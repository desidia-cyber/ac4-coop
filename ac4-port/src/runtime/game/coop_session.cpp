// Co-op session layer: lobby, mission start, load barrier, host->join mission events, Lua channel.
// See coop_session.h for the contract and research\28_HOST_DRIVEN_SESSION.md for the measurements.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "ppu/ppu_recomp.h"
#include "runtime/game/coop_barrier.h"
#include "runtime/game/coop_body.h"
#include "runtime/game/coop_build.h"
#include "runtime/game/coop_entities.h"
#include "runtime/game/coop_net.h"
#include "runtime/game/coop_session.h"
#include "runtime/game/frame_policy.h"
#include "runtime/game/key_assign.h"
#include "runtime/game/menu_mouse.h"
#include "runtime/gpu/window.h"
#include "runtime/log.h"
#include "runtime/memory.h"

void f_002a0bd4(ppu::Ctx&);  // lua_pushlstring(L, s, len)
void f_007cca94(ppu::Ctx&);  // the mission screen's sortie start (hooked: sortie_start)
void f_009723e0(ppu::Ctx&);  // MissionParamTable* getter (used by f_007ce2e4)
void f_00972da0(ppu::Ctx&);  // MissionParamEntry* lookup(table, index): r16(entry + 2) == mission number
void f_00b0e4d8(ppu::Ctx&);  // SetMissionResult (vtable 0x101463c0 slot 0x88)
void f_00b0e2bc(ppu::Ctx&);  // SetMissionCAPEvent (vtable 0x101463c0 slot 0x38)
void f_00b0e2e4(ppu::Ctx&);  // SetMissionEndingFlowCAPEvent (vtable 0x101463c0 slot 0x3c)
void f_00b0ebe0(ppu::Ctx&);  // SetMissionMode (vtable 0x101463c0 slot 0x100)
void f_00b0e718(ppu::Ctx&);  // SetEnableImmortal (vtable 0x101463c0 slot 0x114)

namespace {

using ppu::r32;
using ppu::r8;
namespace cs = rt::game::coopsession;
namespace net = rt::game::coopnet;

constexpr uint8_t kTypeLobby = 4;
constexpr uint8_t kTypeEvent = 5;
constexpr uint8_t kTypeDesign = 6;
constexpr uint8_t kDesignChunks = 8;
constexpr uint16_t kDesignChunkSize = cs::kAcDesignBytes / kDesignChunks;  // 960 bytes x 8 = 7680
static_assert(kDesignChunks * kDesignChunkSize == cs::kAcDesignBytes, "design chunking exact");
// The scene tree around the hub (research\28 s2, measured in run s28a): the root scene (vtable
// 0x10130680) keeps its children pre-built: +104 the hub (MissionSelectScene, 0x1013b3b0), +92 the
// mission launcher (0x1013a820, mission record at +68). Accepting a mission in the hub makes the root
// switch to the launcher (f_0073da70 -> f_0074cf88: +24 next, +28 request, +60/+64 fades 1.0/0.5).
constexpr u32 kRootVt = 0x10130680;
// The mission-flow scene (vtable 0x101385f8) is what the player is on while choosing a mission and
// preparing (its sub-scene 0x10138598 is the mission list with GARAGE). Its sortie child (+68,
// vtable 0x10138b18) is started by f_007cca94(flow, mission index, r5, r6) - the real "start this
// mission" (run s28c: the flow scene itself is built on every hub entry, with the default mission).
constexpr u32 kFlowVt = 0x101385f8, kFlowSortie = 68, kSortieVt = 0x10138b18;
// The mission list the flow scene runs as its sub-scene (vtable 0x10138598). Its update is the generic
// menu-scene update f_004dd4d0 (slot 3), which dispatches the list's confirm back to the flow scene
// (f_007cce6c -> f_007cca94): the join's automatic start is made from the same place (run s28d).
constexpr u32 kMissionListVt = 0x10138598;
std::atomic<u32> g_flow{0};  // the latest mission-flow scene (ctor_b this)
std::atomic<double> g_at_list_tick{0};  // test runs: when the mission list was last updated
// The TOC (r2) of the mission-flow code, seen at its constructor: f_007cca94 addresses its globals
// through r2, and the menu update that reaches it does so through a function descriptor with its
// own TOC - calling it with the menu's r2 read garbage and crashed (run s28f).
std::atomic<u64> g_flow_toc{0};

// The sortie start's arguments as one lobby word: index (16 bits), r5 (signed 8), r6 (1), valid bit.
uint32_t key_encode(u64 r4, u64 r5, u64 r6) {
  return 0x80000000u | (u32(r4) & 0xffffu) | ((u32(r5) & 0xffu) << 16) | ((u32(r6) & 1u) << 24);
}
void key_decode(uint32_t k, ppu::Ctx& ctx) {
  ctx.r[4] = u64(k & 0xffffu);
  ctx.r[5] = u64(s64(int8_t((k >> 16) & 0xffu)));
  ctx.r[6] = u64((k >> 24) & 1u);
}
thread_local bool t_in_autostart = false;
bool g_join_ready = false;          // join: confirmed its sortie before the host had started one
uint16_t g_autostart_tried = 0;     // join: the host epoch the automatic start was last tried for
// join: the last host epoch this instance started. A mission is entered once: after it ends here (or
// the player quits it) while the host is still in it, it is not started again (run s28g re-entered
// epoch 30465 and replayed its events a second time).
std::atomic<uint16_t> g_join_played{0};

#pragma pack(push, 1)
struct LobbyWire {
  uint8_t phase;
  uint8_t role;  // 1 host, 2 join
  uint16_t mission;
  uint16_t epoch;
  uint16_t design_mask;  // bits 0..7: chunks of peer's AC design received for this epoch
  uint32_t key;          // the sortie start's arguments (key_encode), 0 = none
  uint32_t ev_ack;       // join: the highest event seq received contiguously
  uint32_t ev_count;     // host: events published in this epoch
  uint8_t keys_valid;    // 1 when keys[19] holds this player's live control table (TYPE A/B/CUSTOM)
  uint8_t keys[19];      // rt::game::kSlotCount (operator +60 / +80)
  uint16_t mod_version;  // since 0.2.3 (cs::kModVersion); a shorter packet comes from an older release
};
constexpr size_t kLobbyWireV022 = offsetof(LobbyWire, mod_version);
struct EventWire {
  uint16_t epoch;
  uint16_t len;
  uint32_t seq;  // 1-based within the epoch
};
struct DesignWire {
  uint16_t epoch;
  uint8_t chunk;
  uint8_t total;
  uint16_t len;
  uint16_t reserved;
};
#pragma pack(pop)
static_assert(rt::game::kSlotCount == 19, "LobbyWire keys[] matches kSlotCount");

std::mutex g_mu;

// Local state.
std::atomic<uint8_t> g_phase{cs::kMenu};
std::atomic<uint16_t> g_epoch{0};
std::atomic<uint16_t> g_mission{0};  // the mission number (Ac4SortieScene +7976), for display
std::atomic<uint32_t> g_key{0};      // the sortie being played (key_encode of f_007cca94's arguments)
std::atomic<u32> g_root{0};          // the root scene, from the scene-change log
// The load barrier decided to run this sortie without the partner: no second AC, no event relay, the
// mission scripts run as they do in the original game (epoch 0). Until the sortie ends.
std::atomic<bool> g_solo{false};
std::atomic<bool> g_barrier_waiting{false};  // the game's own thread is held in load_barrier
bool g_last_was_solo = false;                // the sortie before this one ended up without the partner
double g_sortie_since = -1;                  // when phase kSortie began (a start the game then refuses)
double g_autostart_at = -1e9, g_idle_since = -1;
// join: a start decided inside the menu frame, made after it (autostart_after_frame)
// the per-player objects (vtable 0x101463c0) of the two copies of the mission script, [1] and [2]
constexpr u32 kPlayerObjVt = 0x101463c0u;
std::atomic<u32> g_player_obj[3] = {0, 0, 0};
std::atomic<uint16_t> g_kill_epoch{0};  // test aid: the epoch whose success stopped the autokill
std::atomic<uint16_t> g_result_epoch{0};  // epoch in which SetMissionResult or EndingFlow already ran
std::atomic<int> g_lua_handler_depth{0};  // >0 while inside a wrapped mXXX.lua handler (host or join replay)
thread_local bool t_in_native_exec = false;
bool g_autostart_pending = false;
u32 g_autostart_flow = 0, g_autostart_key = 0;
uint16_t g_epoch_counter = 0;

// Peer state (last lobby).
struct Peer {
  uint8_t phase = cs::kMenu;
  uint16_t mission = 0, epoch = 0;
  uint16_t design_mask = 0;
  uint32_t key = 0;
  uint32_t ev_ack = 0, ev_count = 0;
  bool keys_valid = false;
  uint8_t keys[19] = {};
  uint16_t mod_version = 0;  // 0: a release before 0.2.3
  double at = -1e9;
} g_peer;

// AC design exchange (7680 bytes = 7660 schematic + 20 colour bytes), keyed by epoch.
uint8_t g_local_design[cs::kAcDesignBytes] = {};
bool g_local_design_valid = false;
uint8_t g_peer_design[cs::kAcDesignBytes] = {};
uint16_t g_peer_design_epoch = 0;
uint16_t g_peer_design_mask = 0;
double g_last_design_send = -1e9;

// Host: events of the current epoch, seq = index + 1.
std::vector<std::string> g_events;
// Host: both copies of the mission script (one per player body) run most handlers, each publishing it.
// The join replays into one copy, so a publication by one copy that the other already made just now is
// left out. These are the ones the other copy has not matched yet.
struct Unpaired {
  std::string call;  // handler name and arguments, without the query results
  char copy;         // '1' or '2'
  double at;
};
std::vector<Unpaired> g_unpaired;
// The endless watches' calls by subject ("EtBoss" of OnNear_EtBoss and OnFar_EtBoss): the one the join was
// last told about, when it last ran here and when it was published.
struct LevelCall {
  std::string call;
  double seen = 0, published = 0;
};
std::map<std::string, LevelCall> g_level;
constexpr double kPairWindow = 1.0;  // seconds; observed pairs are at most a few frames apart
double g_last_resend = -1e9;

// Join: received events by seq, demuxed into main (mXXX.lua) and per-instance sub-script
// (chara/*.lua, obj/*.lua) FIFO queues as soon as contiguous seqs arrive.
std::map<uint32_t, std::string> g_rx;
std::deque<std::string> g_main_q;
std::unordered_map<std::string, std::deque<std::string>> g_sub_q;
// Chara/object sub-scripts: one Lua state per script file, shared by every object running it. Instances
// are told apart by the object behind each call's eventOperation, and named by what both machines agree
// on: the script, the object's mission id and where it was placed.
std::map<std::pair<std::string, u32>, std::string> g_sub_ids;  // (script, object address) -> name
std::unordered_map<std::string, uint32_t> g_sub_counts;        // objects sharing one name: "~2", "~3"
uint32_t g_rx_next = 1;
uint32_t g_rx_contig = 0;
uint32_t g_replayed_count = 0;

void dispatch_rx_locked() {
  while (true) {
    auto it = g_rx.find(g_rx_next);
    if (it == g_rx.end()) break;
    std::string ev = std::move(it->second);
    g_rx.erase(it);
    ++g_rx_next;
    if (ev.size() > 3 && ev[0] == '\1' && ev[1] == 'S' && ev[2] == '\2') {
      const size_t sep = ev.find('\2', 3);
      if (sep != std::string::npos) {
        g_sub_q[ev.substr(3, sep - 3)].push_back(ev.substr(sep + 1));
      }
    } else {
      g_main_q.push_back(std::move(ev));
    }
  }
}

double g_last_lobby = -1e9;
double g_body_gone_since = -1;
// A line on the HUD that goes away by itself, and since when the partner has been silent (g_mu).
std::string g_notice;
double g_notice_until = -1, g_lost_since = -1;
std::string g_title;
uint64_t g_polls_sec = 0, g_events_sec = 0;
double g_last_stat = -1e9;

// --- Automated multi-mission co-op test harness (AC4_COOP_AUTOTEST=1) -------------------------
struct TestJob {
  int mission = 0;
  int hard = 0;
  std::string scenario = "smoke";  // smoke | killp1 | killp2 | autokill
  double hold_s = 7.0;
};
struct TestStats {
  bool active = false;
  bool ever_played = false;
  uint16_t epoch = 0;
  int mission = -1;
  int hard = 0;
  std::string scenario;
  double sortie_t0 = 0;
  double barrier_s = 0;
  double playing_t0 = -1;
  bool barrier_ok = false;
  bool solo = false, solo_result = false;
  bool design_ok = false;
  bool p1_ok = false;
  bool p2_ok = false;
  bool has_p2_origin = false;
  double p2_origin[3] = {};
  double p2_max_disp = 0;
  size_t max_enemies = 0;
  uint32_t lua_errors = 0;
  std::string first_lua_err;
  std::string results;  // the mission results that were set (2 failure, 3 success), repeats left out
};

std::once_flag g_at_init_once;
bool g_at_on = false;
std::string g_at_report_path;
std::vector<TestJob> g_at_queue;
size_t g_at_idx = 0;
bool g_at_has_cur = false;
TestJob g_at_cur;
bool g_at_suite_done_logged = false;
double g_at_hub_ready_since = -1;
TestStats g_at_stats;

std::string json_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(char(c));
    } else if (c >= 0x20 && c < 0x7f) {
      out.push_back(char(c));
    } else {
      out.push_back(' ');
    }
  }
  return out;
}

