// PC VR: how a change of the render resolution is applied, the rules (2026-11-27; CTest native_vr_resolution_change).
//
// The render resolution follows SteamVR's own resolution setting only (SteamVR > Settings > Video, globally or for the game).
// Before, the F2 menu changed it too, and a change was applied between two frames while the game went on drawing. On an RTX 4060
// a step from 4x to 5x (the GPU already 88-95 % busy) left SteamVR's compositor without GPU time for its own work: its log says
// "Failed to wait for GPU work" and "Aborting WaitEvent(CompositorPresent)", it dropped millions of frames, xrEndFrame was held
// for up to 4.9 s, and the headset stayed at about one frame a second even after stepping back to 3x. Stepping back down took
// 5-6 s on its own, because the rescale waited for every queue, the headset's too, which SteamVR held inside xrEndFrame.
//
// Now a change is applied with the game's drawing paused (hw_gs_backend.cpp, change_vr_render_scale), and only as these rules say:
//   1. the new size has held for a moment (a slider being dragged changes it many times);
//   2. the game's own GPU work is done (the rendering and presentation queues, never the headset's);
//   3. the headset runs steadily again (SteamVR ends its frames on time);
//   4. after the rescale, every number is checked against SteamVR's before the game resumes;
//   5. a raise SteamVR then cannot keep up with is undone, and that multiplier is not tried again until SteamVR's size changes.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

namespace gt4::vr::resolution {

// 1. A change starts once the same multiplier has been wanted, and SteamVR's per-eye size has not changed, for kHoldMs. SteamVR
// also nudges its size by a percent or two every second or so on its own (seen after a slider change, 2026-11-27: 872 .. 916 wide
// around 900); the multiplier rarely moves with it, but so that it cannot hold a change back for good, the same multiplier wanted
// for kSteadyWantMs is enough.
inline constexpr std::uint64_t kHoldMs = 1000;
inline constexpr std::uint64_t kSteadyWantMs = 5000;
inline bool ready_to_change(std::uint64_t wanted_held_ms, std::uint64_t asked_age_ms) {
  return wanted_held_ms >= kHoldMs && (asked_age_ms >= kHoldMs || wanted_held_ms >= kSteadyWantMs);
}

// 3. A headset frame SteamVR ended on time: xrEndFrame back within kEndOnTimeMs, and the loop no slower than one and a half
// refresh periods (2 ms of slack for the timer). The headset is steady after kSteadyFrames of them in a row (half a second at
// 90 Hz). The pause waits for that at most kSettleMs: the game's window has no thread answering it meanwhile.
inline constexpr double kEndOnTimeMs = 8.0;
inline constexpr std::uint32_t kSteadyFrames = 45;
inline constexpr std::uint64_t kSettleMs = 3000;
inline bool frame_on_time(double end_ms, double loop_ms, double period_ms) {
  return end_ms < kEndOnTimeMs && (period_ms <= 0.0 || loop_ms <= period_ms * 1.5 + 2.0);
}

// 5. A stall: SteamVR held xrEndFrame at least kStallMs (its compositor could not finish its own work). After a raise the
// headset is watched for kWatchMs; kStallsToUndo stalls in that time undo the raise.
inline constexpr double kStallMs = 250.0;
inline constexpr std::uint64_t kWatchMs = 10000;
inline constexpr std::uint64_t kStallsToUndo = 2;
inline bool undo_raise(std::uint64_t ms_since_resume, std::uint64_t stalls_since_resume) {
  return ms_since_resume <= kWatchMs && stalls_since_resume >= kStallsToUndo;
}
// The multiplier to use when `wanted` is asked for and `too_heavy` (0: none) was found too heavy at SteamVR's current size.
inline std::uint32_t within_what_kept_up(std::uint32_t wanted, std::uint32_t too_heavy) {
  if (too_heavy == 0 || wanted < too_heavy) return wanted;
  return too_heavy > 1 ? too_heavy - 1 : 1;
}

// 4. The numbers checked before the game resumes.
struct Check {
  std::uint32_t renderer_scale = 0;                                 // the multiplier the renderer draws at now
  std::uint32_t wanted = 0;                                         // the one SteamVR's numbers give, read again after the rescale
  std::uint32_t native_width = 640, native_height = 448;            // the picture each multiplier multiplies
  std::uint32_t asked_width = 0, asked_height = 0;                  // SteamVR's per-eye size
  std::uint64_t asked_version_before = 0, asked_version_after = 0;  // its change count at the pause and now
  std::uint32_t eyes_width = 0, eyes_height = 0;                    // the eyes swapchain: both eyes side by side
  bool hud_panel = false;                                           // the HUD is a panel in the car: its swapchain holds the picture
  std::uint32_t hud_width = 0, hud_height = 0;
  double card_used_mb = 0.0, card_budget_mb = 0.0;                  // the card's own memory (0: not known)
};

inline bool over_memory(const Check &c) { return c.card_budget_mb > 0.0 && c.card_used_mb > c.card_budget_mb; }

// "" when every check passed, else the first one that failed, in words for the log.
inline std::string failed_check(const Check &c) {
  char text[192];
  if (c.asked_version_after != c.asked_version_before) return "SteamVR's resolution changed again during the pause";
  if (c.asked_width == 0 || c.asked_height == 0) return "SteamVR's per-eye size is not known";
  if (c.wanted == 0) return "the headset's picture size is not known";
  if (c.renderer_scale != c.wanted) {
    std::snprintf(text, sizeof text, "the renderer draws at %ux, SteamVR's numbers ask for %ux", c.renderer_scale, c.wanted);
    return text;
  }
  if (c.eyes_width < 2u * c.asked_width || c.eyes_height < c.asked_height) {
    std::snprintf(text, sizeof text, "the eyes swapchain is %ux%u, smaller than both eyes at SteamVR's size (%ux%u)", c.eyes_width,
                  c.eyes_height, 2u * c.asked_width, c.asked_height);
    return text;
  }
  const std::uint32_t picture_width = c.native_width * c.renderer_scale, picture_height = c.native_height * c.renderer_scale;
  if (c.hud_panel && (c.hud_width < picture_width || c.hud_height < picture_height)) {
    std::snprintf(text, sizeof text, "the HUD swapchain is %ux%u, smaller than the picture (%ux%u)", c.hud_width, c.hud_height,
                  picture_width, picture_height);
    return text;
  }
  if (over_memory(c)) {
    std::snprintf(text, sizeof text, "the card's memory is over its budget (%.0f of %.0f MB)", c.card_used_mb, c.card_budget_mb);
    return text;
  }
  return "";
}

}  // namespace gt4::vr::resolution
