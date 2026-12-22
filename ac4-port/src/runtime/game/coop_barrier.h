// The load barrier's decision (coop_session.cpp load_barrier): what a loaded mission does while the
// partner is not at the same point yet. Kept free of the runtime so tools\tests\barrier_test.cpp can
// check every case.
#pragma once

#include <cstdint>

namespace rt::game::coopbarrier {

enum class Do {
  kWait,
  kStart,       // both are ready
  kStartEarly,  // the partner is still loading this same mission: start now, they link up on arrival
  kSolo,        // no partner in this mission: play it as in the original game
};

struct View {
  uint16_t epoch = 0;          // this side's mission epoch (0: a join that is ahead of the host's retry)
  bool peer_present = false;   // packets arrive
  bool peer_ever = false;      // some arrived since the game was started
  double silent_s = 0;         // time without packets while waiting here
  uint16_t peer_epoch = 0;     // the partner's last known epoch and phase (0 menu, 1 loading, 2 ready, 3 playing)
  uint8_t peer_phase = 0;
  double apart_s = 0;          // how long the partner has been loading or playing something else (apart())
  bool designs_done = false;   // both AC designs are across
  double ready_s = 0;          // time since both were ready
  bool esc = false;            // the player asked to start alone
  bool alone_before = false;   // the previous sortie already ran without the partner
};

constexpr double kDesignWait = 5.0;     // both ready, a design still missing: start with the local AC's
constexpr double kNeverSeen = 120.0;    // the partner has not connected since the game started
constexpr double kLost = 20.0;          // the partner was connected and fell silent
constexpr double kLostLoading = 60.0;   // ... while loading this mission: a slow disk can hold their game up
constexpr double kStillAlone = 3.0;     // nobody was there for the previous sortie either
constexpr double kApart = 5.0;          // the partner went elsewhere

// The partner is loading or playing something else and will not come here by itself. One who is in the
// menus still can: a host waits for a partner in the garage, a join that pressed Retry first for its
// host. `was_together`: they were in this mission while this side waited.
inline bool apart(bool host, const View& v, bool was_together) {
  if (!v.peer_present || v.peer_phase == 0 || (v.epoch != 0 && v.peer_epoch == v.epoch)) return false;
  if (host) return was_together;
  return v.epoch != 0 || v.peer_phase < 3;
}

inline Do decide(const View& v) {
  const bool same = v.epoch != 0 && v.peer_epoch == v.epoch;
  const bool ready = v.peer_present && same && v.peer_phase >= 2;
  const bool loading = same && v.peer_phase == 1;
  if (ready) return v.designs_done || v.ready_s > kDesignWait || v.esc ? Do::kStart : Do::kWait;
  if (v.esc) return v.peer_present && loading ? Do::kStartEarly : Do::kSolo;
  if (!v.peer_present) {
    const double limit = v.alone_before ? kStillAlone : !v.peer_ever ? kNeverSeen : loading ? kLostLoading : kLost;
    return v.silent_s > limit ? Do::kSolo : Do::kWait;
  }
  if (loading) return Do::kWait;
  return v.apart_s > kApart ? Do::kSolo : Do::kWait;
}

}  // namespace rt::game::coopbarrier
