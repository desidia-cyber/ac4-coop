// Co-op: the mission entity table. M1 is a SEARCH, so this file starts as the instrument that finds the
// container (see coop_entities.h for the request-file commands) and then walks it.
//
// Measured facts this file relies on (research\24, research\21):
//   the AC body object: vtable 0x10142638 at +0, entity id (u32, player = 1000) at +4,
//                       a 4x4 world transform with axis rows at +0x10/+0x20/+0x30 and the position row
//                       at +0x40/+0x44/+0x48 (the block at +0x50.. is its inverse, not a copy).
//   the game's class vtables live in one data band: 0x1013f400, 0x10142638, 0x10146340, 0x10146710,
//                       0x101475c8, 0x10147998, 0x10147a50, 0x101486b0, 0x10148768 were all observed.
//
// Guest memory is BIG-endian (ppu_recomp.h r32 byte-swaps), so the raw scan byte-swaps too.
#include "runtime/game/coop_entities.h"
#include "runtime/game/coop_session.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ppu/ppu_recomp.h"
#include "runtime/game/coop_body.h"
#include "runtime/game/coop_net.h"
#include "runtime/game/coop_watch.h"
#include "runtime/log.h"
#include "runtime/memory.h"

namespace {

using ppu::r32;

struct Ent {
  u32 obj, id, vt;
  float x, y, z, hp, hpmax;
  bool alive;
};

// The band the game's class vtables were observed in (research\24, research\21, research\15).
constexpr u32 kVtLo = 0x10130000u;
constexpr u32 kVtHi = 0x10160000u;
constexpr u32 kMaxHits = 64;      // per scan request
constexpr u32 kMaxListed = 4000;  // per sweep
constexpr int kExamplesPerClass = 12;

std::atomic<bool> g_on{false};
std::atomic<bool> g_ents{false};
std::atomic<bool> g_nosnap{false};
std::atomic<bool> g_reset_req{false};
std::string g_req_path;
std::string g_meter_path;
std::mutex g_mu;
std::vector<std::pair<u32, bool>> g_watch;  // (address, is_float)
bool g_watch_env = false;  // AC4_COOP_WATCH is set
double g_last_req = -1e9;
double g_last_walk = -1e9;

u8* mem() { return ppu::mem(); }
inline bool in_vt(u32 v) { return v >= kVtLo && v < kVtHi; }
inline bool looks_pointer(u32 v) { return v >= 0x00010000u && v < 0x40000000u && (v & 3) == 0; }

bool instrument_on();

void env_init() {
  static std::once_flag once;
  std::call_once(once, [] {
    char buf[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableA("AC4_COOP_REQ", buf, sizeof buf);
    if (n > 0 && n < sizeof buf) g_req_path = buf;
    n = GetEnvironmentVariableA("AC4_COOP_ENTS", buf, sizeof buf);
    if (n > 0 && buf[0] == '1') g_ents = true;
    char path[MAX_PATH]{};
    n = GetEnvironmentVariableA("AC4_COOP_METER", path, sizeof path);
    if (n > 0 && n < sizeof path) g_meter_path = path;
    char nosnap[8]{};
    n = GetEnvironmentVariableA("AC4_COOP_NOSNAP", nosnap, sizeof nosnap);
    if (n > 0 && n < sizeof nosnap) g_nosnap = nosnap[0] == '1';
    // The co-op link needs the walk too: the host builds the snapshots from the slot list, and the
    // join resolves a slot index through its own pool base (research\26). The write-watchpoint tool
    // (coop_watch.cpp) also needs the walk.
    char watch[16]{};
    n = GetEnvironmentVariableA("AC4_COOP_WATCH", watch, sizeof watch);
    g_watch_env = n > 0 && n < sizeof watch;
    g_on = instrument_on() || rt::game::coopnet::active();
    if (g_on)
      LOG_I("coop", "COOP ENT: instrument on (req %s, walk %s, meter %s, snapshots %s, apply %s)",
            g_req_path.empty() ? "off" : g_req_path.c_str(), g_ents.load() ? "on" : "off",
            g_meter_path.empty() ? "off" : g_meter_path.c_str(),
            rt::game::coopnet::active() ? (rt::game::coopnet::role_host() ? "host" : "join") : "off",
            g_nosnap.load() ? "OFF (AC4_COOP_NOSNAP=1)" : "on");
  });
}

// One of the research switches wants the entity list, whatever the session does.
bool instrument_on() { return g_watch_env || !g_req_path.empty() || g_ents.load() || !g_meter_path.empty(); }

// Every committed block of the areas a game object can live in.
template <typename Fn>
void for_each_block(Fn fn) {
  rt::vm::for_each_block(rt::vm::Area::Main, fn);
  rt::vm::for_each_block(rt::vm::Area::User64k, fn);
  rt::vm::for_each_block(rt::vm::Area::User1m, fn);
  rt::vm::for_each_block(rt::vm::Area::Stack, fn);
}

bool orthonormal(u32 a) {
  if (!rt::vm::committed(a, 0x40)) return false;
  double r[3][3];
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j) {
      const double v = ppu::rf32(a + 16 * i + 4 * j);
      if (!std::isfinite(v) || std::fabs(v) > 1.001) return false;
      r[i][j] = v;
    }
  for (int i = 0; i < 3; ++i) {
    const double n = r[i][0] * r[i][0] + r[i][1] * r[i][1] + r[i][2] * r[i][2];
    if (std::fabs(n - 1.0) > 0.02) return false;
  }
  for (int i = 0; i < 3; ++i)
    for (int j = i + 1; j < 3; ++j) {
      const double d = r[i][0] * r[j][0] + r[i][1] * r[j][1] + r[i][2] * r[j][2];
      if (std::fabs(d) > 0.02) return false;
    }
  const double w = ppu::rf32(a + 0x3c);  // the position row's 4th element is 1.0
  return std::fabs(w - 1.0) < 0.01;
}

// The object that contains `hit`: the LOWEST address in [hit-0x100, hit] whose first word is a vtable.
void describe_owner(const char* what, u32 hit) {
  u32 base = 0;
  for (u32 b = (hit >= 0x100 ? hit - 0x100 : 0); b <= hit; b += 4)
    if (rt::vm::committed(b, 8) && in_vt(r32(b))) {
      base = b;
      break;
    }
  std::string ctx;
  for (u32 a = (hit >= 0x20 ? hit - 0x20 : 0); a <= hit + 0x20; a += 4)
    ctx += ac4::strprintf("%s0x%08x", a == hit ? " *" : " ", rt::vm::committed(a, 4) ? r32(a) : 0xeeeeeeeeu);
  if (base)
    LOG_I("coop", "COOP ENT %s hit 0x%08x owner 0x%08x (+0x%x) vt 0x%08x id %u |%s", what, hit, base, hit - base,
          r32(base), r32(base + 4), ctx.c_str());
  else
    LOG_I("coop", "COOP ENT %s hit 0x%08x owner ? |%s", what, hit, ctx.c_str());
}

void do_scan(u32 target, const char* what, u32 cap) {
  u32 hits = 0, total = 0;
  for_each_block([&](u32 begin, u32 size) {
    const u32 end = begin + size;
    for (u32 a = (begin + 3) & ~3u; a + 4 <= end; a += 4) {
      if (r32(a) != target) continue;
      ++total;
      if (hits >= cap) continue;
      ++hits;
      describe_owner(what, a);
    }
  });
  LOG_I("coop", "COOP ENT %s 0x%08x: %u hit(s) in all committed memory (%u logged)", what, target, total, hits);
}

// Every object whose first word is `vt` (no id test, no matrix test): the class listing.
void do_findvt(u32 vt) {
  u32 found = 0;
  std::string list;
  for_each_block([&](u32 begin, u32 size) {
    const u32 end = begin + size;
    for (u32 a = (begin + 3) & ~3u; a + 8 <= end; a += 4) {
      if (r32(a) != vt) continue;
      ++found;
      if (found > 400) continue;
      u32 moff = 0;
      for (u32 o : {0x10u, 0x50u, 0x90u, 0x100u, 0x190u})
        if (orthonormal(a + o)) {
          moff = o;
          break;
        }
      if (moff)
        list += ac4::strprintf("\n   obj 0x%08x id %u +8 0x%08x moff 0x%-3x pos %10.2f %10.2f %10.2f", a, r32(a + 4),
                               r32(a + 8), moff, ppu::rf32(a + moff + 0x30), ppu::rf32(a + moff + 0x34),
                               ppu::rf32(a + moff + 0x38));
      else
        list += ac4::strprintf("\n   obj 0x%08x id %u +8 0x%08x no matrix", a, r32(a + 4), r32(a + 8));
    }
  });
  LOG_I("coop", "COOP ENT findvt 0x%08x: %u object(s)%s", vt, found, list.empty() ? " (none)" : list.c_str());
}

void do_mem(u32 addr, u32 len) {
  if (len > 0x4000) len = 0x4000;
  if (!rt::vm::committed(addr, len)) {
    LOG_W("coop", "COOP ENT mem 0x%08x+0x%x is not committed (%s)", addr, len,
          rt::vm::describe(addr).c_str());
    return;
  }
  LOG_I("coop", "COOP ENT mem 0x%08x..0x%08x (%s)", addr, addr + len, rt::vm::describe(addr).c_str());
  for (u32 off = 0; off < len; off += 16) {
    std::string hex, fl;
    for (u32 i = 0; i < 16; i += 4) {
      hex += ac4::strprintf(" %08x", r32(addr + off + i));
      fl += ac4::strprintf(" %11.4g", ppu::rf32(addr + off + i));
    }
    LOG_I("coop", "COOP ENT +0x%04x %s |%s", off, hex.c_str() + 1, fl.c_str());
  }
}

// One pass for objects that look like a live entity: a class vtable at +0, a small id at +4, and an
// orthonormal 4x4 somewhere in the first 0x200 bytes (which is where the AC body keeps it).
void do_sweep(bool list_all) {
  struct Class {
    u32 vt;
    u32 n;
    int listed;
  };
  std::vector<Class> classes;
  u32 found = 0;
  std::string list;
  for_each_block([&](u32 begin, u32 size) {
    const u32 end = begin + size;
    for (u32 a = (begin + 3) & ~3u; a + 8 <= end; a += 4) {
      const u32 vt = r32(a);
      if (!in_vt(vt)) continue;
      const u32 id = r32(a + 4);
      if (id == 0 || id > 0x100000) continue;
      u32 moff = 0;
      for (u32 o : {0x10u, 0x50u, 0x90u, 0x100u, 0x190u})
        if (orthonormal(a + o)) {
          moff = o;
          break;
        }
      if (!moff) continue;
      ++found;
      Class* c = nullptr;
      for (auto& e : classes)
        if (e.vt == vt) c = &e;
      if (!c) {
        classes.push_back({vt, 0, 0});
        c = &classes.back();
      }
      ++c->n;
      if ((list_all || c->listed < kExamplesPerClass) && found <= kMaxListed) {
        ++c->listed;
        list += ac4::strprintf("\n   id %-6u obj 0x%08x vt 0x%08x moff 0x%-3x pos %10.2f %10.2f %10.2f", id, a, vt,
                               moff, ppu::rf32(a + moff + 0x30), ppu::rf32(a + moff + 0x34),
                               ppu::rf32(a + moff + 0x38));
      }
    }
  });
  LOG_I("coop", "COOP ENT sweep: %u candidate(s) in %zu class(es)", found, classes.size());
  for (const auto& c : classes)
    LOG_I("coop", "COOP ENT sweep class vt 0x%08x: %u entity object(s)", c.vt, c.n);
  LOG_I("coop", "COOP ENT sweep list:%s", list.empty() ? " (none)" : list.c_str());
}

void do_watch() {
  std::vector<std::pair<u32, bool>> w;
  {
    std::lock_guard lk(g_mu);
    w = g_watch;
  }
  if (w.empty()) return;
  std::string line;
  for (auto [addr, is_float] : w) {
    if (!rt::vm::committed(addr, 4)) {
      line += ac4::strprintf(" 0x%08x=n/a", addr);
      continue;
    }
    u32 v = r32(addr);
    line += is_float ? ac4::strprintf(" 0x%08x=%u(%.6g)", addr, v, ppu::rf32(addr))
                     : ac4::strprintf(" 0x%08x=%u(0x%x)", addr, v, v);
  }
  LOG_I("coop", "COOP ENT watch%s", line.c_str());
}

void handle_line(const std::string& line) {
  char cmd[32] = {}, a[64] = {}, b[64] = {};
  int n = std::sscanf(line.c_str(), "%31s %63s %63s", cmd, a, b);
  if (n < 1) return;
  const std::string c(cmd);
  if (c == "scan" && n >= 2) {
    do_scan(u32(std::strtoul(a, nullptr, 0)), "scan", n >= 3 ? u32(std::strtoul(b, nullptr, 0)) : kMaxHits);
  } else if (c == "scanf" && n >= 2) {  // the value is written as a decimal float, searched as its bits
    const float f = float(std::atof(a));
    do_scan(ppu::fbits(f), "scanf", n >= 3 ? u32(std::strtoul(b, nullptr, 0)) : kMaxHits);
  } else if (c == "findvt" && n >= 2) {
    do_findvt(u32(std::strtoul(a, nullptr, 0)));
  } else if (c == "mem" && n >= 3) {
    do_mem(u32(std::strtoul(a, nullptr, 0)), u32(std::strtoul(b, nullptr, 0)));
  } else if (c == "watch" && n >= 2) {
    const bool as_float = n >= 3 && (b[0] == 'f' || b[0] == 'F');
    std::lock_guard lk(g_mu);
    g_watch.push_back({u32(std::strtoul(a, nullptr, 0)), as_float});
  } else if (c == "sweep") {
    do_sweep(false);
  } else if (c == "sweepall") {
    do_sweep(true);
  } else if (c == "dumpbody") {  // both AC bodies, 0x200 bytes: the reference for the entity layout
    for (int i = 1; i <= 2; ++i) {
      const u32 body = rt::game::coop_body(i);
      if (!body) continue;
      LOG_I("coop", "COOP ENT body%d 0x%08x vt 0x%08x id %u", i, body, r32(body), r32(body + 4));
      do_mem(body, 0x200);
    }
  } else if (c == "clear") {
    std::lock_guard lk(g_mu);
    g_watch.clear();
  } else {
    LOG_W("coop", "COOP ENT: unknown request '%s'", line.c_str());
  }
}

void poll_requests() {
  if (g_req_path.empty()) return;
  const double now = rt::log_time();
  if (now - g_last_req < 1.0) return;
  FILE* f = std::fopen(g_req_path.c_str(), "r");
  if (!f) return;
  std::string text;
  char buf[512];
  while (std::fgets(buf, sizeof buf, f)) text += buf;
  std::fclose(f);
  if (text.empty()) return;
  g_last_req = now;
  // spent: empty it; the driver writes the next request when it wants one
  if (FILE* w = std::fopen(g_req_path.c_str(), "w")) std::fclose(w);
  LOG_I("coop", "COOP ENT: %zu byte request", text.size());
  size_t i = 0;
  while (i < text.size()) {
    size_t j = text.find('\n', i);
    if (j == std::string::npos) j = text.size();
    std::string line = text.substr(i, j - i);
    i = j + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    handle_line(line);
  }
}

// ---------------------------------------------------------------------------------------------
// M2/M3: the entity walk. Measured (research\e10_raw\ent2_*.log, run 20261115-115551):
//   the player's AC body  0x12fd7ff0  vt 0x10142638  id 1000 at +4  matrix +0x10  position +0x40
//   an m010 unit          0x12f9f8e0  vt 0x10142638  id    2 at +4  matrix +0x10  position +0x40
//   AP (player, 35888)    body+0x2a4 = current, body+0x2a8 = maximum, both floats
//   a unit's HP           0x12ddf2c0+0x2a4 = 1.0 (max +0x2a8 = 1.0); a DEAD unit beside it read
//                         0x12dd8240+0x2a4 = 0.0 with its first axis row collapsed to (0,0,0)
// so one class covers both the player AC and the mission's units, hp is a float pair at +0x2a4/+0x2a8,
// and "alive" is hp > 0.
constexpr u32 kActorVt = 0x10142638;
// The ELF image (0x00010000-0x0FFFFFFF) holds one data word equal to the actor vtable — the false
// positive research\25 s2 counted (0x00ef499c). Every live entity and every AC body was measured at an
// address above 0x10000000 (the runtime-owned half of main memory), so the walk ignores below that.
constexpr u32 kEntAddrFloor = 0x10000000;
constexpr u32 kEntId = 4;
constexpr u32 kEntPos = 0x40;
constexpr u32 kEntHp = 0x2a4;
constexpr u32 kEntHpMax = 0x2a8;

u32 g_pool_lo = 0, g_pool_hi = 0;  // the pool's address window, learned by one full scan
bool g_scanned_playing = false;    // that scan has been made since the mission started

// --- M1: the stable key ---------------------------------------------------------------------------
// research\25 called the pool's spacing 0x7080, but a measurement of a live mission shows it is only
// the AVERAGE: the objects are heap allocations, and the gaps are 0x7080, 0x7170, 0x150e0 ... (M1
// measured this in the meter: 319 objects, and no residue modulo 0x7080 holds more than 16 of them).
// So the key is not a stride index. What the two instances DO share is the object graph itself: both
// allocate the same objects at the same addresses (research\24 M3 saw both log body2 0x10d9c100).
// The key is therefore the ENTITY ADDRESS, and its rank in the address-ordered list is carried along
// so a join whose layout ever differed could still map by order.
constexpr u32 kEntRot = 0x10;  // axis rows at +0x10 / +0x20 / +0x30, 16 bytes each

bool g_pool_dumped = false;
std::vector<u32> g_ent_addr;        // all occupied entities, ascending
std::vector<u32> g_nonplayer_addr;  // non-player entities only, ascending (for heap-shift-safe ordinal matching)
std::unordered_map<u32, u32> g_id_unique;  // entity_id -> addr when unique (0 = ambiguous/shared id)
std::unordered_set<u32> g_known_set;       // fast O(1) membership check for instant reinforcement discovery
std::mutex g_live_mu;
std::vector<u32> g_pending_live;           // newly seen actor addresses from hook_actor_update/hook_xform_blit
u32 g_ent_lowest = 0;         // diagnostic: the lowest entity address of the last walk

void take_entity(std::vector<Ent>& out, u32 a) {
  Ent e{};
  e.obj = a;
  e.vt = r32(a);
  e.id = r32(a + kEntId);
  e.x = float(ppu::rf32(a + kEntPos));
  e.y = float(ppu::rf32(a + kEntPos + 4));
  e.z = float(ppu::rf32(a + kEntPos + 8));
  e.hp = float(ppu::rf32(a + kEntHp));
  e.hpmax = float(ppu::rf32(a + kEntHpMax));
  e.alive = std::isfinite(e.hp) && e.hp > 0.0f;
  out.push_back(e);
}

// Calls fn(address) for every word in [from, end) that holds the actor vtable. Compares 64 KiB at a
// time without looking at single words (an actor is one word in a million), and only memory that is
// still committed when its turn comes.
template <typename Fn>
void scan_actors(u32 from, u32 end, Fn fn) {
  constexpr u32 kStep = 0x10000;
  const u32 key = __builtin_bswap32(kActorVt);  // guest words are big-endian
  for (u32 a = (std::max(from, kEntAddrFloor) + 3) & ~3u; a < end;) {
    const u32 stop = u32(std::min<u64>(end, u64(a & ~(kStep - 1)) + kStep)) & ~3u;
    if (stop <= a) return;
    if (rt::vm::committed(a, stop - a)) {
      const u32* p = reinterpret_cast<const u32*>(mem() + a);
      const u32 n = (stop - a) / 4;
      u32 any = 0;
      for (u32 i = 0; i < n; ++i) any |= u32(p[i] == key);
      if (any)
        for (u32 i = 0; i < n; ++i)
          if (p[i] == key && rt::vm::committed(a + 4 * i, kEntHpMax + 4)) fn(a + 4 * i);
    }
    a = stop;
  }
}

// The areas the game's heaps are in (no actor lives on a thread's stack).
template <typename Fn>
void for_each_heap_block(Fn fn) {
  rt::vm::for_each_block(rt::vm::Area::Main, fn);
  rt::vm::for_each_block(rt::vm::Area::User64k, fn);
  rt::vm::for_each_block(rt::vm::Area::User1m, fn);
}

// `full` scans every committed block; otherwise only the window learned by the previous full scan,
// which is the entity pool (its objects sit 0x7080 bytes apart, so the window is ~6 MB and cheap).
void collect_entities(std::vector<Ent>& out, bool full) {
  out.clear();
  if (!full && g_pool_lo && g_pool_hi > g_pool_lo) {
    // the window can span uncommitted gaps (late reinforcements widen it): scan its committed parts
    for_each_heap_block([&](u32 begin, u32 size) {
      scan_actors(std::max(begin, g_pool_lo), std::min(begin + size, g_pool_hi), [&](u32 a) { take_entity(out, a); });
    });
    if (!out.empty()) return;
  }
  u32 lo = 0, hi = 0;
  for_each_heap_block([&](u32 begin, u32 size) {
    scan_actors(begin, begin + size, [&](u32 a) {
      take_entity(out, a);
      if (lo == 0 || a < lo) lo = a;
      if (a + kEntHpMax + 4 > hi) hi = a + kEntHpMax + 4;
    });
  });
  if (lo) {
    g_pool_lo = lo;
    g_pool_hi = hi;
  }
}

// Actors outside the window that no hook has reported (coop_entities_note_live) are looked for a slice
// per frame. The whole memory in one go every 20 s, as this used to be, cost a 45-65 ms frame each time.
std::vector<std::pair<u32, u32>> g_sweep_blocks;  // [begin, end)
size_t g_sweep_at = 0;
u32 g_sweep_pos = 0;

void sweep_slice() {
  constexpr u32 kSlice = 2u << 20;
  if (g_sweep_at >= g_sweep_blocks.size()) {
    g_sweep_blocks.clear();
    g_sweep_at = 0;
    g_sweep_pos = 0;
    for_each_heap_block([](u32 begin, u32 size) {
      if (begin + size > kEntAddrFloor) g_sweep_blocks.push_back({std::max(begin, kEntAddrFloor), begin + size});
    });
  }
  for (u32 left = kSlice; left && g_sweep_at < g_sweep_blocks.size();) {
    const auto [begin, end] = g_sweep_blocks[g_sweep_at];
    const u32 from = std::max(begin, g_sweep_pos), to = u32(std::min<u64>(end, u64(from) + left));
    scan_actors(from, to, [](u32 a) { rt::game::coop_entities_note_live(a); });
    left -= std::min(left, to - from);
    g_sweep_pos = to;
    if (to >= end) {
      ++g_sweep_at;
      g_sweep_pos = 0;
    }
  }
}

// Once, when the mission is populated: the whole occupancy/order table, so two instances can be
// compared line by line (M1: is the entity set the same, in the same order, with the same spawn
// position?).
void pool_dump_once(const std::vector<Ent>& ents, double now) {
  g_pool_dumped = true;
  LOG_I("coop", "COOP POOL t=%.1f n=%zu lowest 0x%08x (address order)", now, ents.size(), ents.front().obj);
  u32 shown = 0;
  for (const auto& e : ents) {
    if (shown >= 400) break;
    LOG_I("coop", "COOP POOL ord %u addr 0x%08x id %u pos %.3f %.3f %.3f hp %.4f", shown, e.obj, e.id, e.x, e.y,
          e.z, e.hp);
    ++shown;
  }
}

void entity_walk() {
  std::vector<Ent> ents;
  const double now = rt::log_time();
  // Once the mission is built, one look at everything; after that the window, the hooks and sweep_slice.
  const bool full = !g_pool_lo || !g_scanned_playing;
  if (rt::game::coopsession::phase() == rt::game::coopsession::kPlaying) g_scanned_playing = true;
  collect_entities(ents, full);
  std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.obj < b.obj; });
  g_ent_addr.clear();
  g_nonplayer_addr.clear();
  g_id_unique.clear();
  {
    std::lock_guard lk(g_live_mu);
    g_known_set.clear();
    for (const auto& e : ents) g_known_set.insert(e.obj);
  }
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  for (const auto& e : ents) {
    g_ent_addr.push_back(e.obj);
    if (e.obj != b1 && e.obj != b2 && e.id != 1000u && e.id != 1001u) {
      g_nonplayer_addr.push_back(e.obj);
      if (e.id != 0) {
        auto [it, inserted] = g_id_unique.emplace(e.id, e.obj);
        if (!inserted) it->second = 0;  // shared id across multiple actors: fall back to ordinal
      }
    }
  }
  g_ent_lowest = ents.empty() ? 0 : ents.front().obj;
  u32 alive = 0;
  for (const auto& e : ents)
    if (e.alive) ++alive;
  if (g_ents.load())
    LOG_I("coop", "COOP ENT t=%.1f objects=%zu alive=%u lowest 0x%08x (pool 0x%08x..0x%08x)", now, ents.size(),
          alive, g_ent_lowest, g_pool_lo, g_pool_hi);
  if (!g_pool_dumped && ents.size() >= 200) pool_dump_once(ents, now);
  if (g_meter_path.empty()) return;
  FILE* f = std::fopen(g_meter_path.c_str(), "a");
  if (!f) return;
  std::fprintf(f, "# t=%.1f n=%zu lowest=0x%08x\n", now, ents.size(), g_ent_lowest);
  u32 ord = 0;
  for (const auto& e : ents) {
    std::fprintf(f, "%.1f 0x%08x %u 0x%x %.3f %.3f %.3f %.4f %d %u\n", now, e.obj, e.id, e.vt, e.x, e.y, e.z, e.hp,
                 e.alive ? 1 : 0, ord);
    ++ord;
  }
  std::fclose(f);
}

