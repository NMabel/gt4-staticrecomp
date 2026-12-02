// CTest native_vr_shake: the head shake's rules (vr_shake.hpp).
#include "vr_shake.hpp"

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

using namespace gt4::vr::shake;

float size(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

CarSample cruising() {
  CarSample c;
  c.valid = true;
  c.rpm = 6000.0f;
  c.limiter_rpm = 9000.0f;
  c.speed = 40.0f;
  c.throttle = 0.6f;
  c.gear = 4;
  for (float &w : c.wheel_load) w = 3500.0f;
  return c;
}

Levels all_on() {
  Levels l;
  l.enabled = true;
  return l;
}

// The largest shake over `frames` frames at 60 Hz.
float peak_after(Shaker &s, const CarSample &c, int frames, const Levels &levels) {
  float peak = 0.0f;
  for (int i = 0; i < frames; ++i) {
    s.tick(c, 1.0f / 60.0f);
    float r[3];
    s.rotation(levels, r);
    peak = std::fmax(peak, size(r));
  }
  return peak;
}

}  // namespace

int main() {
  {
    Shaker s;
    float r[3];
    Levels off;  // disabled
    for (int i = 0; i < 120; ++i) s.tick(cruising(), 1.0f / 60.0f);
    s.rotation(off, r);
    check(r[0] == 0.0f && r[1] == 0.0f && r[2] == 0.0f, "a disabled shake is exactly zero");
  }
  {
    Shaker s;
    const float peak = peak_after(s, cruising(), 600, all_on());
    check(peak > 0.02f && peak < 1.0f, "steady driving gives a small, living shake (sway and engine)");
  }
  {
    Shaker slow_s, fast_s;
    CarSample slow = cruising(), fast = cruising();
    slow.speed = 2.0f;
    slow.rpm = fast.rpm = 3000.0f;
    fast.speed = 80.0f;
    Levels sway_only = all_on();
    sway_only.engine = 0.0f;
    sway_only.bumps = 0.0f;
    const float at_rest = peak_after(slow_s, slow, 600, sway_only), at_speed = peak_after(fast_s, fast, 600, sway_only);
    check(at_speed > 3.0f * at_rest, "the sway grows with the speed");
  }
  {
    Shaker s;
    Levels bumps_only = all_on();
    bumps_only.sway = 0.0f;
    bumps_only.engine = 0.0f;
    peak_after(s, cruising(), 120, bumps_only);
    CarSample crash = cruising();
    crash.speed = 3.0f;  // 37 m/s lost in one frame
    s.tick(crash, 1.0f / 60.0f);
    float peak = peak_after(s, crash, 30, bumps_only);
    check(peak > 0.3f, "a collision (the speed lost at once) kicks the view");
    Shaker brake;
    peak_after(brake, cruising(), 120, bumps_only);
    CarSample braking = cruising();
    float strongest = 0.0f;
    for (int i = 0; i < 90; ++i) {
      braking.speed -= 0.15f;  // 9 m/s^2: hard braking
      brake.tick(braking, 1.0f / 60.0f);
      float r[3];
      brake.rotation(bumps_only, r);
      strongest = std::fmax(strongest, size(r));
    }
    check(strongest < 0.05f, "hard braking is not a collision");
  }
  {
    Shaker s;
    Levels bumps_only = all_on();
    bumps_only.sway = 0.0f;
    bumps_only.engine = 0.0f;
    peak_after(s, cruising(), 120, bumps_only);
    CarSample kerb = cruising();
    kerb.wheel_load[0] = 6500.0f;  // a wheel's force far above its own average
    s.tick(kerb, 1.0f / 60.0f);
    const float peak = peak_after(s, kerb, 20, bumps_only);
    check(peak > 0.05f, "a kerb (a wheel's force leaving its average) kicks the view");
  }
  {
    Shaker s;
    Levels bumps_only = all_on();
    bumps_only.sway = 0.0f;
    bumps_only.engine = 0.0f;
    peak_after(s, cruising(), 120, bumps_only);
    CarSample air = cruising();
    for (float &w : air.wheel_load) w = 0.0f;
    peak_after(s, air, 20, bumps_only);
    const float landing = peak_after(s, cruising(), 30, bumps_only);
    check(landing > 0.5f, "a landing after the wheels were in the air kicks the view");
  }
  {
    Shaker s;
    Levels bumps_only = all_on();
    bumps_only.sway = 0.0f;
    bumps_only.engine = 0.0f;
    peak_after(s, cruising(), 120, bumps_only);
    CarSample up = cruising();
    up.gear = 5;
    s.tick(up, 1.0f / 60.0f);
    check(peak_after(s, up, 20, bumps_only) > 0.1f, "a gear change kicks the view");
  }
  {
    Shaker s;
    CarSample low = cruising(), limiter = cruising();
    low.rpm = 7000.0f;
    limiter.rpm = 9050.0f;  // at the car's own shift point with the pedal down
    limiter.throttle = 1.0f;
    low.throttle = 1.0f;
    Levels engine_only = all_on();
    engine_only.sway = 0.0f;
    engine_only.bumps = 0.0f;
    Shaker a, b;
    check(peak_after(b, limiter, 300, engine_only) > peak_after(a, low, 300, engine_only), "the engine buzz is stronger on the limiter");
  }
  {
    Shaker s;
    Levels big = all_on();
    big.head = kMaxLevel;
    big.sway = big.engine = big.bumps = kMaxLevel;
    CarSample crash = cruising();
    peak_after(s, crash, 60, big);
    crash.speed = 0.0f;
    float worst = 0.0f;
    for (int i = 0; i < 120; ++i) {
      s.tick(crash, 1.0f / 60.0f);
      float r[3];
      s.rotation(big, r);
      for (int k = 0; k < 3; ++k) worst = std::fmax(worst, std::fabs(r[k]));
    }
    check(worst <= kMaxDegrees + 1e-4f, "an axis never goes past 3 degrees");
  }
  {
    Shaker s;
    CarSample gone;  // no car
    for (int i = 0; i < 300; ++i) s.tick(cruising(), 1.0f / 60.0f);
    float r[3];
    for (int i = 0; i < 600; ++i) s.tick(gone, 1.0f / 60.0f);
    s.rotation(all_on(), r);
    check(size(r) < 0.05f, "without a car the shake dies away");
  }
  {
    Shaker half, full;
    const float h = peak_after(half, cruising(), 300, [] { Levels l = all_on(); l.head = 0.5f; return l; }());
    const float f = peak_after(full, cruising(), 300, all_on());
    check(std::fabs(h - 0.5f * f) < 1e-3f, "the head strength scales the whole shake");
  }
  {
    // Settling: on a long straight at a steady speed the eye is spared (the engine fully still), a corner, hard acceleration in a low
    // gear, braking and a kerb wake it.
    Levels settle = all_on();
    settle.settle = 0.65f;
    Shaker calm;
    CarSample straight = cruising();  // steady rpm, no steering, no turn
    float tail = 0.0f;
    for (int i = 0; i < 360; ++i) {
      calm.tick(straight, 1.0f / 60.0f, settle);
      float r[3];
      calm.rotation(settle, r);
      if (i >= 300) tail = std::fmax(tail, size(r));
    }
    float sway_share = 1.0f, engine_share = 1.0f;
    calm.eye_shares(settle, &sway_share, &engine_share);
    check(calm.demand().demand < 0.05f, "a straight at a steady speed has no demand");
    check(engine_share < 0.01f, "the engine buzz is fully still on a straight at 65 % settling");
    check(std::fabs(sway_share - 0.35f) < 0.03f, "the road sway keeps the share settling leaves (35 %)");
    Shaker off;  // the same drive without settling
    float unsettled = 0.0f;
    for (int i = 0; i < 360; ++i) {
      off.tick(straight, 1.0f / 60.0f);
      float r[3];
      off.rotation(all_on(), r);
      if (i >= 300) unsettled = std::fmax(unsettled, size(r));
    }
    check(tail < 0.5f * unsettled, "settling takes the steady shake off the eye on a straight");

    CarSample bend = straight;
    bend.steering = 0.2f;
    bend.yaw_rate = 8.0f;
    bend.wheel_load[0] = bend.wheel_load[2] = 4800.0f;
    bend.wheel_load[1] = bend.wheel_load[3] = 2600.0f;
    for (int i = 0; i < 30; ++i) calm.tick(bend, 1.0f / 60.0f, settle);
    check(calm.demand().demand > 0.8f, "a corner wakes the eye in a moment");
    calm.eye_shares(settle, &sway_share, &engine_share);
    check(engine_share > 0.8f && sway_share > 0.8f, "and gives the steady layers back");
    for (int i = 0; i < 360; ++i) calm.tick(straight, 1.0f / 60.0f, settle);
    check(calm.demand().demand < 0.1f, "it calms again on the next straight");

    Shaker launch;
    CarSample pull = straight;
    for (int i = 0; i < 90; ++i) launch.tick(straight, 1.0f / 60.0f, settle);
    for (int i = 0; i < 20; ++i) {
      pull.rpm += 70.0f;  // 4200 rpm a second: the low gears
      launch.tick(pull, 1.0f / 60.0f, settle);
    }
    check(launch.demand().ramp > 0.7f && launch.demand().demand > 0.5f, "a fast rpm climb (a low gear under power) is demand");
    Shaker slow;
    CarSample high = straight;
    for (int i = 0; i < 90; ++i) slow.tick(straight, 1.0f / 60.0f, settle);
    for (int i = 0; i < 120; ++i) {
      high.rpm += 4.0f;  // 240 rpm a second: a high gear
      slow.tick(high, 1.0f / 60.0f, settle);
    }
    check(slow.demand().ramp < 0.05f && slow.demand().demand < 0.1f, "a slow rpm climb (a high gear) is not demand");

    Shaker brake;
    CarSample stop = straight;
    for (int i = 0; i < 90; ++i) brake.tick(straight, 1.0f / 60.0f, settle);
    stop.brake = 1.0f;
    for (int i = 0; i < 30; ++i) brake.tick(stop, 1.0f / 60.0f, settle);
    check(brake.demand().demand > 0.5f, "braking is demand");

    Shaker sensitive, dull;
    Levels keen = settle, blunt = settle;
    keen.corner = 2.0f;
    blunt.corner = 0.5f;
    CarSample gentle = straight;
    gentle.yaw_rate = 2.5f;
    gentle.steering = 0.06f;
    for (int i = 0; i < 90; ++i) {
      sensitive.tick(gentle, 1.0f / 60.0f, keen);
      dull.tick(gentle, 1.0f / 60.0f, blunt);
    }
    check(sensitive.demand().demand > dull.demand().demand + 0.3f, "cornering sensitivity makes a gentle bend count sooner");

    Shaker quick, sluggish;
    Levels fast = settle, lazy = settle;
    fast.settle_speed = 2.0f;
    lazy.settle_speed = 0.5f;
    for (int i = 0; i < 30; ++i) {
      quick.tick(bend, 1.0f / 60.0f, fast);
      sluggish.tick(bend, 1.0f / 60.0f, lazy);
    }
    for (int i = 0; i < 90; ++i) {
      quick.tick(straight, 1.0f / 60.0f, fast);
      sluggish.tick(straight, 1.0f / 60.0f, lazy);
    }
    check(quick.demand().demand < sluggish.demand().demand, "a higher settle speed calms sooner");

    Shaker kerb_s;
    for (int i = 0; i < 120; ++i) kerb_s.tick(straight, 1.0f / 60.0f, settle);
    CarSample kerb = straight;
    kerb.wheel_load[0] = 7000.0f;
    kerb_s.tick(kerb, 1.0f / 60.0f, settle);
    for (int i = 0; i < 6; ++i) kerb_s.tick(kerb, 1.0f / 60.0f, settle);
    check(kerb_s.demand().demand > 0.3f, "a kerb wakes the eye");
  }
  {
    // The cabin shake: what the eye is spared goes to the car's body.
    Levels settle = all_on();
    settle.settle = 0.65f;
    Shaker s;
    CarSample straight = cruising();
    float cabin_peak = 0.0f, eye_peak = 0.0f;
    for (int i = 0; i < 480; ++i) {
      s.tick(straight, 1.0f / 60.0f, settle);
      float eye[3], body[3];
      s.rotation(settle, eye);
      s.cabin_rotation(settle, body);
      if (i >= 300) {
        cabin_peak = std::fmax(cabin_peak, size(body));
        eye_peak = std::fmax(eye_peak, size(eye));
      }
    }
    check(cabin_peak > 0.05f, "on a straight the car's body carries the shake the eye is spared");
    check(cabin_peak > eye_peak, "and it is more than the eye keeps (the body moves more than the view)");

    Shaker unsettled;
    Levels none = all_on();  // no settling: the eye keeps the whole steady shake
    for (int i = 0; i < 480; ++i) unsettled.tick(straight, 1.0f / 60.0f, none);
    float body[3];
    unsettled.cabin_rotation(none, body);
    check(size(body) < 1e-3f, "without settling the steady layers stay with the eye: the car does not move");

    Levels off = settle;
    off.cabin = 0.0f;
    s.cabin_rotation(off, body);
    check(body[0] == 0.0f && body[1] == 0.0f && body[2] == 0.0f, "a cabin strength of 0 is exactly zero");
    Levels no_head = settle;
    no_head.head = 0.0f;
    s.cabin_rotation(no_head, body);
    check(size(body) == 0.0f, "the whole shake strength scales the cabin too");
    Levels big = settle;
    big.cabin = kMaxLevel;
    big.head = kMaxLevel;
    big.sway = big.engine = big.bumps = kMaxLevel;
    float worst = 0.0f;
    for (int i = 0; i < 120; ++i) {
      CarSample crash = cruising();
      crash.speed = i < 10 ? 40.0f : 0.0f;
      s.tick(crash, 1.0f / 60.0f, big);
      s.cabin_rotation(big, body);
      for (int k = 0; k < 3; ++k) worst = std::fmax(worst, std::fabs(body[k]));
    }
    check(worst <= kMaxDegrees + 1e-4f, "the car's turn never goes past 3 degrees");
  }
  if (failures == 0) std::printf("native_vr_shake: all checks passed\n");
  return failures == 0 ? 0 : 1;
}