void at_init() {
  std::call_once(g_at_init_once, [] {
    const char* v = std::getenv("AC4_COOP_AUTOTEST");
    g_at_on = (v && v[0] == '1');
    if (!g_at_on) return;
    if (const char* rp = std::getenv("AC4_COOP_TEST_REPORT"); rp && *rp) g_at_report_path = rp;
    if (const char* qp = std::getenv("AC4_COOP_TEST_QUEUE"); qp && *qp) {
      std::ifstream in(qp);
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (size_t h = line.find('#'); h != std::string::npos) line.resize(h);
        std::istringstream ls(line);
        TestJob j;
        if (!(ls >> j.mission)) continue;
        if (ls >> j.hard) {
          if (ls >> j.scenario) {
            double hs = 0;
            if (ls >> hs && hs > 0) j.hold_s = hs;
          }
        }
        g_at_queue.push_back(j);
      }
      LOG_W("coop", "COOP AUTOTEST: loaded %zu mission job(s) from %s", g_at_queue.size(), qp);
    }
    LOG_W("coop", "COOP AUTOTEST: enabled (report=%s)", g_at_report_path.empty() ? "-" : g_at_report_path.c_str());
  });
}

void at_write_line(const std::string& json_line) {
  if (g_at_report_path.empty()) return;
  std::ofstream out(g_at_report_path, std::ios::app);
  if (out) {
    out << json_line << "\n";
    out.flush();
  }
}

bool is_on_mission_screen() {
  const std::string scenes = rt::game::live_scenes();
  if (scenes.find("MissionSelectScene") == std::string::npos) return false;
  for (size_t a = 0; a < scenes.size();) {
    size_t b = scenes.find(',', a);
    if (b == std::string::npos) b = scenes.size();
    const std::string n = scenes.substr(a, b - a);
    if (!n.empty() && n != "MissionSelectScene" && n != "TitleAfterInitScene") return false;
    a = b + 1;
  }
  return true;
}

double now_s() { return rt::log_time(); }

void set_notice(const std::string& text, double seconds) {
  std::lock_guard lk(g_mu);
  g_notice = text;
  g_notice_until = now_s() + seconds;
}

// ESC held while this game has the keyboard. The rig has no keyboard: AC4_COOP_TEST_ESC=<seconds> holds
// it from that time in the barrier on.
bool esc_held(double waited) {
  if (g_at_on) {
    static const char* const v = std::getenv("AC4_COOP_TEST_ESC");
    if (v && *v && waited >= std::atof(v)) return true;
  }
  if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) == 0) return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

std::string version_name(uint16_t v) {
  return v ? ac4::strprintf("0.%u.%u", unsigned(v / 10), unsigned(v % 10)) : std::string("0.2.2 or older");
}

bool host() { return net::role_host(); }
bool join() { return net::role_join(); }

void send_lobby() {
  LobbyWire w{};
  w.phase = g_phase.load();
  w.role = host() ? 1 : 2;
  w.mission = g_mission.load();
  w.epoch = g_epoch.load();
  w.key = g_key.load();
  w.mod_version = cs::kModVersion;
  u8 local_keys[rt::game::kSlotCount] = {};
  if (rt::game::key_assignment(local_keys)) {
    w.keys_valid = 1;
    std::memcpy(w.keys, local_keys, sizeof w.keys);
  }
  {
    std::lock_guard lk(g_mu);
    w.design_mask = (g_peer_design_epoch == w.epoch) ? g_peer_design_mask : 0;
    w.ev_ack = g_rx_contig;
    w.ev_count = uint32_t(g_events.size());
  }
  net::send_raw(kTypeLobby, &w, sizeof w);
  g_last_lobby = now_s();
}

// Sync partner's in-game control scheme (TYPE A / TYPE B / CUSTOM, 19 slots) onto P2's pad
// operator (+60 and +80, matching f_00b5129c_guest), so players can use different control types.
void sync_peer_key_assignment() {
  const u32 op = rt::game::coop_p2_operator();
  if (!op || !rt::vm::committed(op + 60, 40)) return;
  uint8_t pkeys[19] = {};
  {
    std::lock_guard lk(g_mu);
    if (!g_peer.keys_valid) return;
    std::memcpy(pkeys, g_peer.keys, sizeof pkeys);
  }
  bool diff = false;
  for (u32 i = 0; i < 19; ++i) {
    if (r8(op + 80 + i) != pkeys[i] || r8(op + 60 + i) != pkeys[i]) {
      diff = true;
      break;
    }
  }
  if (!diff) return;
  for (u32 i = 0; i < 19; ++i) {
    ppu::w8(op + 60 + i, pkeys[i]);
    ppu::w8(op + 80 + i, pkeys[i]);
  }
  std::string s;
  for (u32 i = 0; i < 19; ++i) s += ac4::strprintf(" %02x", pkeys[i]);
  LOG_I("coop", "COOP INPUT: applied partner control scheme to P2 operator 0x%08x:%s", op, s.c_str());
}

void send_missing_design_chunks() {
  const uint16_t ep = g_epoch.load();
  if (!ep) return;
  uint8_t local_copy[cs::kAcDesignBytes];
  uint16_t peer_mask = 0;
  {
    std::lock_guard lk(g_mu);
    if (!g_local_design_valid) return;
    if (g_peer.epoch == ep) peer_mask = g_peer.design_mask;
    if ((peer_mask & 0xffu) == 0xffu) return;
    std::memcpy(local_copy, g_local_design, sizeof local_copy);
  }
  uint8_t buf[sizeof(DesignWire) + kDesignChunkSize];
  for (uint8_t c = 0; c < kDesignChunks; ++c) {
    if (peer_mask & (1u << c)) continue;
    DesignWire dw{};
    dw.epoch = ep;
    dw.chunk = c;
    dw.total = kDesignChunks;
    dw.len = kDesignChunkSize;
    std::memcpy(buf, &dw, sizeof dw);
    std::memcpy(buf + sizeof dw, local_copy + size_t(c) * kDesignChunkSize, kDesignChunkSize);
    net::send_raw(kTypeDesign, buf, sizeof buf);
  }
  g_last_design_send = now_s();
}

void send_event(uint16_t epoch, uint32_t seq, const std::string& text) {
  uint8_t buf[1192];  // a 1200-byte datagram less coop_net's 8-byte header
  EventWire w{};
  w.epoch = epoch;
  w.len = uint16_t(text.size() > sizeof buf - sizeof w ? sizeof buf - sizeof w : text.size());
  if (w.len < text.size()) {
    // The tail is the list of query results: end it between two of them, so that the join asks its own
    // game for the missing ones instead of reading half a number.
    if (const size_t cut = text.rfind('\2', w.len - 1); cut != std::string::npos && cut > text.find('\3')) w.len = uint16_t(cut);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 20)
      LOG_E("coop", "COOP EV: event #%u is %zu bytes, cut to %u", seq, text.size(), unsigned(w.len));
  }
  w.seq = seq;
  std::memcpy(buf, &w, sizeof w);
  std::memcpy(buf + sizeof w, text.data(), w.len);
  net::send_raw(kTypeEvent, buf, sizeof w + w.len);
}

// Host: resend everything the join has not acknowledged (bounded per call).
void resend_events() {
  if (!host()) return;
  const uint16_t ep = g_epoch.load();
  if (!ep) return;
  std::vector<std::pair<uint32_t, std::string>> out;
  {
    std::lock_guard lk(g_mu);
    if (g_peer.epoch != ep) return;  // the join is not in this mission yet: it gets them on arrival
    const uint32_t from = g_peer.ev_ack + 1;
    for (uint32_t s = from; s <= g_events.size() && out.size() < 24; ++s) out.emplace_back(s, g_events[s - 1]);
  }
  for (auto& e : out) send_event(ep, e.first, e.second);
}

void set_title(const std::string& t) {
  if (t == g_title) return;
  g_title = t;
  rt::gpu::window_set_title(t);
  LOG_I("coop", "COOP SESSION: %s", t.c_str());
}

// The partner is in the mission this instance is in (g_mu held).

const char* phase_name(uint8_t p) {
  switch (p) {
    case cs::kMenu: return "menu";
    case cs::kSortie: return "sortie";
    case cs::kBarrier: return "ready";
    case cs::kPlaying: return "playing";
  }
  return "?";
}

void update_title() {
  const bool up = net::peer_present();
  Peer p;
  {
    std::lock_guard lk(g_mu);
    p = g_peer;
  }
  std::string role = host() ? "HOST" : "JOIN";
  std::string s = "Armored Core 4 co-op [" + role;
  if (net::transport_steam()) {
    std::string st = net::transport_status();
    if (!st.empty()) s += " | " + st;
  }
  s += "] ";
  if (!up) {
    const std::string why = net::link_problem();
    if (!why.empty())
      s += "- " + why;
    else if (g_solo.load())
      s += "- playing this mission alone";
    else
      s += host() ? "- waiting for the partner to connect" : "- connecting to the host...";
  } else if (g_solo.load()) {
    s += ac4::strprintf("- playing this mission alone | partner: %s %03u", phase_name(p.phase), p.mission);
  } else if (g_phase.load() == cs::kMenu && p.at > 0 && p.mod_version != cs::kModVersion) {
    s += "- the partner's mod is version " + version_name(p.mod_version) + ", yours is " + version_name(cs::kModVersion) +
         ": both should install the same release";
  } else if (join() && g_phase.load() == cs::kPlaying && p.phase == cs::kMenu) {
    s += "- host returned to the hub (pause and quit to rejoin)";
  } else if (join() && g_phase.load() == cs::kPlaying && (p.phase == cs::kSortie || p.phase == cs::kBarrier) &&
             p.epoch && p.epoch != g_epoch.load()) {
    s += "- host restarted the mission (pause -> Retry or Quit to rejoin)";
  } else if (join() && g_phase.load() == cs::kMenu && p.phase >= cs::kSortie && p.epoch && p.epoch == g_join_played) {
    s += "- mission over here; the host is still finishing it";
  } else if (join() && g_phase.load() == cs::kMenu && p.phase == cs::kPlaying && p.epoch) {
    s += "- host is mid-mission; waiting for the next sortie";
  } else if (join() && g_phase.load() == cs::kMenu && p.phase >= cs::kSortie && p.epoch) {
    s += "- the host started a mission: it starts here as soon as you are back on the mission screen";
  } else if (join() && g_phase.load() == cs::kMenu && g_join_ready) {
    s += "- you are ready; the mission starts when the host starts it";
  } else if (host() && g_phase.load() == cs::kBarrier && p.phase < cs::kSortie) {
    s += "- mission loaded; waiting for the partner to finish preparing";
  } else if (g_phase.load() == cs::kBarrier) {
    s += ac4::strprintf("- mission %03u loaded, waiting for the partner (partner: %s)", g_mission.load(), phase_name(p.phase));
  } else {
    s += ac4::strprintf("- you: %s %03u | partner: %s %03u", phase_name(g_phase.load()), g_mission.load(),
                        phase_name(p.phase), p.mission);
  }
  set_title(s);
}

// Leaving a mission is seen as the player's own body going away (a freed body no longer holds the
// actor vtable); the next sortie sets the phase again.
void phase_watchdog() {
  static bool seen_running = false;  // this mission's sortie threads were seen
  // A sortie start the game did not carry out leaves the player on the mission screen: without this the
  // partner would wait for a mission that never loads.
  static double refused_since = -1;
  if (g_phase.load() == cs::kSortie && is_on_mission_screen() && !rt::game::scene_alive("Ac4SortieScene")) {
    const double t = now_s();
    if (refused_since < 0) refused_since = t;
    if (t - refused_since > 20.0 && t - g_sortie_since > 20.0) {
      LOG_W("coop", "COOP SESSION: the sortie of epoch %u never started; back to the menu phase", g_epoch.load());
      g_phase = cs::kMenu;
      if (join()) g_join_played = 0;  // it was not played: the host's sortie may be started again
      refused_since = -1;
    }
  } else {
    refused_since = -1;
  }
  if (g_phase.load() != cs::kPlaying) {
    g_body_gone_since = -1;
    seen_running = false;
    return;
  }
  // The sortie's own threads (frame_policy.cpp: a *SortieScene thread and the mission's FcsManager)
  // are the reliable "a mission is running" signal; a freed body can keep its vtable word for a while.
  const bool ok = rt::game::mission_running();
  const double t = now_s();
  if (ok) {
    seen_running = true;
    g_body_gone_since = -1;
    return;
  }
  if (!seen_running) return;  // between the barrier and the first gameplay frame
  if (g_body_gone_since < 0) g_body_gone_since = t;
  if (t - g_body_gone_since > 3.0) {
    LOG_I("coop", "COOP SESSION: mission %03u epoch %u over (player body gone); back to the menu phase", g_mission.load(),
          g_epoch.load());
    g_phase = cs::kMenu;
    g_solo = false;
    g_body_gone_since = -1;
    seen_running = false;
  }
}

// --- the Lua channel -------------------------------------------------------------------------

// The string argument `index` (0 = first) of the C function running on L, or empty.
std::string lua_arg_string(u32 L, u32 index) {
  if (!rt::vm::committed(L, 16)) return {};
  const u32 top = r32(L + 8), base = r32(L + 12);
  const u32 at = base + 8 * index;
  if (top <= at || !rt::vm::committed(at, 8)) return {};
  if (r32(at) != 4) return {};  // not a string
  const u32 ts = r32(at + 4);
  if (!rt::vm::committed(ts, 16)) return {};
  u32 len = r32(ts + 12);
  if (len > 4000) len = 4000;
  if (!rt::vm::committed(ts + 16, len ? len : 1)) return {};
  std::string s(len, '\0');
  for (u32 i = 0; i < len; ++i) s[i] = char(r8(ts + 16 + i));
  return s;
}

