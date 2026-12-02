#pragma once
// PC VR: which head pose a delivered picture is shown with (docs/VR.md). Pure, so CTest native_vr_pose_pairing can check it.
//
// The camera hook queues one pose per head-tracked race frame it draws (HeadPose::frame_id: the frame's number, or 0 for the
// first frame after the camera became an on-board one). The renderer composes a picture every guest VBlank and hands the
// number of the frame it shows (0 when it cannot name one). A picture is shown head-tracked (the eyes layer, with the pose's
// field of view) only when it gets a valid pose; otherwise it goes on the flat virtual screen at the game's 16:9 shape.
//
// Before this (2026-11-27, owner video GT4RecompVRIssue.mp4): a picture that showed the same frame again (a frame left out by
// the frame skip, a list that took more than two VBlanks, a slow emulator) found no pose of its own. It either took the next
// frame's queued pose, which then left that frame without one, or got none and flashed onto the 16:9 screen: the "aspect
// ratio flicker", more frequent the slower the frames (higher resolutions). The rules now:
//
//   1. A numbered picture takes the queued pose with its number (older queued poses belong to frames that were never shown and
//      are dropped). A pose with another number is never taken by it.
//   2. A picture that shows the frame of the last head-tracked picture again (the same number) keeps that picture's pose.
//   3. A numbered picture whose pose left the queue already is found among the recently shown poses.
//   4. An unnumbered picture takes a queued unnumbered pose (the first on-board frame), never a numbered one.
//   5. Otherwise (a repeat without a number, or a numbered pose that was lost), the last head-tracked pose is kept for at most
//      `max_repeats` pictures in a row: the same view a moment later. After that, or when the hook reported another camera, the
//      picture is not head-tracked (menus, replays, other cameras).

#include <cstddef>
#include <cstdint>
#include <vector>

namespace gt4::vr::pairing {

// Pictures in a row (guest VBlanks) that keep the last head-tracked pose without a pose of their own: frame-skip runs (at most
// three in the logs), a list drawn over two VBlanks and a hitch fit; leaving the cockpit for a replay camera shows at most this
// many pictures with the old pose (the hook's report of another camera ends it sooner, see State::other_camera).
inline constexpr std::uint32_t kMaxRepeats = 12;

template <typename Pose> struct State {
  Pose last;                    // the pose of the last head-tracked picture (invalid until the first)
  std::uint32_t repeats = 0;    // pictures since that kept `last` without a pose of their own
  bool other_camera = false;    // the hook drew a scene with a camera that is not head-tracked since `last` was taken
  std::uint64_t dropped = 0;    // queued poses dropped because a later frame's picture came first (diagnostic)
  std::uint64_t kept = 0;       // pictures that kept the last pose (rules 2 and 5; diagnostic)
};

enum class Source { queued, same_frame, recent, kept, none };

template <typename Pose> struct Result {
  Pose pose;  // invalid: not head-tracked
  Source source = Source::none;
};

// `queue`: the hook's poses, oldest first (taken poses are removed). `recent`: the last poses pictures took (any order).
template <typename Pose>
Result<Pose> pair_picture(std::uint32_t frame, std::vector<Pose> &queue, const Pose *recent, std::size_t recent_count,
                          State<Pose> &state, std::uint32_t max_repeats = kMaxRepeats) {
  Result<Pose> out;
  const auto take = [&](const Pose &pose, Source source) {
    out.pose = pose;
    out.source = source;
    state.last = pose;
    state.repeats = 0;
    state.other_camera = false;
  };
  if (frame != 0) {
    for (std::size_t i = 0; i < queue.size(); ++i) {
      if (queue[i].valid && queue[i].frame_id == frame) {
        const Pose pose = queue[i];
        state.dropped += i;
        queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(i) + 1);
        take(pose, Source::queued);  // rule 1
        return out;
      }
    }
    if (state.last.valid && state.last.frame_id == frame) {  // rule 2: the same frame shown again
      out.pose = state.last;
      out.source = Source::same_frame;
      ++state.kept;
      return out;
    }
    for (std::size_t i = 0; i < recent_count; ++i) {
      if (recent[i].valid && recent[i].frame_id == frame) {
        take(recent[i], Source::recent);  // rule 3
        return out;
      }
    }
  } else if (!queue.empty() && queue.front().valid && queue.front().frame_id == 0) {
    const Pose pose = queue.front();
    queue.erase(queue.begin());
    take(pose, Source::queued);  // rule 4
    return out;
  }
  if (state.last.valid && !state.other_camera && state.repeats < max_repeats) {  // rule 5
    ++state.repeats;
    ++state.kept;
    out.pose = state.last;
    out.source = Source::kept;
    return out;
  }
  return out;  // not head-tracked
}

// The hook drew a scene with a camera that is not head-tracked: later pictures without a pose of their own go on the screen.
template <typename Pose> void note_other_camera(State<Pose> &state) { state.other_camera = true; }

}  // namespace gt4::vr::pairing
