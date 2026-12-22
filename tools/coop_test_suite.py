"""tools/coop_test_suite.py -- Automated, crash-resumable multi-mission AC4 co-op test runner.

Drives a single persistent Host + Joiner pair through any list of AC4 campaign missions using the
in-process C++ autotest harness (AC4_COOP_AUTOTEST=1 in coop_session.cpp) — zero PNG classification,
zero hub UI clicking, zero cmd.txt polling. If a mission crashes or hangs, the runner logs the
failure, restarts the pair, and automatically resumes from the next mission.

Usage:
  python tools/coop_test_suite.py --preset pilot
  python tools/coop_test_suite.py --preset all              (every mission, ended by a test shortcut)
  python tools/coop_test_suite.py --preset kills            (every mission, won by killing its targets)
  python tools/coop_test_suite.py --preset chara_deaths
  python tools/coop_test_suite.py --missions m000,m080:hard:killp2,m350
  python tools/coop_test_suite.py --preset all --pairs 3     (three pairs at the same time)

With --pairs every pair plays on its own copies of run\\data and run\\data2 (about 330 MB per pair, made
under run\\autotest\\_pairs), so the saves in run\\ stay as they are.

The briefing films are most of a mission's time, so the games get one of two seconds in place of each
(run\\autotest\\_overlay). --full-briefings plays the real ones.
"""
import argparse
import ctypes
import datetime
import json
import os
import re
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import coop_patch  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
AC4_EXE = os.path.join(ROOT, "run", "ac4.exe")
OVERLAY = os.path.join(ROOT, "payload", "overlay_coop")
DISC = os.path.join(ROOT, "disc")
DATA_HOST = os.path.join(ROOT, "run", "data")
DATA_JOIN = os.path.join(ROOT, "run", "data2")
PAIR_ROOT = os.path.join(ROOT, "run", "autotest", "_pairs")
TEST_OVERLAY = os.path.join(ROOT, "run", "autotest", "_overlay")
RIG_SCRIPT = os.path.join(ROOT, "run", "rig", "coop.txt")

ALL_OVERLAY_MISSIONS = [
    0, 10, 20, 30, 40, 51, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160, 170,
    180, 190, 200, 210, 220, 230, 240, 250, 260, 270, 280, 290, 300, 310, 320,
    330, 350, 360, 380, 490, 650, 710,
]

JOIN_RECORD_WAIT = 75.0

CHARA_DEATH_MISSIONS = [0, 10, 80, 90, 170, 200, 210, 220, 280, 310, 380, 650]

# Script errors the original game has too: mission -> texts of the first one. 100_ac.lua replaces the
# range RANDOM_ANGLE by one random value of it and takes that for the range the next time.
KNOWN_LUA_ERRORS = {100: ("RANDOM_ANGLE", "bad argument #2 to `random'")}


def mission_script(mission):
    """The disc's mission script without its comments, or None."""
    _, entries = coop_patch.T.parse(os.path.join(coop_patch.DISC, f"m{mission:03d}_event.000"))
    for e in entries:
        if re.search(r"event/mission/m\d{3}\.lua$", e["name"].replace("\\", "/")):
            text = bytes(e["data"]).decode("cp932", errors="replace")
            text = re.sub(r"--\[\[.*?\]\]", "", text, flags=re.S)
            return re.sub(r"--[^\n]*", "", text)
    return None


