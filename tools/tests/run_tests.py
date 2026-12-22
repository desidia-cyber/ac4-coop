"""Offline tests of the co-op layer: no game needed, a few seconds.

  python tools/tests/run_tests.py [--lua <lua 5.0 exe>] [--clang <clang++>]

  1. barrier_test.cpp   every decision of the load barrier (coop_barrier.h)
  2. net_test.cpp       the UDP link against a scripted partner (coop_net.cpp)
  3. steam_test.cpp     the Steam transport against a made-up Steam (coop_steam.cpp)
  4. lua_runtime_test   every patched mission script against a mock engine: identical to the disc's
                        script without co-op, and host and join asking the engine for the same things
  5. lua_object_test    the same for the scripts of single enemies and objects
  6. ai_distance_test   the AI scripts that measure the distance to the player: to the nearer one in co-op
  7. ai_region_test     the AI scripts that ask whether the player is in an area: of the right player

The scripts come from disc\\ and payload\\overlay_coop. Lua 5.0 (the game's version) is not part of the
toolchain: build lua-5.0.3 and pass its path, or set AC4_LUA50. Without it that part is skipped."""
import argparse
import glob
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
MOCK = os.path.join(HERE, "mock_engine.lua")
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import bnd3tool as T  # noqa: E402
import coop_patch  # noqa: E402

WORLD = r"PS3_GAME\USRDIR\bind\world"


def find_clang():
    hits = glob.glob(os.path.join(ROOT, "ac4-port", "local", "tools", "llvm-mingw*", "bin", "clang++.exe"))
    hits += glob.glob(os.path.join(ROOT, "tools", "llvm-mingw*", "bin", "clang++.exe"))
    return hits[0] if hits else ""


def build(clang, tmp, name, *flags):
    exe = os.path.join(tmp, name + ".exe")
    env = dict(os.environ, PATH=os.path.dirname(clang) + os.pathsep + os.environ["PATH"])
    src = os.path.join(ROOT, "ac4-port", "src")
    cmd = [clang, "-std=c++20", "-O1", "-static", "-I", src, "-I", os.path.join(src, "runtime", "game"),
           os.path.join(HERE, name + ".cpp"), "-o", exe, *flags]
    subprocess.run(cmd, check=True, env=env)
    return exe


def barrier(clang, tmp):
    return subprocess.run([build(clang, tmp, "barrier_test")]).returncode == 0


def net(clang, tmp):
    exe = build(clang, tmp, "net_test", "-lws2_32", "-w")
    cases = int(subprocess.run([exe], capture_output=True, text=True).stdout)
    ok = True
    for i in range(cases):
        r = subprocess.run([exe, str(i)], capture_output=True, text=True, timeout=30)
        print(r.stdout if r.returncode else r.stdout.splitlines()[-1], flush=True)
        ok &= r.returncode == 0
    return ok


def steam(clang, tmp):
    exe = build(clang, tmp, "steam_test", "-w")
    return all([subprocess.run([exe, side]).returncode == 0 for side in ("host", "join")])


def script_of(path):
    _, entries = T.parse(path)
    for e in entries:
        if re.search(r"event/mission/m\d{3}\.lua$", e["name"].replace("\\", "/")):
            return bytes(e["data"])
    return None


def lua_runtime(lua, tmp):
    common = os.path.join(ROOT, "disc", "PS3_GAME", "USRDIR", "common").replace("\\", "/")
    overlay = os.path.join(ROOT, "payload", "overlay_coop", WORLD)
    ok = True
    for f in sorted(os.listdir(overlay)):
        if not f.endswith("_event.000"):
            continue
        paths = []
        for tag, d in (("coop", overlay), ("disc", os.path.join(ROOT, "disc", WORLD))):
            p = os.path.join(tmp, f[:4] + "_" + tag + ".lua")
            with open(p, "wb") as out:
                out.write(script_of(os.path.join(d, f)))
            paths.append(p.replace("\\", "/"))
        r = subprocess.run([lua, os.path.join(HERE, "lua_runtime_test.lua"), common, *paths, f[:4], MOCK])
        ok &= r.returncode == 0
    return ok