// ---------------------------------------------------------------------------------------------
// M2: entity snapshots, host -> join. The host sends every occupied slot (minus the two player
// bodies) at ~10 Hz; the join writes each record into the same slot of its own pool: the rotation
// rows (+0x10/+0x20/+0x30), the position (+0x40/+0x44/+0x48) and hp (+0x2a4). No smoothing in v0.
double g_last_pub = -1e9, g_last_snap_log = -1e9;
uint64_t g_apply_total = 0, g_skip_total = 0, g_apply_sec = 0, g_skip_sec = 0;
uint64_t g_sent_sec = 0, g_pkts_sec = 0;
double g_maxerr_sec = 0, g_err_sum_sec = 0;
uint64_t g_err_n_sec = 0;
u32 g_worst_addr_sec = 0;
uint32_t g_seen_counter = 0;

// Continuous application (research\27). The snapshot is not written once when it arrives and then
// left to the local simulation: the join re-writes every entity's transform EVERY frame, between
// the two host snapshots interpolating from the previous one. That keeps the entity where the host
// put it even though the join's own AI keeps running underneath (the reason research\26's write
// "snapped back": the write was durable, but a 5-7 Hz stream could not hold a per-frame simulation).
struct Target {
  float prev_pos[3] = {};
  float cur_pos[3] = {};
  float cur_rot[9] = {};
  float hp = 0.0f;
  uint32_t part_state = 0;
  uint16_t queued_parts = 0;
  uint8_t ext_flags = 0;
  uint8_t wpn_active = 0xff;
  uint8_t wpn_purged = 0;
  uint8_t queued_purges = 0;
  int8_t in_axes[5] = {};
  uint32_t in_btn[4] = {};
  float pitch = 0.0f;
  float pa = 0.0f;
  double t_prev = 0.0, t_cur = 0.0;
  bool have = false, have_prev = false;
  bool death_queued = false;
  double death_t = -1e9;
  uint32_t counter = 0;            // the host snapshot the state came from
  u32 rec_id = 0, local_id = 0;    // entity ids (host record / here): another id = another entity
};
struct SyncedInput {
  uint32_t btn[4] = {};
  int8_t axes[5] = {};
  double at = -1e9;
};
std::unordered_map<u32, Target> g_targets;
// first time a record with a shared id pointed at a far-off entity (snapshot_ingest)
std::unordered_map<u32, double> g_far_since;
std::mutex g_kill_mu;
std::vector<u32> g_pending_kills;
std::vector<rt::game::PartBreakJob> g_pending_parts;
std::vector<u32> g_pending_enemy_purges;
struct EntInputRef {
  u32 unit = 0;   // AI unit object (unit+8 == entity, unit+24 == state) when known
  u32 state = 0;  // InputState*
};
std::mutex g_ent_input_mu;
std::unordered_map<u32, EntInputRef> g_ent_input;   // entity -> {unit, InputState*}
std::unordered_set<u32> g_ent_is_ac;                // verified AC/NEXT actors (from hook_ac_turn_input)
std::unordered_map<u32, SyncedInput> g_synced_in;   // Join: entity -> latest Host InputState

