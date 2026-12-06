#pragma once
// The in-headset VR menu (F2): the rules only, no drawing and no OpenXR (CTest native_vr_menu, docs/VR.md).
//
// While it is open the game sees a neutral pad, and the pad the player holds (keyboard bindings and controller, the same
// inputs the game reads) moves through the menu: D-pad up/down chooses a row, left/right changes its value, Cross runs
// an action row, Circle or F2 closes it. A held direction repeats after a short delay.

#include "vr_settings.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace gt4::vr::menu {

// The menu's values. Distances in metres, curve 0..1, aspect_choice an index into kAspectChoices.
struct Values {
  float distance_m = 2.5f;
  float width_m = 4.0f;
  float height_m = 0.0f;
  float curve = 0.0f;
  int aspect_choice = 0;
  Stereo stereo = Stereo::dual;
  float world_scale = 1.2f;  // how large the world looks (settings.hpp): eye distance and body movement grow by 1 / it
  int pose_lead_ms = Settings::kPoseLeadAuto;  // head pose lead: kPoseLeadAuto, 0 = off, or milliseconds (settings.hpp)
  bool curve_supported = true;
  // GRAPHICS (CoreGS enhancements, live): generated mip levels, their bias in levels, anisotropic samples as a choice index.
  bool gen_mips = false;
  // Road/track/grass (generated levels), trees/fences/objects (the game's own levels: 0 = as the game), cars (generated levels).
  float mip_bias[3] = {-2.0f, 0.0f, -1.75f};
  bool groups_tint = false;                    // tint the texture groups (a check)
  int aniso_choice = 0;                        // kAnisoChoices
  bool all_cameras_3d = true;                  // every race camera in 3D, or only the in-car ones (settings.hpp)
  bool clear_windows = false;                  // GRAPHICS: leave the car's window glass out in the cockpit (settings.hpp)
  bool window_fill = false;                    // GRAPHICS: the game window fills its width with the VR picture (settings.hpp)
  WindowHud window_hud = WindowHud::fit;       // GRAPHICS: how the game window shows the race HUD (settings.hpp)
  // OPTIMIZATIONS: how dual stereo draws the eyes (settings.hpp).
  EyeRender eye_render = EyeRender::single_pass;
  bool gs_thread = false;  // CoreGS records its GPU work on a thread of its own (GT4_CORE2_THREADED, experimental)
  // GRAPHICS: the render resolution, shown only (it follows SteamVR's own resolution setting; vr_resolution_change.hpp), and what
  // the renderer reports: the multiplier for SteamVR's resolution, the multiplier in use, the largest one (0 = not known yet) and the
  // picture they multiply. render_scale stays 100 (a percentage of SteamVR's resolution; the menu no longer changes it).
  int render_scale = 100;
  bool render_changing = false;         // a change is being applied (the game paused)
  std::uint32_t render_too_heavy = 0;   // the multiplier SteamVR could not keep up with at its current size (0: none)
  bool render_live = true;              // SteamVR reports changes while the game runs (else they apply at the next start)
  std::uint32_t render_headset_multiplier = 0;
  std::uint32_t render_cap = 0;         // vr.ini's largest multiplier (GT4_VR_RESOLUTION; 0: none, "match"), shown in the row's title
  std::uint32_t render_picture_width = 0, render_picture_height = 0;  // the picture the headset needs (set_render)
  std::uint32_t render_eye_width = 0, render_eye_height = 0;          // each eye as sent to the headset (SteamVR's size)
  std::uint32_t render_multiplier_now = 0;
  std::uint32_t render_ceiling = 0;
  std::uint32_t render_native_width = 640, render_native_height = 448;
  Pacing pacing = Pacing::game;  // OPTIMIZATIONS: the headset's frame pacing (settings.hpp)
  WindowRate window = WindowRate::half;  // OPTIMIZATIONS: the desktop window's rate while in VR (settings.hpp)
  // HUD: where the race HUD is shown and its panel's place in the car (settings.hpp).
  HudMode hud = HudMode::quad;
  float hud_distance_m = 1.3f;
  float hud_width_m = 1.5f;
  float hud_x_m = 0.0f;
  float hud_y_m = -0.12f;
  // CAMERA SHAKE (settings.hpp, vr_shake.hpp): the head shake on or off and its strengths (1 = 100 %, 0 .. 2).
  bool shake = false;
  float shake_head = 0.6f, shake_sway = 0.6f, shake_engine = 0.6f, shake_bumps = 0.6f;
  float shake_settle = 0.65f, shake_settle_speed = 1.0f, shake_corner = 1.0f;  // settings.hpp: the eye calms on straights
  float shake_cabin = 1.0f;                                                      // the car's body shakes by what the eye is spared
};

