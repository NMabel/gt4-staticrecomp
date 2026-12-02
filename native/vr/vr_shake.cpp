#include "vr_shake.hpp"

#include <algorithm>
#include <cmath>

namespace gt4::vr::shake {
namespace {

constexpr float kSwayDegrees = 0.30f;        // the sway's largest at 100 % and the top speed
constexpr float kEngineDegrees = 0.18f;      // the engine's, at the highest rpm (the surge up to 2.5 times it)
constexpr float kKickDegrees = 0.9f;         // a kick of strength 1: the first swing
constexpr float kTopSpeed = 83.3f;           // m/s: 300 km/h, where the drag-like growth of the sway reaches its full size
constexpr float kSwayAtRest = 0.1f;          // the share of the sway at a stop
constexpr float kTwoPi = 6.2831853f;
constexpr float kCabinScale = 1.6f;          // the body moves more than the view for the same layers (the GT3 addon's)
constexpr float kCabinKickShare = 0.5f;      // the share of the kicks the car's body takes
constexpr float kTick = 1.0f / 60.0f;        // the game's tick: the springs and the counts below are in these
constexpr float kCrash = 40.0f;              // m/s^2 lost in one frame that is a collision (hard braking is below 15)

float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// two sines of different frequencies (Hz), the second a third the size: a wobble that does not repeat at once
float wobble(float time, float hz1, float hz2, float phase) {
  return std::sin(kTwoPi * hz1 * time + phase) + 0.33f * std::sin(kTwoPi * hz2 * time + phase * 2.3f);
}

}  // namespace

void Shaker::kick(float strength, float pitch, float yaw, float roll) {
  const float omega = kTwoPi * 6.0f;
  kick_vel_[0] += strength * pitch * kKickDegrees * omega;
  kick_vel_[1] += strength * yaw * kKickDegrees * omega;
  kick_vel_[2] += strength * roll * kKickDegrees * omega;
}

void Shaker::step_springs(float dt) {
  const float omega = kTwoPi * 6.0f, stiffness = omega * omega, damping = 2.0f * 0.22f * omega;
  for (int i = 0; i < 3; ++i) {
    kick_vel_[i] += (-stiffness * kick_pos_[i] - damping * kick_vel_[i]) * dt;
    kick_pos_[i] += kick_vel_[i] * dt;
    kick_pos_[i] = clampf(kick_pos_[i], -4.0f, 4.0f);
  }
}

void Shaker::tick(const CarSample &car, float seconds, const Levels &levels) {
  seconds = clampf(seconds, 0.0f, 0.25f);
  // The sines and the springs run in the game's 60 Hz steps, so a slower frame takes several.
  const int steps = static_cast<int>(clampf(std::round(seconds / kTick), 1.0f, 15.0f));
  const float dt = static_cast<float>(steps) * kTick;
  time_ += dt;
  if (time_ > 3600.0f) time_ -= 3600.0f;  // keeps the sines' arguments small
  alive_ = car.valid;
  if (!car.valid) {
    speed_ = 0.0f;
    for (int s = 0; s < steps; ++s) step_springs(kTick);
    return;
  }
  speed_ = car.speed < 0.0f ? -car.speed : car.speed;
  const float moving = clampf((speed_ - 4.0f) / 7.0f, 0.0f, 1.0f);  // no kick below ~15 km/h, full by ~40 km/h

  // the engine: the rpm smoothed, how fast it rises, the pedal, the limiter
  const float rpm_now = car.rpm > 0.0f ? car.rpm : 0.0f;
  if (!rpm_seen_) {
    rpm_seen_ = true;
    rpm_ = rpm_now;
  }
  const float rpm_before = rpm_;
  rpm_ += (rpm_now - rpm_) * (1.0f - std::pow(0.65f, dt / kTick));
  rpm_peak_ = std::max(rpm_peak_, std::max(rpm_, car.limiter_rpm));
  const float rise = (rpm_ - rpm_before) / dt / 6000.0f;  // 1: 6000 rpm a second
  const float surge_target = clampf(rise, 0.0f, 1.0f);
  surge_ = surge_target > surge_ ? surge_target : surge_ * std::pow(0.94f, dt / kTick);
  throttle_ = clampf(car.throttle, 0.0f, 1.0f);
  limiter_ = car.limiter_rpm > 0.0f && rpm_now >= car.limiter_rpm * 0.985f && throttle_ > 0.9f;
  const float share = clampf(rpm_ / rpm_peak_, 0.0f, 1.0f);
  const float hz = 9.0f + 15.0f * share;
  phase_a_ = std::fmod(phase_a_ + kTwoPi * hz * dt, 1000.0f * kTwoPi);
  phase_b_ = std::fmod(phase_b_ + kTwoPi * hz * 1.37f * dt, 1000.0f * kTwoPi);

  // the bumps: each wheel's vertical force against its own average (about 0.3 s: the slow weight transfer of a corner is the
  // average's, a kerb or a bump is not)
  const float follow = 1.0f - std::pow(1.0f - 0.06f, dt / kTick);
  float total = 0.0f, base_total = 0.0f;
  for (int w = 0; w < 4; ++w) {
    const float force = car.wheel_load[w] > 0.0f ? car.wheel_load[w] : 0.0f;
    if (!base_seen_ || force > 3.0f * wheel_base_[w] + 1.0f) wheel_base_[w] = force;  // placed, or back from the air
    const float base = wheel_base_[w];
    total += force;
    base_total += base;
    const float dev = base > 1.0f ? (force - base) / base : 0.0f;
    const bool hot = dev > 0.35f || dev < -0.35f;
    if (hot && !wheel_hot_[w]) {
      const float over = dev > 0.0f ? dev - 0.35f : dev + 0.35f;
      const float front = w < 2 ? 1.0f : -1.0f;
      const float left = (w & 1) ? -1.0f : 1.0f;
      kick(clampf(over, -1.5f, 1.5f) * 1.2f * moving, 0.7f * front, 0.25f * left, 0.8f * left);
    }
    wheel_hot_[w] = hot;
    wheel_base_[w] += (force - base) * follow;
  }
  base_seen_ = true;
  // a landing: the wheels were off the ground a while, and the force is back
  const bool airborne = base_total > 1.0f && total < 0.2f * base_total;
  const float vertical = prev_seen_ && dt > 0.0f ? (car.height - prev_height_) / dt : 0.0f;
  if (airborne) {
    air_ticks_ += steps;
    if (-vertical > fall_speed_) fall_speed_ = -vertical;
  } else {
    if (air_ticks_ > 4) {
      const float by_time = static_cast<float>(air_ticks_) / 30.0f, by_fall = fall_speed_ / 6.0f;
      kick(1.6f * clampf(std::max(by_time, by_fall), 0.3f, 2.0f), 1.0f, 0.0f, 0.2f);
    }
    air_ticks_ = 0;
    fall_speed_ = 0.0f;
  }
  // a collision: the speed lost in one frame, far beyond what the brakes do
  if (prev_seen_ && prev_speed_ > 3.0f) {
    const float lost = (prev_speed_ - speed_) / dt;
    if (lost > kCrash) kick(clampf(lost / 400.0f, 0.5f, 1.5f), 0.6f, 0.8f, 1.0f);
  }
  prev_speed_ = speed_;
  prev_height_ = car.height;
  prev_seen_ = true;
  // a gear change (not a first sample)
  if (prev_gear_ >= 0 && car.gear != prev_gear_) kick(0.5f, 1.0f, 0.0f, 0.2f);
  prev_gear_ = car.gear;

  for (int s = 0; s < steps; ++s) step_springs(kTick);

  // The demand: what the driver is doing. Each part is 0 until its threshold and 1 at its full value (thresholds from the recorded demo
  // races: a straight at a steady speed has the steering under 0.04, the turn rate under 1, the wheel load side to side within 8 % and
  // the rpm climbing under 300 rpm a second; the rpm climbs 2000 and more in the low gears).
  const float corner = clampf(levels.corner, 0.25f, 4.0f);
  Demand d = demand_;
  d.ramp = clampf((std::fabs(rise) - 0.05f) / 0.4f, 0.0f, 1.0f);
  d.steer = clampf((std::fabs(car.steering) * corner - 0.04f) / 0.12f, 0.0f, 1.0f);
  d.yaw = clampf((std::fabs(car.yaw_rate) * corner - 1.0f) / 6.0f, 0.0f, 1.0f);
  const float side = total > 1.0f ? std::fabs((car.wheel_load[0] + car.wheel_load[2]) - (car.wheel_load[1] + car.wheel_load[3])) / total : 0.0f;
  d.lateral = clampf((side * corner - 0.08f) / 0.2f, 0.0f, 1.0f);
  d.brake = clampf(car.brake, 0.0f, 1.0f) * 0.8f;
  d.event = clampf(std::sqrt(kick_pos_[0] * kick_pos_[0] + kick_pos_[1] * kick_pos_[1] + kick_pos_[2] * kick_pos_[2]) / 0.5f, 0.0f, 1.0f);
  const float want = std::max({d.ramp, d.steer, d.yaw, d.lateral, d.brake, d.event});
  // It wakes in about 0.15 s and calms in about 1 s (both scaled by the settling speed).
  const float speed = clampf(levels.settle_speed, 0.25f, 4.0f);
  const float tau = (want > d.demand ? 0.15f : 1.0f) / speed;
  d.demand += (want - d.demand) * (1.0f - std::exp(-dt / tau));
  demand_ = d;
}

void Shaker::eye_shares(const Levels &levels, float *sway, float *engine) const {
  const float settle = clampf(levels.settle, 0.0f, 1.0f), d = demand_.demand;
  *sway = (1.0f - settle) + settle * d;
  *engine = clampf(1.0f - std::min(1.0f, settle / 0.65f) * (1.0f - d), 0.0f, 1.0f);  // fully still when calm at 65 % and more
}

void Shaker::layers(const Levels &levels, bool cabin, float steady_sway[3], float steady_engine[3], float kicks[3]) const {
  const float ratio = std::min(1.0f, speed_ / kTopSpeed);
  const float growth = kSwayAtRest + (1.0f - kSwayAtRest) * ratio * ratio;  // ~ drag: v squared
  const float swell = 0.65f + 0.35f * std::sin(kTwoPi * 0.37f * time_);     // it comes and goes
  const float live = alive_ ? 1.0f : 0.0f;
  const float sway_amp = live * kSwayDegrees * levels.sway * growth * swell / 1.33f;
  const float share = clampf(rpm_ / rpm_peak_, 0.0f, 1.0f);
  const float engine_amp = live * kEngineDegrees * levels.engine * (0.25f + 0.75f * share) * (0.5f + 0.5f * throttle_) *
                           (1.0f + 1.5f * surge_) * (limiter_ ? 1.4f : 1.0f);
  if (!cabin) {
    steady_sway[0] = sway_amp * wobble(time_, 0.45f, 1.3f, 0.7f);
    steady_sway[1] = sway_amp * 0.5f * wobble(time_, 0.6f, 1.7f, 2.1f);
    steady_sway[2] = sway_amp * 0.8f * wobble(time_, 0.8f, 2.1f, 4.2f);
  } else {  // the body's sway is at other frequencies than the view's (the GT3 addon's)
    steady_sway[0] = sway_amp * wobble(time_, 0.55f, 1.1f, 1.3f);
    steady_sway[1] = sway_amp * 0.4f * wobble(time_, 0.7f, 1.5f, 3.4f);
    steady_sway[2] = sway_amp * wobble(time_, 0.4f, 1.9f, 5.6f);
  }
  steady_engine[0] = engine_amp * std::sin(phase_a_);
  steady_engine[1] = engine_amp * 0.3f * std::sin(phase_b_ * 0.7f);
  steady_engine[2] = engine_amp * 0.8f * std::sin(phase_b_ + 1.1f);
  for (int i = 0; i < 3; ++i) kicks[i] = levels.bumps * kick_pos_[i];
}

void Shaker::rotation(const Levels &levels, float out[3]) const {
  out[0] = out[1] = out[2] = 0.0f;
  if (!levels.enabled) return;
  float sway_share = 1.0f, engine_share = 1.0f;
  eye_shares(levels, &sway_share, &engine_share);
  float sway[3], engine[3], kicks[3];
  layers(levels, false, sway, engine, kicks);
  for (int i = 0; i < 3; ++i) out[i] = clampf((sway_share * sway[i] + engine_share * engine[i] + kicks[i]) * levels.head, -kMaxDegrees, kMaxDegrees);
}

void Shaker::cabin_rotation(const Levels &levels, float out[3]) const {
  out[0] = out[1] = out[2] = 0.0f;
  if (!levels.enabled || levels.cabin <= 0.0f) return;
  float sway_share = 1.0f, engine_share = 1.0f;
  eye_shares(levels, &sway_share, &engine_share);
  float sway[3], engine[3], kicks[3];
  layers(levels, true, sway, engine, kicks);
  // What the eye is spared goes to the car, and half of the kicks (the body moves under the view as well as the view with it).
  for (int i = 0; i < 3; ++i) {
    const float turn = (1.0f - sway_share) * sway[i] + (1.0f - engine_share) * engine[i] + kCabinKickShare * kicks[i];
    out[i] = clampf(turn * kCabinScale * levels.cabin * levels.head, -kMaxDegrees, kMaxDegrees);
  }
}

}  // namespace gt4::vr::shake