u32 validate_input_ref(u32 entity, const EntInputRef& ref) {
  if (ref.state < kEntAddrFloor || !rt::vm::committed(ref.state, 52)) return 0;
  if (ref.unit) {
    if (ref.unit < kEntAddrFloor || !rt::vm::committed(ref.unit + 28, 4)) return 0;
    if (r32(ref.unit + 8) != entity || r32(ref.unit + 24) != ref.state) return 0;
  }
  return ref.state;
}

void prune_dead_entity_input(u32 entity) {
  std::lock_guard lk(g_ent_input_mu);
  g_ent_input.erase(entity);
  g_ent_is_ac.erase(entity);
  g_synced_in.erase(entity);
}
uint64_t g_kills_queued_total = 0;
std::mutex g_dead_mu;
std::unordered_map<u32, u32> g_host_dead;  // address -> entity id that died there
uint64_t g_host_dead_logs = 0;

constexpr u32 kAxisOffs[5] = {24u, 28u, 32u, 36u, 48u};

bool read_input_state(u32 state, uint32_t btn[4], int8_t axes[5]) {
  if (state < 0x10000000u || !rt::vm::committed(state, 52)) return false;
  for (int i = 0; i < 4; ++i) btn[i] = r32(state + 4u * u32(i));
  for (int i = 0; i < 5; ++i) {
    float v = float(ppu::rf32(state + kAxisOffs[i]));
    if (!std::isfinite(v)) v = 0.0f;
    if (v > 1.0f) v = 1.0f;
    if (v < -1.0f) v = -1.0f;
    axes[i] = int8_t(std::lround(v * 127.0f));
  }
  return true;
}