// The shake presets: strengths for the head, the road sway, the engine and the bumps. A level changed by hand is "Custom".
struct ShakePreset {
  const char *name;
  float head, sway, engine, bumps;
};
inline constexpr ShakePreset kShakePresets[] = {
    {"Subtle", 0.6f, 0.6f, 0.6f, 0.6f},
    {"Road", 1.0f, 1.0f, 1.0f, 1.0f},
    {"Rally", 1.3f, 1.2f, 1.0f, 1.8f},
    {"Earthquake", 2.0f, 2.0f, 2.0f, 2.0f},
};
inline constexpr int kShakePresetCount = 4;
// The preset these values match (within half a percent), or -1 for Custom.
int shake_preset_of(const Values &values);

// The multiplier the render resolution `percent` gives with the renderer's numbers in `v`: the renderer's own rule
// (render_multiplier, vr_settings.hpp) on the headset's picture size. Before 2026-11-27 the menu had its own rule (each 25 % step one
// multiplier) and showed 2x at 50 % while the renderer drew 3x. Without the picture size (the tests' older numbers), each 25 % step is
// one multiplier from the one at 100 %. 0 while nothing is known.
inline std::uint32_t render_multiplier_at(const Values &v, int percent) {
  if (v.render_picture_width != 0 && v.render_picture_height != 0) {
    return render_multiplier(v.render_picture_width, v.render_picture_height, percent, v.render_ceiling != 0 ? v.render_ceiling : 12);
  }
  if (v.render_headset_multiplier == 0) return 0;
  const int top = v.render_ceiling != 0 ? static_cast<int>(v.render_ceiling) : 12;
  const int steps = (percent - 100) / Settings::kRenderScaleStep;
  return static_cast<std::uint32_t>(std::clamp(static_cast<int>(v.render_headset_multiplier) + steps, 1, std::max(top, 1)));
}

// The head pose lead's choices in menu order: off, auto (the measured delay), then fixed milliseconds.
inline constexpr int kPoseLeadChoices[] = {0, Settings::kPoseLeadAuto, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60};
inline constexpr int kPoseLeadChoiceCount = static_cast<int>(sizeof kPoseLeadChoices / sizeof kPoseLeadChoices[0]);

// The stereo modes the menu offers, in order (depth stereo, one render with the second eye rebuilt from depth, is no longer
// offered: dual with single-pass stereo gives real depth at the same speed; GT4_VR_STEREO=depth still starts it).
inline constexpr Stereo kStereoChoices[] = {Stereo::off, Stereo::mono, Stereo::dual};
inline constexpr int kStereoChoiceCount = 3;
// The eye renderings the menu offers, in order: single-pass stereo (recommended, the default), alternate eyes, full. Left from
// game and cars only still start from GT4_VR_EYE_RENDER; a step from them goes into this list.
inline constexpr EyeRender kEyeRenderChoices[] = {EyeRender::single_pass, EyeRender::alternate, EyeRender::full};
inline constexpr int kEyeRenderChoiceCount = 3;

inline constexpr int kAnisoChoices[] = {0, 2, 4, 8, 16};
inline constexpr int kAnisoChoiceCount = 5;
int aniso_choice_for(int samples);

struct AspectChoice {
  const char *label;
  float ratio;  // 0 = the game's shape
};
inline constexpr AspectChoice kAspectChoices[] = {
    {"Game (as on the monitor)", 0.0f}, {"16:9", 16.0f / 9.0f}, {"21:9", 21.0f / 9.0f},
    {"32:9", 32.0f / 9.0f},             {"4:3", 4.0f / 3.0f},
};
inline constexpr int kAspectChoiceCount = static_cast<int>(sizeof kAspectChoices / sizeof kAspectChoices[0]);

// The choice for a ratio from the settings (an unlisted ratio keeps "Game" as the closest honest label: 0).
int aspect_choice_for(float ratio);

// The rows in order, in three sections (VR from distance to recentre, GRAPHICS from gen_mips to aniso, OPTIMIZATIONS: eye_render);
// close ends the list. Each
// section has a title the cursor stops on: Right (or Cross) opens or closes it, Left closes it. Both start closed, so the menu
// opens small: the two titles and Close.
enum class Row {
  distance, width, height, curve, shape, stereo, all_cameras, world_scale, pose_lead, recentre, calibrate,
  hud_mode, hud_distance, hud_width, hud_x, hud_y,
  render_scale, gen_mips, bias_road, bias_foliage, bias_cars, groups_tint, aniso, clear_windows, window_fill, window_hud,
  eye_render, pacing, window_rate, gs_thread,
  shake_on, shake_preset, shake_head, shake_sway, shake_engine, shake_bumps, shake_settle, shake_settle_speed, shake_corner, shake_cabin, close
};
inline constexpr int kRowCount = 41;

