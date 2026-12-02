#pragma once
// PC VR (OpenXR) settings: what the player asked for, read once at start (docs/VR.md).
//
// VR is off unless GT4_VR asks for it. With it off nothing of the VR code runs: no OpenXR call, no extra Vulkan work, and
// the game and its pictures are exactly those of a build without VR. This file is pure (no OpenXR, no Vulkan) so the
// rules are checked by CTest (vr_settings_fixture.cpp).

#include <cstdint>
#include <functional>
#include <string>

namespace gt4::vr {

// How the race view reaches the two eyes.
enum class Stereo {
  off,    // both eyes see the same picture on a large virtual screen (menus, replays, every camera)
  mono,   // the cockpit follows the head, one picture for both eyes (no stereo depth, no stereo artefacts)
  depth,  // the cockpit is rendered once; the second eye is rebuilt on the GPU from the depth buffer
  dual,   // the cockpit is rendered twice per frame, once per eye
};

enum class EyeRender { full, left_from_game, alternate, single_pass, cars_only };
// How the headset's frame loop is paced (GT4_VR_PACING, F2 OPTIMIZATIONS): `game` ends a headset frame when the game's next picture is
// ready, so SteamVR sees the game's real rate and its own throttling / motion smoothing (Auto) applies; `refresh` ends one every
// refresh, re-showing the last picture (before 2026-11-25).
enum class Pacing { game, refresh };
// Where the race HUD is shown with the stereo eye pass (GT4_VR_HUD, F2 HUD section): `quad` takes it out of the eyes and shows it
// on a panel in the car (the seat's space, never on the head), `picture` leaves it drawn into the eyes as the game drew it (flat at
// the screen), `off` shows no HUD at all.
enum class HudMode { quad, picture, off };
const char *eye_render_name(EyeRender mode);  // the GT4_VR_EYE_RENDER word

struct Settings {
  bool enabled = false;                // GT4_VR
  Stereo stereo = Stereo::dual;        // GT4_VR_STEREO: off | mono | depth | dual (default: Stereo 3D, owner 2026-11-25)
  float screen_distance_m = 2.5f;      // GT4_VR_SCREEN_DISTANCE: metres from the seated head to the virtual screen
  float screen_width_m = 4.0f;         // GT4_VR_SCREEN_WIDTH: its width; the height follows the 16:9 picture
  float screen_height_m = 0.0f;        // GT4_VR_SCREEN_HEIGHT: centre of the screen above (+) or below (-) the eyes
  float screen_curve = 0.0f;           // GT4_VR_SCREEN_CURVE: 0 flat .. 1 a cylinder centred on the head
  // GT4_VR_SCREEN_ASPECT: 0 = the shape the game shows (the race view at its display ratio, menus 16:9; "auto");
  // otherwise this width / height ("32:9", "21:9", "2.39"), the picture stretched to it.
  float screen_aspect = 0.0f;
  // GT4_VR_FOV_CORRECTION: the head-tracked view's zoom (0.5 .. 2, 1 = the computed field of view; above 1 the game
  // draws a narrower view, so the world looks larger). For tuning while the formula is checked (docs/VR.md).
  float fov_correction = 1.0f;
  // GT4_VR_WORLD_SCALE: how large the world looks in the head-tracked cockpit (0.5 .. 2, 1 = life size: the real eye distance
  // and head movement). Below 1 the world looks smaller: the eye distance of every stereo mode and the body's movement (not the
  // head's turn about the neck) grow by 1 / scale. The older GT4_VR_DEPTH_SCALE (an eye distance factor) still reads as 1 / it.
  static constexpr float kWorldScaleMin = 0.5f, kWorldScaleMax = 2.0f;
  float world_scale = 1.2f;  // owner default 2026-11-25: 120 %
  // GT4_VR_POSE_LEAD: how far past the headset frame's display time the head is predicted for the game's camera: "auto" (-1, the
  // measured delay until a picture is first shown, about 22 ms at 30 frames per second), "0" (off: the headset frame's own time)
  // or 1 .. 60 ms. The compositor corrects a picture for the head's turn but not its move, so without the lead the near cockpit
  // swims behind the head (owner test 2026-11-25: gone with auto).
  static constexpr int kPoseLeadAuto = -1;
  // GT4_VR_EYE_RENDER: how dual stereo draws the eyes (the F2 menu's OPTIMIZATIONS section, which offers single_pass (the default,
  // fastest in owner tests 2026-11-25), alternate and full). full: two extra renders, one per eye (the verified mode); left_from_game: the game's own render is the left eye, one extra render the right (about 27 % less GS
  // work); alternate: no extra render, the game's own render alternates between the eyes (60 frames per second at about the
  // cost of mono, each eye updated at half the rate); single_pass: no extra render, CoreGS draws every scene batch a second time
  // for the right eye with each vertex moved by its depth (experimental); cars_only: the first dual mode (cars-only renders over the shifted picture).
  // The older switches still choose it when this is unset: GT4_VR_FULL_EYES=1 (+ GT4_VR_REAL_LEFT=1 or GT4_VR_ALTERNATE_EYES=1).
  EyeRender eye_render = EyeRender::single_pass;
  int pose_lead_ms = kPoseLeadAuto;
  Pacing pacing = Pacing::game;  // GT4_VR_PACING: game | refresh
  // The HUD panel in the car: GT4_VR_HUD (quad | picture | off); GT4_VR_HUD_DISTANCE metres in front of the seated head (0.3 .. 5);
  // GT4_VR_HUD_SIZE its size against the view the game draws (0.1 .. 1.5; 1 covers the HUD at the angles the game drew it);
  // GT4_VR_HUD_X / _Y its move right / up in metres (-1 .. 1). The panel always turns to face the seated head.
  HudMode hud = HudMode::quad;
  float hud_distance_m = 1.0f;
  float hud_size = 0.55f;
  float hud_x_m = 0.0f;
  float hud_y_m = 0.0f;
  // The head shake of the head-tracked cockpit (vr_shake.hpp): GT4_VR_SHAKE (0 off, 1 on; off by default until the owner has judged
  // it) and its strengths in percent, 0 .. 200: GT4_VR_SHAKE_HEAD (the whole sum), GT4_VR_SHAKE_SWAY (the road), GT4_VR_SHAKE_ENGINE
  // (the engine's buzz), GT4_VR_SHAKE_BUMPS (kerbs, bumps, landings, collisions, gear changes). 100 % = 1.
  bool shake = false;
  float shake_head = 0.6f, shake_sway = 0.6f, shake_engine = 0.6f, shake_bumps = 0.6f;
  // Settling (vr_shake.hpp): GT4_VR_SHAKE_SETTLE 0 .. 100 % (how far the eye is spared the steady layers on a straight; 65 % and more
  // leave the engine buzz fully still), GT4_VR_SHAKE_SETTLE_SPEED 50 .. 200 % (how fast it calms and wakes), GT4_VR_SHAKE_CORNER
  // 50 .. 200 % (how early a bend counts as demand).
  float shake_settle = 0.65f, shake_settle_speed = 1.0f, shake_corner = 1.0f;
  // GT4_VR_SHAKE_CABIN 0 .. 200 %: the car's body shakes on the picture by what the eye is spared (CoreGS only; 0 = off).
  float shake_cabin = 1.0f;
  // The F2 menu's GRAPHICS section (CoreGS enhancements, off by default). Unset (-1 / kUnsetBias) = not chosen here: CoreGS's own
  // variables GT4_CORE2_GEN_MIPS, GT4_CORE2_GEN_MIPS_BIAS and GT4_CORE2_ANISO decide.
  static constexpr float kUnsetBias = -99.0f;
  int gen_mips = -1;                   // GT4_VR_GEN_MIPS: 0 off, 1 generated mip levels for textures without any
  // GT4_VR_MIP_BIAS_ROAD / _FOLIAGE / _CARS: their level bias per texture group, -6 .. 2 (positive = softer; about -6 looks as
  // without generated levels).
  float mip_bias_road = kUnsetBias;
  float mip_bias_foliage = kUnsetBias;
  float mip_bias_cars = kUnsetBias;
  bool clear_windows = false;          // GT4_VR_CLEAR_WINDOWS: 1 leaves the car's window glass out in the head-tracked cockpit (dark tints)
  // GT4_VR_WINDOW_FILL: 1 fills the game window's width with the head-tracked picture (cut at the top and bottom, a closer look)
  // instead of fitting its height (black bars at the sides). The headset is not affected.
  bool window_fill = false;
  int mip_groups_tint = -1;            // GT4_VR_MIP_GROUPS_TINT: 1 tints the texture groups (a check), 0 not
  int aniso = -1;                      // GT4_VR_ANISO: 0 off, 2, 4, 8 or 16 samples
  // GT4_VR_CAMERA_OFFSET_<mount>=x,y,z: the F2 menu's camera calibration, metres in the camera's own axes (x right, y up, z back),
  // one per in-car camera mount (Spec II: 6 bonnet, 7 roof, 18 cockpit, 20 raised), each within +-kCameraOffsetMax.
  static constexpr int kCameraMounts = 32;
  static constexpr float kCameraOffsetMax = 1.0f;
  float camera_offset[kCameraMounts][3] = {};
  // GT4_VR_RENDER_SCALE: CoreGS's multiplier with VR on, chosen from the headset's picture the way the launcher chooses it from the
  // monitor (launcher display.rs): 100 % is the smallest whole multiplier whose 640 x 448 frame covers the headset picture on both
  // axes, each 25 % step adds or removes one (50 .. 200 %). It follows the F2 menu and SteamVR's resolution setting while the game
  // runs (the eyes get the frame as drawn, so the multiplier is the eye resolution). "launcher" (0): the launcher's GT4_HW_SCALE.
  static constexpr int kRenderScaleLauncher = 0, kRenderScaleMin = 50, kRenderScaleMax = 200, kRenderScaleStep = 25;
  int render_scale = 100;
};

// The multiplier for a headset picture of `width` x `height` at `render_scale` percent (a step of 50 .. 200), within 1 .. `ceiling`.
// 100 %: max(ceil(width / 640), ceil(height / 448)).
std::uint32_t render_multiplier(std::uint32_t width, std::uint32_t height, int render_scale, std::uint32_t ceiling);

// "auto" -> 0; "W:H" or a decimal -> W / H within 1:2 .. 8:1. Throws std::invalid_argument naming `name` otherwise.
float parse_aspect(const char *name, const char *value);

// Reads the variables through `lookup` (nullptr = unset). An invalid value throws std::invalid_argument naming the
// variable, so a typo never silently starts the game in a mode the player did not ask for.
//   GT4_VR: unset, "" or "0" = off; "1" = on.
Settings parse(const std::function<const char *(const char *)> &lookup);

const char *stereo_name(Stereo stereo);

// vr.ini (GT4_VR_CONFIG_FILE, beside game.ini in a direct start): what the F2 menu saved, one "NAME=value" line per
// variable above (GT4_VR_SCREEN_DISTANCE=2.5, ...). A variable set in the environment wins over the file. Lines that are
// empty, start with '#' or name nothing known are ignored.
std::function<const char *(const char *)> with_config_file(const std::function<const char *(const char *)> &lookup,
                                                           const std::string &file_text);
// The file text for these values (the screen and the stereo mode; GT4_VR itself is the launcher's switch, not saved).
std::string config_file_text(const Settings &settings);

// The process settings (from the environment, read once; an invalid value prints the refusal and exits with status 1).
const Settings &settings();

}  // namespace gt4::vr