void write_input_state(u32 state, const uint32_t btn[4], const int8_t axes[5]) {
  if (state < 0x10000000u || !rt::vm::committed(state, 52)) return;
  for (int i = 0; i < 4; ++i) ppu::w32(state + 4u * u32(i), btn[i]);
  for (int i = 0; i < 5; ++i) ppu::wf32(state + kAxisOffs[i], float(axes[i]) / 127.0f);
}

bool read_enemy_ac_state(u32 entity, float* out_pitch, float* out_pa, uint8_t* out_active, uint8_t* out_purged) {
  if (entity < 0x10000000u || !rt::vm::committed(entity + 716, 4)) return false;
  const u32 ac = r32(entity + 708);
  if (ac < 0x10000000u || !rt::vm::committed(ac + 244, 4)) return false;
  float pitch = NAN;
  const u32 look = r32(ac + 240);
  if (look >= 0x10000000u && rt::vm::committed(look + 52, 4)) {
    const float p = float(ppu::rf32(look + 48));
    if (std::isfinite(p) && std::fabs(p) <= 1.6f) pitch = p;
  }
  float pa = -1.0f;
  const u32 pa_obj = r32(entity + 712);
  if (pa_obj >= 0x10000000u && rt::vm::committed(pa_obj + 824, 4)) {
    const float cur = float(ppu::rf32(pa_obj + 724));
    const float base = float(ppu::rf32(pa_obj + 820));
    if (std::isfinite(cur) && std::isfinite(base) && base > 1.0f) pa = cur;
  }
  uint8_t active = 0xff, purged = 0;
  const u32 wm = r32(ac + 204);
  if (wm >= 0x10000000u && rt::vm::committed(wm + 1096, 4)) {
    const s32 r_cnt = s32(r32(wm + 428 + 48)), r_act = s32(r32(wm + 428));
    const s32 l_cnt = s32(r32(wm + 480 + 48)), l_act = s32(r32(wm + 480));
    const uint8_t rn = (r_cnt > 0 && r_act >= 0 && r_act < 4) ? uint8_t(r_act) : 0x0fu;
    const uint8_t ln = (l_cnt > 0 && l_act >= 0 && l_act < 4) ? uint8_t(l_act) : 0x0fu;
    active = uint8_t(rn | (ln << 4));
    for (int i = 0; i < 6; ++i) {
      const u32 h = r32(wm + 1072 + 4u * u32(i));
      if (h >= 0x10000000u && rt::vm::committed(h + 12, 4) && r32(h + 8) != 0) purged |= uint8_t(1u << i);
    }
  }
  *out_pitch = pitch;
  *out_pa = pa;
  *out_active = active;
  *out_purged = purged;
  return true;
}

