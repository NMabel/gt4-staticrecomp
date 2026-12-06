// PC VR: the calls scripts/camera360_units.py adds to the Spec II race scene pass (vr_camera.hpp).
//
// Part of every game executable: the translated units call them whatever the build. Without the OpenXR bridge
// (GT4_OPENXR_SDK unset) they do nothing; with it they return at once unless VR wants a head-tracked picture.
#include "vr_camera.hpp"
#include "vr_shake.hpp"
#include "../hw_gs/core2/core2_tuning.hpp"

#include <ps2/cpu.hpp>
#include <ps2/generated.hpp>
#include "../gs_stream/gs_stream_sink.hpp"
#include <ps2/memory.hpp>

#ifdef GT4_VR_OPENXR
#include "../display_aspect.hpp"
#include "../game_target.hpp"
#include "vr_openxr.hpp"
#include "vr_settings.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#endif

namespace gt4::vr_camera {

#ifdef GT4_VR_OPENXR
namespace {

namespace cam = gt4::vr::camera;

// Spec II addresses (research 2026-11-24, docs/VR.md; Confirmed in the derived ELF and the translated unit_003A).
struct Addresses {
  std::uint32_t projection_return = 0;   // jal multMatrix at 0x001EB1F8
  std::uint32_t view_return = 0;         // jal scene draw at 0x001EB234
  std::uint32_t active_index = 0;        // manager + this = index of the active camera record
  std::uint32_t record_stride = 0;       // camera records
  std::uint32_t record_camera = 0;       // record + this = the camera object
  std::uint32_t onboard_vtable = 0;      // CameraSys::CameraOnBoard
  std::uint32_t mount_offset = 0;        // camera + this = mount (Spec II: 6 bonnet, 7 roof, 18 cockpit, 20 raised)
  std::uint32_t projection_x_scale = 0;  // camera + this, + 4, + 8: the projection scales x, y, depth (fov_adjust.hpp)
};

constexpr Addresses kSpec2{0x001EB200u, 0x001EB23Cu, 0xA4Cu, 0x1B4u, 0x154u, 0x006B5728u, 0x184u, 0x1Cu};

const Addresses *addresses() {
  return ::gt4::target::kActiveId == ::gt4::target::Id::spec2 ? &kSpec2 : nullptr;
}

float as_float(std::uint32_t bits) { return std::bit_cast<float>(bits); }

cam::Matrix read_current_matrix(const ps2::Cpu &c) {
  cam::Matrix m{};
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) m[j][i] = as_float(c.vu0.vf[28 + j].w[i]);
  return m;
}

void write_current_matrix(ps2::Cpu &c, const cam::Matrix &m) {
  for (int j = 0; j < 4; ++j)
    for (int i = 0; i < 4; ++i) c.vu0.vf[28 + j].w[i] = std::bit_cast<std::uint32_t>(m[j][i]);
}

// The in-car camera mounts (Spec II: 6 bonnet, 7 roof, 18 cockpit, 20 raised); 0 and 1 are the chase views.
bool in_car_mount(std::uint32_t mount) { return mount == 6 || mount == 7 || mount == 18 || mount == 20; }

// The active race camera when it is an on-board camera (0 otherwise). `manager` = s3 at both call sites.
std::uint32_t onboard_camera(const Addresses &a, std::uint32_t manager, std::uint32_t &mount, bool any_mount = false) {
  if (manager == 0 || manager >= ps2::kRamSize) return 0;
  const std::uint32_t index = ps2::ld32(manager + a.active_index);
  if (index > 8) return 0;  // two players, a few records: anything else is not a race camera manager
  const std::uint32_t camera = ps2::ld32(manager + index * a.record_stride + a.record_camera);
  if (camera == 0 || camera >= ps2::kRamSize || ps2::ld32(camera) != a.onboard_vtable) return 0;
  mount = ps2::ld32(camera + a.mount_offset);
  // The chase views (mounts 0 and 1) are CameraOnBoard objects too (first headset test, 2026-11-24). With the F2 menu's "Other
  // race cameras" on 3D (the default, owner 2026-12-05) every mount is head-tracked; on 2D only the in-car ones, the chase views
  // stay on the virtual screen.
  if (!any_mount && !gt4::vr::all_cameras_3d() && !in_car_mount(mount)) return 0;
  return camera;
}

// The head pose this frame is drawn with: taken at the projection hook, used again by the view hook.
gt4::vr::HeadPose g_frame_head;
bool g_frame_head_taken = false;

// --- Dual stereo spike (docs/VR.md): GT4_VR_SPIKE_DUAL=1 renders the race a second time per game frame, with the camera
// 32 mm to the left for the game's own pass and 32 mm to the right for the extra one, and logs what it costs. No headset
// and no OpenXR: it exists to find out whether the render half can run twice per update (frame sheets and the race clock
// are compared against a run without it).
bool spike_enabled() {
  static const bool on = [] { const char *v = std::getenv("GT4_VR_SPIKE_DUAL"); return v && (*v == '1' || *v == '2' || *v == '3' || *v == '4'); }();
  return on;
}
// GT4_VR_SPIKE_DUAL=4: the extra pass is only the main 3D scene pass (0x001EB0F8), run again from render_world with the same
// arguments: no HUD, no post effects, no environment map.
bool spike_world_pass() {
  static const bool on = [] { const char *v = std::getenv("GT4_VR_SPIKE_DUAL"); return v && *v == '4'; }();
  return on;
}
// GT4_VR_SPIKE_DUAL=3: as 1, with the first pass's DMA chain closed, kicked and marked in the GS stream before the second pass.
bool spike_marker() {
  static const bool on = [] { const char *v = std::getenv("GT4_VR_SPIKE_DUAL"); return v && *v == '3'; }();
  return on;
}
// GT4_VR_SPIKE_DUAL=2: no extra pass, only the packet buffer words once a frame (the baseline of the buffer's use).
bool spike_probe_only() {
  static const bool on = [] { const char *v = std::getenv("GT4_VR_SPIKE_DUAL"); return v && *v == '2'; }();
  return on;
}
int g_spike_pass = 0;               // 0 = the game's own pass, 1 = the extra one
// Dual stereo (GT4_VR_STEREO=dual, docs/VR.md): per frame, before the game's own scene pass, three more scene passes draw only the
// cars (the cockpit and every car: the race object's other switches off) from the centre, the left eye and the right eye. The head
// is read once and kept for all four passes of the frame.
int g_eye_pass = 0;                 // 0 = the game's own pass, 1 centre, 2 left eye, 3 right eye (a near-layer pass)
bool g_head_locked = false;         // the frame's head pose is fixed (g_locked_head)
gt4::vr::HeadPose g_locked_head;
gt4::vr::HeadPose g_frame_head_centre;  // the frame's head before an eye offset (the picture's pose)
std::uint32_t g_frame_number = 0;       // the last stereo frame number announced in the GS stream (HeadPose::frame_id)
std::uint32_t g_announced_frame = 0;    // this frame's number until its pose is queued (0: this frame announced nothing)

// Full eyes (every mode but cars only): each eye gets its own full render.
// The eye rendering is the F2 menu's (OPTIMIZATIONS, live; GT4_VR_EYE_RENDER or the older switches below choose its start).
bool full_eyes_wanted() { return gt4::vr::eye_render() != gt4::vr::EyeRender::cars_only; }

// Left from game: the game's own pass is the left eye (taken before its brightening draw) and only the right eye is an extra pass.
// Full: a centre cars pass and two eye passes (the verified mode).
bool real_left_wanted() { return gt4::vr::eye_render() == gt4::vr::EyeRender::left_from_game; }
// Alternate eyes: no extra pass at all; the game's own pass draws the left eye in one frame and the
// right eye in the next. Each eye's picture keeps the head pose it was drawn with, so a turn stays right; each eye updates at half
// the frame rate. For 60 frames per second at about the cost of mono.
bool alternate_wanted() { return gt4::vr::eye_render() == gt4::vr::EyeRender::alternate; }
// Single-pass stereo: no extra pass; the game's own pass is the left eye and CoreGS draws its scene again for the right eye.
bool single_pass_wanted() { return gt4::vr::eye_render() == gt4::vr::EyeRender::single_pass; }
bool g_alternate_right = false;     // alternate eyes: this frame's own pass draws the right eye
bool g_onboard_seen = false;        // the game's own pass of the frame before drew an on-board camera
std::uint32_t g_race_object = 0;    // the race object (r17 in the scene pass)
// The race object's render switches (v2.00 0xE33C / 0xE340 / 0xE344, +0xB0 in Spec II; the scene pass reads them): the track,
// the sky and background, the lens flares. 0xE3E8 (v2.00 0xE338) is the cars.
constexpr std::uint32_t kSwitchCourse = 0xE3ECu, kSwitchBackground = 0xE3F0u, kSwitchFlares = 0xE3F4u, kSwitchCars = 0xE3E8u;
bool g_spike_scene_seen = false;    // this frame's pass drew an on-board cockpit scene
constexpr std::uint32_t kRenderList = 0x0065FD68u;      // Spec II: the render functor list (0x00660000 - 664)
constexpr std::uint32_t kRenderEachFunction = 0x00100798u;  // forEach(list, render functor), called by 0x00100CA8
// PGL's packet buffer state in the scratchpad (0x70002000 + 496..508, set by 0x0059E220): base, size, write pointer, end.
constexpr std::uint32_t kPglBase = 0x700021F0u, kPglSize = 0x700021F4u, kPglWrite = 0x700021F8u;
constexpr std::uint32_t kDmaWait = 0x00353B90u;     // waits for DMA channels 1 and 2 (called by the loop at 0x00100F78)
constexpr std::uint32_t kChainClose = 0x0059E4C8u;  // ends the packet chain and kicks it (the flip's first step)
constexpr std::uint32_t kChainOpen = 0x00353B48u;   // the loop's top: swaps the packet buffers and opens the next chain
constexpr std::uint32_t kDmaWaitReturn = 0x00100F80u;   // r31 the main loop sets for the DMA wait call
constexpr std::uint32_t kWorldPass = 0x001EB0F8u;         // the main 3D scene pass
constexpr std::uint32_t kAfterWorldPassCall = 0x001EA444u;  // render_world's label after its call of the scene pass
constexpr std::uint32_t kBeforeUnlockCall = 0x00100F80u; // the label of the PGL unlock call (hook 2)
constexpr std::uint32_t kUnlockReturn = 0x00100F88u;     // r31 the main loop sets for the unlock call       // r31 the main loop sets for the DMA wait call
constexpr std::uint32_t kBeforeDmaWaitCall = 0x00100F78u;   // the main loop's label of the DMA wait call (after update + render)

// Calls a guest function from a hook: `resume` is the label the function returns to. False when it did not come back there
// (a thread switch unwound the call, which the budget set by the callers keeps from happening).
bool guest_call(ps2::Cpu &c, std::uint32_t function, std::uint32_t resume) {
  c.r[31].sd[0] = static_cast<std::int32_t>(resume);
  c.pc = function;
  ps2::call(c, function, 4u);
  return c.pc == resume;
}

bool g_extra_in_flight = false;  // an extra pass was cut short; the hook runs again where it resumes
bool g_chain_closed = false;     // mode 3: the first pass's chain was closed this frame

// The unit's own return register comes back and the flag clears when a cut-short extra pass has finished and resumed here.
bool finish_in_flight(ps2::Cpu &c, std::uint32_t r31_after) {
  if (!g_extra_in_flight) return false;
  g_extra_in_flight = false;
  g_spike_pass = 0;
  c.r[31].sd[0] = static_cast<std::int32_t>(r31_after);
  return true;
}

// Runs the game's render half once more. It is free in guest time: the budget no thread switch can use up, and the game's own
// comes back after (the game would otherwise fall behind its frame, as a real PS2 does). True: the call was cut short and the
// main loop must return at once; the game's scheduler finishes the pass and resumes at `resume`.
bool run_extra_pass(ps2::Cpu &c, std::uint32_t resume, std::uint32_t r31_after) {
  static std::uint64_t passes = 0, unwinds = 0;
  static double microseconds = 0.0;
  const auto start = std::chrono::steady_clock::now();
  const std::int32_t saved_budget = c.budget;
  c.budget = 0x3FFFFFFF;
  g_spike_pass = 1;
  c.r[4].d[0] = kRenderList;
  // GT4_VR_SPIKE_CARS_ONLY=1: the extra pass leaves out the track, the sky and the flares (the game's own switches).
  // GT4_VR_SPIKE_OFF=<mask>: bit 0 the track, bit 1 the sky and background, bit 2 the lens flares, bit 3 the cars (to find out
  // what the extra pass's draws are made of); GT4_VR_SPIKE_CARS_ONLY=1 is the mask 7.
  static const unsigned off_mask = [] {
    if (const char *m = std::getenv("GT4_VR_SPIKE_OFF")) return static_cast<unsigned>(std::strtoul(m, nullptr, 0));
    const char *v = std::getenv("GT4_VR_SPIKE_CARS_ONLY");
    return v && *v == '1' ? 7u : 0u;
  }();
  const bool cars_only = off_mask != 0;
  std::uint32_t saved_switches[4] = {};
  const std::uint32_t switch_offsets[4] = {kSwitchCourse, kSwitchBackground, kSwitchFlares, kSwitchCars};
  if (cars_only && g_race_object != 0) {
    for (int i = 0; i < 4; ++i) {
      if (!(off_mask & (1u << i))) continue;
      saved_switches[i] = ps2::ld32(g_race_object + switch_offsets[i]);
      ps2::st32(g_race_object + switch_offsets[i], 0u);
    }
  }
  const bool done = guest_call(c, kRenderEachFunction, resume);
  if (cars_only && g_race_object != 0) {
    for (int i = 0; i < 4; ++i) {
      if (off_mask & (1u << i)) ps2::st32(g_race_object + switch_offsets[i], saved_switches[i]);
    }
  }
  if (!done) {
    ++unwinds;
    g_extra_in_flight = true;
    if (unwinds <= 3) std::fprintf(stderr, "[vr] spike: the extra render pass was interrupted (pc 0x%08X)\n", c.pc);
    return true;
  }
  g_spike_pass = 0;
  c.budget = saved_budget;
  c.r[31].sd[0] = static_cast<std::int32_t>(r31_after);  // the unit set it just before the hook; the pass left its own
  microseconds += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
  if (++passes % 120 == 0) {
    std::fprintf(stderr, "[vr] spike: %llu extra render passes, %.0f us each on average, %llu interrupted\n",
                 static_cast<unsigned long long>(passes), microseconds / static_cast<double>(passes),
                 static_cast<unsigned long long>(unwinds));
  }
  return false;
}

// GT4_VR_SPIKE_OFF=<mask>: bit 0 the track, bit 1 the sky and background, bit 2 the lens flares, bit 3 the cars (the race object's
// own render switches), off for the extra pass. GT4_VR_SPIKE_CARS_ONLY=1 is the mask 7.
unsigned spike_off_mask() {
  static const unsigned mask = [] {
    if (const char *m = std::getenv("GT4_VR_SPIKE_OFF")) return static_cast<unsigned>(std::strtoul(m, nullptr, 0));
    const char *v = std::getenv("GT4_VR_SPIKE_CARS_ONLY");
    return v && *v == '1' ? 7u : 0u;
  }();
  return mask;
}

// ---- Car probe (diagnostic research for the VR camera shake, 2026-11-26) ----
// On only when a file named car-probe.on sits beside vr.ini (GT4_VR_CONFIG_FILE). It finds the player's car object (the
// HUD's: Spec II 0x001C35D8 reads rpm = (int)f32@+0x754 through 0x00213BC8, gear = u8@+0x644, speed = f32@+0x6E4) through
// the on-board camera or the race object, then appends one record per game frame to car-probe.bin beside vr.ini: the car
// object's first 0x2000 bytes and 0x400 bytes of each RAM block the car points to (the list frozen at the first record,
// written to car-probe.txt). Reads guest RAM only; stops after kProbeMaxRecords records.
struct CarProbe {
  bool checked = false, on = false;
  std::FILE *bin = nullptr, *txt = nullptr;
  std::uint32_t car = 0;
  std::vector<std::uint32_t> blocks;
  std::uint32_t records = 0, last_tick = 0xFFFFFFFFu;
};
CarProbe g_probe;
constexpr std::uint32_t kProbeCarBytes = 0x2000, kProbeBlockBytes = 0x400, kProbeMaxBlocks = 64;
constexpr std::uint32_t kProbeMaxRecords = 60 * 60 * 5;  // five minutes at 60 frames a second

bool ram_pointer(std::uint32_t p, std::uint32_t room) { return p >= 0x100000u && p < ps2::kRamSize - room && (p & 3u) == 0; }

bool looks_like_car(std::uint32_t p) {
  if (!ram_pointer(p, kProbeCarBytes)) return false;
  const float rpm = as_float(ps2::ld32(p + 0x754));
  const float speed = as_float(ps2::ld32(p + 0x6E4));
  const float boost = as_float(ps2::ld32(p + 0x62C));
  const float pedal_a = as_float(ps2::ld32(p + 0x5AC)), pedal_b = as_float(ps2::ld32(p + 0x5B0));
  const std::uint32_t gear = ps2::ld8(p + 0x644);
  const auto plain = [](float v) { return v == 0.0f || std::isnormal(v); };
  const auto unit = [&](float v) { return plain(v) && v >= -0.01f && v <= 1.01f; };
  return std::isnormal(rpm) && rpm >= 200.0f && rpm <= 25000.0f && plain(speed) && std::fabs(speed) < 2000.0f &&
         plain(boost) && std::fabs(boost) < 100.0f && unit(pedal_a) && unit(pedal_b) && gear <= 7;
}

// The HUD's chain (Spec II 0x001C3A54..0x001C3A74): race +0x60 -> +8 = the entries; entry[player] +0x18 = the car.
std::uint32_t car_of_race(std::uint32_t race, std::uint32_t player) {
  if (!ram_pointer(race, 0x100)) return 0;
  const std::uint32_t list = ps2::ld32(race + 0x60);
  if (!ram_pointer(list, 0x10)) return 0;
  const std::uint32_t entries = ps2::ld32(list + 8);
  if (!ram_pointer(entries, 0x40)) return 0;
  const std::uint32_t entry = ps2::ld32(entries + player * 4);
  if (!ram_pointer(entry, 0x20)) return 0;
  const std::uint32_t car = ps2::ld32(entry + 0x18);
  return looks_like_car(car) ? car : 0;
}

// ---- The head shake (vr_shake.hpp) ----
// The player's car of an on-board camera: camera +0x190 -> +0x18 (research 2026-11-26: the same chain as race +0xA0 and manager
// +0x20), and the fields of Spec II's car class (work/research/spec2-car-telemetry.md), the same for every car.
std::uint32_t car_of_camera(std::uint32_t camera) {
  if (!ram_pointer(camera, 0x200)) return 0;
  const std::uint32_t holder = ps2::ld32(camera + 0x190);
  if (!ram_pointer(holder, 0x40)) return 0;
  const std::uint32_t car = ps2::ld32(holder + 0x18);
  return looks_like_car(car) ? car : 0;
}

gt4::vr::shake::CarSample read_car_sample(std::uint32_t car) {
  gt4::vr::shake::CarSample c;
  c.valid = true;
  c.rpm = as_float(ps2::ld32(car + 0x754));
  c.speed = as_float(ps2::ld32(car + 0x6E4));
  c.throttle = as_float(ps2::ld32(car + 0x5AC));
  c.gear = ps2::ld8(car + 0x644);
  for (int i = 0; i < 4; ++i) c.wheel_load[i] = as_float(ps2::ld32(car + 0x164 + static_cast<std::uint32_t>(i) * 0xF4 + 0x48));
  c.height = as_float(ps2::ld32(car + 0x8F8));
  c.steering = as_float(ps2::ld32(car + 0x580));
  c.yaw_rate = as_float(ps2::ld32(car + 0x684));
  c.brake = as_float(ps2::ld32(car + 0x5B0));
  const std::uint32_t spec = ps2::ld32(car + 0x10);
  if (ram_pointer(spec, 0x1100)) c.limiter_rpm = static_cast<float>(ps2::ld8(spec + 0x10C0)) * 100.0f;
  return c;
}

gt4::vr::shake::Shaker g_shaker;
float g_shake_degrees[3] = {};
std::uint32_t g_shake_car = 0;
bool g_shake_was_on = false;
std::chrono::steady_clock::time_point g_shake_time;

// Once per frame (the game's own pass): the car's state moves the shake on by the time since the last frame.
void shake_frame(std::uint32_t camera, const gt4::vr::ShakeLevels &levels) {
  g_shake_degrees[0] = g_shake_degrees[1] = g_shake_degrees[2] = 0.0f;
  if (!levels.on) {
    g_shake_was_on = false;
    hwgs::core2::tuning::cabin_shake.store(0, std::memory_order_relaxed);
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const std::uint32_t car = car_of_camera(camera);
  if (!g_shake_was_on || car != g_shake_car) {
    g_shaker.reset();  // switched on, or another car: start from rest
    g_shake_time = now;
  }
  g_shake_was_on = true;
  g_shake_car = car;
  const float seconds = std::chrono::duration<float>(now - g_shake_time).count();
  g_shake_time = now;
  gt4::vr::shake::CarSample sample;  // no car: the shake dies away
  if (car != 0) sample = read_car_sample(car);
  gt4::vr::shake::Levels l;
  l.enabled = true;
  l.head = levels.head;
  l.sway = levels.sway;
  l.engine = levels.engine;
  l.bumps = levels.bumps;
  l.settle = levels.settle;
  l.settle_speed = levels.settle_speed;
  l.corner = levels.corner;
  l.cabin = levels.cabin;
  g_shaker.tick(sample, seconds, l);
  g_shaker.rotation(l, g_shake_degrees);
  // The car's body: what the eye is spared moves the car's vertices on the picture (CoreGS 2.0; core2_cabin.hpp).
  float cabin[3] = {};
  g_shaker.cabin_rotation(l, cabin);
  hwgs::core2::tuning::cabin_pitch_deg.store(cabin[0], std::memory_order_relaxed);
  hwgs::core2::tuning::cabin_yaw_deg.store(cabin[1], std::memory_order_relaxed);
  hwgs::core2::tuning::cabin_roll_deg.store(cabin[2], std::memory_order_relaxed);
  hwgs::core2::tuning::cabin_shake.store(levels.cabin > 0.0f ? 1 : 0, std::memory_order_relaxed);
  // Once a second: what the eye is spared and why (to check that a straight reads low and a corner high).
  static int frames = 0;
  if (car != 0 && ++frames % 60 == 0) {
    const gt4::vr::shake::Demand d = g_shaker.demand();
    float sway_share = 1.0f, engine_share = 1.0f;
    g_shaker.eye_shares(l, &sway_share, &engine_share);
    std::fprintf(stderr,
                 "[vr] shake: demand %.2f (ramp %.2f steer %.2f yaw %.2f lateral %.2f brake %.2f event %.2f) -> eye sway %.0f%% engine %.0f%%; "
                 "gear %d, %.0f rpm, %.0f km/h, steering %+.3f, turn rate %+.2f\n",
                 d.demand, d.ramp, d.steer, d.yaw, d.lateral, d.brake, d.event, sway_share * 100.0f, engine_share * 100.0f, sample.gear,
                 sample.rpm, sample.speed * 3.6f, sample.steering, sample.yaw_rate);
  }
}

// q = (shake turn) * q: the shake (pitch about x, yaw about y, roll about z, degrees) turns the view in the seat's frame.
void turn_by_shake(float q[4]) {
  const float k = 0.5f * 3.1415927f / 180.0f;
  const float sx = std::sin(g_shake_degrees[0] * k), cx = std::cos(g_shake_degrees[0] * k);
  const float sy = std::sin(g_shake_degrees[1] * k), cy = std::cos(g_shake_degrees[1] * k);
  const float sz = std::sin(g_shake_degrees[2] * k), cz = std::cos(g_shake_degrees[2] * k);
  // R = Rz * Ry * Rx as quaternions (x, y, z, w)
  const float yx[4] = {cy * sx, sy * cx, -sy * sx, cy * cx};
  // Hamilton product z * yx with z = (0, 0, sz, cz)
  const float s[4] = {cz * yx[0] - sz * yx[1], cz * yx[1] + sz * yx[0], cz * yx[2] + sz * yx[3], cz * yx[3] - sz * yx[2]};
  // q' = s * q
  const float a[4] = {q[0], q[1], q[2], q[3]};
  q[0] = s[3] * a[0] + s[0] * a[3] + s[1] * a[2] - s[2] * a[1];
  q[1] = s[3] * a[1] - s[0] * a[2] + s[1] * a[3] + s[2] * a[0];
  q[2] = s[3] * a[2] + s[0] * a[1] - s[1] * a[0] + s[2] * a[3];
  q[3] = s[3] * a[3] - s[0] * a[0] - s[1] * a[1] - s[2] * a[2];
}

// Every car-shaped object in RAM (rpm, speed, gear and pedals in range), at most `limit`.
std::vector<std::uint32_t> scan_cars(std::size_t limit) {
  std::vector<std::uint32_t> found;
  for (std::uint32_t p = 0x100000u; p < ps2::kRamSize - kProbeCarBytes && found.size() < limit; p += 4) {
    if (looks_like_car(p)) found.push_back(p);
  }
  return found;
}

// A path of up to three pointer hops from `from` to `target` (offsets below `span`), written into `path`.
bool path_to(std::uint32_t from, std::uint32_t target, int depth, std::uint32_t span, std::string &path) {
  if (!ram_pointer(from, span)) return false;
  for (std::uint32_t o = 0; o < span; o += 4) {
    const std::uint32_t q = ps2::ld32(from + o);
    char step[24];
    std::snprintf(step, sizeof step, " +0x%X", o);
    if (q == target) {
      path += step;
      return true;
    }
    if (depth > 1 && ram_pointer(q, 0x100) && path_to(q, target, depth - 1, 0x100, path)) {
      path.insert(0, step);
      return true;
    }
  }
  return false;
}

// Research (the cabin's draw calls): GT4_SCENE_SWITCH_FILE=<path>. While the file exists, its first number (hex or decimal) is a mask of the
// race object's scene switches to turn OFF in the game's own pass: bit 0 the track, bit 1 the sky and background, bit 2 the lens flares,
// bit 3 the cars (the switches the extra eye pass used, 2026-11-25). Removing the file restores them. Checked every 20 scene passes.
void scene_switch_diagnostic(std::uint32_t race_object) {
  static const char *const path = std::getenv("GT4_SCENE_SWITCH_FILE");
  if (path == nullptr || !ram_pointer(race_object, 0xE400u + 0x10u)) return;
  static const std::uint32_t offsets[4] = {kSwitchCourse, kSwitchBackground, kSwitchFlares, kSwitchCars};
  static std::uint32_t saved[4] = {};
  static bool held[4] = {};
  static std::uint64_t calls = 0;
  static unsigned mask = 0;
  if (calls++ % 20 == 0) {
    unsigned wanted = 0;
    if (std::FILE *f = std::fopen(path, "rb")) {
      char text[32] = {};
      std::fread(text, 1, sizeof text - 1, f);
      std::fclose(f);
      wanted = static_cast<unsigned>(std::strtoul(text, nullptr, 0)) & 0xFu;
    }
    if (wanted != mask) std::fprintf(stderr, "[vr] scene switches off: 0x%X (track 1, sky 2, flares 4, cars 8)\n", wanted);
    mask = wanted;
  }
  for (int i = 0; i < 4; ++i) {
    const std::uint32_t at = race_object + offsets[i];
    if ((mask & (1u << i)) != 0) {
      if (!held[i]) {
        saved[i] = ps2::ld32(at);
        held[i] = true;
      }
      ps2::st32(at, 0u);
    } else if (held[i]) {
      ps2::st32(at, saved[i]);
      held[i] = false;
    }
  }
}

void car_probe(const Addresses &a, std::uint32_t manager, std::uint32_t race_object) {
  CarProbe &p = g_probe;
  if (!p.checked) {
    p.checked = true;
    const char *config = std::getenv("GT4_VR_CONFIG_FILE");
    std::string dir = config ? config : "";
    const std::size_t slash = dir.find_last_of("/\\");
    dir = slash == std::string::npos ? std::string(".") : dir.substr(0, slash);
    if (std::FILE *marker = std::fopen((dir + "/car-probe.on").c_str(), "rb")) {
      std::fclose(marker);
      p.bin = std::fopen((dir + "/car-probe.bin").c_str(), "wb");
      p.txt = std::fopen((dir + "/car-probe.txt").c_str(), "w");
      p.on = p.bin != nullptr && p.txt != nullptr;
      std::fprintf(stderr, "[vr] car probe: %s (%s)\n", p.on ? "recording" : "could not open its files", dir.c_str());
    }
  }
  if (!p.on || p.records >= kProbeMaxRecords) return;
  static std::uint64_t passes = 0;
  if (++passes % 300 == 0) {
    std::fprintf(stderr, "[vr] car probe: pass %llu, race 0x%08X, chain car 0x%08X, car 0x%08X, %u records\n",
                 static_cast<unsigned long long>(passes), race_object, car_of_race(race_object, 0), p.car, p.records);
  }
  static std::uint64_t scan_pass = 0;
  static std::vector<std::uint32_t> previous;
  static std::vector<std::array<std::uint32_t, 2>> previous_values;
  static std::uint32_t moving_seen_at = 0;
  if (p.car == 0 || !looks_like_car(p.car) || p.records - moving_seen_at > 600) {
    // Find the cars by behaviour: car-shaped objects whose rpm or speed changed since the scan two seconds ago.
    if (++scan_pass % 120 != 0) {
      if (p.car == 0) return;
    } else {
      const std::vector<std::uint32_t> now = scan_cars(400000);
      std::vector<std::uint32_t> moving;
      for (std::size_t i = 0; i < previous.size(); ++i) {
        const std::uint32_t c = previous[i];
        if (std::find(now.begin(), now.end(), c) == now.end()) continue;
        if (ps2::ld32(c + 0x754) != previous_values[i][0] || ps2::ld32(c + 0x6E4) != previous_values[i][1]) moving.push_back(c);
      }
      previous = now;
      previous_values.clear();
      for (std::uint32_t c : now) previous_values.push_back({ps2::ld32(c + 0x754), ps2::ld32(c + 0x6E4)});
      std::fprintf(p.txt, "scan at pass %llu: %zu car-shaped, %zu moving\n", static_cast<unsigned long long>(scan_pass),
                   now.size(), moving.size());
      std::uint32_t mount = 0, chosen = 0;
      const std::uint32_t camera = onboard_camera(a, manager, mount, true);
      for (std::uint32_t c : moving) {
        std::string from_race, from_camera, from_manager;
        const bool by_race = path_to(race_object, c, 2, 0x20000, from_race);
        const bool by_camera = camera != 0 && path_to(camera, c, 2, 0x800, from_camera);
        const bool by_manager = path_to(manager, c, 2, 0x2000, from_manager);
        std::fprintf(p.txt, "  moving car 0x%08X rpm %.0f speed %.2f gear %u | race 0x%08X:%s | camera 0x%08X (mount %u):%s | "
                     "manager 0x%08X:%s\n", c, as_float(ps2::ld32(c + 0x754)), as_float(ps2::ld32(c + 0x6E4)), ps2::ld8(c + 0x644),
                     race_object, by_race ? from_race.c_str() : " -", camera, mount, by_camera ? from_camera.c_str() : " -",
                     manager, by_manager ? from_manager.c_str() : " -");
        if (by_camera && chosen == 0) chosen = c;
      }
      if (chosen == 0 && !moving.empty()) chosen = moving.front();
      std::fflush(p.txt);
      if (chosen != 0) moving_seen_at = p.records;
      if (chosen == 0 || chosen == p.car) {
        if (p.car == 0) return;
      } else {
        p.car = chosen;
        p.blocks.clear();
      }
    }
  }
  static std::uint32_t blocks_of = 0;
  if (blocks_of != p.car) {
    const std::uint32_t car = p.car;
    blocks_of = car;
    {
      p.blocks.clear();
      for (std::uint32_t o = 0; o < kProbeCarBytes && p.blocks.size() < kProbeMaxBlocks; o += 4) {
        const std::uint32_t q = ps2::ld32(car + o);
        if (!ram_pointer(q, kProbeBlockBytes) || (q >= car && q < car + kProbeCarBytes)) continue;
        if (std::find(p.blocks.begin(), p.blocks.end(), q) == p.blocks.end()) {
          p.blocks.push_back(q);
          std::fprintf(p.txt, "block %zu = car+0x%X -> 0x%08X\n", p.blocks.size() - 1, o, q);
        }
      }
      std::fprintf(p.txt, "car 0x%08X from record %u, %zu blocks\n", car, p.records, p.blocks.size());
      // The tachometer's numbers (Spec II 0x002310B8 on car +0x10): dial top u8 +0x10C0 x 100, red zone u8 +0x10C1 x 1000.
      const std::uint32_t spec = ps2::ld32(car + 0x10);
      if (ram_pointer(spec, 0x1100)) {
        std::fprintf(p.txt, "spec 0x%08X: +0x10C0 = %u (x100 rpm), +0x10C1 = %u (x1000 rpm)\n", spec, ps2::ld8(spec + 0x10C0),
                     ps2::ld8(spec + 0x10C1));
      }
      std::fflush(p.txt);
    }
  }
  // Skip a second pass of the same frame: the car's bytes have not changed since the last record.
  static std::vector<std::uint8_t> last;
  const std::uint8_t *car_bytes = ps2::g_ram + p.car;
  if (last.size() == kProbeCarBytes && std::memcmp(last.data(), car_bytes, kProbeCarBytes) == 0) return;
  last.assign(car_bytes, car_bytes + kProbeCarBytes);
  const std::uint32_t header[4] = {0x46524143u /* "CARF" */, p.records, p.car, static_cast<std::uint32_t>(p.blocks.size())};
  std::fwrite(header, sizeof header, 1, p.bin);
  std::fwrite(car_bytes, kProbeCarBytes, 1, p.bin);
  for (std::uint32_t b : p.blocks) {
    std::fwrite(&b, 4, 1, p.bin);
    std::fwrite(ps2::g_ram + b, kProbeBlockBytes, 1, p.bin);
  }
  if (++p.records % 600 == 0) {
    std::fflush(p.bin);
    std::fprintf(stderr, "[vr] car probe: %u records\n", p.records);
  }
  if (p.records == kProbeMaxRecords) {
    std::fclose(p.bin);
    p.bin = nullptr;
    p.on = false;
    std::fprintf(stderr, "[vr] car probe: done (%u records)\n", p.records);
  }
}

}  // namespace
#endif

void before_scene_projection_multiply(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  g_frame_head_taken = false;
  hwgs::core2::tuning::cockpit_view.store(0, std::memory_order_relaxed);  // set again below once this pass is a head-tracked cockpit
  const Addresses *a = addresses();
  if (a == nullptr || c.r[31].w[0] != a->projection_return) return;
  car_probe(*a, c.r[19].w[0], c.r[17].w[0]);
  scene_switch_diagnostic(c.r[17].w[0]);
  const bool spike = spike_enabled();
  if (!spike && !gt4::vr::immersive_wanted()) {
    if (g_eye_pass == 0) gt4::vr::note_scene_not_head_tracked();
    return;
  }
  std::uint32_t mount = 0;
  const std::uint32_t camera = onboard_camera(*a, c.r[19].w[0], mount, spike);
  if (camera == 0) {
    // Another camera (replay, chase, a menu scene): pictures without a pose of their own stop keeping the cockpit's last pose.
    if (g_eye_pass == 0 && !spike) gt4::vr::note_scene_not_head_tracked();
    return;
  }
  if (spike) {
    // The spike: a head that only sits 32 mm left (pass 0) or right (pass 1) of the camera, the game's own projection.
    g_frame_head = gt4::vr::HeadPose{};
    g_frame_head.valid = true;
    g_frame_head.position[0] = g_spike_pass == 0 ? -0.032f : 0.032f;
    g_frame_head_taken = true;
    g_spike_scene_seen = true;
    g_race_object = c.r[17].w[0];
    {
      static std::uint32_t last_mount = 0xFFFFFFFFu;
      static std::uint64_t calls = 0;
      ++calls;
      if (mount != last_mount) {
        last_mount = mount;
        std::fprintf(stderr, "[vr] spike: camera mount %u (scene pass call %llu)\n", mount, static_cast<unsigned long long>(calls));
      }
    }
    // GT4_VR_SPIKE_FAR=<metres>: the extra pass keeps only what is nearer than this (a far plane in the game's own
    // perspective: z' = -(f + n) / (f - n) z - 2 f n / (f - n), n = -P43 / 2), to see how much of the frame the GS then skips.
    static const float far_plane = [] { const char *v = std::getenv("GT4_VR_SPIKE_FAR"); return v ? static_cast<float>(std::atof(v)) : 0.0f; }();
    if (g_spike_pass == 1 && far_plane > 0.0f) {
      cam::Matrix m = read_current_matrix(c);
      const float n = -m[3][2] / 2.0f;
      static int announced = 0;
      if (announced++ < 3) std::fprintf(stderr, "[vr] spike: far plane %.1f m, projection P33 %.6f P43 %.6f (n %.4f)\n", far_plane, m[2][2], m[3][2], n);
      if (std::fabs(m[2][2] + 1.0f) < 1e-3f && n > 0.0f && far_plane > n) {
        m[2][2] = -(far_plane + n) / (far_plane - n);
        m[3][2] = -2.0f * far_plane * n / (far_plane - n);
        write_current_matrix(c, m);
      }
    }
    return;
  }
  gt4::vr::HeadPose head = g_head_locked ? g_locked_head : gt4::vr::current_head();
  if (!head.valid) return;
  if (g_eye_pass == 0) g_onboard_seen = true;
  g_frame_head_centre = head;  // the head itself: the pose the picture is shown with (each eye adds its half of the eye distance)
  // Left from game / alternate eyes: the game's own pass draws an eye.
  // Alternate eyes: the game's own pass draws this frame's eye.
  const bool real_is_eye = g_eye_pass == 0 && g_head_locked && (real_left_wanted() || alternate_wanted() || single_pass_wanted());
  const bool real_is_right = real_is_eye && alternate_wanted() && g_alternate_right;
  // The F2 menu's world scale: below 1 the world looks smaller, so the camera sees it with the body's movement (not the head's
  // turn about the neck) and the eye distance grown by 1 / scale. The picture is still shown with the real head pose.
  const float eye_factor = 1.0f / gt4::vr::world_scale();
  if (eye_factor != 1.0f) {
    cam::Head body;
    for (int i = 0; i < 4; ++i) body.orientation[i] = head.orientation[i];
    for (int i = 0; i < 3; ++i) body.position[i] = head.position[i];
    const cam::Head scaled = cam::scale_head(body, eye_factor);
    for (int i = 0; i < 3; ++i) head.position[i] = scaled.position[i];
  }
  {
    // The F2 menu's camera calibration of this camera (its seat moved in the camera's own axes; not scaled by the world scale).
    float offset[3];
    gt4::vr::camera_offset(mount, offset);
    for (int i = 0; i < 3; ++i) head.position[i] += offset[i];
  }
  {
    // The head shake: the game's camera is turned by the car's road, engine and bumps (the picture is still shown with the real
    // head pose, so the shake is part of the picture). Moved on once a frame, by the game's own pass.
    // In the car only: a chase view is not shaken by the car's road.
    gt4::vr::ShakeLevels shake = gt4::vr::shake_levels();
    if (!in_car_mount(mount)) shake.on = false;
    if (g_eye_pass == 0) shake_frame(camera, shake);
    if (shake.on) turn_by_shake(head.orientation);
  }
  if (g_eye_pass >= 2 || real_is_eye) {
    // A near-layer pass for one eye: the head's own position moved half the eye distance along the head's right axis.
    const float *q = head.orientation;
    const float side = (g_eye_pass == 2 || (real_is_eye && !real_is_right) ? -0.5f : 0.5f) * head.ipd * eye_factor;
    // (q * (1 0 0) * q^-1) * side: the first column of the rotation matrix of q.
    head.position[0] += side * (1.0f - 2.0f * (q[1] * q[1] + q[2] * q[2]));
    head.position[1] += side * (2.0f * (q[0] * q[1] + q[3] * q[2]));
    head.position[2] += side * (2.0f * (q[0] * q[2] - q[3] * q[1]));
  }
  // The game's vertical half-angle tangent: the scales the projection function stored (x = y = k, depth = k / t).
  const float y_scale = as_float(ps2::ld32(camera + a->projection_x_scale + 4));
  const float depth_scale = as_float(ps2::ld32(camera + a->projection_x_scale + 8));
  const float game_tan = depth_scale != 0.0f ? y_scale / depth_scale : 0.0f;
  const float ratio = static_cast<float>(gt4::display_aspect::race_projection_ratio());
  // The projection is a plain perspective one (headset test 2026-11-24: columns (a 0 0 0) (0 b 0 0) (0 0 -1 -1)
  // (0 0 -0.2 0), x = a x_e / -z_e): its x and y scales are 1 / tan of the half view. Set them to the headset's view
  // exactly, whatever the camera's own numbers were.
  const cam::Matrix before = read_current_matrix(c);
  cam::ProjectionFactors factors;
  if (before[0][0] > 0.0f && before[1][1] > 0.0f) {
    factors.x = 1.0f / (head.tan_right * before[0][0]);
    factors.y = 1.0f / (head.tan_up * before[1][1]);
  } else {
    factors = cam::projection_factors(game_tan, ratio > 0.0f ? ratio : 16.0f / 9.0f, head.tan_right, head.tan_up);
  }
  // The F2 menu's field-of-view correction (1 = none; a diagnosis knob: anything else no longer matches the headset).
  const float correction = gt4::vr::fov_correction();
  factors.x *= correction;
  factors.y *= correction;
  write_current_matrix(c, cam::scale_projection(before, factors.x, factors.y));
  g_frame_head = head;
  g_frame_head_taken = true;
  // The cockpit's extras (the forced rear-view mirror, the clear windows) stay in the car; a chase view is head-tracked without them.
  hwgs::core2::tuning::cockpit_view.store(in_car_mount(mount) ? 1 : 0, std::memory_order_relaxed);
  static std::uint32_t logged_mount = 0xFFFFFFFFu;
  static float logged_correction = 0.0f;
  if (mount != logged_mount || correction != logged_correction) {
    logged_mount = mount;
    logged_correction = correction;
    // Everything needed to check the field of view by hand: the camera's own numbers and the matrix as the game made it.
    const float fov_degrees = as_float(ps2::ld32(camera + 0xC));
    const float x_scale = as_float(ps2::ld32(camera + a->projection_x_scale));
    std::fprintf(stderr,
                 "[vr] on-board camera (mount %u): head-tracked; camera fov %.3f deg, scales x %.4f y %.4f depth %.4f "
                 "(game tan %.4f), race ratio %.4f, headset tan %.4f x %.4f, correction %.3f, projection factors x %.4f y %.4f\n"
                 "[vr]   game projection columns: (%.4f %.4f %.4f %.4f) (%.4f %.4f %.4f %.4f) (%.4f %.4f %.4f %.4f) (%.4f %.4f %.4f %.4f)\n",
                 mount, fov_degrees, x_scale, y_scale, depth_scale, game_tan, ratio, head.tan_right, head.tan_up, correction,
                 factors.x, factors.y, before[0][0], before[0][1], before[0][2], before[0][3], before[1][0], before[1][1],
                 before[1][2], before[1][3], before[2][0], before[2][1], before[2][2], before[2][3], before[3][0],
                 before[3][1], before[3][2], before[3][3]);
    std::fflush(stderr);
  }
#else
  (void)c;
#endif
}

#ifdef GT4_VR_OPENXR
// GT4_VR_TRACE=1: once a second, where the head is (relative to the seat, centimetres, degrees) and how far the game's
// camera is moved for it. For measuring the world scale and the head's displacement (docs/VR.md).
void trace_head(const gt4::vr::HeadPose &head, const cam::Matrix &view) {
  static const bool enabled = [] { const char *v = std::getenv("GT4_VR_TRACE"); return v && *v == '1'; }();
  static int frames = 0;
  if (!enabled || ++frames % 30 != 0) return;
  const float *q = head.orientation;
  const float yaw = std::atan2(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[1] * q[1] + q[0] * q[0])) * 57.29578f;
  const float pitch = std::asin(std::fmax(-1.0f, std::fmin(1.0f, 2.0f * (q[3] * q[0] - q[1] * q[2])))) * 57.29578f;
  const float roll = std::atan2(2.0f * (q[3] * q[2] + q[0] * q[1]), 1.0f - 2.0f * (q[2] * q[2] + q[0] * q[0])) * 57.29578f;
  // The camera's own position in the game's world (game units, which are metres), from the view matrix:
  // E_j = -dot(column j, translation).
  float eye[3];
  for (int j = 0; j < 3; ++j) eye[j] = -(view[j][0] * view[3][0] + view[j][1] * view[3][1] + view[j][2] * view[3][2]);
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  const double seconds = std::chrono::duration<double>(now).count();
  std::fprintf(stderr,
               "[vr] trace: head (%.1f %.1f %.1f) cm, yaw %.1f pitch %.1f roll %.1f deg, ipd %.1f mm; game eye (%.4f %.4f %.4f) "
               "m at %.3f s\n",
               head.position[0] * 100.0f, head.position[1] * 100.0f, head.position[2] * 100.0f, yaw, pitch, roll,
               head.ipd * 1000.0f, eye[0], eye[1], eye[2], seconds);
}
#endif