u32 g_lua_buf = 0;
// Guards the buffer across the guest call that copies from it. Its own lock, so the session state is
// never held while guest code runs; recursive because that code can reach print again.
std::recursive_mutex g_lua_buf_mu;

// Pushes `s` as the C function's result. Returns the result count for r3.
int lua_return_string(ppu::Ctx& ctx, u32 L, const std::string& s) {
  std::lock_guard lk(g_lua_buf_mu);
  if (!g_lua_buf) g_lua_buf = rt::vm::alloc(rt::vm::Area::Main, 0x1000, 0x10);
  if (!g_lua_buf) return 0;
  const u32 n = u32(s.size() < 0xff0 ? s.size() : 0xff0);
  for (u32 i = 0; i < n; ++i) ppu::w8(g_lua_buf + i, u8(s[i]));
  ppu::w8(g_lua_buf + n, 0);
  const u64 lr = ctx.lr;
  ctx.r[3] = L;
  ctx.r[4] = g_lua_buf;
  ctx.r[5] = n;
  ctx.lr = 0;
  f_002a0bd4(ctx);
  ctx.lr = lr;
  return 1;
}

// The game object a sub-script's eventOperation (print argument 1) is acting for, or 0. The userdata
// holds {class record, instance}; the instance's +24 is the object's own event interface, whose +8 is
// the object (measured on m010/m080/m150/m180/m350, same layout for characters and map objects).
u32 sub_script_object(u32 L) {
  if (!rt::vm::committed(L, 16)) return 0;
  const u32 top = r32(L + 8), base = r32(L + 12);
  const u32 at = base + 8;
  if (top <= at || !rt::vm::committed(at, 8) || r32(at) != 7) return 0;
  const u32 ud = r32(at + 4);
  const u32 inst = rt::vm::committed(ud + 16, 8) ? r32(ud + 20) : 0;
  const u32 iface = inst && rt::vm::committed(inst + 24, 4) ? r32(inst + 24) : 0;
  const u32 obj = iface && rt::vm::committed(iface + 8, 4) ? r32(iface + 8) : 0;
  if (!obj || (obj & 3) || !rt::vm::committed(obj, 0x50)) return 0;
  const u32 vt = r32(obj);
  return vt >= 0x10100000u && vt < 0x10200000u ? obj : 0;
}

// The instance name of the sub-script call running on L; "" when its object cannot be found.
// `fresh` (from Initial) names the object anew, also when its address was used before.
std::string sub_script_instance(u32 L, const std::string& script, bool fresh) {
  const u32 obj = sub_script_object(L);
  if (!obj) return {};
  std::lock_guard lk(g_mu);
  if (!fresh)
    if (auto it = g_sub_ids.find({script, obj}); it != g_sub_ids.end()) return it->second;
  long at[3] = {};
  for (u32 i = 0; i < 3; ++i) {
    const float v = float(ppu::rf32(obj + 0x40 + i * 4));
    if (std::isfinite(v) && std::fabs(v) < 1e7f) at[i] = std::lround(v);
  }
  std::string name = ac4::strprintf("%s@%d:%ld,%ld,%ld", script.c_str(), int(r32(obj + 4)), at[0], at[1], at[2]);
  if (const uint32_t n = ++g_sub_counts[name]; n > 1) name += ac4::strprintf("~%u", n);
  g_sub_ids[{script, obj}] = name;
  return name;
}

// Replays a host-originated native player-object call (from an unpatched mXXX_mission.000 chara
// script: SetMissionResult, SetMissionEndingFlowCAPEvent, SetMissionMode, SetEnableImmortal) onto
// both local per-player objects (p1 and p2) on a clean PPC64 stack frame.
void call_player_obj_method(ppu::Ctx& ctx, u32 obj, u32 slot_off, void (*fn)(ppu::Ctx&), u32 a4, u32 a5) {
  if (!obj || !rt::vm::committed(obj, 4) || r32(obj) != kPlayerObjVt) return;
  const u32 vt = r32(obj);
  if (!rt::vm::committed(vt + slot_off, 4)) return;
  const u32 opd = r32(vt + slot_off);
  if (!opd || !rt::vm::committed(opd, 8)) return;
  const u32 toc = r32(opd + 4);
  const u32 sp = u32(ctx.r[1]);
  const u32 new_sp = (sp - 160u) & ~15u;
  if (!rt::vm::committed(new_sp, 160)) return;
  u64 saved_r[13];
  for (int i = 0; i < 13; ++i) saved_r[i] = ctx.r[i];
  const u64 saved_lr = ctx.lr, saved_ctr = ctx.ctr, saved_cia = ctx.cia;
  ppu::w64(new_sp, sp);
  ppu::w64(new_sp + 40, ctx.r[2]);
  ctx.r[1] = new_sp;
  ctx.r[2] = toc;
  ctx.r[3] = obj;
  ctx.r[4] = a4;
  ctx.r[5] = a5;
  ctx.lr = 0;
  t_in_native_exec = true;
  fn(ctx);
  t_in_native_exec = false;
  for (int i = 0; i < 13; ++i) ctx.r[i] = saved_r[i];
  ctx.lr = saved_lr;
  ctx.ctr = saved_ctr;
  ctx.cia = saved_cia;
}

void exec_native_player_event(ppu::Ctx& ctx, const std::string& payload) {
  // payload format: "\1N\2<kind>\2<a4>\2<a5>"
  if (payload.size() < 4 || payload[0] != '\1' || payload[1] != 'N' || payload[2] != '\2') return;
  const size_t p1 = payload.find('\2', 3);
  if (p1 == std::string::npos) return;
  const size_t p2 = payload.find('\2', p1 + 1);
  if (p2 == std::string::npos) return;
  const std::string kind = payload.substr(3, p1 - 3);
  const u32 a4 = u32(std::strtoul(payload.substr(p1 + 1, p2 - p1 - 1).c_str(), nullptr, 10));
  const u32 a5 = u32(std::strtoul(payload.substr(p2 + 1).c_str(), nullptr, 10));
  void (*fn)(ppu::Ctx&) = nullptr;
  u32 slot = 0;
  if (kind == "res") {
    fn = f_00b0e4d8;
    slot = 0x88;
  } else if (kind == "cap") {
    fn = f_00b0e2bc;
    slot = 0x38;
  } else if (kind == "end") {
    fn = f_00b0e2e4;
    slot = 0x3c;
  } else if (kind == "mode") {
    fn = f_00b0ebe0;
    slot = 0x100;
  } else if (kind == "imm") {
    fn = f_00b0e718;
    slot = 0x114;
  } else {
    return;
  }
  const u32 obj1 = g_player_obj[1].load(std::memory_order_relaxed);
  const u32 obj2 = g_player_obj[2].load(std::memory_order_relaxed);
  LOG_W("coop", "COOP NATIVE join replays %s(r4=%u, r5=%u) on p1=0x%08x p2=0x%08x", kind.c_str(), a4, a5, obj1, obj2);
  // A call on player 2's object reaches player 1's too (player_redirect), so calling both would run it
  // twice on player 1.
  const auto live = [](u32 o) { return o && rt::vm::committed(o, 4) && r32(o) == kPlayerObjVt; };
  const u32 target = live(obj2) ? obj2 : obj1;
  if (target) call_player_obj_method(ctx, target, slot, fn, a4, a5);
}

constexpr u32 kMissionSuccess = 3;  // MISSION_EVENT_STATE__SUCCESS (common\event\include\msgid.lua); 2 is failure

void publish_native_event(const char* kind, u32 a4, u32 a5) {
  if (!host()) return;
  const uint16_t ep = g_epoch.load();
  if (!ep) return;
  const std::string msg = ac4::strprintf("\1N\2%s\2%u\2%u", kind, a4, a5);
  uint32_t seq = 0;
  {
    std::lock_guard lk(g_mu);
    // Avoid duplicate consecutive identical native events (e.g. if both bodies fire in the same tick).
    if (!g_events.empty() && g_events.back() == msg) return;
    g_events.push_back(msg);
    seq = uint32_t(g_events.size());
    ++g_events_sec;
  }
  if (seq) send_event(ep, seq, msg);
  if (std::strcmp(kind, "res") == 0 && a4 == kMissionSuccess) g_kill_epoch = ep;
  LOG_W("coop", "COOP NATIVE host #%u epoch %u: %s(r4=%u, r5=%u) [chara script]", seq, ep, kind, a4, a5);
}