void apply_enemy_ac_state(u32 entity, Target& t) {
  if (entity < 0x10000000u || !rt::vm::committed(entity + 716, 4)) return;
  const u32 ac = r32(entity + 708);
  if (ac < 0x10000000u || !rt::vm::committed(ac + 244, 4)) return;
  if (std::isfinite(t.pitch) && std::fabs(t.pitch) <= 1.6f) {
    const u32 look = r32(ac + 240);
    if (look >= 0x10000000u && rt::vm::committed(look + 52, 4)) ppu::wf32(look + 48, t.pitch);
  }
  if (std::isfinite(t.pa) && t.pa >= 0.0f) {
    const u32 pa_obj = r32(entity + 712);
    if (pa_obj >= 0x10000000u && rt::vm::committed(pa_obj + 824, 4)) {
      const float base = float(ppu::rf32(pa_obj + 820));
      const float mult = float(ppu::rf32(pa_obj + 776));
      const float maxv = (std::isfinite(mult) && mult > 0.01f && mult <= 10.0f) ? (base * mult) : base;
      if (std::isfinite(maxv) && maxv > 1.0f) ppu::wf32(pa_obj + 724, t.pa > maxv ? maxv : t.pa);
    }
  }
  const u32 wm = r32(ac + 204);
  if (wm < 0x10000000u || !rt::vm::committed(wm + 1096, 4)) return;
  const u32 banks[2] = {wm + 428u, wm + 480u};
  for (int b = 0; b < 2; ++b) {
    const uint8_t want = uint8_t((t.wpn_active >> (b * 4)) & 0x0fu);
    const s32 cnt = s32(r32(banks[b] + 48));
    const s32 cur = s32(r32(banks[b]));
    const s32 tgt = s32(r32(banks[b] + 4));
    if (want < 4 && s32(want) < cnt && cur != s32(want) && tgt != s32(want)) {
      ppu::w32(banks[b] + 4, u32(want));
    }
  }
  if (t.wpn_purged) {
    for (int i = 0; i < 6; ++i) {
      if (!(t.wpn_purged & (1u << i)) || (t.queued_purges & (1u << i))) continue;
      const u32 holder = r32(wm + 1072 + 4u * u32(i));
      if (holder < 0x10000000u || !rt::vm::committed(holder + 12, 4) || r32(holder + 8) != 0) continue;
      u32 slot_addr = 0;
      for (int b = 0; b < 2 && !slot_addr; ++b) {
        const s32 cnt = s32(r32(banks[b] + 48));
        for (s32 k = 0; k < cnt && k < 2; ++k) {
          const u32 sp = banks[b] + 8u + 20u * u32(k);
          if (r32(sp + 12) == holder) { slot_addr = sp; break; }
        }
      }
      if (slot_addr) {
        t.queued_purges |= uint8_t(1u << i);
        std::lock_guard lk(g_kill_mu);
        g_pending_enemy_purges.push_back(slot_addr);
      }
    }
  }
}

// Reads entity+672+12 sub-part durability vector (f_00b76ecc: begin at +0x2b0, end at +0x2b4,
// 8 bytes per part: { float cur_hp, float max_hp }). Encodes 2 bits per part (up to 16 parts):
//   0 = >50% HP, 1 = <=50% HP, 2 = <=30% HP, 3 = broken (<=0 HP).
uint32_t read_part_state(u32 addr) {
  if (!rt::vm::committed(addr + 0x2b8, 4)) return 0;
  const u32 beg = r32(addr + 0x2b0);
  const u32 end = r32(addr + 0x2b4);
  if (beg < 0x10000000u || end <= beg || ((end - beg) & 7u) != 0) return 0;
  const u32 cnt = (end - beg) >> 3;
  if (cnt == 0 || cnt > 16 || !rt::vm::committed(beg, end - beg)) return 0;
  uint32_t state = 0;
  for (u32 p = 0; p < cnt; ++p) {
    const float cur = float(ppu::rf32(beg + p * 8u));
    const float maxv = float(ppu::rf32(beg + p * 8u + 4u));
    if (!std::isfinite(maxv) || maxv <= 0.0f || !std::isfinite(cur)) continue;
    uint32_t code = 0;
    if (cur <= 0.0f)
      code = 3u;
    else if (cur <= maxv * 0.30f)
      code = 2u;
    else if (cur <= maxv * 0.50f)
      code = 1u;
    state |= (code << (p * 2u));
  }
  return state;
}

struct SentState {
  float pos[3] = {};
  float rot[9] = {};
  float hp = -1.0f;
  uint32_t part_state = 0;
  uint8_t ext_flags = 0;
  uint8_t wpn_active = 0xff;
  uint8_t wpn_purged = 0;
  uint32_t in_btn[4] = {};
  float pitch = 0.0f;
  float pa = -1.0f;
  uint8_t dead_sends = 0;
  double last_t = -1e9;
};
std::unordered_map<u32, SentState> g_sent;

// Join: enemies the host last reported alive, address -> entity id (coop_entity_alive_on_host).
std::mutex g_alive_mu;
std::unordered_map<u32, u32> g_host_alive;

void note_host_alive(u32 addr, u32 id, bool alive) {
  std::lock_guard lk(g_alive_mu);
  if (alive)
    g_host_alive[addr] = id;
  else
    g_host_alive.erase(addr);
}

void drain_pending_live() {
  std::vector<u32> fresh;
  {
    std::lock_guard lk(g_live_mu);
    if (g_pending_live.empty()) return;
    fresh.swap(g_pending_live);
  }
  bool added = false;
  for (u32 a : fresh) {
    if (a < kEntAddrFloor || !rt::vm::committed(a + kEntHpMax + 4, 4) || r32(a) != kActorVt) continue;
    auto it = std::lower_bound(g_ent_addr.begin(), g_ent_addr.end(), a);
    if (it != g_ent_addr.end() && *it == a) continue;
    g_ent_addr.insert(it, a);
    if (g_pool_lo == 0 || a < g_pool_lo) g_pool_lo = a;
    if (a + kEntHpMax + 4 > g_pool_hi) g_pool_hi = a + kEntHpMax + 4;
    added = true;
  }
  if (!added) return;
  g_nonplayer_addr.clear();
  g_id_unique.clear();
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  for (u32 a : g_ent_addr) {
    if (!rt::vm::committed(a + kEntHpMax + 4, 4) || r32(a) != kActorVt) continue;
    const u32 eid = r32(a + kEntId);
    if (a != b1 && a != b2 && eid != 1000u && eid != 1001u) {
      g_nonplayer_addr.push_back(a);
      if (eid != 0) {
        auto [it, ins] = g_id_unique.emplace(eid, a);
        if (!ins) it->second = 0;
      }
    }
  }
  g_ent_lowest = g_ent_addr.empty() ? 0 : g_ent_addr.front();
}