// Hook 1, before the main loop's DMA wait (0x00100F78, after update + render). Mode 1: the extra pass runs here, in the same
// chain. Mode 3: only the first pass's chain is closed; the game's own wait follows, and hook 2 does the rest.
// Returns true when the call was cut short (the main loop returns at once).
bool before_dma_wait(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  if (!spike_enabled() || spike_world_pass()) return false;
  if (spike_marker()) {
    if (!g_spike_scene_seen || g_chain_closed) return false;
    const std::int32_t saved_budget = c.budget;
    c.budget = 0x3FFFFFFF;
    g_chain_closed = guest_call(c, kChainClose, kBeforeDmaWaitCall);
    c.budget = saved_budget;
    c.r[31].sd[0] = static_cast<std::int32_t>(kDmaWaitReturn);
    return false;
  }
  if (finish_in_flight(c, kDmaWaitReturn)) return false;
  if (!g_spike_scene_seen) return false;
  g_spike_scene_seen = false;
  if (spike_probe_only()) {
    static int probes = 0;
    if (++probes <= 40) {
      std::fprintf(stderr, "[vr] spike probe: call %d PGL base 0x%08X write 0x%08X\n", probes, ps2::ld32(kPglBase),
                   ps2::ld32(kPglWrite));
    }
    return false;
  }
  return run_extra_pass(c, kBeforeDmaWaitCall, kDmaWaitReturn);
#else
  (void)c;
  return false;
#endif
}