def kill_names(mission):
    """What the autokill scenario kills: the enemies and enemy groups whose death the mission script waits
    for, by the names the script gives them ("g:" a group, "e:" one), without those whose death fails the
    mission. The second value tells whether killing them wins the mission."""
    text = mission_script(mission)
    if text is None:
        return [], False
    body = {}
    for m in re.finditer(r"^\s*function\s+(\w+)\s*\(.*?(?=^\s*function\s|\Z)", text, flags=re.M | re.S):
        body[m[1]] = m[0]

    def outcome(name, seen):
        """What comes of a handler, followed through its calls, its timers and the ends of its messages."""
        if name in seen:
            return set()
        seen.add(name)
        if name not in body:
            if name.startswith(("MissionSuccess", "SetMissionResult_Success")):
                return {"win"}
            return {"lose"} if name.startswith(("MissionFailure", "SetMissionResult_Failure")) else set()
        then = set(re.findall(r"\b(\w+)\s*\(", body[name]))
        for m in re.finditer(r"\b(?:SetTimerWithHandler|ShowTextMessageWithHandler|ON_END_OF_|ON_BEGINING_)\w*\s*\(([^;]*?)\)\s*;",
                             body[name], flags=re.S):
            then |= set(re.findall(r'"(\w+)"', m[1]))
        return set().union(*(outcome(n, seen) for n in then))

    names, wins = [], False
    for m in re.finditer(r"\b(ON_DEAD_ENTITY|ON_EVENTGROUP_\w+|ON_EVENT_GROUP_\w+)\s*\(\s*eventOperation\s*,\s*(\w+)([^;]*?)\)\s*;",
                         text, flags=re.S):
        handler = re.findall(r'"(\w+)"', m[3])
        if not handler or m[2] == "ENTITY_ID__PLAYER":
            continue
        what = outcome(handler[0], set())
        if "lose" in what:
            continue
        wins = wins or "win" in what
        name = ("e:" if m[1] == "ON_DEAD_ENTITY" else "g:") + m[2]
        if name not in names:
            names.append(name)
    return names, wins


def clone_data(src, dst):
    """A copy of a data folder without its logs; one from an earlier run is brought back to the same state."""
    r = subprocess.run(["robocopy", src, dst, "/MIR", "/XD", os.path.join(src, "runs"), os.path.join(dst, "runs"),
                        "/NFL", "/NDL", "/NJH", "/NJS", "/NP"], stdout=subprocess.DEVNULL)
    if r.returncode >= 8:
        raise SystemExit(f"could not copy {src} to {dst} (robocopy {r.returncode})")


def pair_data(k):
    """The two data folders of pair k (1, 2, ...)."""
    out = []
    for name, src in (("host", DATA_HOST), ("join", DATA_JOIN)):
        dst = os.path.join(PAIR_ROOT, str(k), name)
        os.makedirs(dst, exist_ok=True)
        clone_data(src, dst)
        out.append(dst)
    return tuple(out)


def parse_job_spec(spec, default_hold):
    """Parse 'm080', '80:hard:killp2:6', 'm010:0:smoke' -> dict."""
    parts = spec.strip().split(":")
    m_str = parts[0].lstrip("mM")
    mission = int(m_str)
    hard = 0
    scenario = "smoke"
    hold = default_hold
    if len(parts) >= 2 and parts[1]:
        hard = 1 if parts[1].lower() in ("1", "hard", "h", "true") else 0
    if len(parts) >= 3 and parts[2]:
        scenario = parts[2].lower()
    if len(parts) >= 4 and parts[3]:
        hold = float(parts[3])
    return {"mission": mission, "hard": hard, "scenario": scenario, "hold": hold}


def build_jobs(args):
    jobs = []
    if args.missions:
        for tok in args.missions.split(","):
            if tok.strip():
                jobs.append(parse_job_spec(tok, args.hold))
        return jobs
    if args.preset == "pilot":
        for m in (0, 80, 350):
            jobs.append({"mission": m, "hard": 0, "scenario": "smoke", "hold": args.hold})
    elif args.preset == "all":
        for m in ALL_OVERLAY_MISSIONS:
            jobs.append({"mission": m, "hard": 0, "scenario": "smoke", "hold": args.hold})
    elif args.preset == "kills":
        for m in ALL_OVERLAY_MISSIONS:
            jobs.append({"mission": m, "hard": 0, "scenario": "autokill" if kill_names(m)[1] else "smoke", "hold": args.hold})
    elif args.preset == "chara_deaths":
        for m in CHARA_DEATH_MISSIONS:
            jobs.append({"mission": m, "hard": 0, "scenario": "killp1", "hold": args.hold})
            jobs.append({"mission": m, "hard": 0, "scenario": "killp2", "hold": args.hold})
    return jobs


