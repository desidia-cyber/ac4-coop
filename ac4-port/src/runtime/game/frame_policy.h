// Frame rate policy for AC4: the configured frame rate applies in missions, menus and movies run
// at up to 60 Hz (frame_policy.cpp).
#pragma once
#include <cstdint>
#include <string>

namespace rt::game {

// A guest thread started / exited (ppu_thread.cpp).
void thread_started(const std::string& name);
void thread_exited(const std::string& name);
// Gameplay runs: the AC's fire control thread inside a sortie scene (missions, tutorial, AC TEST,
// arena; frame_policy.cpp).
bool mission_running();
// Scene threads alive now (comma-separated) / whether one named `name` is alive (research\28).
std::string live_scenes();
bool scene_alive(const std::string& name);
// A movie plays: the system movie player runs (also behind the title screen; frame_policy.cpp).
bool movie_playing();
// Called by a guest thread that has waited (sys_cond_wait) or is about to take an event, `cia` being
// where: at the game's two meeting points with the film player's control thread it waits until that
// thread has finished what it is doing (frame_policy.cpp).
void movie_settle(uint32_t cia);

}  // namespace rt::game