def lua_objects(lua, tmp):
    common = os.path.join(ROOT, "disc", "PS3_GAME", "USRDIR", "common").replace("\\", "/")
    overlay = os.path.join(ROOT, "payload", "overlay_coop", WORLD)
    ok = True
    for f in sorted(os.listdir(overlay)):
        if not f.endswith("_mission.000"):
            continue
        for e in T.parse(os.path.join(overlay, f))[1]:
            data = bytes(e["data"])
            if b"AC4 CO-OP SUB-SCRIPT RUNTIME" not in data:
                continue
            name = re.split(r"[\\/]", e["name"])[-1]
            p = os.path.join(tmp, name)
            with open(p, "wb") as out:
                out.write(data)
            r = subprocess.run([lua, os.path.join(HERE, "lua_object_test.lua"), common, p.replace("\\", "/"), name, MOCK])
            ok &= r.returncode == 0
    return ok


def ai_distance(lua, tmp):
    common = os.path.join(ROOT, "disc", "PS3_GAME", "USRDIR", "common").replace("\\", "/")
    ok = True
    for bundle, script in (("m110_mission.000", "110_friend.lua"), ("m150_mission.000", "150_ac_hasen11.lua")):
        paths = []
        for tag, d in (("coop", os.path.join(ROOT, "payload", "overlay_coop", WORLD)), ("disc", os.path.join(ROOT, "disc", WORLD))):
            data = [bytes(e["data"]) for e in T.parse(os.path.join(d, bundle))[1] if re.split(r"[\\/]", e["name"])[-1] == script]
            p = os.path.join(tmp, tag + "_" + script)
            with open(p, "wb") as out:
                out.write(data[0])
            paths.append(p.replace("\\", "/"))
        ok &= subprocess.run([lua, os.path.join(HERE, "ai_distance_test.lua"), common, *paths, script]).returncode == 0
    return ok


def ai_region(lua, tmp):
    common = os.path.join(ROOT, "disc", "PS3_GAME", "USRDIR", "common").replace("\\", "/")
    ok = True
    for script, modes in coop_patch.REGION_CHECKS.items():
        bundle = "m%s_mission.000" % script[:3]
        paths = []
        for tag, d in (("coop", os.path.join(ROOT, "payload", "overlay_coop", WORLD)), ("disc", os.path.join(ROOT, "disc", WORLD))):
            data = [bytes(e["data"]) for e in T.parse(os.path.join(d, bundle))[1] if re.split(r"[\\/]", e["name"])[-1] == script]
            p = os.path.join(tmp, tag + "_" + script)
            with open(p, "wb") as out:
                out.write(data[0])
            paths.append(p.replace("\\", "/"))
        code = re.sub(r"--[^\n]*", "", data[0].decode("cp932", errors="replace"))
        zones = sorted(set(re.findall(r"PlayerIsInRegion\s*\(\s*context\s*,\s*(\w+)", code)))
        args = ["%s=%s" % (z, modes.get(z, modes[""])) for z in zones]
        ok &= subprocess.run([lua, os.path.join(HERE, "ai_region_test.lua"), common, *paths, script, *args]).returncode == 0
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--lua", default=os.environ.get("AC4_LUA50", ""))
    ap.add_argument("--clang", default=find_clang())
    a = ap.parse_args()
    results = {}
    with tempfile.TemporaryDirectory() as tmp:
        results["barrier"] = barrier(a.clang, tmp) if a.clang else None
        results["net"] = net(a.clang, tmp) if a.clang else None
        results["steam"] = steam(a.clang, tmp) if a.clang else None
        results["lua runtime"] = lua_runtime(a.lua, tmp) if a.lua else None
        results["lua objects"] = lua_objects(a.lua, tmp) if a.lua else None
        results["ai distance"] = ai_distance(a.lua, tmp) if a.lua else None
        results["ai region"] = ai_region(a.lua, tmp) if a.lua else None
    for k, v in results.items():
        print("%-12s %s" % (k, "PASS" if v else "SKIPPED (tool missing)" if v is None else "FAIL"))
    return 1 if False in results.values() else 0


if __name__ == "__main__":
    sys.exit(main())