// Hook 2, before the main loop's unlock (0x00100F80), after the game's own DMA wait: mode 3 only. The channel is idle, the
// first pass's chain is closed: start its transfer, mark the boundary in the GS stream, open the second chain and run the
// second pass into it. The flip then closes and kicks that chain as it always does.
bool before_unlock(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  if (!spike_marker()) return false;
  if (finish_in_flight(c, kUnlockReturn)) return false;
  if (!g_spike_scene_seen || !g_chain_closed) return false;
  g_spike_scene_seen = false;
  g_chain_closed = false;
  const std::int32_t saved_budget = c.budget;
  c.budget = 0x3FFFFFFF;
  // The game's own kick (seen with PS2_TRACE_DMA): channel 1, chain mode with the tag interrupt, from the buffer's first tag,
  // 0x20 bytes in. The runtime takes the chain's data right here, so the marker that follows sits after all of it.
  const std::uint32_t head = (ps2::ld32(kPglBase) & 0x0FFFFFFFu) + 0x20u;
  ps2::st32(0x10009020u, 0u);
  ps2::st32(0x10009030u, head);
  ps2::st32(0x10009000u, 0x100001C5u);
  const auto &sink = gt4::gs_stream::hw_in_process_sink();
  if (sink.eye_boundary) sink.eye_boundary(0);
  const bool opened = guest_call(c, kChainOpen, kBeforeUnlockCall);
  c.budget = saved_budget;
  c.r[31].sd[0] = static_cast<std::int32_t>(kUnlockReturn);
  if (!opened) {
    static int announced = 0;
    if (announced++ < 3) std::fprintf(stderr, "[vr] spike: the second chain could not be opened (pc 0x%08X)\n", c.pc);
    return false;
  }
  return run_extra_pass(c, kBeforeUnlockCall, kUnlockReturn);
#else
  (void)c;
  return false;
#endif
}

