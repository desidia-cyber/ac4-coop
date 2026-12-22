// Every situation the load barrier meets (coop_barrier.h). Started by run_tests.py.
#include "coop_barrier.h"

#include <cstdio>
#include <initializer_list>

using namespace rt::game::coopbarrier;

namespace {
int failures = 0, checks = 0;
const char* name(Do d) {
  return d == Do::kWait ? "wait" : d == Do::kStart ? "start" : d == Do::kStartEarly ? "start early" : "solo";
}
void expect(const char* what, const View& v, Do want) {
  ++checks;
  const Do got = decide(v);
  if (got == want) return;
  ++failures;
  std::printf("FAIL %s: %s, expected %s\n", what, name(got), name(want));
}
void expect_apart(const char* what, bool host, const View& v, bool together, bool want) {
  ++checks;
  if (apart(host, v, together) == want) return;
  ++failures;
  std::printf("FAIL apart, %s: expected %d\n", what, want);
}
// The partner is here, in mission epoch `ep`, in phase `ph`.
View with_peer(uint16_t own, uint16_t ep, uint8_t ph) {
  View v;
  v.epoch = own;
  v.peer_present = v.peer_ever = true;
  v.peer_epoch = ep;
  v.peer_phase = ph;
  return v;
}
View silent(uint16_t own, uint16_t ep, uint8_t ph, double s) {
  View v = with_peer(own, ep, ph);
  v.peer_present = false;
  v.silent_s = s;
  return v;
}
}  // namespace

int main() {
  // both at the barrier
  for (uint8_t ph : {2, 3}) {
    View v = with_peer(5, 5, ph);
    expect("ready, designs missing", v, Do::kWait);
    v.ready_s = kDesignWait + 0.1;
    expect("ready, designs never came", v, Do::kStart);
    v.ready_s = 0;
    v.designs_done = true;
    expect("ready, designs across", v, Do::kStart);
    v.alone_before = true;
    expect("ready after a solo sortie", v, Do::kStart);
    v.designs_done = false;
    v.esc = true;
    expect("ESC with a ready partner starts together", v, Do::kStart);
  }
  // the partner is loading the same mission
  {
    View v = with_peer(5, 5, 1);
    expect("partner loading", v, Do::kWait);
    v.apart_s = 1000;
    expect("partner loading for long", v, Do::kWait);
    v.esc = true;
    expect("ESC while the partner loads", v, Do::kStartEarly);
  }
  // in the garage, or in another mission
  {
    View v = with_peer(5, 0, 0);
    expect("partner in the menus", v, Do::kWait);
    v.esc = true;
    expect("ESC, partner in the menus", v, Do::kSolo);
    v = with_peer(5, 4, 3);
    expect("partner elsewhere, just now", v, Do::kWait);
    v.apart_s = kApart + 0.1;
    expect("partner elsewhere", v, Do::kSolo);
  }
  // no epoch of the own (a join that pressed Retry before its host): never "the same mission"
  {
    View v = with_peer(0, 0, 2);
    v.designs_done = true;
    expect("two sides without an epoch are not together", v, Do::kWait);
    v = with_peer(0, 7, 3);
    expect("waiting for the host's retry", v, Do::kWait);
  }
  // nobody there
  {
    View v;
    v.epoch = 5;
    v.silent_s = kNeverSeen - 1;
    expect("never connected, waiting", v, Do::kWait);
    v.silent_s = kNeverSeen + 1;
    expect("never connected", v, Do::kSolo);
    v.silent_s = 0;
    v.esc = true;
    expect("never connected, ESC", v, Do::kSolo);
    v.esc = false;
    v.alone_before = true;
    v.silent_s = kStillAlone + 0.1;
    expect("alone again", v, Do::kSolo);
  }
  expect("lost, short", silent(5, 5, 2, kLost - 1), Do::kWait);
  expect("lost at the barrier", silent(5, 5, 2, kLost + 1), Do::kSolo);
  expect("lost in the menus", silent(5, 0, 0, kLost + 1), Do::kSolo);
  expect("silent while loading", silent(5, 5, 1, kLost + 1), Do::kWait);
  expect("lost while loading", silent(5, 5, 1, kLostLoading + 1), Do::kSolo);
  {
    View v = silent(5, 5, 1, 1);
    v.esc = true;
    expect("ESC while a loading partner is silent", v, Do::kSolo);
    v = silent(5, 5, 2, 1);
    v.designs_done = true;
    expect("a silent partner never counts as ready", v, Do::kWait);
  }

  // apart: who will not come here by itself
  expect_apart("same mission", true, with_peer(5, 5, 1), true, false);
  expect_apart("host, partner in the menus after a crash", true, with_peer(5, 0, 0), true, false);
  expect_apart("host, partner still in the last mission", true, with_peer(5, 4, 3), false, false);
  expect_apart("host, partner left this mission for another", true, with_peer(5, 6, 1), true, true);
  expect_apart("join, host in the menus", false, with_peer(5, 5, 0), true, false);
  expect_apart("join, host plays another mission", false, with_peer(5, 6, 3), false, true);
  expect_apart("join ahead of the host's retry", false, with_peer(0, 4, 3), false, false);
  expect_apart("join without an epoch, host loads one", false, with_peer(0, 6, 1), false, true);
  expect_apart("silent partner", true, silent(5, 6, 3, 1), true, false);

  std::printf("barrier: %d check(s), %d failure(s)\n", checks, failures);
  return failures != 0;
}
