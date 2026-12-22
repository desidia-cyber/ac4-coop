// Places where the game takes the console's thread timing for granted. There a thread that outranks
// another, or one that has a hardware thread to itself, is not held up in the middle of a few
// instructions; a PC with more to do than processors holds up any thread, anywhere, for milliseconds.
// Each hook here closes a gap that is a few instructions wide and was hit on the rig.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "runtime/log.h"
#include "runtime/lv2/sync.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ppu_thread.h"

namespace {
std::mutex g_mu;
std::condition_variable g_left;
struct Inside {
  u32 stream, thread;
};
std::vector<Inside> g_inside;  // stream callbacks that are running
std::vector<u32> g_gone;       // streams being destroyed or destroyed (until their memory holds a new one)

u32 this_thread() {
  const rt::PpuThread* t = rt::cur_thread();
  return t ? t->id : 0;
}

// A sound stream is closed and deleted by one of the game's sound threads, while others call it back:
// Sony's MultiStream when it wants more data (the mixer thread first notes which streams do and calls
// them afterwards) and the file reader when a part of the file is there. A callback that was on its way
// when the stream was deleted took the lock of a destroyed object: "pure virtual function called", and
// the game ended (abort(); when the music changes, as at the start and at the end of a mission).
void stream_callback(ppu::Ctx& ctx, void (*orig)(ppu::Ctx&), u32 stream) {
  const Inside me{stream, this_thread()};
  {
    std::lock_guard lk(g_mu);
    if (std::find(g_gone.begin(), g_gone.end(), stream) != g_gone.end()) {
      static std::atomic<int> n{0};
      if (n.fetch_add(1) < 10) LOG_I("sound", "a callback came too late for the stream 0x%08x; left out", stream);
      return;  // what the game's own callback does once the sound is being shut down
    }
    g_inside.push_back(me);
  }
  orig(ctx);
  {
    std::lock_guard lk(g_mu);
    const auto it = std::find_if(g_inside.begin(), g_inside.end(),
                                 [&](const Inside& i) { return i.stream == me.stream && i.thread == me.thread; });
    if (it != g_inside.end()) g_inside.erase(it);
  }
  g_left.notify_all();
}

void stream_created(u32 stream) {
  std::lock_guard lk(g_mu);
  g_gone.erase(std::remove(g_gone.begin(), g_gone.end(), stream), g_gone.end());
}

void stream_destroyed(u32 stream) {
  const u32 me = this_thread();
  std::unique_lock lk(g_mu);
  if (std::find(g_gone.begin(), g_gone.end(), stream) == g_gone.end()) g_gone.push_back(stream);
  if (g_gone.size() > 256) g_gone.erase(g_gone.begin());
  // Not without end: the callback may want a lock that this thread holds.
  if (!g_left.wait_for(lk, std::chrono::milliseconds(200), [&] {
        return std::none_of(g_inside.begin(), g_inside.end(),
                            [&](const Inside& i) { return i.stream == stream && i.thread != me; });
      }))
    LOG_W("sound", "the stream 0x%08x is destroyed during its callback", stream);
}
}  // namespace

namespace ppu {

void hook_stream_ctor(Ctx& ctx, void (*orig)(Ctx&)) {
  stream_created(u32(ctx.r[3]));
  orig(ctx);
}
void hook_stream_ctor_b(Ctx& ctx, void (*orig)(Ctx&)) { hook_stream_ctor(ctx, orig); }
void hook_stream_dtor(Ctx& ctx, void (*orig)(Ctx&)) {
  stream_destroyed(u32(ctx.r[3]));
  orig(ctx);
}
void hook_stream_dtor_b(Ctx& ctx, void (*orig)(Ctx&)) { hook_stream_dtor(ctx, orig); }
void hook_stream_more_data(Ctx& ctx, void (*orig)(Ctx&)) { stream_callback(ctx, orig, u32(ctx.r[4])); }
void hook_stream_file_read(Ctx& ctx, void (*orig)(Ctx&)) { stream_callback(ctx, orig, u32(ctx.r[5])); }

// 0x00d42f98: the body of every save-data job (r3 the thread's object, +68 the job), on a thread of its
// own; at its end it writes "finished" to the job (+16: 0 new, 1 running, 2 finished, 3 joined). All the
// starts (0x00d3cce4 and its siblings) let the thread go first and write "running" after it: a job that
// was done by then stayed "running", and the title screen, a load or an autosave waited for it for ever.
// The console's save data takes many frames; here a job can be done in a few milliseconds. So a job
// begins only when its start has written that.
void hook_save_job_run(Ctx& ctx, void (*orig)(Ctx&)) {
  const u32 job = r32(u32(ctx.r[3]) + 68);
  for (int ms = 0; job && r32(job + 16) == 0; ++ms) {
    if (ms == 5000) {
      LOG_W("savedata", "the start of job 0x%08x has not returned after 5 s; the job goes on", job);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  orig(ctx);
}

// 0x00d0e638: cellSurMixerStart. It asks the audio library to send its events to the mixer thread's
// queue, which that thread makes itself as soon as it runs (key at toc + 16504, one higher when taken).
// The console runs the new thread at once; here the start could come first: no queue of that key yet,
// the start failed, nobody looks at its result, and the game had neither sound effects nor films (their
// clock is this mixer) until it was started again. So the start waits for the queue.
void hook_mixer_start(Ctx& ctx, void (*orig)(Ctx&)) {
  const u32 toc = u32(ctx.r[2]), mixer = r32(r32(toc + 16480)), key = r32(toc + 16504);
  for (int ms = 0; mixer && !rt::lv2::event_queue_find_by_key(r64(key)); ++ms) {
    if (ms == 5000) {
      LOG_W("sound", "the mixer thread has made no queue after 5 s; the start goes on");
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  orig(ctx);
}

}  // namespace ppu