#ifdef GT4_VR_OPENXR
// Runs the game's scene pass once more with the race object's switches in `off_mask` off (the arguments are those of the call
// the hook sits before). False when the nested call did not come back where it should have.
bool run_scene_pass_again(ps2::Cpu &c, unsigned off_mask) {
  const std::uint32_t self = c.r[4].w[0];
  std::uint32_t saved_switches[4] = {};
  const std::uint32_t switch_offsets[4] = {kSwitchCourse, kSwitchBackground, kSwitchFlares, kSwitchCars};
  for (int i = 0; i < 4; ++i) {
    if (!(off_mask & (1u << i))) continue;
    saved_switches[i] = ps2::ld32(self + switch_offsets[i]);
    ps2::st32(self + switch_offsets[i], 0u);
  }
  const bool done = guest_call(c, kWorldPass, kAfterWorldPassCall);
  for (int i = 0; i < 4; ++i) {
    if (off_mask & (1u << i)) ps2::st32(self + switch_offsets[i], saved_switches[i]);
  }
  return done;
}

// GT4_VR_STEREO=dual: before the game's own scene pass, the near-layer passes (centre, left eye, right eye), when the camera of
// the frame before was an on-board one. Returns true when a nested call did not come back (the caller returns).
// The next stereo frame number (HeadPose::frame_id: 1 .. 2^24 - 1, never 0).
std::uint32_t next_frame_number() {
  g_frame_number = (g_frame_number + 1u) & 0xFFFFFFu;
  if (g_frame_number == 0) g_frame_number = 1;
  g_announced_frame = g_frame_number;
  return g_frame_number;
}

