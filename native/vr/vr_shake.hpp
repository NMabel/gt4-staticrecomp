#pragma once
// PC VR: the head shake of the head-tracked cockpit (docs/VR.md). The algorithm is the one of the GT3 VR addon (road sway, engine
// vibration, bumps and kerbs), fed by what the Spec II car object holds (research: work/research/spec2-car-telemetry.md). The math
// is pure (CTest native_vr_shake); vr_camera_hook.cpp reads the car and turns the view by the result.
//
// Three layers, each a small rotation (pitch, yaw, roll) in degrees at 100 % of its level:
//   sway    slow sines (0.4 .. 2 Hz) under a swell, growing with the square of the speed: the car on the road;
//   engine  a faster, smaller buzz (9 .. 24 Hz) that follows the rpm, surging while the rpm ramps up, stronger on the limiter;
//   bumps   decaying kicks (each a push on three springs of about 6 Hz) from what the car's state shows: a wheel's vertical force
//           far from its own average (kerb, bump, dip), the wheels leaving the ground and coming back (a landing), a collision
//           (the speed dropping at once), a gear change.

namespace gt4::vr::shake {

// What the car says, once per rendered frame. `valid` false = no car (the shake decays and stops).
struct CarSample {
  bool valid = false;
  float rpm = 0.0f;
  float limiter_rpm = 0.0f;   // the car's own shift point (spec +0x10C0 x 100); 0 = not known
  float speed = 0.0f;         // m/s
  float throttle = 0.0f;      // pedal, 0 .. 1
  int gear = 0;
  float wheel_load[4] = {};   // vertical force, newtons: front left, front right, rear left, rear right
  float height = 0.0f;        // the body's height (y up), metres
  float steering = 0.0f;      // the steering value (small: 0 on a straight, about 0.3 at full lock)
  float yaw_rate = 0.0f;      // the car's turn rate (0 on a straight, up to about 20 in a corner)
  float brake = 0.0f;         // pedal, 0 .. 1
};

// The levels, 0 .. 2 (100 % = 1). `head` scales the whole sum.
struct Levels {
  bool enabled = false;
  float head = 1.0f, sway = 1.0f, engine = 1.0f, bumps = 1.0f;
  // Settling (the eye is spared the steady layers on a straight): `settle` 0 .. 1 is how far the road sway calms (the engine buzz is
  // fully still when it is 0.65 or more), `settle_speed` scales how fast it calms and wakes (1 = about 1 s to calm, 0.15 s to wake),
  // `corner` scales how early a bend counts as demand (1 = normal). 0 settle = the shake of before.
  float settle = 0.0f, settle_speed = 1.0f, corner = 1.0f;
  // The cabin shake: the car's body moves on the picture by what the eye is spared (and half of the kicks), `cabin` is its strength
  // (0 off .. 2, 1 = the GT3 addon's size). The renderer moves the car's vertices by it (core2_cabin.hpp).
  float cabin = 1.0f;
};

// What decides the eye's share of the steady layers, for the log (the parts are 0 .. 1; `demand` is their smoothed maximum).
struct Demand {
  float demand = 0.0f, ramp = 0.0f, steer = 0.0f, yaw = 0.0f, lateral = 0.0f, brake = 0.0f, event = 0.0f;
};

inline constexpr float kMaxLevel = 2.0f;
inline constexpr float kMaxDegrees = 3.0f;  // an axis is capped here

class Shaker {
 public:
  // Advances by `seconds` (the time since the last call) with the car's state; `levels` carries the settling's speed and the cornering
  // sensitivity (the shake's own levels are used by rotation).
  void tick(const CarSample &car, float seconds, const Levels &levels = Levels());
  // The shake in degrees: pitch (about x, the head's right), yaw (about y, up), roll (about z, back), at `levels`.
  void rotation(const Levels &levels, float out[3]) const;
  void reset() { *this = Shaker(); }
  // The demand now (0 on a long straight at a steady speed, towards 1 in a corner, under braking or hard acceleration, on a kerb).
  Demand demand() const { return demand_; }
  // The share of each steady layer the eye gets at `levels` (the rest is what a cabin shake would carry).
  void eye_shares(const Levels &levels, float *sway, float *engine) const;
  // The car's turn against the view in degrees (pitch, yaw, roll): the share the eye does not get, at the cabin's strength.
  void cabin_rotation(const Levels &levels, float out[3]) const;

 private:
  void step_springs(float dt);
  // The three layers' rotations at 100 % of their shares (the eye's sway or the body's, which moves at other frequencies).
  void layers(const Levels &levels, bool cabin, float steady_sway[3], float steady_engine[3], float kicks[3]) const;
  void kick(float strength, float pitch, float yaw, float roll);

  bool alive_ = false;  // the last sample had a car: without one only the springs ring out
  float time_ = 0.0f;
  Demand demand_;
  float speed_ = 0.0f;
  // the engine
  bool rpm_seen_ = false;
  float rpm_ = 0.0f, rpm_peak_ = 3000.0f, surge_ = 0.0f, throttle_ = 0.0f;
  bool limiter_ = false;
  float phase_a_ = 0.0f, phase_b_ = 0.0f;
  // the kicks
  float kick_pos_[3] = {}, kick_vel_[3] = {};
  float wheel_base_[4] = {};
  bool base_seen_ = false;
  bool wheel_hot_[4] = {};
  int air_ticks_ = 0;
  float fall_speed_ = 0.0f;
  float prev_height_ = 0.0f, prev_speed_ = 0.0f;
  bool prev_seen_ = false;
  int prev_gear_ = -1;
};

}  // namespace gt4::vr::shake