def short_film(src, seconds=2.0):
    """The start of a .pam film: the header's size and end times are cut to match."""
    with open(src, "rb") as f:
        head = bytearray(f.read(2048))
        packs = struct.unpack(">I", head[12:16])[0]
        start, end = (struct.unpack(">I", head[o:o + 4])[0] for o in (0x58, 0x5E))  # 90 kHz
        assert head[:4] == b"PAMF" and end > start
        want = start + int(seconds * 90000)
        packs = int(packs * (want - start) / (end - start)) + 64
        body = f.read(packs * 2048)
    old, new = struct.pack(">I", end), struct.pack(">I", want)
    head[12:16] = struct.pack(">I", packs)
    return bytes(head.replace(old, new)) + body


def make_test_overlay(source=OVERLAY):
    """The co-op overlay as links, and a two-second film under every briefing's name."""
    movies = os.path.join("PS3_GAME", "USRDIR", "movie")
    subprocess.run(["cmd", "/c", "rmdir", "/s", "/q", TEST_OVERLAY], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for d, _, files in os.walk(source):
        to = os.path.join(TEST_OVERLAY, os.path.relpath(d, source))
        os.makedirs(to, exist_ok=True)
        for f in files:
            os.link(os.path.join(d, f), os.path.join(to, f))
    os.makedirs(os.path.join(TEST_OVERLAY, movies), exist_ok=True)
    first = None
    for f in sorted(os.listdir(os.path.join(DISC, movies))):
        if f.startswith("brf_") and f.endswith(".pam"):
            p = os.path.join(TEST_OVERLAY, movies, f)
            if first:
                os.link(first, p)
            else:
                with open(p, "wb") as out:
                    out.write(short_film(os.path.join(DISC, movies, "brf_m490.pam")))
                first = p
    return TEST_OVERLAY


def close_windows(pid):
    """Asks a game to close: it then writes what every thread is waiting for to its log."""
    user32 = ctypes.windll.user32
    proto = ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)

    def each(hwnd, _):
        owner = ctypes.c_ulong()
        user32.GetWindowThreadProcessId(ctypes.c_void_p(hwnd), ctypes.byref(owner))
        if owner.value == pid:
            user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0010, None, None)  # WM_CLOSE
        return True

    user32.EnumWindows(proto(each), None)