bool dual_world_passes(ps2::Cpu &c) {
  if (!gt4::vr::dual_wanted()) {
    // Mono and depth stereo: no extra pass, but the frame is still numbered in the GS stream (bit 6: a number only), so its
    // picture takes this frame's head pose by number (a stall cannot leave later pictures with an older pose).
    const bool onboard = g_onboard_seen;
    g_head_locked = false;
    g_onboard_seen = false;
    const auto &sink = gt4::gs_stream::hw_in_process_sink();
    if (onboard && sink.eye_boundary) sink.eye_boundary(0x40u | (next_frame_number() << 8));
    return false;
  }
  const bool onboard = g_onboard_seen;
  g_onboard_seen = false;
  g_locked_head = gt4::vr::current_head();
  g_head_locked = g_locked_head.valid;
  if (!onboard || !g_head_locked) return false;
  if (single_pass_wanted()) {
    // No extra pass: announce single-pass stereo (0x82) and the frame's number.
    const auto &sink = gt4::gs_stream::hw_in_process_sink();
    if (sink.eye_boundary) sink.eye_boundary(0x82u | (next_frame_number() << 8));
    return false;
  }
  if (alternate_wanted()) {
    // No extra pass: announce this frame's eye (bit 7: alternate eyes, bit 0: the right eye) and its number.
    g_alternate_right = !g_alternate_right;
    const auto &sink = gt4::gs_stream::hw_in_process_sink();
    if (sink.eye_boundary) sink.eye_boundary(0x80u | (g_alternate_right ? 1u : 0u) | (next_frame_number() << 8));
    return false;
  }
  static const unsigned off_mask = [] {
    const char *m = std::getenv("GT4_VR_NEAR_OFF");
    return m ? static_cast<unsigned>(std::strtoul(m, nullptr, 0)) : 7u;
  }();
  std::uint64_t saved_args[5];
  for (int i = 0; i < 5; ++i) saved_args[i] = c.r[4 + i].d[0];
  const auto saved_f12 = c.f[12];
  const std::int32_t saved_budget = c.budget;
  const auto &sink = gt4::gs_stream::hw_in_process_sink();
  const bool full_eyes = full_eyes_wanted();
  // In stream order: three near-layer passes (centre cars-only, left, right); or with full eyes 0x21: one extra pass (the right eye),
  // then the game's own pass draws the left eye (bit 5).
  // Bits 8-31: the frame's number, which the renderer hands back with the eye images so the picture gets this frame's pose.
  const std::uint32_t number = next_frame_number();
  if (sink.eye_boundary) sink.eye_boundary((real_left_wanted() ? 0x21u : full_eyes ? 0x13u : 3u) | (number << 8));
  c.budget = 0x3FFFFFFF;
  bool done = true;
  for (int pass = real_left_wanted() ? 3 : 1; pass <= 3 && done; ++pass) {
    for (int i = 0; i < 5; ++i) c.r[4 + i].d[0] = saved_args[i];
    c.f[12] = saved_f12;
    g_eye_pass = pass;
    done = run_scene_pass_again(c, full_eyes && pass >= 2 ? 0u : off_mask);
  }
  g_eye_pass = 0;
  c.budget = saved_budget;
  for (int i = 0; i < 5; ++i) c.r[4 + i].d[0] = saved_args[i];
  c.f[12] = saved_f12;
  c.r[31].sd[0] = static_cast<std::int32_t>(kAfterWorldPassCall);
  if (!done) {
    std::fprintf(stderr, "[vr] dual: a near-layer scene pass did not return (pc 0x%08X)\n", c.pc);
    return true;
  }
  return false;
}
#endif