void snapshot_publish() {
  if (!rt::game::coopnet::role_host() || g_ent_addr.empty()) return;
  const double now = rt::log_time();
  if (now - g_last_pub < 0.1) return;  // ~10 Hz
  g_last_pub = now;
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  {
    // An address that holds no actor any more says nothing about the next one placed there.
    std::lock_guard lk(g_dead_mu);
    std::erase_if(g_host_dead, [](const auto& kv) {
      return !rt::vm::committed(kv.first + kEntId, 4) || r32(kv.first) != kActorVt || r32(kv.first + kEntId) != kv.second;
    });
  }
  std::vector<rt::game::coopnet::SnapshotRecord> recs;
  recs.reserve(g_ent_addr.size());
  u16 ord = 0;
  for (u32 a : g_ent_addr) {
    if (!rt::vm::committed(a + kEntHpMax + 4, 4) || r32(a) != kActorVt) continue;
    const u32 eid = r32(a + kEntId);
    if (a == b1 || a == b2 || eid == 1000u || eid == 1001u) continue;  // players belong to type-2 path
    const u16 this_ord = ord++;
    rt::game::coopnet::SnapshotRecord r{};
    r.addr = a;
    r.entity_id = eid;
    r.ord = this_ord;
    for (int i = 0; i < 3; ++i) r.position[i] = float(ppu::rf32(a + kEntPos + 4 * i));
    for (int row = 0; row < 3; ++row)
      for (int c = 0; c < 3; ++c) r.rotation[row * 3 + c] = float(ppu::rf32(a + kEntRot + 16 * row + 4 * c));
    r.hp = float(ppu::rf32(a + kEntHp));
    {
      std::lock_guard lk(g_dead_mu);
      if (auto d = g_host_dead.find(a); d != g_host_dead.end()) {
        if (d->second == eid)
          r.hp = 0.0f;
        else
          g_host_dead.erase(d);  // the address now holds another entity
      }
    }
    r.part_state = read_part_state(a);
    r.wpn_active = 0xff;
    r.pitch = NAN;
    r.pa = -1.0f;
    const bool dead = std::isfinite(r.hp) && r.hp <= 0.0f;
    if (dead) {
      prune_dead_entity_input(a);
    } else {
      EntInputRef ref{};
      bool is_ac = false;
      {
        std::lock_guard lk(g_ent_input_mu);
        auto it_in = g_ent_input.find(a);
        if (it_in != g_ent_input.end()) ref = it_in->second;
        is_ac = (g_ent_is_ac.count(a) != 0);
      }
      const u32 in_state = validate_input_ref(a, ref);
      if (ref.state && !in_state) {
        std::lock_guard lk(g_ent_input_mu);
        g_ent_input.erase(a);
      }
      if (in_state && read_input_state(in_state, r.in_btn, r.in_axes)) r.ext_flags |= 1u;
      if (is_ac && read_enemy_ac_state(a, &r.pitch, &r.pa, &r.wpn_active, &r.wpn_purged)) r.ext_flags |= 2u;
    }

    // Bandwidth culling: send immediately when moving, rotating, damaged, sub-part state changed,
    // firing/boosting/weapon-switching/PA-changing, or newly dead (5x); stationary refresh at ~1 Hz.
    auto it = g_sent.find(a);
    bool send_now = (it == g_sent.end());
    if (!send_now) {
      const SentState& s = it->second;
      if (dead) {
        send_now = (s.dead_sends < 5) || (r.part_state != s.part_state) || (now - s.last_t >= 1.0);
      } else {
        const float dx = r.position[0] - s.pos[0], dy = r.position[1] - s.pos[1], dz = r.position[2] - s.pos[2];
        float dr = 0.0f;
        for (int k = 0; k < 9; ++k) dr = std::max(dr, std::fabs(r.rotation[k] - s.rot[k]));
        const bool moved = (dx * dx + dy * dy + dz * dz) > (0.05f * 0.05f);
        const bool turned = dr > 0.005f;
        const bool hp_chg = std::fabs(r.hp - s.hp) > 0.01f;
        const bool part_chg = (r.part_state != s.part_state);
        const bool btn_chg = ((r.ext_flags & 1u) != 0) &&
                             (r.in_btn[0] != s.in_btn[0] || r.in_btn[1] != s.in_btn[1] ||
                              r.in_btn[2] != s.in_btn[2] || r.in_btn[3] != s.in_btn[3]);
        const bool ac_chg = ((r.ext_flags & 2u) != 0) &&
                            (r.wpn_active != s.wpn_active || r.wpn_purged != s.wpn_purged ||
                             (std::isfinite(r.pitch) && std::fabs(r.pitch - s.pitch) > 0.05f) ||
                             (r.pa >= 0.0f && std::fabs(r.pa - s.pa) > 50.0f));
        send_now = moved || turned || hp_chg || part_chg || btn_chg || ac_chg || (now - s.last_t >= 1.0);
      }
    }
    if (!send_now) continue;
    SentState& s = g_sent[a];
    std::memcpy(s.pos, r.position, sizeof s.pos);
    std::memcpy(s.rot, r.rotation, sizeof s.rot);
    s.hp = r.hp;
    s.part_state = r.part_state;
    s.ext_flags = r.ext_flags;
    s.wpn_active = r.wpn_active;
    s.wpn_purged = r.wpn_purged;
    std::memcpy(s.in_btn, r.in_btn, sizeof s.in_btn);
    if (std::isfinite(r.pitch)) s.pitch = r.pitch;
    s.pa = r.pa;
    s.dead_sends = dead ? (s.dead_sends < 250 ? uint8_t(s.dead_sends + 1) : 250) : 0;
    s.last_t = now;
    recs.push_back(r);
  }
  const size_t pk = recs.empty() ? 0 : rt::game::coopnet::send_snapshot(recs.data(), recs.size(), g_ent_lowest);
  g_sent_sec += recs.size();
  g_pkts_sec += pk;
  if (now - g_last_snap_log < 1.0) return;
  g_last_snap_log = now;
  LOG_I("coop", "COOP SNAP host t=%.1f sent %llu records in %llu datagrams (%zu/%u active entity(s), lowest 0x%08x)",
        now, (unsigned long long)g_sent_sec, (unsigned long long)g_pkts_sec, recs.size(), unsigned(ord), g_ent_lowest);
  g_sent_sec = g_pkts_sec = 0;
}

constexpr float kMatchRadius = 200.0f;

// Records received this frame go into the interpolation table; nothing is written here.
void snapshot_ingest() {
  if (!rt::game::coopnet::role_join()) return;
  rt::game::coopnet::SnapshotRecord recs[512];
  uint32_t ctr = 0;
  const size_t n = rt::game::coopnet::take_snapshot(recs, 512, &ctr);
  if (n) g_seen_counter = ctr;
  if (!n) return;
  if (g_nosnap.load()) return;
  const double now = rt::log_time();
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  for (size_t i = 0; i < n; ++i) {
    // A transform that is not a number (an entity caught while the host was building it) must not reach
    // this game's physics; the next snapshot has it right.
    bool sane = true;
    for (float v : recs[i].position) sane = sane && std::isfinite(v);
    for (float v : recs[i].rotation) sane = sane && std::isfinite(v);
    if (!sane || !std::isfinite(recs[i].hp)) {
      ++g_skip_sec;
      ++g_skip_total;
      continue;
    }
    // Heap-shift-safe resolution (when host & join equip different AC parts, pool addresses can shift):
    //   1) Fast path: exact guest address AND matching entity_id (not a player body).
    //   2) Unique entity_id match in join's non-player pool.
    //   3) Non-player ordinal fallback (excludes player bodies so player allocation order never shifts it).
    u32 addr = 0;
    const u32 cand = recs[i].addr;
    if (cand && cand != b1 && cand != b2 && rt::vm::committed(cand + kEntHpMax + 4, 4) &&
        r32(cand) == kActorVt && r32(cand + kEntId) == recs[i].entity_id) {
      addr = cand;
    }
    if (!addr && recs[i].entity_id != 0) {
      auto it = g_id_unique.find(recs[i].entity_id);
      if (it != g_id_unique.end() && it->second != 0) addr = it->second;
    }
    if (!addr && recs[i].ord < g_nonplayer_addr.size()) {
      const u32 by_ord = g_nonplayer_addr[recs[i].ord];
      if (rt::vm::committed(by_ord + kEntHpMax + 4, 4) && r32(by_ord + kEntId) == recs[i].entity_id) addr = by_ord;
    }
    if (!addr || addr == b1 || addr == b2 || !rt::vm::committed(addr + kEntHpMax + 4, 4) || r32(addr) != kActorVt) {
      ++g_skip_sec;
      ++g_skip_total;
      continue;
    }
    const u32 local_id = r32(addr + kEntId);
    // Enemies with a shared id are matched by address or list position, which is wrong while one
    // game has not spawned them all yet (m040: a fortress was moved onto its neighbour, 350 units
    // off, and its sub-script got the neighbour's name). A new match must be close; one that stays
    // far for 3 s is taken anyway, so a host-side warp cannot leave an enemy unmatched.
    auto known = g_targets.find(addr);
    const bool matched = known != g_targets.end() && known->second.have && known->second.rec_id == recs[i].entity_id &&
                         known->second.local_id == local_id;
    const auto uq = g_id_unique.find(recs[i].entity_id);
    if (!matched && (uq == g_id_unique.end() || uq->second != addr)) {
      float d2 = 0.0f;
      for (int k = 0; k < 3; ++k) {
        const float d = float(ppu::rf32(addr + kEntPos + 4 * k)) - recs[i].position[k];
        d2 += d * d;
      }
      if (d2 > kMatchRadius * kMatchRadius && now - g_far_since.emplace(addr, now).first->second < 3.0) {
        ++g_skip_sec;
        ++g_skip_total;
        continue;
      }
    }
    g_far_since.erase(addr);
    Target& t = g_targets[addr];
    if (t.have && (t.rec_id != recs[i].entity_id || t.local_id != local_id)) t = Target{};
    // UDP can deliver an older snapshot after a newer one (a long gap accepts any: the host restarted
    // its count). An equal number is a repeat, or a second record mapped onto this entity.
    if (t.have && now - t.t_cur < 2.0 && int32_t(recs[i].counter - t.counter) <= 0) continue;
    t.counter = recs[i].counter;
    t.rec_id = recs[i].entity_id;
    t.local_id = local_id;
    if (t.have) {
      std::memcpy(t.prev_pos, t.cur_pos, sizeof t.prev_pos);
      t.t_prev = t.t_cur;
      t.have_prev = true;
    }
    std::memcpy(t.cur_pos, recs[i].position, sizeof t.cur_pos);
    std::memcpy(t.cur_rot, recs[i].rotation, sizeof t.cur_rot);
    t.hp = recs[i].hp;
    t.part_state = recs[i].part_state;
    t.ext_flags = recs[i].ext_flags;
    t.wpn_active = recs[i].wpn_active;
    t.wpn_purged = recs[i].wpn_purged;
    std::memcpy(t.in_axes, recs[i].in_axes, sizeof t.in_axes);
    std::memcpy(t.in_btn, recs[i].in_btn, sizeof t.in_btn);
    t.pitch = recs[i].pitch;
    t.pa = recs[i].pa;
    if (recs[i].ext_flags & 1u) {
      std::lock_guard lk(g_ent_input_mu);
      SyncedInput& si = g_synced_in[addr];
      std::memcpy(si.btn, recs[i].in_btn, sizeof si.btn);
      std::memcpy(si.axes, recs[i].in_axes, sizeof si.axes);
      si.at = now;
    }
    t.t_cur = now;
    t.have = true;
    note_host_alive(addr, local_id, t.hp > 0.0f);
    ++g_apply_sec;
    ++g_apply_total;
  }
}

