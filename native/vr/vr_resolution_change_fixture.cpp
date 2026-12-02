// CTest native_vr_resolution_change: the rules for applying a change of the PC VR render resolution (vr_resolution_change.hpp).
#include "vr_resolution_change.hpp"

#include <cstdio>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

using namespace gt4::vr::resolution;

// A Valve Index at SteamVR's 100 %: 2016 x 2240 per eye, the game at 4x, every swapchain made for it.
Check index_at_4x() {
  Check c;
  c.renderer_scale = 4;
  c.wanted = 4;
  c.asked_width = 2016;
  c.asked_height = 2240;
  c.asked_version_before = c.asked_version_after = 3;
  c.eyes_width = 4032;
  c.eyes_height = 2240;
  c.hud_panel = true;
  c.hud_width = 2560;
  c.hud_height = 1792;
  c.card_used_mb = 3352.0;
  c.card_budget_mb = 7189.0;
  return c;
}

void hold_checks() {
  check(!ready_to_change(0, 60000), "a new answer waits");
  check(!ready_to_change(999, 60000), "until it held for a second");
  check(ready_to_change(1000, 60000), "then the change starts");
  check(!ready_to_change(3000, 200), "not while SteamVR's size is still moving (a slider being dragged)");
  check(ready_to_change(2000, 1000), "once it held for a second too");
  check(!ready_to_change(4999, 300), "SteamVR nudging its size holds a change back a while");
  check(ready_to_change(5000, 300), "but not for good: the same multiplier wanted for 5 s is enough");
}

void steady_checks() {
  check(frame_on_time(1.0, 11.1, 11.1), "a normal 90 Hz frame is on time");
  check(frame_on_time(7.9, 16.0, 11.1), "a frame a bit late in the loop is still on time (1.5 periods + 2 ms)");
  check(!frame_on_time(8.0, 11.1, 11.1), "xrEndFrame held 8 ms is not on time");
  check(!frame_on_time(4920.0, 4931.0, 11.1), "SteamVR holding xrEndFrame 4.9 s (the 5x jam) is not");
  check(!frame_on_time(1.0, 50.0, 11.1), "a loop waiting 50 ms for a picture is not (the pause stops that wait)");
  check(frame_on_time(1.0, 50.0, 0.0), "without a known period only xrEndFrame counts");
  check(kSteadyFrames >= 30 && kSettleMs <= 4000, "steady means a good part of a second; the pause stays under the window's 5 s");
}

void undo_checks() {
  check(!undo_raise(500, 1), "one stall is not enough to undo a raise");
  check(undo_raise(500, 2), "two stalls soon after a raise undo it");
  check(undo_raise(kWatchMs, 5), "up to the end of the watch");
  check(!undo_raise(kWatchMs + 1, 5), "not after it (a stall later is something else)");
  check(within_what_kept_up(5, 0) == 5, "nothing found too heavy: as wanted");
  check(within_what_kept_up(5, 5) == 4 && within_what_kept_up(6, 5) == 4, "5x too heavy: 4x at most");
  check(within_what_kept_up(3, 5) == 3, "below it: as wanted");
  check(within_what_kept_up(2, 1) == 1, "never below 1x");
}

void resume_checks() {
  check(failed_check(index_at_4x()).empty(), "every number matches: the game resumes");
  Check c = index_at_4x();
  c.asked_version_after = 4;
  check(failed_check(c) == "SteamVR's resolution changed again during the pause", "SteamVR changed again: checked again");
  c = index_at_4x();
  c.wanted = 5;
  check(failed_check(c) == "the renderer draws at 4x, SteamVR's numbers ask for 5x", "the renderer at another multiplier");
  c = index_at_4x();
  c.asked_width = 0;
  check(!failed_check(c).empty(), "SteamVR's size not known");
  c = index_at_4x();
  c.wanted = 0;
  check(!failed_check(c).empty(), "the headset's picture not known");
  c = index_at_4x();
  c.eyes_width = 3600;
  check(failed_check(c).find("eyes swapchain is 3600x2240") != std::string::npos, "an eyes swapchain too small for both eyes");
  c.eyes_width = 4800;
  c.eyes_height = 2400;
  check(failed_check(c).empty(), "a larger eyes swapchain is fine (it only grows; each eye uses SteamVR's size in it)");
  c = index_at_4x();
  c.hud_width = 1920;
  check(failed_check(c).find("HUD swapchain") != std::string::npos, "a HUD swapchain smaller than the picture");
  c.hud_panel = false;
  check(failed_check(c).empty(), "the HUD swapchain does not matter when the HUD is not a panel");
  c = index_at_4x();
  c.card_used_mb = 7300.0;
  check(over_memory(c) && failed_check(c).find("over its budget") != std::string::npos, "the card's memory over its budget");
  c.card_budget_mb = 0.0;
  check(!over_memory(c) && failed_check(c).empty(), "memory not known: not a failure");
}

}  // namespace

int main() {
  hold_checks();
  steady_checks();
  undo_checks();
  resume_checks();
  if (failures != 0) {
    std::printf("%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("native_vr_resolution_change: all checks passed\n");
  return 0;
}