// Hook 3, before render_world's call of the scene pass (0x001EA428, the argument registers are set): mode 4 runs the scene pass once
// more, with the other camera, before the game's own call. Returns true when the nested call did not come back (the caller returns).
bool before_world_pass(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  if (!spike_world_pass()) return dual_world_passes(c);
  static std::uint64_t passes = 0;
  static double microseconds = 0.0;
  const auto start = std::chrono::steady_clock::now();
  std::uint64_t saved_args[5];
  for (int i = 0; i < 5; ++i) saved_args[i] = c.r[4 + i].d[0];
  const auto saved_f12 = c.f[12];
  const std::int32_t saved_budget = c.budget;
  const std::uint32_t self = c.r[4].w[0];
  const unsigned mask = spike_off_mask();
  {  // tell the renderer, in stream order, that this frame has a near-layer pass after the real one
    const auto &sink = gt4::gs_stream::hw_in_process_sink();
    if (sink.eye_boundary) sink.eye_boundary(1);
  }
  static int dumps = 0;
  if (dumps < 3 && c.r[17].w[0] != 0) {
    ++dumps;
    // The buffer descriptors the scene pass draws into: a1 buf, a2 cur, a3 aux (15 words each).
    for (int k = 1; k <= 3; ++k) {
      const std::uint32_t address = c.r[4 + k].w[0];
      std::fprintf(stderr, "[vr] spike: scene pass arg a%d = 0x%08X:", k, address);
      for (int w = 0; w < 15; ++w) std::fprintf(stderr, " %X", ps2::ld32(address + 4u * static_cast<std::uint32_t>(w)));
      std::fprintf(stderr, "\n");
    }
  }
  std::uint32_t saved_switches[4] = {};
  const std::uint32_t switch_offsets[4] = {kSwitchCourse, kSwitchBackground, kSwitchFlares, kSwitchCars};
  for (int i = 0; i < 4; ++i) {
    if (!(mask & (1u << i))) continue;
    saved_switches[i] = ps2::ld32(self + switch_offsets[i]);
    ps2::st32(self + switch_offsets[i], 0u);
  }
  c.budget = 0x3FFFFFFF;
  g_spike_pass = 1;
  const bool done = guest_call(c, kWorldPass, kAfterWorldPassCall);
  g_spike_pass = 0;
  for (int i = 0; i < 4; ++i) {
    if (mask & (1u << i)) ps2::st32(self + switch_offsets[i], saved_switches[i]);
  }
  c.budget = saved_budget;
  for (int i = 0; i < 5; ++i) c.r[4 + i].d[0] = saved_args[i];
  c.f[12] = saved_f12;
  c.r[31].sd[0] = static_cast<std::int32_t>(kAfterWorldPassCall);
  if (!done) {
    std::fprintf(stderr, "[vr] spike: the extra scene pass did not return (pc 0x%08X)\n", c.pc);
    return true;
  }
  microseconds += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count();
  if (++passes % 120 == 0) {
    std::fprintf(stderr, "[vr] spike: %llu extra scene passes, %.0f us each on average\n", static_cast<unsigned long long>(passes),
                 microseconds / static_cast<double>(passes));
  }
  return false;
#else
  (void)c;
  return false;
#endif
}