// Every frame, after the join's own simulation and before the frame is presented: hold each entity
// at the host's interpolated transform. This is the fix for "the write snaps back".
void snapshot_apply() {
  if (!rt::game::coopnet::role_join() || g_targets.empty() || g_nosnap.load()) return;
  if (!rt::game::coopsession::linked_in_mission()) return;
  const double now = rt::log_time();
  std::erase_if(g_targets, [now](const auto& kv) {
    const u32 a = kv.first;
    // The host repeats every entity at least once a second. One it has not named for this long is gone
    // over there without its death having been seen; it is left to this game (and can be shot down).
    const bool forgotten = kv.second.have && now - kv.second.t_cur > 6.0;
    const bool gone = forgotten || !rt::vm::committed(a + kEntHpMax + 4, 4) || r32(a) != kActorVt ||
                      (kv.second.have && r32(a + kEntId) != kv.second.local_id);
    if (gone) note_host_alive(a, 0, false);
    return gone;
  });
  for (auto& kv : g_targets) {
    const u32 addr = kv.first;
    Target& t = kv.second;
    if (!t.have) continue;
    double alpha = 1.0;
    if (t.have_prev) {
      const double dt = t.t_cur - t.t_prev;
      if (dt > 1e-4) alpha = (now - t.t_cur) / dt;
      if (alpha < 0.0) alpha = 0.0;
      if (alpha > 1.25) alpha = 1.25;  // one host snapshot of extrapolation at most
    }
    float pos[3];
    for (int k = 0; k < 3; ++k)
      pos[k] = t.have_prev ? float(t.prev_pos[k] + alpha * (t.cur_pos[k] - t.prev_pos[k])) : t.cur_pos[k];

    const double dx = double(pos[0]) - ppu::rf32(addr + kEntPos);
    const double dy = double(pos[1]) - ppu::rf32(addr + kEntPos + 4);
    const double dz = double(pos[2]) - ppu::rf32(addr + kEntPos + 8);
    const double err = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (std::isfinite(err)) {
      g_err_sum_sec += err;
      ++g_err_n_sec;
      if (err > g_maxerr_sec) {
        g_maxerr_sec = err;
        g_worst_addr_sec = addr;
      }
    }

    // Write both live (+0x10/+0x40) and controller-source (+0x190/+0x1c0) transforms so active AI
    // on the join aims/fires from the host's exact position. When host reports hp <= 0, queue a
    // native kill (f_00a50cb8 on the PPU thread) instead of silently zeroing HP & collapsing the
    // rotation matrix on frame 0 — that triggers AC4's full explosion VFX, debris, and SFX.
    const bool dead = std::isfinite(t.hp) && t.hp <= 0.0f;
    const bool have_copy4 = rt::vm::committed(addr + 0x190, 0x40);
    if (dead) {
      prune_dead_entity_input(addr);
      const float local_hp = float(ppu::rf32(addr + kEntHp));
      if (!t.death_queued) {
        t.death_queued = true;
        t.death_t = now;
        if (std::isfinite(local_hp) && local_hp > 0.0f) {
          std::lock_guard lk(g_kill_mu);
          g_pending_kills.push_back(addr);
          ++g_kills_queued_total;
          continue;  // leave live transform intact 1 frame so explosion spawns at exact world position
        }
      }
      if (!std::isfinite(local_hp) || local_hp <= 0.0f) {
        continue;  // native death/explosion/wreck animation is running cleanly; don't stomp it
      }
      if (now - t.death_t < 8.0) continue;  // waiting for PPU thread to run f_00a50cb8
      // Safety fallback only if an immortal/un-killable actor still has local_hp > 0 after 8 s:
      for (int row = 0; row < 3; ++row)
        for (int c = 0; c < 3; ++c) {
          ppu::wf32(addr + kEntRot + 16 * row + 4 * c, 0.0f);
          if (have_copy4) ppu::wf32(addr + 0x190 + 16 * row + 4 * c, 0.0f);
        }
      ppu::wf32(addr + kEntHp, 0.0f);
      continue;
    }
    t.death_queued = false;
    for (int row = 0; row < 3; ++row)
      for (int c = 0; c < 3; ++c) {
        const float v = t.cur_rot[row * 3 + c];
        ppu::wf32(addr + kEntRot + 16 * row + 4 * c, v);
        if (have_copy4) ppu::wf32(addr + 0x190 + 16 * row + 4 * c, v);
      }
    for (int k = 0; k < 3; ++k) {
      ppu::wf32(addr + kEntPos + 4 * k, pos[k]);
      if (have_copy4) ppu::wf32(addr + 0x1c0 + 4 * k, pos[k]);
      // On large teleports/spawns (>25 u), sync previous position (+0xf0) too so f_004b9eb8
      // (actor_update) does not compute a bogus single-frame velocity spike and play fall anims.
      if (std::isfinite(err) && err > 25.0 && rt::vm::committed(addr + 0xf0, 12)) {
        ppu::wf32(addr + 0xf0 + 4 * k, pos[k]);
      }
    }
    // HP is written directly. The game's HP setter (f_00a53900) must not be called here: nothing in
    // the game calls it, and calling it from the join moved both mechs ~70 km underground (m200).
    ppu::wf32(addr + kEntHp, t.hp);
    // Tier 1 & Tier 2: re-assert Host enemy InputState and enemy NEXT pitch/PA/weapons every frame.
    if (t.ext_flags & 3u) {
      EntInputRef ref{};
      bool is_ac = false;
      {
        std::lock_guard lk(g_ent_input_mu);
        auto it_in = g_ent_input.find(addr);
        if (it_in != g_ent_input.end()) ref = it_in->second;
        is_ac = (g_ent_is_ac.count(addr) != 0);
      }
      const u32 in_state = validate_input_ref(addr, ref);
      if (ref.state && !in_state) {
        std::lock_guard lk(g_ent_input_mu);
        g_ent_input.erase(addr);
      }
      if ((t.ext_flags & 1u) && in_state) write_input_state(in_state, t.in_btn, t.in_axes);
      if ((t.ext_flags & 2u) && is_ac) apply_enemy_ac_state(addr, t);
    }
    // Multi-part boss/ship sub-part durability & destruction sync (entity+0x2b0 durability array):
    // 2 bits per part: 1=<=50%, 2=<=30%, 3=broken (queues native f_00a5091c break VFX & disable).
    if (t.part_state) {
      const uint32_t local_state = read_part_state(addr);
      if (local_state != t.part_state && rt::vm::committed(addr + 0x2b8, 4)) {
        const u32 beg = r32(addr + 0x2b0), end = r32(addr + 0x2b4);
        const u32 cnt = (beg >= 0x10000000u && end > beg && ((end - beg) & 7u) == 0) ? ((end - beg) >> 3) : 0;
        const bool have_arr = cnt > 0 && cnt <= 16 && rt::vm::committed(beg, end - beg);
        for (u32 p = 0; p < cnt && p < 16; ++p) {
          const uint32_t hc = (t.part_state >> (p * 2u)) & 3u;
          const uint32_t lc = (local_state >> (p * 2u)) & 3u;
          if (hc == 3u && lc != 3u && !(t.queued_parts & (1u << p))) {
            std::lock_guard lk(g_kill_mu);
            t.queued_parts |= uint16_t(1u << p);
            g_pending_parts.push_back({addr, s32(p), t.hp});
          } else if (have_arr && (hc == 1u || hc == 2u) && lc < hc) {
            const float maxv = float(ppu::rf32(beg + p * 8u + 4u));
            if (std::isfinite(maxv) && maxv > 0.0f) {
              ppu::wf32(beg + p * 8u, maxv * (hc == 2u ? 0.29f : 0.49f));
            }
          }
        }
      }
    }
  }
  if (now - g_last_snap_log < 1.0) return;
  g_last_snap_log = now;
  const double mean_err = g_err_n_sec ? g_err_sum_sec / double(g_err_n_sec) : 0.0;
  size_t n_in = 0, n_ac = 0;
  {
    std::lock_guard lk(g_ent_input_mu);
    n_in = g_ent_input.size();
    n_ac = g_ent_is_ac.size();
  }
  LOG_I("coop", "COOP SNAP join t=%.1f applied %llu rec (total %llu), skipped %llu, counter %u, host lowest 0x%08x vs local 0x%08x, pre-apply error mean %.2f max %.2f at 0x%08x, %zu live target(s), kills_q=%llu, in=%zu ac=%zu%s",
        now, (unsigned long long)g_apply_sec, (unsigned long long)g_apply_total, (unsigned long long)g_skip_sec,
        g_seen_counter, rt::game::coopnet::snapshot_tag(), g_ent_lowest, mean_err, g_maxerr_sec, g_worst_addr_sec,
        g_targets.size(), (unsigned long long)g_kills_queued_total, n_in, n_ac,
        g_nosnap.load() ? " [AC4_COOP_NOSNAP=1: received, NOT applied]" : "");
  g_apply_sec = g_skip_sec = 0;
  g_maxerr_sec = 0;
  g_err_sum_sec = 0;
  g_err_n_sec = 0;
  g_worst_addr_sec = 0;
}

}  // namespace