int lua_command(ppu::Ctx& ctx, u32 L, const std::string& cmd) {
  // cmd is the text after "\1C".
  const size_t sep = cmd.find('\2');
  const std::string verb = cmd.substr(0, sep);
  const std::string rest = sep == std::string::npos ? std::string() : cmd.substr(sep + 1);
  if (verb == "hbeg") {
    g_lua_handler_depth.fetch_add(1, std::memory_order_relaxed);
    return 0;
  }
  if (verb == "hend") {
    if (g_lua_handler_depth.fetch_sub(1, std::memory_order_relaxed) <= 0)
      g_lua_handler_depth.store(0, std::memory_order_relaxed);
    return 0;
  }
  if (verb == "exec") {
    exec_native_player_event(ctx, rest);
    return 0;
  }
  if (verb == "role") {
    if (!net::active() || g_solo.load()) return 0;  // nil: the scripts run as in the original game
    return lua_return_string(ctx, L, host() ? "host" : "join");
  }
  if (verb == "ev") {  // host: a top-level handler is about to run
    if (!host()) return 0;
    const uint16_t ep = g_epoch.load();
    const std::string call = rest.substr(0, rest.find('\x03'));  // handler name and arguments
    const std::string copy_arg = lua_arg_string(L, 1);
    const char copy = (copy_arg == "1" || copy_arg == "2") ? copy_arg[0] : 0;
    const bool level = lua_arg_string(L, 2) == "level";
    uint32_t seq = 0;
    bool paired = false;
    {
      std::lock_guard lk(g_mu);
      if (ep) {
        // An endless watch (near or far from something, outside the mission area) runs its handler every
        // frame while it holds, in both copies: published when it begins or changes, and then every few
        // seconds, because a message shown by it would be shown again.
        if (level) {
          // OnNear_X and OnFar_X are the two sides of one thing
          std::string subject = call.substr(0, call.find('\x02'));
          for (const char* side : {"OnNear_", "OnFar_"})
            if (subject.rfind(side, 0) == 0) subject.erase(0, std::strlen(side));
          LevelCall& c = g_level[subject];
          const double t = now_s();
          const bool repeat = c.call == call && t - c.seen < 1.0 && t - c.published < 4.0;
          const bool flicker = !c.call.empty() && c.call != call && t - c.published < 0.25;
          c.seen = t;
          if (repeat || flicker) return 0;
          c.call = call;
          c.published = t;
        } else if (copy) {
          const double t = now_s();
          std::erase_if(g_unpaired, [t](const Unpaired& u) { return t - u.at > kPairWindow; });
          for (auto it = g_unpaired.begin(); it != g_unpaired.end(); ++it)
            if (it->copy != copy && it->call == call) {
              g_unpaired.erase(it);
              paired = true;
              break;
            }
          if (!paired) g_unpaired.push_back({call, copy, t});
        }
        if (!paired) {
          g_events.push_back(rest);
          seq = uint32_t(g_events.size());
        }
      }
      if (!paired) ++g_events_sec;
    }
    if (seq) send_event(ep, seq, rest);
    if (paired) {
      static std::atomic<int> skipped{0};
      if (skipped.fetch_add(1) < 200)
        LOG_I("coop", "COOP EV host epoch %u: player %c's copy ran %s too (already published)", ep, copy,
              call.substr(0, 120).c_str());
    }
    {
      // test aid: the repeating autokill stops once a success-type handler has run (in any copy)
      const std::string head = rest.substr(0, rest.find('\x02'));
      if (head.find("Destroyed") != std::string::npos || head.find("Success") != std::string::npos) g_kill_epoch = ep;
    }
    static std::atomic<int> logged{0};
    if (!paired && logged.fetch_add(1) < 2000)
      LOG_I("coop", "COOP EV host #%u epoch %u: %s", seq, ep, rest.substr(0, 160).c_str());
    return 0;
  }
  // "p2": the second player's body stands (and has its number, 1001). "p2build": it is being built.
  if (verb == "p2") return !rt::game::coop_p2_building() && rt::game::coop_body(2) ? lua_return_string(ctx, L, "1") : 0;
  // "p2in": ... and its player is in this mission with us (an AC left standing by a lost partner wakes nobody).
  // Enemy scripts ask only when it matters: the answer then goes by where the second player is.
  if (verb == "p2in") {
    if (rt::game::coop_p2_building() || !rt::game::coop_body(2) || !rt::game::coopsession::linked_in_mission()) return 0;
    {
      static std::set<std::string> said;  // each script once a mission
      static uint16_t said_epoch = 0;
      std::lock_guard lk(g_mu);
      if (said_epoch != g_epoch.load()) said.clear(), said_epoch = g_epoch.load();
      if (said.insert(rest).second) LOG_I("coop", "COOP AI: %s: goes by where the second player is", rest.c_str());
    }
    return lua_return_string(ctx, L, "1");
  }
  if (verb == "p2build") return rt::game::coop_p2_building() ? lua_return_string(ctx, L, "1") : 0;
  // chara/obj sub-script instance name: "sinit" from Initial, "sid" from a handler or the poll timer
  if (verb == "sinit" || verb == "sid") {
    const std::string sid = sub_script_instance(L, rest, verb == "sinit");
    if (sid.empty()) {
      static std::atomic<int> logged{0};
      if (logged.fetch_add(1) < 20) LOG_W("coop", "COOP SUB: no object behind a call of %s; it is not mirrored", rest.c_str());
      return 0;
    }
    if (verb == "sinit") LOG_I("coop", "COOP SUB instance %s", sid.c_str());
    return lua_return_string(ctx, L, sid);
  }
  if (verb == "sev") {  // host: a chara/obj sub-script handler ran
    if (!host()) return 0;
    const uint16_t ep = g_epoch.load();
    uint32_t seq = 0;
    const std::string wire = "\1S\2" + rest;
    {
      std::lock_guard lk(g_mu);
      if (ep) {
        g_events.push_back(wire);
        seq = uint32_t(g_events.size());
      }
      ++g_events_sec;
    }
    if (seq) send_event(ep, seq, wire);
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 2000)
      LOG_I("coop", "COOP SUBEV host #%u epoch %u: %s", seq, ep, rest.substr(0, 160).c_str());
    return 0;
  }
  if (verb == "spoll") {  // join: next host event for this chara/obj sub-script instance
    std::string out;
    bool have = false;
    {
      std::lock_guard lk(g_mu);
      ++g_polls_sec;
      dispatch_rx_locked();
      auto it = g_sub_q.find(rest);
      if (it != g_sub_q.end() && !it->second.empty()) {
        out = std::move(it->second.front());
        it->second.pop_front();
        ++g_replayed_count;
        have = true;
      }
    }
    if (!have) return 0;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 2000)
      LOG_I("coop", "COOP SUBEV join replays [%s]: %s", rest.c_str(), out.substr(0, 140).c_str());
    return lua_return_string(ctx, L, out);
  }
  if (verb == "poll") {  // join: the next host event, if any
    std::string out;
    bool have = false;
    {
      std::lock_guard lk(g_mu);
      ++g_polls_sec;
      dispatch_rx_locked();
      if (!g_main_q.empty()) {
        out = std::move(g_main_q.front());
        g_main_q.pop_front();
        ++g_replayed_count;
        have = true;
      }
    }
    if (!have) return 0;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 2000) LOG_I("coop", "COOP EV join replays #%u: %s", g_rx_next - 1, out.substr(0, 160).c_str());
    return lua_return_string(ctx, L, out);
  }
  if (verb == "log") {
    LOG_I("coop", "COOP LUA: %s", rest.substr(0, 400).c_str());
    return 0;
  }
  if (verb == "flag") {  // test switches from the environment, e.g. "autokill" = AC4_COOP_TEST_AUTOKILL
    at_init();
    if (rest == "autokill" && host() && g_kill_epoch.load() != g_epoch.load() && g_result_epoch.load() != g_epoch.load()) {
      if (g_at_on && g_at_has_cur && g_at_cur.scenario == "autokill")
        return lua_return_string(ctx, L, ac4::strprintf("%.1f", g_at_cur.hold_s));
      const char* v = std::getenv("AC4_COOP_TEST_AUTOKILL");
      if (v && *v) return lua_return_string(ctx, L, v);
    }
    // "killp2" = AC4_COOP_TEST_KILLP2=<seconds>: the host kills the second player's body (entity
    // 1001) once, to exercise the second player's death path (research\28, s28z5)
    if (rest == "killp2" && host()) {
      if (g_at_on && g_at_has_cur && g_at_cur.scenario == "killp2")
        return lua_return_string(ctx, L, ac4::strprintf("%.1f", g_at_cur.hold_s));
      const char* v = std::getenv("AC4_COOP_TEST_KILLP2");
      if (v && *v) return lua_return_string(ctx, L, v);
    }
    // "killp1" = AC4_COOP_TEST_KILLP1=<seconds>: the host kills player 1 (entity 1000) once,
    // to exercise host-death replication (including unpatched m080-m380 player chara scripts).
    if (rest == "killp1" && host()) {
      if (g_at_on && g_at_has_cur && g_at_cur.scenario == "killp1")
        return lua_return_string(ctx, L, ac4::strprintf("%.1f", g_at_cur.hold_s));
      const char* v = std::getenv("AC4_COOP_TEST_KILLP1");
      if (v && *v) return lua_return_string(ctx, L, v);
    }
    // "killnames" = AC4_COOP_TEST_KILLNAMES="m200=<name>,<name>;m210=...": what autokill kills in this
    // mission (names of the mission's constants; tools/coop_test_suite.py works them out)
    if (rest == "killnames" && host()) {
      const char* v = std::getenv("AC4_COOP_TEST_KILLNAMES");
      const std::string all = v ? v : "";
      const std::string key = ac4::strprintf("m%03u=", unsigned(g_mission.load()));
      for (size_t a = 0; a < all.size();) {
        size_t b = all.find(';', a);
        if (b == std::string::npos) b = all.size();
        if (all.compare(a, key.size(), key) == 0) return lua_return_string(ctx, L, all.substr(a + key.size(), b - a - key.size()));
        a = b + 1;
      }
      return 0;
    }
    if (rest == "autotest_succeed" && host()) {
      if (g_at_on && g_at_has_cur && g_at_cur.scenario == "smoke")
        return lua_return_string(ctx, L, ac4::strprintf("%.1f", g_at_cur.hold_s));
    }
    if (rest == "has_result") {
      const uint16_t ep = g_epoch.load(std::memory_order_relaxed);
      if (ep && g_result_epoch.load(std::memory_order_relaxed) == ep) return lua_return_string(ctx, L, "1");
    }
    return 0;
  }
  if (verb == "epoch") return lua_return_string(ctx, L, ac4::strprintf("%u", g_epoch.load()));
  // Which player body this copy of the mission script belongs to (research\28, run s28q). Every AC
  // the sortie builds gets its own mission-event manager and its own run of the script's Initial,
  // inside that body's Build; so while the second build runs, the script being initialised is the
  // second player's. "2" there, "1" otherwise.
  if (verb == "who") {
    const int who = rt::game::coop_p2_building() ? 2 : 1;
    // print("\1Cwho", eventOperation): the userdata's payload is {class record, instance}; the
    // instance's +4 -> +4 is this player's per-player object (vtable 0x101463c0), the one the
    // eventOperation player methods act on.
    const u32 top = r32(L + 8), base = r32(L + 12);
    u32 obj = 0;
    if (base + 16 <= top && r32(base + 8) == 7) {
      const u32 ud = r32(base + 12);
      const u32 inst = rt::vm::committed(ud + 16, 8) ? r32(ud + 20) : 0;
      const u32 mid = rt::vm::committed(inst + 4, 4) ? r32(inst + 4) : 0;
      obj = rt::vm::committed(mid + 4, 4) ? r32(mid + 4) : 0;
      if (!rt::vm::committed(obj, 4) || r32(obj) != kPlayerObjVt) obj = 0;
    }
    g_player_obj[who] = obj;
    LOG_I("coop", "COOP LUA: script copy of player %d, per-player object 0x%08x", who, obj);
    return lua_return_string(ctx, L, who == 2 ? "2" : "1");
  }
  LOG_W("coop", "COOP LUA: unknown command '%s'", verb.c_str());
  return 0;
}

