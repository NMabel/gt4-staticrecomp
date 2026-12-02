// CTest native_vr_camera: the head-tracked camera math of vr_camera.hpp.
#include "vr_camera.hpp"

#include <cmath>
#include <cstdio>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-5f; }

using namespace gt4::vr::camera;

// The eye-space point of a world point through a view matrix (column vectors).
std::array<float, 3> apply(const Matrix &m, float x, float y, float z) {
  return {m[0][0] * x + m[1][0] * y + m[2][0] * z + m[3][0], m[0][1] * x + m[1][1] * y + m[2][1] * z + m[3][1],
          m[0][2] * x + m[1][2] * y + m[2][2] * z + m[3][2]};
}

}  // namespace

int main() {
  // A camera at the world origin looking down -z (identity view), and one moved and turned.
  const Matrix identity{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}};
  const Matrix moved{{{0, 0, -1, 0}, {0, 1, 0, 0}, {1, 0, 0, 0}, {3, -2, 5, 1}}};

  const Head rest;
  check(turn_view(identity, rest, 1.0f) == identity, "a head at rest leaves the view exactly as it was");
  check(turn_view(moved, rest, 1.0f) == moved, "at rest any view stays bit for bit the same");

  // Turning the head 90 degrees to the left (about +y): a point straight ahead (-z) is then on the right (+x).
  Head left;
  left.orientation[1] = std::sin(0.7853982f);
  left.orientation[3] = std::cos(0.7853982f);
  const auto ahead = apply(turn_view(identity, left, 1.0f), 0, 0, -1);
  check(near(ahead[0], 1.0f) && near(ahead[1], 0.0f) && near(ahead[2], 0.0f),
        "head turned left: what was ahead is to the right");
  // Looking up 90 degrees (about +x): a point ahead is then below (-y).
  Head up;
  up.orientation[0] = std::sin(0.7853982f);
  up.orientation[3] = std::cos(0.7853982f);
  const auto ahead_up = apply(turn_view(identity, up, 1.0f), 0, 0, -1);
  check(near(ahead_up[1], -1.0f) && near(ahead_up[2], 0.0f), "head turned up: what was ahead is below");

  // Leaning 0.1 m to the right: a point straight ahead moves 0.1 to the left in the eye; the scale applies.
  Head lean;
  lean.position[0] = 0.1f;
  const auto leaned = apply(turn_view(identity, lean, 1.0f), 0, 0, -1);
  check(near(leaned[0], -0.1f) && near(leaned[2], -1.0f), "leaning right moves the world left");
  // World size: leaning is scaled, turning about the neck is not, and a scale of one changes nothing.
  Head neck_turn;  // a 60 degree turn to the left about the neck: the eye swings to where the pivot's offset puts it
  neck_turn.orientation[1] = std::sin(0.5235988f);
  neck_turn.orientation[3] = std::cos(0.5235988f);
  neck_turn.position[0] = -0.09f * std::sin(1.0471976f);  // R*o - o for o = (0, 0.08, -0.09), turned 60 degrees
  neck_turn.position[2] = -0.09f * std::cos(1.0471976f) + 0.09f;
  const Head neck_scaled = scale_head(neck_turn, 4.0f);
  check(near(neck_scaled.position[0], neck_turn.position[0]) && near(neck_scaled.position[2], neck_turn.position[2]) &&
            near(neck_scaled.position[1], neck_turn.position[1]),
        "turning the head about the neck is not scaled");
  Head body_lean;
  body_lean.position[0] = 0.05f;
  body_lean.position[1] = 0.10f;
  body_lean.position[2] = -0.20f;
  const Head lean_scaled = scale_head(body_lean, 3.0f);
  check(near(lean_scaled.position[0], 0.15f) && near(lean_scaled.position[1], 0.30f) && near(lean_scaled.position[2], -0.60f),
        "leaning is scaled by 1 / world size");
  const Head unchanged = scale_head(neck_turn, 1.0f);
  check(near(unchanged.position[0], neck_turn.position[0]) && near(unchanged.position[2], neck_turn.position[2]),
        "a world size of 1 leaves the head as it is");
  const auto leaned_half = apply(turn_view(identity, lean, 0.5f), 0, 0, -1);
  check(near(leaned_half[0], -0.05f), "the position scale (world scale) shortens the movement");

  // Projection: only P00 and P11 change.
  const Matrix projection{{{2, 0, 0, 0}, {0, 3, 0, 0}, {0.25f, -0.5f, -1.1f, -1}, {7, 8, -2, 0}}};
  const Matrix scaled = scale_projection(projection, 0.5f, 0.25f);
  check(scaled[0][0] == 1.0f && scaled[1][1] == 0.75f, "x and y scales multiplied");
  check(scaled[2] == projection[2] && scaled[3] == projection[3] && scaled[0][1] == 0.0f,
        "the centre, depth and every other term are untouched");

  // A game view of tan 0.5 vertical at 16:9 widened to a headset view of tan 1.2 both ways.
  const auto factors = projection_factors(0.5f, 16.0f / 9.0f, 1.2f, 1.2f);
  check(near(factors.x, 0.5f * (16.0f / 9.0f) / 1.2f) && near(factors.y, 0.5f / 1.2f), "projection factors");
  const auto none = projection_factors(0.0f, 1.0f, 1.0f, 1.0f);
  check(none.x == 1.0f && none.y == 1.0f, "an unknown game field of view changes nothing");

  if (failures == 0) std::printf("PASS: vr camera\n");
  return failures == 0 ? 0 : 1;
}
