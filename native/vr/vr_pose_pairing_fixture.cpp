// CTest native_vr_pose_pairing: which head pose a delivered picture is shown with (vr_pose_pairing.hpp).
#include "vr_pose_pairing.hpp"

#include <cstdio>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

struct Pose {
  bool valid = false;
  std::uint32_t frame_id = 0;
  float yaw = 0.0f;  // stands for the head's orientation
};

Pose pose(std::uint32_t frame, float yaw) {
  Pose p;
  p.valid = true;
  p.frame_id = frame;
  p.yaw = yaw;
  return p;
}

using namespace gt4::vr::pairing;

}  // namespace

int main() {
  const Pose none[8] = {};
  {
    // Steady 60 FPS: every picture takes its own frame's pose.
    State<Pose> state;
    std::vector<Pose> queue;
    for (std::uint32_t f = 1; f <= 5; ++f) {
      queue.push_back(pose(f, static_cast<float>(f)));
      const Result<Pose> r = pair_picture(f, queue, none, 8, state);
      check(r.pose.valid && r.pose.frame_id == f && r.source == Source::queued, "each frame's picture takes its own pose");
    }
    check(queue.empty(), "and the queue is empty after");
  }
  {
    // The owner's flicker (2026-11-27): a frame left out shows the last frame again. Before, the repeat took the next frame's queued
    // pose or none (the 16:9 screen). Now it keeps the last pose and the next frame still finds its own.
    State<Pose> state;
    std::vector<Pose> queue{pose(10, 1.0f)};
    check(pair_picture(10, queue, none, 8, state).pose.frame_id == 10, "frame 10 shown");
    queue.push_back(pose(11, 2.0f));  // frame 11 is being drawn while frame 10 is shown again
    const Result<Pose> again = pair_picture(10, queue, none, 8, state);
    check(again.pose.valid && again.pose.frame_id == 10 && again.source == Source::same_frame, "the same frame again keeps its pose");
    check(queue.size() == 1 && queue[0].frame_id == 11, "and does not take frame 11's queued pose");
    const Result<Pose> unnumbered = pair_picture(0, queue, none, 8, state);
    check(unnumbered.pose.valid && unnumbered.pose.frame_id == 10 && unnumbered.source == Source::kept,
          "an unnumbered repeat (the number expired) keeps the last pose too");
    check(queue.size() == 1, "and leaves frame 11's pose queued");
    const Result<Pose> next = pair_picture(11, queue, none, 8, state);
    check(next.pose.valid && next.pose.frame_id == 11 && next.source == Source::queued, "frame 11 then takes its own pose");
  }
  {
    // Frames that never reached the screen: their poses are dropped when a later frame's picture comes.
    State<Pose> state;
    std::vector<Pose> queue{pose(20, 0.0f), pose(21, 0.0f), pose(22, 0.0f)};
    const Result<Pose> r = pair_picture(22, queue, none, 8, state);
    check(r.pose.frame_id == 22 && queue.empty() && state.dropped == 2, "older queued poses are dropped by a later frame's picture");
  }
  {
    // A run of repeats longer than the limit, then menus: the flat screen.
    State<Pose> state;
    std::vector<Pose> queue{pose(30, 0.0f)};
    pair_picture(30, queue, none, 8, state);
    int kept = 0;
    for (std::uint32_t i = 0; i < kMaxRepeats + 5; ++i) {
      if (pair_picture(0, queue, none, 8, state).pose.valid) ++kept;
    }
    check(kept == static_cast<int>(kMaxRepeats), "the last pose is kept for at most kMaxRepeats pictures without a pose");
  }
  {
    // Another camera: a picture without a pose goes on the screen at once.
    State<Pose> state;
    std::vector<Pose> queue{pose(40, 0.0f)};
    pair_picture(40, queue, none, 8, state);
    note_other_camera(state);
    check(!pair_picture(0, queue, none, 8, state).pose.valid, "after another camera an unnumbered picture is not head-tracked");
    check(pair_picture(40, queue, none, 8, state).pose.valid, "the cockpit frame itself shown again still is (same number)");
    queue.push_back(pose(41, 0.0f));
    check(pair_picture(41, queue, none, 8, state).pose.valid && !state.other_camera, "a new cockpit frame clears the other camera");
  }
  {
    // The first on-board frame has no number: its unnumbered pose goes to the unnumbered picture; a numbered pose never does.
    State<Pose> state;
    std::vector<Pose> queue{pose(0, 5.0f)};
    const Result<Pose> first = pair_picture(0, queue, none, 8, state);
    check(first.pose.valid && first.pose.yaw == 5.0f && first.source == Source::queued && queue.empty(),
          "the first on-board frame's unnumbered pose is taken by its unnumbered picture");
    State<Pose> fresh;
    std::vector<Pose> numbered{pose(50, 0.0f)};
    check(!pair_picture(0, numbered, none, 8, fresh).pose.valid && numbered.size() == 1,
          "an unnumbered picture never takes a numbered pose (no head-tracked picture yet: the screen)");
  }
  {
    // A numbered picture whose pose was already taken (the queue's limit dropped it): found among the recent poses.
    State<Pose> state;
    std::vector<Pose> queue;
    Pose recent[8] = {};
    recent[3] = pose(60, 7.0f);
    const Result<Pose> r = pair_picture(60, queue, recent, 8, state);
    check(r.pose.valid && r.pose.yaw == 7.0f && r.source == Source::recent, "a numbered picture finds its pose among the recent ones");
  }
  {
    // A numbered picture whose pose is nowhere (lost): the last pose for a moment, never another frame's queued pose.
    State<Pose> state;
    std::vector<Pose> queue{pose(70, 1.0f)};
    pair_picture(70, queue, none, 8, state);
    queue.push_back(pose(72, 3.0f));
    const Result<Pose> lost = pair_picture(71, queue, none, 8, state);
    check(lost.pose.valid && lost.pose.frame_id == 70 && lost.source == Source::kept && queue.size() == 1,
          "a lost frame's picture keeps the last pose and leaves frame 72's queued");
  }
  {
    // Nothing head-tracked ever (menus from the start): every picture is on the screen.
    State<Pose> state;
    std::vector<Pose> queue;
    bool any = false;
    for (int i = 0; i < 30; ++i) any = any || pair_picture(0, queue, none, 8, state).pose.valid;
    check(!any, "menus without any head-tracked frame stay on the screen");
  }
  if (failures == 0) std::printf("native_vr_pose_pairing: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