uint16_t new_epoch() {
  if (!g_epoch_counter) {
    // A restarted host must not repeat a recent run's epochs: the join keeps the one it already played.
    LARGE_INTEGER q{};
    QueryPerformanceCounter(&q);
    uint64_t x = uint64_t(q.QuadPart) ^ (uint64_t(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    x *= 0x9e3779b97f4a7c15ull;
    g_epoch_counter = uint16_t((x >> 48) & 0x7fff);
  }
  ++g_epoch_counter;
  g_epoch_counter &= 0x7fff;
  if (!g_epoch_counter) g_epoch_counter = 1;
  return g_epoch_counter;
}

void reset_rx_locked() {
  g_rx.clear();
  g_main_q.clear();
  g_sub_q.clear();
  g_rx_next = 1;
  g_rx_contig = 0;
  g_replayed_count = 0;
}

// Join: from now on this sortie is the host's mission epoch `ep`. The queues and the epoch change
// together, so a late event of the previous mission cannot slip in.
void adopt_epoch_locked(uint16_t ep) {
  reset_rx_locked();
  g_epoch = ep;
  g_join_played = ep;
}

// f_007cca94(flow, mission index, r5, r6): a player starts a sortie from the mission screen.
// Returns false when the call must not go through (a join that is ready before the host started).
//   host: a new epoch; the arguments are announced (lobby key) and the join plays exactly them.
//   join: the host's sortie replaces whatever was chosen here; with no host sortie yet, the confirm
//         only marks the join ready, and the host's start later starts it (autostart_tick).
bool on_sortie_start(ppu::Ctx& ctx) {
  if (!net::active()) return true;
  at_init();
  if (host()) {
    // Optional rig test aid: AC4_COOP_TEST_MISSION=<3-digit mission num, e.g. 80, 290, 350, 490>
    // and AC4_COOP_TEST_HARD=1 (or AC4_COOP_AUTOTEST=1 queue) override the mission launched from
    // the hub so any mission can be live-tested on a fresh save. Complete no-op when unset.
    int want = -1;
    int want_hard = -1;
    if (g_at_on && g_at_has_cur) {
      want = g_at_cur.mission;
      want_hard = g_at_cur.hard;
    } else if (const char* tm = std::getenv("AC4_COOP_TEST_MISSION"); tm && *tm) {
      want = std::atoi(tm);
    }
    if (want >= 0 && want <= 999) {
      u64 saved_r[14];
      for (int i = 0; i < 14; ++i) saved_r[i] = ctx.r[i];
      const u64 saved_lr = ctx.lr;
      f_009723e0(ctx);
      const u32 tbl = u32(ctx.r[3]);
      int found = -1;
      for (int idx = 0; idx < 120 && tbl; ++idx) {
        ctx.r[2] = saved_r[2];
        ctx.r[3] = tbl;
        ctx.r[4] = u64(idx);
        f_00972da0(ctx);
        const u32 ent = u32(ctx.r[3]);
        if (ent && rt::vm::committed(ent, 4) && int(ppu::r16(ent + 2)) == want) {
          found = idx;
          break;
        }
      }
      for (int i = 0; i < 14; ++i) ctx.r[i] = saved_r[i];
      ctx.lr = saved_lr;
      if (found >= 0) {
        LOG_W("coop", "COOP TEST: overriding sortie mission index %u -> %d (m%03d)", u32(ctx.r[4]), found, want);
        ctx.r[4] = u64(found);
      } else {
        LOG_W("coop", "COOP TEST: mission m%03d not found in MissionParam table", want);
        if (g_at_on && g_at_has_cur) {
          at_write_line(ac4::strprintf(
              "{\"event\":\"mission\",\"role\":\"host\",\"mission\":%d,\"hard\":%d,\"scenario\":\"%s\",\"status\":\"not_in_table\"}",
              g_at_cur.mission, g_at_cur.hard, json_escape(g_at_cur.scenario).c_str()));
          g_at_has_cur = false;
          g_at_hub_ready_since = -1;
          return false;
        }
      }
    }
    if (want_hard == 1) {
      LOG_W("coop", "COOP TEST: overriding sortie difficulty -> HARD (r5=1)");
      ctx.r[5] = 1;
    } else if (want_hard == 0) {
      ctx.r[5] = 0;
    } else if (const char* th = std::getenv("AC4_COOP_TEST_HARD"); th && th[0] == '1') {
      LOG_W("coop", "COOP TEST: overriding sortie difficulty -> HARD (r5=1)");
      ctx.r[5] = 1;
    }
  }
  const uint32_t mine = key_encode(ctx.r[4], ctx.r[5], ctx.r[6]);
  if (host()) {
    const uint16_t ep = new_epoch();
    {
      std::lock_guard lk(g_mu);
      g_events.clear();
      g_unpaired.clear();
      g_level.clear();
      if (g_at_on) {
        g_at_stats = TestStats{};
        g_at_stats.active = true;
        g_at_stats.epoch = ep;
        g_at_stats.mission = g_at_has_cur ? g_at_cur.mission : -1;
        g_at_stats.hard = g_at_has_cur ? g_at_cur.hard : int(s32(ctx.r[5]));
        g_at_stats.scenario = g_at_has_cur ? g_at_cur.scenario : "manual";
        g_at_stats.sortie_t0 = now_s();
      }
    }
    g_key = mine;
    g_mission = 0;
    g_epoch = ep;
    g_solo = false;
    g_sortie_since = now_s();
    g_phase = cs::kSortie;
    LOG_W("coop", "COOP SESSION: host starts sortie index %u (r5 %d r6 %u, flow 0x%08x, lr 0x%08x) -> epoch %u",
          u32(ctx.r[4]) & 0xffff, int(s32(ctx.r[5])), u32(ctx.r[6]) & 1, u32(ctx.r[3]), u32(ctx.lr), ep);
    send_lobby();
    return true;
  }
  Peer p;
  {
    std::lock_guard lk(g_mu);
    p = g_peer;
  }
  if (p.phase >= cs::kSortie && p.phase <= cs::kPlaying && p.epoch && p.epoch == g_join_played) {
    // the mission screen retries a held confirm every frame: say it once per epoch
    static uint16_t said = 0;
    if (said != p.epoch)
      LOG_W("coop", "COOP SESSION: the host is still in mission epoch %u, which this join already played; waiting for the next one",
            p.epoch);
    said = p.epoch;
    g_join_ready = true;
    return false;
  }
  // A host already playing cannot be joined: this side would miss OnMissionStart and wait at the
  // barrier alone. The confirm only marks the join ready, as with no host sortie at all.
  if (p.phase >= cs::kSortie && p.phase <= cs::kBarrier && p.epoch && p.key && net::peer_present()) {
    if (p.key != mine)
      LOG_W("coop", "COOP SESSION: join's sortie (index %u) replaced by the host's (index %u)", mine & 0xffff,
            p.key & 0xffff);
    key_decode(p.key, ctx);
    g_key = p.key;
    g_mission = 0;
    {
      std::lock_guard lk(g_mu);
      adopt_epoch_locked(p.epoch);
    }
    g_solo = false;
    g_sortie_since = now_s();
    g_phase = cs::kSortie;
    g_join_ready = false;
    if (g_at_on) {
      std::lock_guard lk(g_mu);
      g_at_stats = TestStats{};
      g_at_stats.active = true;
      g_at_stats.epoch = p.epoch;
      g_at_stats.mission = int(p.mission);
      g_at_stats.hard = int(int8_t((p.key >> 16) & 0xffu));
      g_at_stats.scenario = "join";
      g_at_stats.sortie_t0 = now_s();
    }
    LOG_W("coop", "COOP SESSION: join starts the host's sortie index %u, epoch %u%s", p.key & 0xffff, p.epoch,
          t_in_autostart ? " (automatic)" : "");
    send_lobby();
    return true;
  }
  if (!g_join_ready)
    LOG_W("coop", "COOP SESSION: join is ready (chose index %u) %s; it waits on the mission screen", mine & 0xffff,
          p.phase == cs::kPlaying && p.epoch ? "while the host is mid-mission" : "before the host started a sortie");
  g_join_ready = true;
  return false;
}

// Join, every tick of the mission-flow scene (on its own thread, after the scene's own update):
// once the host has started a sortie, start the same one here - when the player is on the mission
// screen itself (not in the garage, shop, ACSIS ... which run scene threads of their own) and the
// screen has been at rest for a second, or at once when they had already confirmed (ready).
void autostart_tick(ppu::Ctx& ctx, u32 flow) {
  if (!join() || !net::active() || g_phase.load() != cs::kMenu || !net::peer_present()) {
    g_idle_since = -1;
    return;
  }
  Peer p;
  {
    std::lock_guard lk(g_mu);
    p = g_peer;
  }
  // Only auto-start when host is still loading/at the barrier (not mid-mission kPlaying, which would
  // miss OnMissionStart and hang waiting for design exchange after a mid-mission reconnect).
  if ((p.phase != cs::kSortie && p.phase != cs::kBarrier) || !p.epoch || !p.key || p.epoch == g_join_played) {
    g_idle_since = -1;
    return;
  }
  const double t = now_s();
  if (g_autostart_tried == p.epoch && t - g_autostart_at < 8.0) return;  // one try per 8 s
  if (!rt::vm::committed(flow, 128) || r32(flow) != kFlowVt) return;
  const u32 sortie = r32(flow + kFlowSortie);
  if (!sortie || !rt::vm::committed(sortie, 8) || r32(sortie) != kSortieVt) return;
  const std::string scenes = rt::game::live_scenes();
  // Scene threads that stay up behind the mission screen do not count (TitleAfterInitScene lives for
  // the whole session - run s28e); any other one (GarageScene, AssemblyScene, AcsisScene, ...) means
  // the player is still preparing.
  bool on_mission_screen = true;
  for (size_t a = 0; a < scenes.size();) {
    size_t b = scenes.find(',', a);
    if (b == std::string::npos) b = scenes.size();
    const std::string n = scenes.substr(a, b - a);
    if (!n.empty() && n != "MissionSelectScene" && n != "TitleAfterInitScene") on_mission_screen = false;
    a = b + 1;
  }
  if (!on_mission_screen) {
    g_idle_since = -1;
    static std::string last;
    if (scenes != last) {
      last = scenes;
      LOG_I("coop", "COOP AUTOSTART: the host started a sortie; waiting while the player is in '%s'", scenes.c_str());
    }
    return;
  }
  if (g_idle_since < 0) g_idle_since = t;
  if (!g_join_ready && t - g_idle_since < 1.0) return;
  g_autostart_tried = p.epoch;
  g_autostart_at = t;
  LOG_W("coop", "COOP AUTOSTART: starting the host's sortie index %u (epoch %u) from flow 0x%08x", p.key & 0xffff,
        p.epoch, flow);
  // Not called from here: this tick runs inside the menu frame (f_005eda50), which holds its manager's
  // lock (+792); f_007cca94 hands a job to a worker and waits for it, and that job can need the same
  // lock (f_005ec64c) - a deadlock (runs s28p, s28r; cdb stacks in research\28). The call is made
  // by autostart_after_frame, once the menu frame has returned and released the lock.
  g_autostart_flow = flow;
  g_autostart_key = p.key;
  g_autostart_pending = true;
}

// Host autotest queue driver: launches the next queued mission directly from MissionSelectScene
// once both Host and Joiner are at rest in kMenu, without touching the hub UI.
void host_autotest_tick(ppu::Ctx& ctx, u32 flow) {
  (void)ctx;
  at_init();
  // AC4_COOP_TEST_ALONE=1: the queue is played whether a partner is there and ready or not.
  static const bool alone = std::getenv("AC4_COOP_TEST_ALONE") != nullptr;
  if (!g_at_on || !host() || !net::active() || g_phase.load() != cs::kMenu || (!alone && !net::peer_present())) {
    g_at_hub_ready_since = -1;
    return;
  }
  if (g_autostart_pending || g_at_has_cur) return;
  bool stats_active = false;
  Peer p;
  {
    std::lock_guard lk(g_mu);
    p = g_peer;
    stats_active = g_at_stats.active;
  }
  if (stats_active || (!alone && p.phase != cs::kMenu) || !is_on_mission_screen()) {
    g_at_hub_ready_since = -1;
    return;
  }
  if (!rt::vm::committed(flow, 128) || r32(flow) != kFlowVt) return;
  const u32 sortie = r32(flow + kFlowSortie);
  if (!sortie || !rt::vm::committed(sortie, 8) || r32(sortie) != kSortieVt) return;
  const double t = now_s();
  if (g_at_hub_ready_since < 0) {
    g_at_hub_ready_since = t;
    return;
  }
  if (t - g_at_hub_ready_since < 2.0) return;
  if (g_at_idx >= g_at_queue.size()) {
    if (!g_at_suite_done_logged) {
      g_at_suite_done_logged = true;
      LOG_W("coop", "COOP AUTOTEST: all %zu queued mission(s) completed", g_at_queue.size());
      at_write_line(ac4::strprintf("{\"event\":\"suite_done\",\"role\":\"host\",\"total\":%zu}", g_at_queue.size()));
    }
    return;
  }
  g_at_cur = g_at_queue[g_at_idx++];
  g_at_has_cur = true;
  g_at_hub_ready_since = -1;
  LOG_W("coop", "COOP AUTOTEST: launching [%zu/%zu] m%03d hard=%d scenario=%s hold=%.1fs from flow 0x%08x",
        g_at_idx, g_at_queue.size(), g_at_cur.mission, g_at_cur.hard, g_at_cur.scenario.c_str(), g_at_cur.hold_s, flow);
  g_autostart_flow = flow;
  g_autostart_key = key_encode(0, g_at_cur.hard ? 1 : 0, 1);
  g_autostart_pending = true;
}

void autostart_call(ppu::Ctx& ctx, u32 flow, u32 key) {
  Peer p;
  p.key = key;
  // Called the way the mission screen calls it; every register touched is restored.
  const u64 r3 = ctx.r[3], r4 = ctx.r[4], r5 = ctx.r[5], r6 = ctx.r[6], lr = ctx.lr;
  // f_007cca94's own function descriptor (0x00e86cd0: code, TOC) gives the TOC to call it with.
  constexpr u32 kSortieStartOpd = 0x00e86cd0;
  if (!rt::vm::committed(kSortieStartOpd, 8) || r32(kSortieStartOpd) != 0x007cca94u) return;
  const u64 toc = r32(kSortieStartOpd + 4), r2 = ctx.r[2];
  if (toc != g_flow_toc.load())
    LOG_I("coop", "COOP AUTOSTART: TOC 0x%08x (r2 at the flow constructor was 0x%08x)", u32(toc), u32(g_flow_toc.load()));
  ctx.r[2] = toc;
  ctx.r[3] = flow;
  key_decode(p.key, ctx);
  t_in_autostart = true;
  f_007cca94(ctx);
  t_in_autostart = false;
  ctx.r[2] = r2;
  ctx.r[3] = r3;
  ctx.r[4] = r4;
  ctx.r[5] = r5;
  ctx.r[6] = r6;
  ctx.lr = lr;
}

}  // namespace

namespace rt::game::coopsession {

// The menu framework's frame (0x0091af7c) has returned: its lock is free, so a pending automatic
// start is made now (same thread, same frame as it was decided).
void autostart_after_frame(ppu::Ctx& ctx) {
  if (!g_autostart_pending) return;
  g_autostart_pending = false;
  const u32 flow = g_autostart_flow;
  // the scene may have moved on during the rest of the frame: the same checks as when it was decided
  if (g_phase.load() != cs::kMenu || !rt::vm::committed(flow, 128) || r32(flow) != kFlowVt) return;
  const u32 sortie = r32(flow + kFlowSortie);
  if (!sortie || !rt::vm::committed(sortie, 8) || r32(sortie) != kSortieVt) return;
  autostart_call(ctx, flow, g_autostart_key);
}

void reset_mission_objects() {
  g_player_obj[1].store(0, std::memory_order_relaxed);
  g_player_obj[2].store(0, std::memory_order_relaxed);
  g_lua_handler_depth.store(0, std::memory_order_relaxed);
}

void note_scene_init(int mission) {
  if (!net::active()) return;
  g_solo = false;
  // A sortie that did not come from the mission screen is a retry of the same mission, or the start of a
  // new game: the menu's record then belongs to some earlier mission and must not be announced.
  if (g_phase.load() != cs::kSortie && mission >= 0 && mission != int(g_mission.load())) g_key = 0;
  note_mission_number(mission);
  {
    // the one point both machines pass before the mission's scripts run their Initial
    std::lock_guard lk(g_mu);
    g_sub_ids.clear();
    g_sub_counts.clear();
  }
  if (host() && g_phase.load() != cs::kSortie) {
    // Entered Ac4SortieScene::Init without going through MissionSelectScene (e.g. Retry Mission
    // or New Game prologue m000): draw a fresh epoch and clear previous events.
    const uint16_t ep = new_epoch();
    {
      std::lock_guard lk(g_mu);
      g_events.clear();
      g_unpaired.clear();
      g_level.clear();
    }
    g_epoch = ep;
    g_sortie_since = now_s();
    g_phase = cs::kSortie;
    LOG_W("coop", "COOP SESSION: host sortie init without menu accept (retry/prologue) -> fresh epoch %u", ep);
    send_lobby();
  } else if (join() && g_phase.load() != cs::kSortie) {
    // Join clicked Retry (or started New Game m000) directly without going through MissionSelectScene:
    // clear epoch so load_barrier adopts host's fresh retry/prologue epoch seamlessly.
    {
      std::lock_guard lk(g_mu);  // queues and epoch change together, as in on_sortie_start
      const Peer p = g_peer;
      if ((p.phase == cs::kSortie || p.phase == cs::kBarrier) && p.epoch && p.epoch != g_epoch.load() &&
          p.key == g_key.load()) {
        adopt_epoch_locked(p.epoch);
      } else {
        reset_rx_locked();
        g_epoch = 0;  // on_packet() will adopt host's new epoch as soon as host enters kSortie/kBarrier
      }
    }
    g_sortie_since = now_s();
    g_phase = cs::kSortie;
    LOG_W("coop", "COOP SESSION: join sortie init without menu accept (retry/prologue) -> epoch %u", g_epoch.load());
    send_lobby();
  }
}

void set_local_ac_design(const uint8_t* data, size_t len) {
  if (!data || len != kAcDesignBytes) return;
  const uint16_t ep = g_epoch.load();
  {
    std::lock_guard lk(g_mu);
    std::memcpy(g_local_design, data, kAcDesignBytes);
    g_local_design_valid = true;
  }
  LOG_I("coop", "COOP DESIGN: captured local AC design (%zu bytes) for epoch %u", len, ep);
  if (ep) send_missing_design_chunks();
}

bool get_peer_ac_design(uint8_t* out, size_t len) {
  if (!out || len != kAcDesignBytes) return false;
  const uint16_t ep = g_epoch.load();
  if (!ep) return false;
  std::lock_guard lk(g_mu);
  if (g_peer_design_epoch != ep || (g_peer_design_mask & 0xffu) != 0xffu) return false;
  std::memcpy(out, g_peer_design, kAcDesignBytes);
  return true;
}

uint16_t epoch() { return g_epoch.load(); }

void note_mission_number(int n) {
  if (n >= 0 && n < 1000) g_mission = uint16_t(n);
}

void note_scene_change(uint32_t cur, uint32_t next) {
  (void)next;
  if (cur && rt::vm::committed(cur, 4) && r32(cur) == kRootVt) g_root = cur;
}
Phase phase() { return Phase(g_phase.load()); }

bool solo() { return g_solo.load(std::memory_order_relaxed); }
bool barrier_waiting() { return g_barrier_waiting.load(std::memory_order_relaxed); }

bool partner_missing() {
  return net::active() && !g_solo.load() && g_phase.load() == kPlaying && g_epoch.load() && !linked_in_mission();
}

bool linked_in_mission() {
  if (!net::active() || !net::peer_present()) return false;
  const uint16_t ep = g_epoch.load();
  if (!ep || g_phase.load() != kPlaying) return false;
  std::lock_guard lk(g_mu);
  return g_peer.epoch == ep && g_peer.phase >= kBarrier;
}

void on_packet(uint8_t type, const uint8_t* p, size_t n) {
  if (type == kTypeLobby) {
    if (n < kLobbyWireV022) return;
    LobbyWire w{};
    std::memcpy(&w, p, n < sizeof w ? n : sizeof w);
    std::lock_guard lk(g_mu);
    const bool changed = w.phase != g_peer.phase || w.epoch != g_peer.epoch || w.mission != g_peer.mission;
    if (host() && !g_solo.load() && g_phase.load() == kPlaying && g_peer.epoch == g_epoch.load() && g_peer.phase == kPlaying &&
        w.phase == kMenu && g_result_epoch.load() != g_epoch.load()) {
      g_notice = "THE PARTNER LEFT THE MISSION - CONTINUING WITHOUT THEM";
      g_notice_until = now_s() + 10.0;
    }
    g_peer.phase = w.phase;
    g_peer.mission = w.mission;
    g_peer.epoch = w.epoch;
    g_peer.design_mask = w.design_mask;
    g_peer.key = w.key;
    g_peer.ev_ack = w.ev_ack;
    g_peer.ev_count = w.ev_count;
    if (w.keys_valid) {
      std::memcpy(g_peer.keys, w.keys, sizeof g_peer.keys);
      g_peer.keys_valid = true;
    }
    g_peer.at = now_s();
    if (g_peer.mod_version != w.mod_version) {
      g_peer.mod_version = w.mod_version;
      if (w.mod_version != kModVersion)
        LOG_W("coop", "COOP SESSION: the partner's mod is version %s, this one is %s", version_name(w.mod_version).c_str(),
              version_name(kModVersion).c_str());
    }
    if (changed)
      LOG_I("coop", "COOP SESSION: partner is now %s, mission %03u record 0x%08x epoch %u", phase_name(w.phase), w.mission,
            w.key, w.epoch);
    // A join that accepted first (or clicked Retry) adopts the host's epoch once the host is ready.
    if (join() && (g_phase.load() == kSortie || g_phase.load() == kBarrier) && g_epoch.load() == 0 &&
        (w.phase == kSortie || w.phase == kBarrier) && w.epoch && w.epoch != g_join_played && w.key == g_key.load()) {
      adopt_epoch_locked(w.epoch);
      LOG_W("coop", "COOP SESSION: join adopts the host's epoch %u for mission record 0x%08x", w.epoch, w.key);
    }
    return;
  }
  if (type == kTypeEvent) {
    if (n < sizeof(EventWire) || !join()) return;
    EventWire w;
    std::memcpy(&w, p, sizeof w);
    if (sizeof w + w.len > n) return;
    std::lock_guard lk(g_mu);
    if (w.epoch != g_epoch.load() || !w.seq) return;  // another mission instance (or not followed yet)
    if (w.seq < g_rx_next) return;                    // already taken by the script
    if (w.seq - g_rx_next > 4096) return;             // not a number this host can have reached
    g_rx.emplace(w.seq, std::string(reinterpret_cast<const char*>(p + sizeof w), w.len));
    while (g_rx_contig + 1 < g_rx_next || g_rx.count(g_rx_contig + 1)) ++g_rx_contig;
    dispatch_rx_locked();
    return;
  }
  if (type == kTypeDesign) {
    if (n < sizeof(DesignWire)) return;
    DesignWire dw{};
    std::memcpy(&dw, p, sizeof dw);
    if (!dw.epoch || dw.chunk >= kDesignChunks || dw.total != kDesignChunks || dw.len != kDesignChunkSize) return;
    if (sizeof dw + dw.len > n) return;
    bool completed = false;
    {
      std::lock_guard lk(g_mu);
      if (g_peer_design_epoch != dw.epoch) {
        g_peer_design_epoch = dw.epoch;
        g_peer_design_mask = 0;
        std::memset(g_peer_design, 0, sizeof g_peer_design);
      }
      const bool was_done = (g_peer_design_mask & 0xffu) == 0xffu;
      std::memcpy(g_peer_design + size_t(dw.chunk) * kDesignChunkSize, p + sizeof dw, dw.len);
      g_peer_design_mask |= uint16_t(1u << dw.chunk);
      completed = !was_done && (g_peer_design_mask & 0xffu) == 0xffu;
    }
    if (completed) {
      LOG_I("coop", "COOP DESIGN: received complete partner AC design (%zu bytes) for epoch %u", kAcDesignBytes, dw.epoch);
      send_lobby();
    }
    return;
  }
}

void frame() {
  if (!net::active()) return;
  at_init();
  const double t = now_s();
  if (t - g_last_lobby > 0.2) send_lobby();
  {
    static bool was_up = false;
    const bool up = net::peer_present();
    if (up != was_up) {
      was_up = up;
      LOG_I("coop", "COOP SESSION: partner %s", up ? "connected" : "connection lost");
      set_notice(up ? "PARTNER CONNECTED" : "PARTNER DISCONNECTED", 6.0);
      std::lock_guard lk(g_mu);
      g_lost_since = up ? -1.0 : t;
    }
  }
  if (host() && t - g_last_resend > 0.25) {
    g_last_resend = t;
    resend_events();
  }
  sync_peer_key_assignment();
  phase_watchdog();
  update_title();
  if (g_at_on) {
    if ((linked_in_mission() || g_solo.load() || partner_missing()) && rt::game::mission_running()) {
      const u32 b1 = rt::game::coop_body(1);
      const u32 b2 = rt::game::coop_body(2);
      double p2pos[3] = {};
      const bool got_pos = rt::game::coop_body_position(host() ? 2 : 1, p2pos);
      u32 ebuf[256];
      const size_t nent = rt::game::coop_entity_addrs(ebuf, 256);
      std::lock_guard lk(g_mu);
      if (g_at_stats.active) {
        g_at_stats.ever_played = true;
        if (g_at_stats.playing_t0 < 0) g_at_stats.playing_t0 = t;
        if (g_mission.load() > 0 && g_at_stats.mission <= 0) g_at_stats.mission = int(g_mission.load());
        if (b1) g_at_stats.p1_ok = true;
        if (b2) g_at_stats.p2_ok = true;
        if (nent > g_at_stats.max_enemies) g_at_stats.max_enemies = nent;
        if (got_pos && (t - g_at_stats.playing_t0) >= 0.4) {
          if (!g_at_stats.has_p2_origin) {
            g_at_stats.has_p2_origin = true;
            g_at_stats.p2_origin[0] = p2pos[0];
            g_at_stats.p2_origin[1] = p2pos[1];
            g_at_stats.p2_origin[2] = p2pos[2];
          } else {
            const double dx = p2pos[0] - g_at_stats.p2_origin[0];
            const double dy = p2pos[1] - g_at_stats.p2_origin[1];
            const double dz = p2pos[2] - g_at_stats.p2_origin[2];
            const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (d > g_at_stats.p2_max_disp) g_at_stats.p2_max_disp = d;
          }
        }
      }
    } else if (g_phase.load() == kMenu && is_on_mission_screen() && !rt::game::scene_alive("Ac4SortieScene")) {
      TestStats snap;
      uint32_t hev = 0, jrep = 0;
      bool flush = false;
      {
        std::lock_guard lk(g_mu);
        if (g_at_stats.active && g_at_stats.ever_played) {
          snap = g_at_stats;
          hev = uint32_t(g_events.size());
          jrep = g_replayed_count;
          g_at_stats.active = false;
          flush = true;
        }
      }
      if (flush) {
        if (host()) g_at_has_cur = false;
        const bool res_ok = snap.solo ? snap.solo_result : (g_result_epoch.load() == snap.epoch);
        const double total_s = t - snap.sortie_t0;
        const std::string line = ac4::strprintf(
            "{\"event\":\"mission\",\"role\":\"%s\",\"mission\":%d,\"hard\":%d,\"scenario\":\"%s\",\"epoch\":%u,"
            "\"status\":\"completed\",\"total_s\":%.1f,\"barrier_ok\":%s,\"solo\":%s,\"barrier_s\":%.1f,\"design_ok\":%s,"
            "\"p1_ok\":%s,\"p2_ok\":%s,\"p2_disp\":%.2f,\"max_enemies\":%zu,\"host_events\":%u,\"join_replayed\":%u,"
            "\"result_synced\":%s,\"results\":\"%s\",\"lua_errors\":%u,\"first_lua_err\":\"%s\"}",
            host() ? "host" : "join", snap.mission, snap.hard, json_escape(snap.scenario).c_str(), snap.epoch,
            total_s, snap.barrier_ok ? "true" : "false", snap.solo ? "true" : "false", snap.barrier_s, snap.design_ok ? "true" : "false",
            snap.p1_ok ? "true" : "false", snap.p2_ok ? "true" : "false", snap.p2_max_disp, snap.max_enemies,
            hev, jrep, res_ok ? "true" : "false", snap.results.c_str(), snap.lua_errors, json_escape(snap.first_lua_err).c_str());
        LOG_W("coop", "COOP AUTOTEST RESULT: %s", line.c_str());
        at_write_line(line);
      }
    }
  }
  if (t - g_last_stat > 5.0) {
    g_last_stat = t;
    uint64_t polls, evs;
    size_t queued;
    {
      std::lock_guard lk(g_mu);
      polls = g_polls_sec;
      evs = g_events_sec;
      queued = g_rx.size();
      g_polls_sec = g_events_sec = 0;
    }
    if (g_phase.load() != kMenu || polls || evs)
      LOG_I("coop", "COOP SESSION %s: phase %s mission %03u epoch %u | 5 s: %llu event(s) published, %llu poll(s), %zu queued, next %u",
            host() ? "host" : "join", phase_name(g_phase.load()), g_mission.load(), g_epoch.load(),
            (unsigned long long)evs, (unsigned long long)polls, queued, g_rx_next);
  }
}

void note_local_keys_changed() {
  if (!net::active()) return;
  send_lobby();
}

std::string hud_banner() {
  if (!net::active()) return {};
  const Phase ph = Phase(g_phase.load());
  const bool up = net::peer_present();
  const uint16_t ep = g_epoch.load();
  const double t = now_s();
  Peer p;
  std::string note;
  double lost_since;
  {
    std::lock_guard lk(g_mu);
    p = g_peer;
    if (t < g_notice_until) note = g_notice;
    lost_since = g_lost_since;
  }
  const bool peer_starting = up && (p.phase == kSortie || p.phase == kBarrier) && p.epoch;
  if (ph == kBarrier) {
    const char* const alone = " - HOLD ESC TO START ALONE";
    if (!up) return std::string("MISSION LOADED - THE PARTNER IS NOT CONNECTED") + alone;
    if (ep && p.epoch == ep) return p.phase == kSortie ? std::string("WAITING FOR THE PARTNER TO FINISH LOADING") + alone : "STARTING...";
    if (join()) return std::string("WAITING FOR THE HOST TO START THIS MISSION") + alone;
    if (p.phase == kPlaying) return std::string("THE PARTNER IS STILL IN ANOTHER MISSION") + alone;
    return std::string("MISSION LOADED - WAITING FOR THE PARTNER ON THE MISSION SCREEN") + alone;
  }
  if (ph == kPlaying) {
    if (g_solo.load()) {
      if (join() && peer_starting) return "THE HOST STARTED A MISSION - PAUSE AND QUIT TO JOIN IT";
      return note;
    }
    if (!up) {
      const double gone = lost_since < 0 ? 0.0 : t - lost_since;
      if (gone < 20.0) return host() ? "PARTNER CONNECTION LOST - RECONNECTING..." : "HOST CONNECTION LOST - RECONNECTING...";
      if (join()) return "THE HOST IS GONE - PAUSE AND QUIT TO RETURN TO THE HUB";
      return gone < 35.0 ? "THE PARTNER IS GONE - CONTINUING WITHOUT THEM" : "";
    }
    if (host() && p.phase == kSortie && p.epoch == ep) return "THE PARTNER IS STILL LOADING";
    if (join() && p.phase == kMenu) return "THE HOST RETURNED TO THE HUB - PAUSE AND QUIT TO REJOIN";
    if (join() && peer_starting && p.epoch != ep)
      return p.key == g_key.load() ? "THE HOST RESTARTED THE MISSION - PAUSE, THEN RETRY OR QUIT TO REJOIN"
                                   : "THE HOST STARTED ANOTHER MISSION - PAUSE AND QUIT TO JOIN IT";
    if (join() && p.phase == kPlaying && p.epoch != ep) return "THE HOST IS IN ANOTHER MISSION - PAUSE AND QUIT TO REJOIN";
    return note;
  }
  if (ph == kMenu) {
    std::string why = net::link_problem();
    if (!why.empty()) {
      for (char& c : why)
        if (c >= 'a' && c <= 'z') c = char(c - 'a' + 'A');
      return why;
    }
    if (join() && peer_starting && p.epoch != g_join_played) return "THE HOST IS WAITING - RETURN TO THE MISSION SCREEN TO START";
    return note;
  }
  return {};
}

void load_barrier() {
  if (!net::active()) return;
  if (g_phase.load() == kMenu) {
    LOG_W("coop", "COOP BARRIER: no mission accept was seen for this sortie; it runs without the partner");
    g_solo = true;
    g_epoch = 0;
    return;
  }
  struct Waiting {
    Waiting() { g_barrier_waiting = true; }
    ~Waiting() { g_barrier_waiting = false; }
  } waiting;
  g_phase = kBarrier;
  const double t0 = now_s();
  LOG_W("coop", "COOP BARRIER: mission %03u (record 0x%08x) epoch %u loaded; waiting for the partner", g_mission.load(),
        g_key.load(), g_epoch.load());
  const bool alone_before = g_last_was_solo;
  double last_seen = t0, both_at = -1.0, esc_since = -1.0, apart_since = -1.0;
  bool was_together = false, designs_done = false;
  using coopbarrier::Do;
  Do todo = Do::kWait;
  for (;;) {
    net::pump();
    const double t = now_s();
    coopbarrier::View v;
    v.peer_present = net::peer_present();
    v.peer_ever = net::peer_ever_seen();
    if (v.peer_present) last_seen = t;
    v.silent_s = t - last_seen;
    {
      std::lock_guard lk(g_mu);
      // The host may have started this mission over while this side was still loading it.
      if (join() && v.peer_present && (g_peer.phase == kSortie || g_peer.phase == kBarrier) && g_peer.epoch &&
          g_peer.epoch != g_epoch.load() && g_peer.epoch != g_join_played && g_peer.key == g_key.load()) {
        adopt_epoch_locked(g_peer.epoch);
        LOG_W("coop", "COOP BARRIER: the host started this mission again; following it to epoch %u", g_peer.epoch);
      }
      const uint16_t ep = g_epoch.load();  // a join that came first adopts the host's epoch meanwhile
      v.epoch = ep;
      v.peer_epoch = g_peer.epoch;
      v.peer_phase = g_peer.phase;
      const bool got_peer = (g_peer_design_epoch == ep && (g_peer_design_mask & 0xffu) == 0xffu);
      const bool peer_got_mine = (g_peer.epoch == ep && (g_peer.design_mask & 0xffu) == 0xffu);
      designs_done = got_peer && (peer_got_mine || !g_local_design_valid);
    }
    v.designs_done = designs_done;
    const bool together = v.epoch && v.peer_epoch == v.epoch && v.peer_phase >= kSortie;
    if (together) was_together = true;
    if (!coopbarrier::apart(host(), v, was_together)) apart_since = -1.0;
    else if (apart_since < 0.0) apart_since = t;
    v.apart_s = apart_since < 0.0 ? 0.0 : t - apart_since;
    const bool ready = v.peer_present && together && v.peer_phase >= kBarrier;
    if (!ready) both_at = -1.0;
    else if (both_at < 0.0) both_at = t;
    v.ready_s = both_at < 0.0 ? 0.0 : t - both_at;
    if (!esc_held(t - t0)) esc_since = -1.0;
    else if (esc_since < 0.0) esc_since = t;
    v.esc = esc_since >= 0.0 && t - esc_since >= 1.5;
    v.alone_before = alone_before;
    todo = coopbarrier::decide(v);
    if (todo != Do::kWait) {
      LOG_W("coop", "COOP BARRIER: %s after %.1f s%s (partner %s, phase %s, epoch %u)",
            todo == Do::kStart        ? "both ready"
            : todo == Do::kStartEarly ? "starting before the partner has finished loading"
                                      : "starting without the partner",
            t - t0, v.esc ? " (ESC)" : "", v.peer_present ? "connected" : "not connected", phase_name(v.peer_phase), v.peer_epoch);
      break;
    }
    if (t - g_last_lobby > 0.05) send_lobby();
    if (t - g_last_design_send > 0.08) send_missing_design_chunks();
    update_title();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  g_last_was_solo = todo == Do::kSolo;
  if (todo == Do::kSolo) {
    {
      std::lock_guard lk(g_mu);
      reset_rx_locked();
      g_events.clear();
      g_unpaired.clear();
      g_level.clear();
      g_epoch = 0;
    }
    g_solo = true;
    set_notice("PLAYING THIS MISSION WITHOUT THE PARTNER", 10.0);
  }
  g_phase = kPlaying;
  if (g_at_on) {
    std::lock_guard lk(g_mu);
    if (g_at_stats.active) {
      g_at_stats.barrier_ok = todo == Do::kStart;
      g_at_stats.solo = todo == Do::kSolo;
      g_at_stats.design_ok = todo == Do::kStart && designs_done;
      g_at_stats.barrier_s = now_s() - t0;
      if (g_mission.load() > 0 && g_at_stats.mission <= 0) g_at_stats.mission = int(g_mission.load());
    }
  }
  send_lobby();
  LOG_W("coop", "COOP BARRIER: mission %03u epoch %u starts%s", g_mission.load(), g_epoch.load(), g_solo.load() ? " (alone)" : "");
}

bool autotest_enabled() {
  at_init();
  return g_at_on;
}

void note_lua_error(const std::string& msg) {
  at_init();
  if (!g_at_on) return;
  std::lock_guard lk(g_mu);
  if (g_at_stats.active) {
    ++g_at_stats.lua_errors;
    if (g_at_stats.first_lua_err.empty()) g_at_stats.first_lua_err = msg.substr(0, 200);
  }
}

bool autotest_pad_override(uint32_t port, uint16_t* d1, uint16_t* d2, uint8_t* lx, uint8_t* ly, uint8_t* rx, uint8_t* ry) {
  at_init();
  if (!g_at_on || port != 0 || !d1 || !d2 || !lx || !ly || !rx || !ry) return false;
  constexpr uint16_t kStart = 0x8;
  constexpr uint16_t kL2 = 0x1, kR1 = 0x8, kTri = 0x10, kCross = 0x40;
  const double t = now_s();
  const bool in_hub = is_on_mission_screen();
  const bool in_sortie = rt::game::scene_alive("Ac4SortieScene");
  const bool running = rt::game::mission_running();

  // Phase A: Boot -> Title Menu -> LOAD GAME -> MissionSelectScene.
  if (!rt::game::scene_alive("MissionSelectScene") && !in_sortie) {
    if (rt::game::input_context() == rt::game::InputContext::Menu) {
      // Title menu defaults to LOAD GAME: pulse Cross every 1.8 s.
      if (std::fmod(t, 1.8) < 0.15) *d2 |= kCross;
    } else {
      // Attract movies / title card / startup screens: pulse Start every 1.0 s.
      if (std::fmod(t, 1.0) < 0.15) *d1 |= kStart;
    }
    return true;
  }

  // Phase B: Hub at rest — hands off! host_autotest_tick / autostart_tick launch missions directly.
  // Except when the list, once seen, has stopped being updated: the hub is showing a notice ("Acquired
  // Arm unit ...") over it after a mission was won, which waits for a button.
  static std::atomic<double> hub_since{-1};
  if (!(in_hub && !in_sortie)) hub_since = -1;
  if (in_hub && !in_sortie) {
    if (hub_since.load() < 0) hub_since = t;
    const double listed = g_at_list_tick.load();
    if (listed <= 0 || t - std::max(listed, hub_since.load()) < 4) return false;
    if (std::fmod(t, 1.5) < 0.15) *d2 |= kCross;
    return true;
  }

  // Without the partner nothing is steered: the mission plays out around a standing AC.
  if ((g_solo.load() || partner_missing()) && running) return false;

  // Phase C: Active gameplay — Joiner injects a deterministic 5 s movement/combat/weapon-switch test.
  if (linked_in_mission() && running) {
    if (!join()) return false;
    double t0 = -1;
    {
      std::lock_guard lk(g_mu);
      if (g_at_stats.active) t0 = g_at_stats.playing_t0;
    }
    if (t0 < 0) return false;
    const double dt = t - t0;
    if (dt >= 0.5 && dt < 2.5) {
      *ly = 20;  // forward (PS3 Y axis points down: 0 = full forward)
      *d2 |= kL2;  // boost
      return true;
    }
    if (dt >= 2.5 && dt < 4.0) {
      *rx = 225;  // turn right
      *d2 |= kR1;  // fire right arm
      return true;
    }
    if (dt >= 4.0 && dt < 4.25) {
      *d2 |= kTri;  // weapon switch rising edge
      return true;
    }
    if (dt >= 4.3 && dt < 5.5) {
      *lx = 225;  // strafe right
      *ly = 40;   // forward
      return true;
    }
    return false;
  }

  // Phase D: Briefing (skip after 2.5 s) or Ending/Debriefing (advance back to hub).
  bool ever_played = false;
  double sortie_t0 = 0;
  {
    std::lock_guard lk(g_mu);
    ever_played = g_at_stats.ever_played;
    sortie_t0 = g_at_stats.sortie_t0;
  }
  if (in_sortie && !ever_played) {
    // Briefing movie / BATTLE START banner: pulse Start/Cross after 2.5 s.
    if (t - sortie_t0 > 2.5) {
      const double phase = std::fmod(t, 1.2);
      if (phase < 0.15) *d1 |= kStart;
      else if (phase >= 0.6 && phase < 0.75) *d2 |= kCross;
    }
    return true;
  }
  // Ending cutscene / Debriefing / Rank / Reward screens: pulse Cross (and periodic Start).
  const double phase = std::fmod(t, 0.8);
  if (phase < 0.15) *d2 |= kCross;
  else if (std::fmod(t, 2.4) >= 1.2 && std::fmod(t, 2.4) < 1.35) *d1 |= kStart;
  return true;
}

}  // namespace rt::game::coopsession

namespace ppu {

// Lua's `print`: "\1C<command>" is the co-op channel (coop_session.h). Two C functions carry the
// name: the stock luaB_print (0x002a6bdc, base library) and the engine's own (0x00100224, OPD
// 0x00e4c948, from the {name, OPD} table at 0x00e12250, registered over the stock one). The mission
// scripts reach the engine's: hooking only the stock one left the co-op runtime silent (run s28b).
static bool lua_print_common(Ctx& ctx, const char* which) {
  const u32 L = u32(ctx.r[3]);
  const std::string a = lua_arg_string(L, 0);
  if (a.size() >= 2 && a[0] == '\1' && a[1] == 'C') {
    static std::atomic<int> seen{0};
    if (seen.fetch_add(1) < 3) LOG_I("coop", "COOP LUA: channel via the %s print (L 0x%08x)", which, L);
    // Research probe: print("\1Cfn\2<label>", f, ...) dumps the raw objects after the string; for a
    // function, its closure words (Lua 5.0 CClosure: isC at +6, nupvalues at +7, f at +12, upvalues
    // from +16) and the upvalue objects - how an engine binding is found at run time.
    if (a.compare(2, 3, "fn\2") == 0) {
      const u32 top = r32(L + 8), base = r32(L + 12);
      for (u32 o = base + 8; o < top && o < base + 8 * 8; o += 8) {
        const u32 tag = r32(o), v = r32(o + 4);
        std::string w;
        if ((tag == 6 || tag == 7) && rt::vm::committed(v, 64))
          for (u32 i = 0; i < 16; ++i) w += ac4::strprintf(" %08x", r32(v + 4 * i));
        LOG_I("coop", "COOP LUA fn %s: arg tag %u value 0x%08x |%s", a.substr(5).c_str(), tag, v, w.c_str());
        // a full userdata (the eventOperation): payload +16 -> the C++ object; its +4 is the inner object
        // the methods forward to (f_00b24bc4). Resolve the mission-ending slots on both.
        if (tag == 7 && rt::vm::committed(v + 16, 8)) {
          const u32 obj = r32(v + 20);  // payload {class record, instance}
          for (int lvl = 0; lvl < 3 && rt::vm::committed(obj, 8); ++lvl) {
            u32 o = obj;
            for (int i = 0; i < lvl && rt::vm::committed(o + 4, 4); ++i) o = r32(o + 4);
            if (!rt::vm::committed(o, 4)) break;
            const u32 vt = r32(o);
            if (!rt::vm::committed(vt, 0x120)) continue;
            auto slot = [&](u32 off) {
              const u32 opd = r32(vt + off);
              return rt::vm::committed(opd, 8) ? r32(opd) : 0u;
            };
            LOG_I("coop", "COOP LUA fn %s:   obj(+4 x%d) 0x%08x vt 0x%08x | 0x38 %08x 0x3c %08x 0x100 %08x 0x114 %08x", a.substr(5).c_str(),
                  lvl, o, vt, slot(0x38), slot(0x3c), slot(0x100), slot(0x114));
          }
        }
        if (tag == 6 && rt::vm::committed(v, 16) && r8(v + 6)) {
          const u32 f = r32(v + 12);
          LOG_I("coop", "COOP LUA fn %s: C closure f 0x%08x -> code 0x%08x toc 0x%08x, %u upvalue(s)", a.substr(5).c_str(), f,
                rt::vm::committed(f, 8) ? r32(f) : 0, rt::vm::committed(f, 8) ? r32(f + 4) : 0, r8(v + 7));
          for (u32 k = 0; k < r8(v + 7) && k < 4; ++k) {
            const u32 ut = r32(v + 16 + 8 * k), uv = r32(v + 20 + 8 * k);
            std::string uw;
            if (rt::vm::committed(uv, 32))
              for (u32 i = 0; i < 8; ++i) uw += ac4::strprintf(" %08x", r32(uv + 4 * i));
            LOG_I("coop", "COOP LUA fn %s:   upvalue %u tag %u value 0x%08x |%s", a.substr(5).c_str(), k, ut, uv, uw.c_str());
            // the userdata's payload (+16) points at the engine's method record: dump it, one level deep,
            // and name anything that looks like a function descriptor {code, toc}
            const u32 rec = rt::vm::committed(uv + 16, 4) ? r32(uv + 16) : 0;
            if (k == 1 && rt::vm::committed(rec, 64)) {
              for (u32 i = 0; i < 16; ++i) {
                const u32 w = r32(rec + 4 * i);
                std::string d;
                if (w >= 0x10000 && rt::vm::committed(w, 32)) {
                  for (u32 j = 0; j < 8; ++j) d += ac4::strprintf(" %08x", r32(w + 4 * j));
                  const u32 c = r32(w), t = r32(w + 4);
                  if (c >= 0x10000 && c < 0x00e00000 && t >= 0x00e00000 && t < 0x00f80000) d += " <- OPD";
                }
                LOG_I("coop", "COOP LUA fn %s:     rec+%u = 0x%08x |%s", a.substr(5).c_str(), 4 * i, w, d.c_str());
              }
              // the whole runtime region around the record: every word that is an object whose first
              // word is a vtable of function descriptors gets its first 6 slots resolved to code
              for (u32 p = rec; p < rec + 0xd0; p += 4) {
                const u32 o = r32(p);
                if (!rt::vm::committed(o, 8)) continue;
                for (int hop = 0; hop < 2; ++hop) {  // the word itself, or an object it points to
                  const u32 obj = hop == 0 ? o : r32(o);
                  if (!rt::vm::committed(obj, 4)) break;
                  const u32 vt = r32(obj);
                  if (!rt::vm::committed(vt, 24)) continue;
                  std::string s;
                  int good = 0;
                  for (u32 j = 0; j < 6; ++j) {
                    const u32 opd = r32(vt + 4 * j);
                    const u32 c = rt::vm::committed(opd, 8) ? r32(opd) : 0;
                    if (c >= 0x10000 && c < 0x00e00000) ++good;
                    s += ac4::strprintf(" %08x", c);
                  }
                  if (good >= 2)
                    LOG_I("coop", "COOP LUA fn %s:       [rec+0x%x] hop %d obj 0x%08x vt 0x%08x code:%s", a.substr(5).c_str(), p - rec,
                          hop, obj, vt, s.c_str());
                }
              }
              // the invoker (first element of the overload vector at rec+16): {vt, member fn, this adjust}
              {
                const u32 vb = r32(rec + 16);
                const u32 inv = rt::vm::committed(vb, 4) ? r32(vb) : 0;
                if (rt::vm::committed(inv, 16)) {
                  const u32 pm = r32(inv + 4), adj = r32(inv + 8);
                  const u32 code = (!(pm & 1) && rt::vm::committed(pm, 8)) ? r32(pm) : 0;
                  LOG_I("coop", "COOP LUA fn %s:     invoker 0x%08x words %08x %08x %08x %08x -> member %s 0x%08x adj %d code 0x%08x",
                        a.substr(5).c_str(), inv, r32(inv), pm, adj, r32(inv + 12), (pm & 1) ? "VIRTUAL slot+" : "opd", pm, int(adj),
                        code);
                }
              }
              // and the raw words, for the layout
              std::string raw;
              for (u32 p = rec; p < rec + 0xd0; p += 4) raw += ac4::strprintf(" %08x", r32(p));
              LOG_I("coop", "COOP LUA fn %s:     raw%s", a.substr(5).c_str(), raw.c_str());
            }
          }
        }
      }
      ctx.r[3] = 0;
      return true;
    }
    ctx.r[3] = u64(lua_command(ctx, L, a.substr(2)));
    return true;
  }
  return false;
}
void hook_lua_print(Ctx& ctx, void (*orig)(Ctx&)) {
  if (!lua_print_common(ctx, "stock")) orig(ctx);
}
void hook_lua_print_engine(Ctx& ctx, void (*orig)(Ctx&)) {
  if (!lua_print_common(ctx, "engine")) orig(ctx);
}

// 0x007cc0ec / 0x007cc19c: the mission-flow scene's two constructors, (this, mission record). Built on
// every hub entry with the default mission (run s28c), so only logged: the sortie start decides.
void hook_flow_ctor_a(Ctx& ctx, void (*orig)(Ctx&)) {
  LOG_I("coop", "COOP FLOW ctor_a this 0x%08x mission %u lr 0x%08x", u32(ctx.r[3]), u32(ctx.r[4]), u32(ctx.lr));
  const u32 flow = u32(ctx.r[3]);
  g_flow_toc = ctx.r[2];
  orig(ctx);
  g_flow = flow;
}
void hook_flow_ctor_b(Ctx& ctx, void (*orig)(Ctx&)) {
  const u32 rec = u32(ctx.r[4]);
  std::string words;
  for (u32 i = 0; i < 12 && rt::vm::committed(rec + 4 * i, 4); ++i) words += ac4::strprintf(" %08x", r32(rec + 4 * i));
  LOG_I("coop", "COOP FLOW ctor_b this 0x%08x record 0x%08x lr 0x%08x |%s", u32(ctx.r[3]), rec, u32(ctx.lr), words.c_str());
  const u32 flow = u32(ctx.r[3]);
  g_flow_toc = ctx.r[2];
  orig(ctx);
  g_flow = flow;
}

// 0x007cca94: the mission screen starts a sortie (this = the mission-flow scene, r4 the mission
// index, r5/r6 two more arguments taken from the screen). See on_sortie_start.
void hook_sortie_start(Ctx& ctx, void (*orig)(Ctx&)) {
  if (on_sortie_start(ctx)) orig(ctx);
}

// 0x007cd424: the mission-flow scene's per-tick method (vtable 0x101385f8 slot 10): the join's
// automatic start runs here, on the scene's own thread, after the scene's own work.
// (Not called while the mission list is up - run s28d - so only counted; menu_tick does the work.)
void hook_flow_tick(Ctx& ctx, void (*orig)(Ctx&)) {
  static std::atomic<uint64_t> n{0};
  if (n.fetch_add(1) < 3) LOG_I("coop", "COOP FLOW tick flow 0x%08x", u32(ctx.r[3]));
  orig(ctx);
}

// 0x004dd4d0: the generic menu-scene update (slot 3 of the hub and of the mission list). While the
// mission list of the current mission-flow scene is the scene being updated, the join's automatic
// start runs here, after the list's own work for this frame.
void hook_menu_tick(Ctx& ctx, void (*orig)(Ctx&)) {
  const u32 scene = u32(ctx.r[3]);
  const u32 msg_type = u32(ctx.r[4]);
  const u32 msg_id = u32(ctx.r[5]);
  orig(ctx);
  // Universal non-player actor death observer on host: both weapon kills (f_00a5091c) and scripted
  // kills (KillEventGroup/KillEntity -> f_00b0edfc) dispatch (2, 0x80020064) through f_004dd4d0.
  if (msg_type == 2u && msg_id == 0x80020064u && scene >= 0x10000000u &&
      rt::game::coopnet::role_host() && rt::vm::committed(scene, 8) && r32(scene) == 0x10142638u) {
    rt::game::coop_entities_note_dead(scene);
  }
  if (!rt::vm::committed(scene, 4) || r32(scene) != kMissionListVt) return;
  if (g_at_on) g_at_list_tick = now_s();
  const u32 flow = g_flow.load();
  if (!flow) return;
  if (rt::game::coopnet::role_join()) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 2) LOG_I("coop", "COOP FLOW mission list 0x%08x ticking (flow 0x%08x)", scene, flow);
    autostart_tick(ctx, flow);
  } else if (rt::game::coopnet::role_host() && rt::game::coopsession::autotest_enabled()) {
    host_autotest_tick(ctx, flow);
  }
}

// The per-player object's player actions (vtable 0x101463c0 slots 0x38 SetMissionCAPEvent, 0x3c
// SetMissionEndingFlowCAPEvent, 0x100 SetMissionMode, 0x114 SetEnableImmortal): one aimed at the
// second player's object goes to the first's - the local player, whose view the ending and the mission
// cutscenes play on. The second copy of the script is the one the event-group events reach (s28h-s28s),
// so without this MissionSuccess ended the mission for the remote player's body only.
static void player_redirect(Ctx& ctx, void (*orig)(Ctx&), const char* what) {
  const u32 self = u32(ctx.r[3]);
  const u32 p1 = g_player_obj[1].load(), p2 = g_player_obj[2].load();
  if (p1 && p2 && self == p2 && rt::vm::committed(p1, 4) && r32(p1) == kPlayerObjVt) {
    // Both objects get it: player 1 for the local view, player 2 as well - the mission end waits for
    // both bodies' ending flows (s28t: player 1 only -> the ending played and then stayed on black).
    static std::atomic<int> n{0};
    if (n.fetch_add(1) < 40) LOG_I("coop", "COOP PLAYER: %s for player 2's object 0x%08x -> also player 1's 0x%08x", what, p2, p1);
    u64 saved[8];
    for (int i = 0; i < 8; ++i) saved[i] = ctx.r[3 + i];
    const double f1 = ctx.f[1], f2 = ctx.f[2];
    const u64 lr = ctx.lr;
    ctx.r[3] = p1;
    orig(ctx);
    for (int i = 0; i < 8; ++i) ctx.r[3 + i] = saved[i];
    ctx.f[1] = f1;
    ctx.f[2] = f2;
    ctx.lr = lr;
  }
  orig(ctx);
}
// Replicates mission-ending player calls originated by unpatched mXXX_mission.000 chara scripts
// (e.g. m080/m090/m200/m210/m220/m280/m380 player death, m010_rocket failure, m000_ac/joshua
// victory, m170/m310 endings) from host -> join over the reliable event stream, and blocks local
// unpatched chara scripts from unilaterally ending the joiner's mission.
static void native_event_gate(Ctx& ctx, void (*orig)(Ctx&), const char* kind, const char* what, bool block_on_join) {
  const bool is_end_or_res = (std::strcmp(kind, "res") == 0 || std::strcmp(kind, "end") == 0);
  // The host's calls go out while the partner is away as well: the event list is replayed to them when
  // they are back (or have finished loading).
  const bool sharing = !g_solo.load() && g_phase.load() == cs::kPlaying && g_epoch.load() != 0;
  if (!t_in_native_exec && (host() ? sharing : rt::game::coopsession::linked_in_mission()) &&
      g_lua_handler_depth.load(std::memory_order_relaxed) == 0) {
    const u32 a4 = u32(ctx.r[4]), a5 = u32(ctx.r[5]);
    if (join() && block_on_join) {
      static std::atomic<int> blocked{0};
      if (blocked.fetch_add(1, std::memory_order_relaxed) < 20)
        LOG_W("coop", "COOP NATIVE: blocked local chara-script %s(r4=%u, r5=%u) on join (waiting for host)", what, a4, a5);
      return;
    }
    if (host()) publish_native_event(kind, a4, a5);
  }
  if (is_end_or_res && sharing) g_result_epoch.store(g_epoch.load(std::memory_order_relaxed), std::memory_order_relaxed);
  if (is_end_or_res && g_at_on) {
    std::lock_guard lk(g_mu);
    if (g_solo.load()) g_at_stats.solo_result = true;
    if (std::strcmp(kind, "res") == 0 && g_at_stats.results.size() < 40) {
      const std::string v = ac4::strprintf("%u", u32(ctx.r[4]));
      std::string& all = g_at_stats.results;
      if (all.substr(all.rfind(',') + 1) != v) all += (all.empty() ? "" : ",") + v;
    }
  }
  player_redirect(ctx, orig, what);
}

void hook_player_cap(Ctx& ctx, void (*orig)(Ctx&)) {
  native_event_gate(ctx, orig, "cap", "SetMissionCAPEvent", true);
}
void hook_player_ending(Ctx& ctx, void (*orig)(Ctx&)) {
  native_event_gate(ctx, orig, "end", "SetMissionEndingFlowCAPEvent", true);
}
void hook_player_mode(Ctx& ctx, void (*orig)(Ctx&)) {
  native_event_gate(ctx, orig, "mode", "SetMissionMode", true);
}
void hook_player_immortal(Ctx& ctx, void (*orig)(Ctx&)) {
  native_event_gate(ctx, orig, "imm", "SetEnableImmortal", false);
}
// Slot 0x88 (invoker 0x15cef3f0 holds slot+1 = 0x89, read at run time in s28z). Without it the host's
// SetMissionResult(SUCCESS/FAILURE) only reached player 2's object, so the host's own mission never
// had a result and its ending stayed on black (s28t, s28y) while the join, which replays the event
// through copy 1, reached the debriefing.
void hook_player_result(Ctx& ctx, void (*orig)(Ctx&)) {
  native_event_gate(ctx, orig, "res", "SetMissionResult", true);
}

// 0x0074cf88: a scene requests the next scene (r3 the current scene, r4 the next, f1/f2 the fades).
// Logged so the hub -> mission chain is on record (and the hub scene object is known).
void hook_scene_change(Ctx& ctx, void (*orig)(Ctx&)) {
  const u32 cur = u32(ctx.r[3]), next = u32(ctx.r[4]);
  LOG_I("coop", "COOP SCENE change: cur 0x%08x vt 0x%08x -> next 0x%08x vt 0x%08x | fades %.2f %.2f | lr 0x%08x", cur,
        rt::vm::committed(cur, 4) ? r32(cur) : 0, next, rt::vm::committed(next, 4) ? r32(next) : 0, ctx.f[1], ctx.f[2],
        u32(ctx.lr));
  rt::game::coopsession::note_scene_change(cur, next);
  orig(ctx);
}

}  // namespace ppu
