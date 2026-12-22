#include "runtime/film_trace.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "runtime/ppu_thread.h"

namespace rt::filmtrace {
std::atomic<bool> g_on{false};
namespace {
struct Entry {
  double t = 0;
  u32 thread = 0;
  char mark = 0;  // '>' call, '<' return, '*' note
  const char* what = nullptr;
  u32 cia = 0, lr = 0;
  u64 a[4] = {};
  u32 r[9] = {};  // r7 r17 r18 r21 r27..r31: libsail's message fields live in these
};
constexpr size_t kRing = 1 << 17;
std::mutex g_mu;
std::vector<Entry> g_ring;
u64 g_pos = 0;
int g_permille = 0, g_max_us = 0;
const auto g_t0 = std::chrono::steady_clock::now();

bool film_thread(const PpuThread* t) {
  const std::string& n = t->name;
  return n.rfind("_libsail", 0) == 0 || n.rfind("_dmux", 0) == 0 || n.rfind("_cellVdec", 0) == 0 || n.rfind("_Lpcm", 0) == 0;
}
void add(Entry e) {
  e.t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
  std::lock_guard lk(g_mu);
  g_ring[g_pos++ % kRing] = e;
}
void maybe_sleep() {
  if (!g_permille) return;
  thread_local std::minstd_rand rng{std::random_device{}()};
  if (int(rng() % 1000) >= g_permille) return;
  std::this_thread::sleep_for(std::chrono::microseconds(rng() % u32(g_max_us + 1)));
}
}  // namespace

void init() {
  const char* on = std::getenv("AC4_FILM_TRACE");
  const char* fuzz = std::getenv("AC4_FILM_FUZZ");
  if (fuzz && std::sscanf(fuzz, "%d %d", &g_permille, &g_max_us) != 2) g_permille = 0;
  if (!(on && on[0] == '1') && !g_permille) return;
  g_ring.resize(kRing);
  g_on = true;
}

void call_slow(const char* name, const ppu::Context& ctx, bool done) {
  PpuThread* t = cur_thread();
  if (!t) return;
  // The player's own threads, and the game's calls into the player's modules.
  const auto module = [](u32 a) { return (a >= 0x0a400000 && a < 0x0a430000) || (a >= 0x0b000000 && a < 0x0c000000) ||
                                            (a >= 0x00d29000 && a < 0x00d31000); };  // ... and its movie class
  if (!film_thread(t) && !module(ctx.cia) && !module(u32(ctx.lr))) {
    const std::string& n = t->name;  // the game's sound threads: a film's clock is its own sound
    if (n.rfind("MagicOrchestra", 0) == 0 || n.rfind("_cellsur", 0) == 0 || n.rfind("_sys_", 0) == 0) maybe_sleep();
    return;
  }
  if (done) maybe_sleep();
  // Not worth their room in the ring: locks, copies, and the game's waits for the screen.
  for (const char* n : {"sys_mutex_", "sys_lwmutex_", "_sys_mem", "cellGcm", "sys_timer_"})
    if (!std::strncmp(name, n, std::strlen(n))) {
      if (!done) maybe_sleep();
      return;
    }
  Entry e;
  e.thread = t->id;
  e.mark = done ? '<' : '>';
  e.what = name;
  e.cia = ctx.cia;
  e.lr = u32(ctx.lr);
  for (int i = 0; i < 4; ++i) e.a[i] = ctx.r[3 + i];
  static const int regs[9] = {7, 17, 18, 21, 27, 28, 29, 30, 31};
  for (int i = 0; i < 9; ++i) e.r[i] = u32(ctx.r[regs[i]]);
  add(e);
  if (!done) maybe_sleep();
}

void note_slow(const char* what, u64 a, u64 b, u64 c, u64 d) {
  Entry e;
  PpuThread* t = cur_thread();
  e.thread = t ? t->id : 0;
  e.mark = '*';
  e.what = what;
  e.a[0] = a, e.a[1] = b, e.a[2] = c, e.a[3] = d;
  add(e);
}

void dump(const std::string& path) {
  if (!g_on.load()) return;
  std::lock_guard lk(g_mu);
  std::FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  for (u64 i = g_pos > kRing ? g_pos - kRing : 0; i < g_pos; ++i) {
    const Entry& e = g_ring[i % kRing];
    PpuThread* t = e.thread ? thread_get(e.thread) : nullptr;
    std::fprintf(f, "%.6f %-20s %c %s cia %08x lr %08x (%llx %llx %llx %llx) r7 %x r17 %x r18 %x r21 %x r27 %x r28 %x r29 %x r30 %x r31 %x\n",
                 e.t, t ? t->name.c_str() : "host", e.mark, e.what, e.cia, e.lr, (unsigned long long)e.a[0], (unsigned long long)e.a[1],
                 (unsigned long long)e.a[2], (unsigned long long)e.a[3], e.r[0], e.r[1], e.r[2], e.r[3], e.r[4], e.r[5], e.r[6], e.r[7], e.r[8]);
  }
  std::fclose(f);
}
}  // namespace rt::filmtrace
