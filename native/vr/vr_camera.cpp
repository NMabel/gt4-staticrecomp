#include "vr_camera.hpp"

namespace gt4::vr::camera {
namespace {

struct Vec3 {
  float x, y, z;
};

// Rotates v by the conjugate (inverse) of the unit quaternion q: Rh^T * v.
Vec3 rotate_inverse(const float q[4], const Vec3 &v) {
  const float x = -q[0], y = -q[1], z = -q[2], w = q[3];
  // v' = v + 2 w (u x v) + 2 u x (u x v), u = (x, y, z)
  const float cx = y * v.z - z * v.y, cy = z * v.x - x * v.z, cz = x * v.y - y * v.x;
  const float ccx = y * cz - z * cy, ccy = z * cx - x * cz, ccz = x * cy - y * cx;
  return {v.x + 2.0f * (w * cx + ccx), v.y + 2.0f * (w * cy + ccy), v.z + 2.0f * (w * cz + ccz)};
}

// Rotates v by the unit quaternion q: Rh * v.
Vec3 rotate(const float q[4], const Vec3 &v) {
  const float x = q[0], y = q[1], z = q[2], w = q[3];
  const float cx = y * v.z - z * v.y, cy = z * v.x - x * v.z, cz = x * v.y - y * v.x;
  const float ccx = y * cz - z * cy, ccy = z * cx - x * cz, ccz = x * cy - y * cx;
  return {v.x + 2.0f * (w * cx + ccx), v.y + 2.0f * (w * cy + ccy), v.z + 2.0f * (w * cz + ccz)};
}

}  // namespace

Head scale_head(const Head &head, float k) {
  // The eye relative to the neck pivot, in the head's frame (x right, y up, -z forward): 8 cm up, 9 cm forward.
  constexpr Vec3 eye_from_neck{0.0f, 0.08f, -0.09f};
  const Vec3 swing = rotate(head.orientation, eye_from_neck);
  Head out = head;
  out.position[0] = head.position[0] + (k - 1.0f) * (head.position[0] - swing.x + eye_from_neck.x);
  out.position[1] = head.position[1] + (k - 1.0f) * (head.position[1] - swing.y + eye_from_neck.y);
  out.position[2] = head.position[2] + (k - 1.0f) * (head.position[2] - swing.z + eye_from_neck.z);
  return out;
}

Matrix turn_view(const Matrix &view, const Head &head, float position_scale) {
  Matrix out = view;
  for (int j = 0; j < 3; ++j) {
    const Vec3 turned = rotate_inverse(head.orientation, {view[j][0], view[j][1], view[j][2]});
    out[j] = {turned.x, turned.y, turned.z, view[j][3]};
  }
  const Vec3 moved{view[3][0] - head.position[0] * position_scale, view[3][1] - head.position[1] * position_scale,
                   view[3][2] - head.position[2] * position_scale};
  const Vec3 turned = rotate_inverse(head.orientation, moved);
  out[3] = {turned.x, turned.y, turned.z, view[3][3]};
  return out;
}

Matrix scale_projection(const Matrix &projection, float x_factor, float y_factor) {
  Matrix out = projection;
  out[0][0] *= x_factor;
  out[1][1] *= y_factor;
  return out;
}

ProjectionFactors projection_factors(float game_tan_v, float ratio, float headset_tan_h, float headset_tan_v) {
  if (!(game_tan_v > 0.0f) || !(ratio > 0.0f) || !(headset_tan_h > 0.0f) || !(headset_tan_v > 0.0f)) return {};
  // The projection's scale is 1 / tan: drawing a wider view divides it by (headset tan / game tan).
  return {game_tan_v * ratio / headset_tan_h, game_tan_v / headset_tan_v};
}

}  // namespace gt4::vr::camera
