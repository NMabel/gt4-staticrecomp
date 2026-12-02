#pragma once
// PC VR: the head-tracked cockpit camera of Spec II (docs/VR.md, research notes in docs/VR.md "Camera hook").
//
// The race scene pass (Spec II 0x001EB0F8) builds the PGL current matrix in VU0 vf28..vf31, one column per register
// (vf28..30 = basis columns with w 0, vf31 = translation with w 1; eye axes x right, y up, z back: the OpenXR view axes):
//   * after the camera manager's applyProjection it is the projection P, then `jal multMatrix` at 0x001EB1F8 (return
//     0x001EB200): before_scene_projection_multiply() widens P to the headset's field of view;
//   * after applyModelview it is the view V, then `jal` the scene draw at 0x001EB234 (return 0x001EB23C):
//     before_scene_draw() turns V by the head: V' = Rh^T * T(-p) * V, with Rh, p the head relative to the seat.
// Both act only while VR wants a head-tracked picture and the active race camera is an on-board camera
// (CameraSys::CameraOnBoard, every mount: bonnet, roof, cockpit, raised). They change VU0 registers only, never guest
// RAM: the game's state, timing and physics are untouched (the drawn picture differs, as with TASK-159/160).
//
// The math is pure (CTest native_vr_camera); the hooks that read the guest are in vr_camera_hook.cpp.

#include <array>
#include <cstdint>

namespace gt4::vr::camera {

using Column = std::array<float, 4>;  // x, y, z, w
using Matrix = std::array<Column, 4>;  // four columns (vf28..vf31)

struct Head {
  float orientation[4] = {0, 0, 0, 1};  // quaternion x, y, z, w (seat-relative, OpenXR axes)
  float position[3] = {0, 0, 0};        // metres, seat-relative
};

// V' = Rh^T * T(-p * scale) * V. `position_scale` turns the head's metres into the game's units (1 / world scale).
Matrix turn_view(const Matrix &view, const Head &head, float position_scale);

// The head for a world scale (the F2 menu's World size). The head's position moves with the body (leaning) and with the neck:
// turning the head swings the eyes around the neck pivot, about 9 cm behind and 8 cm below the eyes. Only the body's movement
// is scaled: c = p + (k - 1) * (p - R*o + o), with o the eye's offset from the neck pivot in the head's frame. A pure turn
// about the pivot (p = R*o - o) stays as it is (turning the head never swings the camera by metres), a pure translation is
// scaled by k, and k = 1 returns the head unchanged. `k` is 1 / world size.
Head scale_head(const Head &head, float k);

// P with its x and y scales multiplied by `x_factor` and `y_factor` (P00 = vf28.x and P11 = vf29.y only: the other
// terms hold the screen centre and the depth mapping).
Matrix scale_projection(const Matrix &projection, float x_factor, float y_factor);

// The factors that make a projection drawn for tan(half vertical fov) `game_tan_v` and display ratio `ratio` cover the
// headset's symmetric view tan_h, tan_v instead.
struct ProjectionFactors {
  float x = 1.0f, y = 1.0f;
};
ProjectionFactors projection_factors(float game_tan_v, float ratio, float headset_tan_h, float headset_tan_v);

}  // namespace gt4::vr::camera