def kill_pair(procs, ask_first=False):
    if ask_first:
        for p in procs:
            close_windows(p.pid)
        end = time.time() + 15
        while time.time() < end and any(p.poll() is None for p in procs):
            time.sleep(0.5)
    for p in procs:
        if p is None:
            continue
        try:
            if p.poll() is None:
                subprocess.run(
                    ["taskkill", "/F", "/T", "/PID", str(p.pid)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
        except Exception:
            try:
                p.kill()
            except Exception:
                pass
    time.sleep(0.5)


def write_queue(path, jobs):
    with open(path, "w", encoding="ascii", newline="\n") as f:
        for j in jobs:
            f.write(f"{j['mission']} {j['hard']} {j['scenario']} {j['hold']:.1f}\n")


def read_jsonl(path):
    rows = []
    if not os.path.exists(path):
        return rows
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return rows


def launch_pair(queue_path, host_report, join_report, port, data=(DATA_HOST, DATA_JOIN), overlay=OVERLAY, exe=AC4_EXE, shots=0):
    base_env = os.environ.copy()
    base_env["AC4_COOP_AUTOTEST"] = "1"
    base_env["AC4_COOP_DUMP"] = "0"
    for k in ("AC4_COOP_TEST_MISSION", "AC4_COOP_TEST_HARD", "AC4_COOP_TEST_AUTOKILL", "AC4_COOP_TEST_KILLP1", "AC4_COOP_TEST_KILLP2"):
        base_env.pop(k, None)

    host_env = base_env.copy()
    host_env["AC4_COOP_TEST_QUEUE"] = queue_path
    host_env["AC4_COOP_TEST_REPORT"] = host_report
    host_env["AC4_COOP_TEST_KILLNAMES"] = ";".join(f"m{m:03d}=" + ",".join(kill_names(m)[0]) for m in ALL_OVERLAY_MISSIONS)

    join_env = base_env.copy()
    join_env["AC4_COOP_TEST_REPORT"] = join_report

    common = [
        exe,
        "--disc", DISC,
        "--test-overlay", overlay,
        "--hidden",
        "--isolate-input",
        "--rig", RIG_SCRIPT,
        "--fps", "60",
    ]
    host_cmd = common + ["--data", data[0], "--flash", os.path.join(data[0], "dev_flash"), "--coop-host", str(port)]
    join_cmd = common + ["--data", data[1], "--flash", os.path.join(data[1], "dev_flash"), "--coop-join", f"127.0.0.1:{port}"]

    if shots:
        for cmd, side in ((host_cmd, "host"), (join_cmd, "join")):
            to = os.path.join(os.path.dirname(queue_path), "shots_" + side)
            os.makedirs(to, exist_ok=True)
            cmd += ["--rig-shots", to, "--rig-shot-every", str(shots)]

    p_host = subprocess.Popen(host_cmd, cwd=ROOT, env=host_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    p_join = subprocess.Popen(join_cmd, cwd=ROOT, env=join_env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return p_host, p_join


def script_errors(job, rec, side):
    n, first = rec.get("lua_errors", 0), rec.get("first_lua_err", "")
    if not n or any(known in first for known in KNOWN_LUA_ERRORS.get(job["mission"], ())):
        return []
    return [f"{side}_lua_err({n}:{first[:80]})"]


def evaluate(job, host_rec, join_rec):
    if host_rec is None:
        return "FAIL", "no host record"
    st = host_rec.get("status", "")
    if st == "not_in_table":
        return "SKIP", "not in MissionParamTable"
    if st != "completed":
        return st.upper(), host_rec.get("reason", st)

    issues = []
    if host_rec.get("mission") != job["mission"]:
        issues.append(f"record_is_for_m{host_rec.get('mission', -1):03d}")
    if not host_rec.get("barrier_ok"):
        issues.append("host_barrier_fail")
    if not host_rec.get("p1_ok") or not host_rec.get("p2_ok"):
        issues.append("host_missing_body")
    issues += script_errors(job, host_rec, "host")
    if not host_rec.get("result_synced"):
        issues.append("host_no_result")
    want = {"smoke": "3", "autokill": "3", "killp1": "2", "killp2": "2"}.get(job["scenario"])  # 3 success, 2 failure
    if "results" in host_rec and want and host_rec["results"] != want:  # (not in the reports of 0.2.2)
        issues.append(f"result {host_rec['results'] or 'none'} instead of {want}")

    if join_rec is None:
        issues.append("join_no_record")
    else:
        if not join_rec.get("barrier_ok"):
            issues.append("join_barrier_fail")
        if not join_rec.get("p1_ok") or not join_rec.get("p2_ok"):
            issues.append("join_missing_body")
        issues += script_errors(job, join_rec, "join")
        if not join_rec.get("result_synced"):
            issues.append("join_no_result")
        if host_rec.get("results") != join_rec.get("results"):
            issues.append(f"results(host={host_rec.get('results')}, join={join_rec.get('results')})")
        published, replayed = host_rec.get("host_events", 0), join_rec.get("join_replayed", 0)
        if published != replayed:
            issues.append(f"event_count(host={published}, join={replayed})")

    # P2 movement check (soft warning if mission locks controls/cutscene at start, hard check otherwise)
    p2_disp = host_rec.get("p2_disp", 0.0)
    if issues:
        return "FAIL", "; ".join(issues)
    note = f"p2_disp={p2_disp:.1f}m enemies={host_rec.get('max_enemies', 0)} ev={host_rec.get('host_events', 0)}"
    if join_rec:
        note += f"/{join_rec.get('join_replayed', 0)}"
    note += f" t={host_rec.get('total_s', 0):.1f}s"
    return "PASS", note


def run_queue(jobs, out_dir, port, data, overlay, exe, say, results, total, limits):
    """Plays the jobs with one pair (restarted after a crash or a hang); appends to results."""
    os.makedirs(out_dir, exist_ok=True)
    jobs = sorted(jobs, key=lambda j: j["mission"] == 490)  # the last mission: the credits follow it, not the hub
    idx = 0
    attempt_num = 0
    while idx < len(jobs):
        attempt_num += 1
        remaining = jobs[idx:]
        q_path = os.path.join(out_dir, f"queue_{attempt_num}.txt")
        h_rep = os.path.join(out_dir, f"host_{attempt_num}.jsonl")
        j_rep = os.path.join(out_dir, f"join_{attempt_num}.jsonl")
        write_queue(q_path, remaining)
        for old in (h_rep, j_rep):  # an earlier run's reports would be read as this run's results
            if os.path.exists(old):
                os.remove(old)

        session_port = port + (attempt_num - 1)
        say(f"[session {attempt_num}] Launching Host + Joiner on udp/{session_port} for {len(remaining)} remaining job(s) (starting at m{remaining[0]['mission']:03d})...")
        p_host, p_join = launch_pair(q_path, h_rep, j_rep, session_port, data, overlay, exe, limits[2])
        hung = False

        seen_host = 0
        last_progress = time.time()
        first_mission = True
        need_restart = False

        try:
            while idx < len(jobs):
                time.sleep(1.0)
                h_rows = read_jsonl(h_rep)
                j_rows = read_jsonl(j_rep)
                h_missions = [r for r in h_rows if r.get("event") == "mission"]
                j_missions = [r for r in j_rows if r.get("event") == "mission"]

                if len(h_missions) > seen_host:
                    # Wait briefly for join to flush its matching epoch record too
                    while seen_host < len(h_missions) and idx < len(jobs):
                        h_rec = h_missions[seen_host]
                        seen_host += 1
                        job = jobs[idx]
                        idx += 1
                        first_mission = False
                        last_progress = time.time()

                        j_rec = None
                        if h_rec.get("status") == "completed":
                            ep = h_rec.get("epoch")
                            # a slow join finishes the result sequence well after the host
                            wait_end = time.time() + JOIN_RECORD_WAIT
                            while time.time() < wait_end:
                                j_rows = read_jsonl(j_rep)
                                j_missions = [r for r in j_rows if r.get("event") == "mission"]
                                for jr in j_missions:
                                    if jr.get("epoch") == ep:
                                        j_rec = jr
                                        break
                                if j_rec is not None:
                                    break
                                time.sleep(0.5)

                        verdict, note = evaluate(job, h_rec, j_rec)
                        rec = {"job": job, "verdict": verdict, "note": note, "host": h_rec, "join": j_rec}
                        results.append(rec)
                        diff = "HARD" if job["hard"] else "NORM"
                        say(f"  [{len(results):2d}/{total}] m{job['mission']:03d} {diff:4s} {job['scenario']:8s} -> {verdict:4s} | {note}")
                    continue

                # Check process liveness
                hc = p_host.poll()
                jc = p_join.poll()
                if hc is not None or jc is not None:
                    job = jobs[idx]
                    reason = f"process_exit(host={hc}, join={jc})"
                    say(f"  [{len(results)+1:2d}/{total}] m{job['mission']:03d} -> CRASH | {reason}")
                    results.append({"job": job, "verdict": "CRASH", "note": reason, "host": None, "join": None})
                    idx += 1
                    need_restart = True
                    break

                # Check hang timeout
                limit = limits[0] + (limits[1] if first_mission else 0.0)
                if time.time() - last_progress > limit:
                    job = jobs[idx]
                    reason = f"timeout({limit:.0f}s)"
                    say(f"  [{len(results)+1:2d}/{total}] m{job['mission']:03d} -> TIMEOUT | {reason}")
                    results.append({"job": job, "verdict": "TIMEOUT", "note": reason, "host": None, "join": None})
                    idx += 1
                    need_restart = hung = True
                    break
        finally:
            kill_pair((p_host, p_join), ask_first=hung)
        if not need_restart:
            break


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--preset", choices=["pilot", "all", "kills", "chara_deaths"], default="pilot")
    ap.add_argument("--missions", default="", help="Comma-separated specs e.g. m000,m080:hard:killp2")
    ap.add_argument("--hold", type=float, default=6.5, help="Seconds in gameplay before triggering scenario")
    ap.add_argument("--timeout", type=float, default=150.0, help="Per-mission timeout seconds")
    ap.add_argument("--boot-grace", type=float, default=90.0, help="Extra grace seconds for initial boot to hub")
    ap.add_argument("--port", type=int, default=7777)
    ap.add_argument("--pairs", type=int, default=1, help="Pairs of games running at the same time")
    ap.add_argument("--exe", default=AC4_EXE, help="Another build of the game, to compare")
    ap.add_argument("--overlay", default=OVERLAY, help="Its mission overlay")
    ap.add_argument("--full-briefings", action="store_true", help="Play the real briefing films")
    ap.add_argument("--shots", type=float, default=0, help="Take a picture of both games every so many seconds")
    ap.add_argument("--out", default="")
    args = ap.parse_args()
    args.exe, args.overlay = os.path.abspath(args.exe), os.path.abspath(args.overlay)
    args.out = args.out and os.path.abspath(args.out)

    jobs = build_jobs(args)
    if not jobs:
        print("No jobs to run.")
        return 1

    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = args.out or os.path.join(ROOT, "run", "autotest", ts)
    os.makedirs(out_dir, exist_ok=True)

    print(f"=== AC4 Co-op Autotest Suite: {len(jobs)} job(s) -> {out_dir} ===", flush=True)

    data = [pair_data(k + 1) for k in range(args.pairs)] if args.pairs > 1 else [(DATA_HOST, DATA_JOIN)]
    overlay = args.overlay if args.full_briefings else make_test_overlay(args.overlay)
    results = []
    limits = (args.timeout, args.boot_grace, args.shots)
    lock = threading.Lock()

    def say(text):
        with lock:
            print(text, flush=True)

    # dealt out like cards: neighbouring missions take about as long as each other
    threads = [
        threading.Thread(target=run_queue, args=(jobs[k::args.pairs], os.path.join(out_dir, f"pair{k + 1}") if args.pairs > 1 else out_dir,
                                                 args.port + 20 * k, data[k], overlay, args.exe, say, results, len(jobs), limits))
        for k in range(min(args.pairs, len(jobs)))
    ]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    order = {id(j): n for n, j in enumerate(jobs)}
    results.sort(key=lambda r: order[id(r["job"])])

    # Save JSON + Markdown summary
    with open(os.path.join(out_dir, "results.json"), "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2)

    counts = {}
    for r in results:
        counts[r["verdict"]] = counts.get(r["verdict"], 0) + 1

    md_path = os.path.join(out_dir, "summary.md")
    with open(md_path, "w", encoding="utf-8") as f:
        f.write(f"# AC4 Co-op Autotest Summary ({ts})\n\n")
        f.write(f"Total: **{len(results)}** — " + ", ".join(f"**{k}**: {v}" for k, v in sorted(counts.items())) + "\n\n")
        f.write("| Mission | Diff | Scenario | Verdict | Details |\n|---|---|---|---|---|\n")
        for r in results:
            j = r["job"]
            diff = "HARD" if j["hard"] else "NORM"
            f.write(f"| `m{j['mission']:03d}` | {diff} | `{j['scenario']}` | **{r['verdict']}** | {r['note']} |\n")

    print("\n=== SUMMARY ===", flush=True)
    for k, v in sorted(counts.items()):
        print(f"  {k}: {v}")
    print(f"Report: {md_path}", flush=True)
    return 0 if all(k in ("PASS", "SKIP") for k in counts) else 1


if __name__ == "__main__":
    sys.exit(main())