// What one VBlank of input did.
// calibrate: Cross on Calibrate camera (the menu closes; the caller starts the calibration of the camera in use).
// (The render resolution row only shows SteamVR's resolution since 2026-11-27: it changes nothing.)
enum class Change { none, layout, stereo, recentre, graphics, eye_render, layout_menu, closed, calibrate, pacing, hud, shake, window };  // layout_menu: a section opened or closed

// The DualShock 2 button bits of PadState::buttons (pressed = 1; controls.hpp).
inline constexpr std::uint16_t kUp = 1u << 4, kRight = 1u << 5, kDown = 1u << 6, kLeft = 1u << 7;
inline constexpr std::uint16_t kCircle = 1u << 13, kCross = 1u << 14;

// Camera calibration (VR > Calibrate camera): the keys held this VBlank move the camera of the current in-car view in its own
// axes (x right, y up, z back). W/S forward/back, A/D left/right, E/Q up/down; Shift moves four times faster.
inline constexpr std::uint32_t kCalForward = 1u << 0, kCalBack = 1u << 1, kCalLeft = 1u << 2, kCalRight = 1u << 3,
                               kCalUp = 1u << 4, kCalDown = 1u << 5, kCalFast = 1u << 6;
inline constexpr float kCalibrationStep = 0.0025f;  // metres per VBlank held (15 cm a second; Shift: 60)
// The offset after one VBlank with `keys` held, each part within +-Settings::kCameraOffsetMax.
void calibration_step(float offset[3], std::uint32_t keys);
// The calibration panel's lines: the camera's name (mount; 0xFFFFFFFF = no in-car camera in use), its offset in centimetres and the
// keys. The first line is the panel's title.
std::vector<std::string> calibration_lines(std::uint32_t mount, const float offset[3]);
const char *camera_name(std::uint32_t mount);  // Spec II mounts: "Bonnet", "Roof", "Cockpit", "Raised", else "Camera <n>"

class Menu {
 public:
  explicit Menu(const Values &values) : values_(values) {}

  bool is_open() const { return open_; }
  // The entries shown now, in order: kSectionVr / kSectionGraphics for a title, else a Row as int.
  static constexpr int kSectionVr = -1, kSectionGraphics = -2, kSectionOptimizations = -3, kSectionHud = -4, kSectionShake = -5;
  // The index of a section title in expanded_ (VR 0, GRAPHICS 1, OPTIMIZATIONS 2, HUD 3).
  static constexpr int section_index(int section) { return -section - 1; }
  std::vector<int> visible() const;
  bool expanded(int section) const { return expanded_[section_index(section)]; }
  void open();
  void close() { open_ = false; }
  int selected() const { return selected_; }
  const Values &values() const { return values_; }
  // What the renderer draws with (it decides after the menu exists, and again whenever the resolution changes).
  // `picture_width` x `picture_height`: the picture the headset needs (the multiplier's input); `eye_width` x `eye_height`: each eye's
  // size as sent to the headset (SteamVR's per-eye resolution). 0 when not known.
  void set_render(std::uint32_t headset, std::uint32_t now, std::uint32_t ceiling, std::uint32_t native_width,
                  std::uint32_t native_height, std::uint32_t picture_width = 0, std::uint32_t picture_height = 0,
                  std::uint32_t eye_width = 0, std::uint32_t eye_height = 0) {
    values_.render_picture_width = picture_width;
    values_.render_picture_height = picture_height;
    values_.render_eye_width = eye_width;
    values_.render_eye_height = eye_height;
    values_.render_headset_multiplier = headset;
    values_.render_multiplier_now = now;
    values_.render_ceiling = ceiling;
    if (native_width != 0 && native_height != 0) {
      values_.render_native_width = native_width;
      values_.render_native_height = native_height;
    }
  }
  // How a change of the render resolution goes (vr_openxr.hpp note_resolution_change).
  void set_render_cap(std::uint32_t cap) { values_.render_cap = cap; }
  void set_render_change(bool changing, std::uint32_t too_heavy, bool live) {
    values_.render_changing = changing;
    values_.render_too_heavy = too_heavy;
    values_.render_live = live;
  }

  // One guest VBlank with the pad's pressed buttons. Returns what changed (layout, stereo, recentre, closed).
  Change vblank(std::uint16_t pressed);

  // The lines to draw: the section titles (starting with "# ") and the rows, "label: value"; the panel title is not included.
  std::vector<std::string> lines() const;
  // The line of lines() that shows the selected entry (the same as selected()).
  int selected_line() const { return selected_; }

 private:
  bool step(int direction);  // left/right on the selected row; true when a value changed

  Values values_;
  bool open_ = false;
  int selected_ = 0;          // index into visible()
  bool expanded_[5] = {false, false, false, false, false};  // VR, GRAPHICS, OPTIMIZATIONS, HUD, CAMERA SHAKE
  std::uint16_t held_ = 0;  // buttons down at the last VBlank
  int repeat_ = 0;          // VBlanks the same direction has been held
};

}  // namespace gt4::vr::menu