namespace rt::game {

bool coop_entities_on() {
  env_init();
  return g_on.load();
}

size_t coop_entity_addrs(u32* out, size_t max) {
  if (!out || !max) return 0;
  const size_t n = g_ent_addr.size() < max ? g_ent_addr.size() : max;
  for (size_t i = 0; i < n; ++i) out[i] = g_ent_addr[i];
  return n;
}

void coop_entities_reset() { g_reset_req = true; }  // done on the frame thread (coop_entities_frame)

bool coop_entity_alive_on_host(u32 addr) {
  std::lock_guard lk(g_alive_mu);
  const auto it = g_host_alive.find(addr);
  return it != g_host_alive.end() && rt::vm::committed(addr + kEntId, 4) && r32(addr + kEntId) == it->second;
}

void do_reset() {
  g_targets.clear();
  {
    std::lock_guard lk(g_alive_mu);
    g_host_alive.clear();
  }
  g_sweep_blocks.clear();
  g_sweep_at = 0;
  g_sent.clear();
  g_ent_addr.clear();
  g_nonplayer_addr.clear();
  g_id_unique.clear();
  {
    std::lock_guard lk(g_live_mu);
    g_known_set.clear();
    g_pending_live.clear();
  }
  {
    std::lock_guard lk(g_kill_mu);
    g_pending_kills.clear();
    g_pending_parts.clear();
    g_pending_enemy_purges.clear();
  }
  g_far_since.clear();
  {
    std::lock_guard lk(g_ent_input_mu);
    g_ent_input.clear();
    g_ent_is_ac.clear();
    g_synced_in.clear();
  }
  {
    std::lock_guard lk(g_dead_mu);
    g_host_dead.clear();
    g_host_dead_logs = 0;
  }
  g_kills_queued_total = 0;
  g_pool_lo = g_pool_hi = 0;
  g_pool_dumped = false;
  g_scanned_playing = false;
  g_seen_counter = 0;
  LOG_I("coop", "COOP ENT: reset for a new sortie");
}

void coop_entities_note_live(u32 addr) {
  if (addr < kEntAddrFloor || !rt::vm::committed(addr + kEntHpMax + 4, 4)) return;
  if (r32(addr) != kActorVt) return;
  std::lock_guard lk(g_live_mu);
  if (g_known_set.insert(addr).second) g_pending_live.push_back(addr);
}

void coop_entities_note_dead(u32 addr) {
  if (addr < kEntAddrFloor || !rt::vm::committed(addr + kEntHpMax + 4, 4)) return;
  if (r32(addr) != kActorVt) return;
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  const u32 eid = r32(addr + kEntId);
  if (addr == b1 || addr == b2 || eid == 1000u || eid == 1001u) return;
  prune_dead_entity_input(addr);
  std::lock_guard lk(g_dead_mu);
  const bool added = g_host_dead.insert_or_assign(addr, eid).second;
  if (added && g_host_dead_logs < 30) {
    ++g_host_dead_logs;
    LOG_I("coop", "COOP ENT: host death event 0x%08x (id=%u, hp=%.1f)", addr, eid, double(ppu::rf32(addr + kEntHp)));
  }
}

size_t coop_entities_drain_kills(u32* out, size_t max) {
  if (!out || !max) return 0;
  std::lock_guard lk(g_kill_mu);
  // All that is waiting, as in the host's game, where a ship and its turrets die in the same frame. Spread
  // over a second or two (as this once was, against a crash whose cause race_hooks.cpp has since dealt
  // with), turrets were still at work on a ship that was already being taken apart: m120 crashed in it.
  const size_t n = std::min(max, g_pending_kills.size());
  std::copy_n(g_pending_kills.begin(), n, out);
  g_pending_kills.erase(g_pending_kills.begin(), g_pending_kills.begin() + std::ptrdiff_t(n));
  return n;
}

size_t coop_entities_drain_part_breaks(PartBreakJob* out, size_t max) {
  if (!out || !max) return 0;
  std::lock_guard lk(g_kill_mu);
  const size_t n = g_pending_parts.size() < max ? g_pending_parts.size() : max;
  for (size_t i = 0; i < n; ++i) out[i] = g_pending_parts[i];
  g_pending_parts.erase(g_pending_parts.begin(), g_pending_parts.begin() + std::ptrdiff_t(n));
  return n;
}

void coop_entities_note_input_state(u32 entity, u32 state, bool is_ac, u32 unit) {
  if (entity < kEntAddrFloor || state < kEntAddrFloor) return;
  const u32 b1 = rt::game::coop_body(1), b2 = rt::game::coop_body(2);
  if (entity == b1 || entity == b2) return;
  if (!rt::vm::committed(entity, 8) || r32(entity) != kActorVt) return;
  const u32 eid = r32(entity + kEntId);
  if (eid == 1000u || eid == 1001u) return;
  std::lock_guard lk(g_ent_input_mu);
  auto& ref = g_ent_input[entity];
  if (unit) {
    ref.unit = unit;
    ref.state = state;
  } else if (ref.state != state) {
    ref.unit = 0;
    ref.state = state;
  }
  if (is_ac) g_ent_is_ac.insert(entity);
}

bool coop_entities_apply_input_state(u32 entity, u32 state) {
  if (entity < kEntAddrFloor || state < kEntAddrFloor) return false;
  if (!rt::game::coopnet::role_join() || !rt::game::coopsession::linked_in_mission()) return false;
  uint32_t btn[4];
  int8_t axes[5];
  {
    std::lock_guard lk(g_ent_input_mu);
    auto it = g_synced_in.find(entity);
    if (it == g_synced_in.end() || (rt::log_time() - it->second.at) > 1.5) return false;
    std::memcpy(btn, it->second.btn, sizeof btn);
    std::memcpy(axes, it->second.axes, sizeof axes);
  }
  write_input_state(state, btn, axes);
  return true;
}

size_t coop_entities_drain_enemy_purges(u32* out_slots, size_t max) {
  if (!out_slots || !max) return 0;
  std::lock_guard lk(g_kill_mu);
  const size_t n = g_pending_enemy_purges.size() < max ? g_pending_enemy_purges.size() : max;
  for (size_t i = 0; i < n; ++i) out_slots[i] = g_pending_enemy_purges[i];
  g_pending_enemy_purges.erase(g_pending_enemy_purges.begin(), g_pending_enemy_purges.begin() + std::ptrdiff_t(n));
  return n;
}

void coop_entities_frame() {
  if (!coop_entities_on()) return;
  if (g_reset_req.exchange(false)) do_reset();
  // Without a partner in the mission (menus, a mission played alone) nobody asks for the entity list.
  if (!instrument_on() && (rt::game::coopsession::phase() != rt::game::coopsession::kPlaying || rt::game::coopsession::solo())) return;
  sweep_slice();
  drain_pending_live();  // 1-frame discovery for newly spawned reinforcements/bosses
  poll_requests();
  snapshot_ingest();   // join: update the interpolation table from anything that arrived
  snapshot_apply();    // join: re-assert every entity's host transform this frame
  snapshot_publish();  // host: ~10 Hz, delta/idle-culled from the live entity list
  const double now = rt::log_time();
  if (now - g_last_walk < 1.0) return;
  g_last_walk = now;
  do_watch();
  entity_walk();
  watch_frame();
}

}  // namespace rt::game
