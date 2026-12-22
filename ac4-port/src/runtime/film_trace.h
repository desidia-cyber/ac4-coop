// Diagnostics for the system movie player (libsail and the modules it drives), off unless
// AC4_FILM_TRACE=1: a ring of the player threads' system and library calls, written to
// film_trace.txt next to the log when a film stands still. AC4_FILM_FUZZ="<permille> <max us>"
// also makes those threads, and the game's sound threads (a film's clock is its own sound), sleep at
// random around their calls: scheduling races that take hours to meet on an idle machine show up
// within minutes. "2 20000" is about what a busy PC does; much more slows the films to a crawl.
#pragma once
#include <atomic>
#include <string>

#include "runtime/ppu_runtime.h"

namespace rt::filmtrace {
extern std::atomic<bool> g_on;
void init();
void call_slow(const char* name, const ppu::Context& ctx, bool done);
void note_slow(const char* what, u64 a, u64 b, u64 c, u64 d);
inline void call(const char* name, const ppu::Context& ctx, bool done) {
  if (g_on.load(std::memory_order_relaxed)) call_slow(name, ctx, done);
}
inline void note(const char* what, u64 a, u64 b = 0, u64 c = 0, u64 d = 0) {
  if (g_on.load(std::memory_order_relaxed)) note_slow(what, a, b, c, d);
}
void dump(const std::string& path);
}  // namespace rt::filmtrace