// After the race scene pass asks its race object whether to draw the rear-view mirror (Spec II: the jalr at 0x001EB5C8, method
// +0x3D0 of the object's table at +0x64; v0 0 skips the mirror block, 0x001EB630 onwards, which places the mirror 260 frame pixels
// wide at the top centre). The game says yes only in the bumper view. In a head-tracked VR view (cockpit_view) the answer is yes
// too, so the mirror is drawn there, from the game's own pass only (not the near-layer passes). GT4_VR_MIRROR=0: the game's answer.
void after_mirror_query(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  static const bool wanted = [] {
    const char *v = std::getenv("GT4_VR_MIRROR");
    return !(v && std::strcmp(v, "0") == 0);
  }();
  if (!wanted || g_eye_pass != 0) return;
  if (hwgs::core2::tuning::cockpit_view.load(std::memory_order_relaxed) == 0) return;
  // The mirror is drawn at the game's own rate (every step, as on the monitor).
  c.r[2].d[0] = 1;
  static std::uint64_t forced = 0;
  if (++forced == 1 || forced % 3600 == 0) {
    std::fprintf(stderr, "[vr] rear-view mirror: drawn in the head-tracked view at the game's rate (%llu frames)\n",
                 static_cast<unsigned long long>(forced));
  }
#else
  (void)c;
#endif
}

void before_scene_draw(ps2::Cpu &c) {
#ifdef GT4_VR_OPENXR
  const Addresses *a = addresses();
  if (a == nullptr || !g_frame_head_taken || c.r[31].w[0] != a->view_return) return;
  g_frame_head_taken = false;
  cam::Head head;
  for (int i = 0; i < 4; ++i) head.orientation[i] = g_frame_head.orientation[i];
  for (int i = 0; i < 3; ++i) head.position[i] = g_frame_head.position[i];
  // The head moves the camera 1:1 (metres are game units): the view is the game's own, turned and moved by the head.
  if (g_eye_pass == 0) trace_head(g_frame_head, read_current_matrix(c));
  write_current_matrix(c, cam::turn_view(read_current_matrix(c), head, 1.0f));
  if (!spike_enabled() && g_eye_pass == 0) {
    gt4::vr::HeadPose pose = g_frame_head_centre;
    pose.frame_id = g_announced_frame;
    g_announced_frame = 0;
    gt4::vr::use_head_for_next_picture(pose);
  }
#else
  (void)c;
#endif
}

}  // namespace gt4::vr_camera
