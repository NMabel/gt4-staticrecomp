#include "vr_menu.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace gt4::vr::menu {
namespace {

constexpr int kRepeatDelay = 18;  // VBlanks before a held direction repeats (0.3 s)
constexpr int kRepeatEvery = 3;   // then every 3 VBlanks (20 per second)

float stepped(float value, float step, int direction, float low, float high) {
  // Rounded to the step, so repeated additions never drift (2.5 + 0.1 x 10 is exactly 3.5 on screen).
  const float next = std::round((value + step * static_cast<float>(direction)) / step) * step;
  return std::clamp(next, low, high);
}

std::string format(const char *pattern, float value) {
  char text[64];
  std::snprintf(text, sizeof text, pattern, value);
  return text;
}

}  // namespace

void calibration_step(float offset[3], std::uint32_t keys) {
  const float step = kCalibrationStep * ((keys & kCalFast) ? 4.0f : 1.0f);
  const float move[3] = {
      ((keys & kCalRight) ? step : 0.0f) - ((keys & kCalLeft) ? step : 0.0f),
      ((keys & kCalUp) ? step : 0.0f) - ((keys & kCalDown) ? step : 0.0f),
      ((keys & kCalBack) ? step : 0.0f) - ((keys & kCalForward) ? step : 0.0f),  // forward is -z
  };
  for (int i = 0; i < 3; ++i) {
    // Rounded to a tenth of a millimetre, so steps there and back return exactly to the start.
    const float next = std::round((offset[i] + move[i]) * 10000.0f) / 10000.0f;
    offset[i] = std::clamp(next, -Settings::kCameraOffsetMax, Settings::kCameraOffsetMax);
  }
}

const char *camera_name(std::uint32_t mount) {
  switch (mount) {
    case 6: return "Bonnet";
    case 7: return "Roof";
    case 18: return "Cockpit";
    case 20: return "Raised";
    default: return nullptr;
  }
}

std::vector<std::string> calibration_lines(std::uint32_t mount, const float offset[3]) {
  std::vector<std::string> out;
  out.push_back("Calibrate camera");
  if (mount == 0xFFFFFFFFu) {
    out.push_back("Switch to an in-car camera (cockpit, bonnet, roof)");
  } else {
    const char *name = camera_name(mount);
    char text[96];
    if (name != nullptr) std::snprintf(text, sizeof text, "Camera:  %s", name);
    else std::snprintf(text, sizeof text, "Camera:  %u", mount);
    out.push_back(text);
    std::snprintf(text, sizeof text, "Right %+.1f cm   Up %+.1f cm   Forward %+.1f cm", offset[0] * 100.0f, offset[1] * 100.0f,
                  -offset[2] * 100.0f);
    out.push_back(text);
  }
  out.push_back("W/S or I/K  forward / back     A/D or J/L  left / right");
  out.push_back("E/Q or O/U  up / down     Shift  faster     R  reset");
  out.push_back("Cross, Circle or F2:  done (saved)");
  return out;
}

int aniso_choice_for(int samples) {
  for (int i = 0; i < kAnisoChoiceCount; ++i) {
    if (kAnisoChoices[i] == samples) return i;
  }
  return 0;
}

int aspect_choice_for(float ratio) {
  for (int i = 0; i < kAspectChoiceCount; ++i) {
    if (std::fabs(kAspectChoices[i].ratio - ratio) < 0.001f) return i;
  }
  return 0;
}

int shake_preset_of(const Values &v) {
  for (int i = 0; i < kShakePresetCount; ++i) {
    const ShakePreset &p = kShakePresets[i];
    if (std::fabs(p.head - v.shake_head) < 0.005f && std::fabs(p.sway - v.shake_sway) < 0.005f &&
        std::fabs(p.engine - v.shake_engine) < 0.005f && std::fabs(p.bumps - v.shake_bumps) < 0.005f) {
      return i;
    }
  }
  return -1;
}

std::vector<int> Menu::visible() const {
  std::vector<int> out;
  out.push_back(kSectionVr);
  if (expanded_[0]) {
    for (int r = static_cast<int>(Row::distance); r <= static_cast<int>(Row::calibrate); ++r) out.push_back(r);
  }
  out.push_back(kSectionHud);
  if (expanded_[3]) {
    for (int r = static_cast<int>(Row::hud_mode); r <= static_cast<int>(Row::hud_y); ++r) out.push_back(r);
  }
  out.push_back(kSectionGraphics);
  if (expanded_[1]) {
    for (int r = static_cast<int>(Row::render_scale); r <= static_cast<int>(Row::window_hud); ++r) out.push_back(r);
  }
  out.push_back(kSectionOptimizations);
  if (expanded_[2]) {
    out.push_back(static_cast<int>(Row::eye_render));
    out.push_back(static_cast<int>(Row::pacing));
    out.push_back(static_cast<int>(Row::window_rate));
    out.push_back(static_cast<int>(Row::gs_thread));
  }
  out.push_back(kSectionShake);
  if (expanded_[4]) {
    for (int r = static_cast<int>(Row::shake_on); r <= static_cast<int>(Row::shake_cabin); ++r) out.push_back(r);
  }
  out.push_back(static_cast<int>(Row::close));
  return out;
}

void Menu::open() {
  open_ = true;
  selected_ = 0;
  held_ = 0xFFFF;  // the press that opened it (or anything still held) is not a menu press
  repeat_ = 0;
}

bool Menu::step(int direction) {
  Values before = values_;
  const int entry = visible()[static_cast<std::size_t>(selected_)];
  if (entry < 0) return false;  // a section title
  switch (static_cast<Row>(entry)) {
    case Row::distance: values_.distance_m = stepped(values_.distance_m, 0.1f, direction, 0.5f, 20.0f); break;
    case Row::width: values_.width_m = stepped(values_.width_m, 0.1f, direction, 0.5f, 40.0f); break;
    case Row::height: values_.height_m = stepped(values_.height_m, 0.05f, direction, -3.0f, 3.0f); break;
    case Row::curve:
      if (values_.curve_supported) values_.curve = stepped(values_.curve, 0.05f, direction, 0.0f, 1.0f);
      break;
    case Row::shape:
      values_.aspect_choice = (values_.aspect_choice + direction + kAspectChoiceCount) % kAspectChoiceCount;
      break;
    case Row::stereo: {
      int now = 0;  // a mode not in the list (depth) steps as if it were the first
      for (int i = 0; i < kStereoChoiceCount; ++i) if (kStereoChoices[i] == values_.stereo) now = i;
      values_.stereo = kStereoChoices[(now + direction + kStereoChoiceCount) % kStereoChoiceCount];
      break;
    }
    case Row::all_cameras: values_.all_cameras_3d = !values_.all_cameras_3d; break;
    case Row::world_scale:
      values_.world_scale = stepped(values_.world_scale, 0.05f, direction, Settings::kWorldScaleMin, Settings::kWorldScaleMax);
      break;
    case Row::pose_lead: {
      // The next choice in kPoseLeadChoices (a value from the settings file not in the list starts from the nearest above it).
      int index = kPoseLeadChoiceCount - 1;
      for (int i = 0; i < kPoseLeadChoiceCount; ++i) {
        if (kPoseLeadChoices[i] == values_.pose_lead_ms || (i >= 2 && kPoseLeadChoices[i] >= values_.pose_lead_ms && values_.pose_lead_ms > 0)) {
          index = i;
          break;
        }
      }
      values_.pose_lead_ms = kPoseLeadChoices[std::clamp(index + direction, 0, kPoseLeadChoiceCount - 1)];
      break;
    }
    case Row::render_scale: break;  // shown only: SteamVR's resolution setting decides (vr_resolution_change.hpp)
    case Row::gen_mips: values_.gen_mips = !values_.gen_mips; break;
    case Row::bias_road: values_.mip_bias[0] = stepped(values_.mip_bias[0], 0.25f, direction, -6.0f, 2.0f); break;
    case Row::bias_foliage: values_.mip_bias[1] = stepped(values_.mip_bias[1], 0.25f, direction, -6.0f, 2.0f); break;
    case Row::bias_cars: values_.mip_bias[2] = stepped(values_.mip_bias[2], 0.25f, direction, -6.0f, 2.0f); break;
    case Row::groups_tint: values_.groups_tint = !values_.groups_tint; break;
    case Row::aniso: values_.aniso_choice = std::clamp(values_.aniso_choice + direction, 0, kAnisoChoiceCount - 1); break;
    case Row::clear_windows: values_.clear_windows = !values_.clear_windows; break;
    case Row::window_fill: values_.window_fill = !values_.window_fill; break;
    case Row::window_hud:
      values_.window_hud = values_.window_hud == WindowHud::fit ? (direction > 0 ? WindowHud::headset : WindowHud::game)
                           : values_.window_hud == WindowHud::headset ? (direction > 0 ? WindowHud::game : WindowHud::fit)
                                                                       : (direction > 0 ? WindowHud::fit : WindowHud::headset);
      break;
    case Row::eye_render: break;  // shown only: the other modes are heavy and a switch while racing could stall the headset (vr.ini GT4_VR_EYE_RENDER)
    case Row::hud_mode:
      values_.hud = values_.hud == HudMode::quad ? (direction > 0 ? HudMode::picture : HudMode::off)
                    : values_.hud == HudMode::picture ? (direction > 0 ? HudMode::off : HudMode::quad)
                                                      : (direction > 0 ? HudMode::quad : HudMode::picture);
      break;
    case Row::hud_distance: values_.hud_distance_m = stepped(values_.hud_distance_m, 0.05f, direction, 0.3f, 5.0f); break;
    case Row::hud_width: values_.hud_width_m = stepped(values_.hud_width_m, 0.05f, direction, 0.3f, 4.0f); break;
    case Row::hud_x: values_.hud_x_m = stepped(values_.hud_x_m, 0.01f, direction, -1.0f, 1.0f); break;
    case Row::hud_y: values_.hud_y_m = stepped(values_.hud_y_m, 0.01f, direction, -1.0f, 1.0f); break;
    case Row::pacing: break;  // shown only: the game's pace is the supported one (vr.ini GT4_VR_PACING)
    case Row::window_rate:
      // Order: 30 Hz, Every game frame, Off.
      values_.window = values_.window == WindowRate::half ? (direction > 0 ? WindowRate::game : WindowRate::off)
                       : values_.window == WindowRate::game ? (direction > 0 ? WindowRate::off : WindowRate::half)
                                                            : (direction > 0 ? WindowRate::half : WindowRate::game);
      break;
    case Row::gs_thread: values_.gs_thread = !values_.gs_thread; break;
    case Row::shake_on: values_.shake = !values_.shake; break;
    case Row::shake_preset: {
      // Forward from Custom starts at the first preset, back at the last; the presets wrap.
      const int now = shake_preset_of(values_);
      const int next = now < 0 ? (direction > 0 ? 0 : kShakePresetCount - 1) : (now + direction + kShakePresetCount) % kShakePresetCount;
      values_.shake_head = kShakePresets[next].head;
      values_.shake_sway = kShakePresets[next].sway;
      values_.shake_engine = kShakePresets[next].engine;
      values_.shake_bumps = kShakePresets[next].bumps;
      break;
    }
    case Row::shake_head: values_.shake_head = stepped(values_.shake_head, 0.05f, direction, 0.0f, 2.0f); break;
    case Row::shake_sway: values_.shake_sway = stepped(values_.shake_sway, 0.05f, direction, 0.0f, 2.0f); break;
    case Row::shake_engine: values_.shake_engine = stepped(values_.shake_engine, 0.05f, direction, 0.0f, 2.0f); break;
    case Row::shake_bumps: values_.shake_bumps = stepped(values_.shake_bumps, 0.05f, direction, 0.0f, 2.0f); break;
    case Row::shake_settle: values_.shake_settle = stepped(values_.shake_settle, 0.05f, direction, 0.0f, 1.0f); break;
    case Row::shake_settle_speed: values_.shake_settle_speed = stepped(values_.shake_settle_speed, 0.05f, direction, 0.5f, 2.0f); break;
    case Row::shake_corner: values_.shake_corner = stepped(values_.shake_corner, 0.05f, direction, 0.5f, 2.0f); break;
    case Row::shake_cabin: values_.shake_cabin = stepped(values_.shake_cabin, 0.05f, direction, 0.0f, 2.0f); break;
    case Row::recentre:
    case Row::calibrate:
    case Row::close: break;
  }
  return before.distance_m != values_.distance_m || before.width_m != values_.width_m ||
         before.height_m != values_.height_m || before.curve != values_.curve ||
         before.aspect_choice != values_.aspect_choice || before.stereo != values_.stereo || before.all_cameras_3d != values_.all_cameras_3d ||
         before.world_scale != values_.world_scale || before.render_scale != values_.render_scale || before.pacing != values_.pacing || before.window != values_.window || before.hud != values_.hud ||
         before.hud_distance_m != values_.hud_distance_m || before.hud_width_m != values_.hud_width_m || before.hud_x_m != values_.hud_x_m ||
         before.hud_y_m != values_.hud_y_m || before.pose_lead_ms != values_.pose_lead_ms || before.gen_mips != values_.gen_mips ||
         before.mip_bias[0] != values_.mip_bias[0] || before.mip_bias[1] != values_.mip_bias[1] ||
         before.mip_bias[2] != values_.mip_bias[2] || before.groups_tint != values_.groups_tint ||
         before.aniso_choice != values_.aniso_choice || before.clear_windows != values_.clear_windows || before.window_fill != values_.window_fill || before.window_hud != values_.window_hud || before.eye_render != values_.eye_render ||
         before.gs_thread != values_.gs_thread || before.shake != values_.shake ||
         before.shake_head != values_.shake_head || before.shake_sway != values_.shake_sway ||
         before.shake_engine != values_.shake_engine || before.shake_bumps != values_.shake_bumps ||
         before.shake_settle != values_.shake_settle || before.shake_settle_speed != values_.shake_settle_speed ||
         before.shake_corner != values_.shake_corner || before.shake_cabin != values_.shake_cabin;
}

Change Menu::vblank(std::uint16_t pressed) {
  if (!open_) {
    held_ = pressed;
    return Change::none;
  }
  const std::uint16_t fresh = static_cast<std::uint16_t>(pressed & ~held_);
  const std::uint16_t directions = pressed & (kUp | kDown | kLeft | kRight);
  // A held direction repeats; a new press acts at once.
  bool repeat_now = false;
  if (directions != 0 && directions == (held_ & (kUp | kDown | kLeft | kRight))) {
    ++repeat_;
    repeat_now = repeat_ >= kRepeatDelay && (repeat_ - kRepeatDelay) % kRepeatEvery == 0;
  } else {
    repeat_ = 0;
  }
  held_ = pressed;
  const auto acts = [&](std::uint16_t bit) { return (fresh & bit) != 0 || (repeat_now && (pressed & bit) != 0); };

  if (fresh & kCircle) {
    open_ = false;
    return Change::closed;
  }
  const int count = static_cast<int>(visible().size());
  if (acts(kUp)) selected_ = (selected_ + count - 1) % count;
  if (acts(kDown)) selected_ = (selected_ + 1) % count;
  const int entry = visible()[static_cast<std::size_t>(selected_)];
  if (entry < 0) {
    // A section title: Right or Cross opens / closes it, Left closes it (the cursor stays on the title).
    bool &open_section = expanded_[section_index(entry)];
    if ((fresh & kRight) || (fresh & kCross)) {
      open_section = !open_section;
      return Change::layout_menu;
    }
    if ((fresh & kLeft) && open_section) {
      open_section = false;
      return Change::layout_menu;
    }
    return Change::none;
  }
  if (fresh & kCross) {
    if (static_cast<Row>(entry) == Row::recentre) return Change::recentre;
    if (static_cast<Row>(entry) == Row::calibrate) {
      open_ = false;
      return Change::calibrate;
    }
    if (static_cast<Row>(entry) == Row::close) {
      open_ = false;
      return Change::closed;
    }
  }
  const int direction = acts(kRight) ? 1 : acts(kLeft) ? -1 : 0;
  if (direction != 0 && step(direction)) {
    const Row row = static_cast<Row>(entry);
    if (row == Row::stereo) return Change::stereo;
    if (row >= Row::gen_mips && row <= Row::window_hud) return Change::graphics;
    if (row == Row::eye_render) return Change::eye_render;
    if (row == Row::pacing) return Change::pacing;
    if (row == Row::window_rate) return Change::window;
    if (row >= Row::shake_on && row <= Row::shake_cabin) return Change::shake;
    if (row >= Row::hud_mode && row <= Row::hud_y) return Change::hud;
    if (row == Row::gs_thread) return Change::graphics;
    return Change::layout;
  }
  return Change::none;
}

std::vector<std::string> Menu::lines() const {
  // Every row's text, then the visible ones in order (titles start with "# ", "+" closed, "-" open).
  std::vector<std::string> out;
  out.push_back(format("Screen distance:  %.1f m", values_.distance_m));
  out.push_back(format("Screen width:  %.1f m", values_.width_m));
  out.push_back(format("Screen height:  %+.2f m", values_.height_m));
  out.push_back(values_.curve_supported ? format("Screen curve:  %.0f %%", values_.curve * 100.0f)
                                        : std::string("Screen curve:  not offered by this runtime"));
  // A shape other than Game stretches the picture now; the game draws its view at that shape from the next start.
  out.push_back(std::string("Screen shape:  ") + kAspectChoices[values_.aspect_choice].label +
                (values_.aspect_choice != 0 ? "  (full view after a restart)" : ""));
  const char *stereo = values_.stereo == Stereo::off     ? "Off (the screen everywhere)"
                       : values_.stereo == Stereo::mono  ? "Mono (head-tracked, no 3D)"
                       : values_.stereo == Stereo::depth ? "Depth (old, one render rebuilt in 3D)"
                                                         : "Stereo 3D (eye rendering in OPTIMIZATIONS)";
  out.push_back(std::string("Cockpit stereo:  ") + stereo);
  out.push_back(std::string("Other race cameras:  ") + (values_.all_cameras_3d ? "3D, head-tracked (as the cockpit)" : "2D screen"));
  out.push_back(format("World scale:  %.0f %%  (100 = life size, less = a smaller world)", values_.world_scale * 100.0f));
  out.push_back(values_.pose_lead_ms == Settings::kPoseLeadAuto ? std::string("Head pose lead:  Auto (the measured picture delay)")
                : values_.pose_lead_ms == 0 ? std::string("Head pose lead:  Off (the cockpit swims behind the head)")
                                            : format("Head pose lead:  %.0f ms", static_cast<float>(values_.pose_lead_ms)));
  out.push_back("Recentre view");
  out.push_back("Calibrate camera  (move the seat of the camera in use)");
  out.push_back(std::string("HUD:  ") + (values_.hud == HudMode::quad      ? "In the car (a panel facing you)"
                                         : values_.hud == HudMode::picture ? "In the picture (as the game draws it)"
                                                                           : "Off (no HUD)"));
  out.push_back(format("HUD distance:  %.2f m", values_.hud_distance_m));
  out.push_back(format("HUD width:  %.2f m", values_.hud_width_m));
  out.push_back(format("HUD horizontal:  %+.0f cm", values_.hud_x_m * 100.0f));
  out.push_back(format("HUD vertical:  %+.0f cm", values_.hud_y_m * 100.0f));
  {
    // The render resolution, shown only: "Resolution (SteamVR):  game 2560x1792 -> headset 2016x2240 per eye" (what the game draws
    // now, and each eye as resampled to SteamVR's per-eye size; SteamVR > Settings > Video changes it). The two eyes go side by side,
    // so there is no "total" (the old "[total]" doubled only the width and read as wrong). Marked while a change is applied (the game
    // pauses for it), when SteamVR's resolution asks for another multiplier than the one in use ("..."), and when a multiplier was
    // too heavy for the GPU with SteamVR (vr_resolution_change.hpp). Without SteamVR's change reports it applies at the next start.
    const std::uint32_t now = values_.render_multiplier_now;
    const std::uint32_t w = values_.render_native_width, h = values_.render_native_height;
    std::uint32_t wanted = render_multiplier_at(values_, 100);
    if (values_.render_too_heavy != 0 && wanted >= values_.render_too_heavy) wanted = std::max(values_.render_too_heavy, 2u) - 1u;
    const std::uint32_t shown = now != 0 ? now : wanted;
    char label[64];
    if (values_.render_cap != 0) {
      std::snprintf(label, sizeof label, values_.render_live ? "Resolution (SteamVR, up to %ux)" : "Resolution (SteamVR, up to %ux, at start)",
                    values_.render_cap);
    } else {
      std::snprintf(label, sizeof label, "%s", values_.render_live ? "Resolution (SteamVR)" : "Resolution (SteamVR, at start)");
    }
    char text[160];
    if (shown == 0) {
      std::snprintf(text, sizeof text, "%s:  waiting for the headset's size", label);
    } else {
      char note[48] = "";
      if (values_.render_changing) {
        std::snprintf(note, sizeof note, "  (changing: game paused)");
      } else if (values_.render_too_heavy != 0) {
        std::snprintf(note, sizeof note, "  (%ux too heavy for the GPU)", values_.render_too_heavy);
      } else if (now != 0 && wanted != 0 && now != wanted) {
        std::snprintf(note, sizeof note, "  ...");
      }
      if (values_.render_eye_width != 0 && values_.render_eye_height != 0) {
        std::snprintf(text, sizeof text, "%s:  game %ux%u -> headset %ux%u per eye%s", label, w * shown, h * shown,
                      values_.render_eye_width, values_.render_eye_height, note);
      } else {
        std::snprintf(text, sizeof text, "%s:  game %ux%u per eye%s", label, w * shown, h * shown, note);
      }
    }
    out.push_back(text);
  }
  out.push_back(std::string("Generated mip levels:  ") + (values_.gen_mips ? "On (less shimmer far away)" : "Off (as the game)"));
  out.push_back(format("Mip bias, road, track, grass:  %+.2f", values_.mip_bias[0]));
  out.push_back(format("Mip bias, trees, fences, objects:  %+.2f", values_.mip_bias[1]));
  out.push_back(format("Mip bias, cars:  %+.2f   (+ softer, - sharper)", values_.mip_bias[2]));
  out.push_back(std::string("Show texture groups:  ") + (values_.groups_tint ? "On (road red, trees green, cars blue)" : "Off"));
  out.push_back(kAnisoChoices[values_.aniso_choice] == 0 ? std::string("Anisotropic filtering:  Off")
                                                         : format("Anisotropic filtering:  %.0fx", static_cast<float>(kAnisoChoices[values_.aniso_choice])));
  out.push_back(std::string("Car windows:  ") + (values_.clear_windows ? "Clear (the glass is left out in the cockpit)" : "As the game (tinted glass stays)"));
  out.push_back(std::string("Game window:  ") + (values_.window_fill ? "Fill the width (cut top and bottom)" : "Fit the height (bars at the sides)"));
  out.push_back(std::string("Window HUD:  ") + (values_.window_hud == WindowHud::fit       ? "Fit the window (whole, its own shape)"
                                                : values_.window_hud == WindowHud::headset ? "As in the headset (the panel)"
                                                                                           : "As the game drew it"));
  const EyeRender eyes = values_.eye_render;
  out.push_back(std::string("Eye rendering (dual):  ") +
                (eyes == EyeRender::single_pass      ? "Single-pass stereo (recommended)"
                 : eyes == EyeRender::alternate      ? "Alternate eyes (each eye 30 Hz)"
                 : eyes == EyeRender::full           ? "Full (two renders, slowest)"
                 : eyes == EyeRender::left_from_game ? "Left from game (old)"
                                                     : "Cars only (old, cockpit doubles)") +
                "   [vr.ini: GT4_VR_EYE_RENDER]");
  out.push_back(std::string("Headset pacing:  ") + (values_.pacing == Pacing::game ? "Follow the game (SteamVR throttles, recommended)"
                                                                                  : "Every refresh (re-shows the last picture)") +
                "   [vr.ini: GT4_VR_PACING]");
  out.push_back(std::string("Desktop window:  ") + (values_.window == WindowRate::game   ? "Every game frame (smooth, to record)"
                                                    : values_.window == WindowRate::half ? "30 Hz (lighter, recommended)"
                                                                                         : "Off (still picture; F2 menu stays visible)"));
  out.push_back(std::string("GS GPU thread (experimental):  ") + (values_.gs_thread ? "On" : "Off (as the launcher)"));
  out.push_back(std::string("Head shake:  ") + (values_.shake ? "On" : "Off (the car's motion is not shown in the view)"));
  {
    const int preset = shake_preset_of(values_);
    out.push_back(std::string("Shake preset:  ") + (preset >= 0 ? kShakePresets[preset].name : "Custom"));
  }
  out.push_back(format("Shake strength (all):  %.0f %%", values_.shake_head * 100.0f));
  out.push_back(format("Road sway:  %.0f %%", values_.shake_sway * 100.0f));
  out.push_back(format("Engine vibration:  %.0f %%", values_.shake_engine * 100.0f));
  out.push_back(format("Bumps, kerbs and collisions:  %.0f %%", values_.shake_bumps * 100.0f));
  out.push_back(format("Settle on straights:  %.0f %%  (0 = the eye always shakes)", values_.shake_settle * 100.0f));
  out.push_back(format("Settle speed:  %.0f %%  (how fast it calms and wakes)", values_.shake_settle_speed * 100.0f));
  out.push_back(format("Cornering sensitivity:  %.0f %%  (how early a bend wakes it)", values_.shake_corner * 100.0f));
  out.push_back(format("Cabin shake:  %.0f %%  (the car shakes under a calmer view; CoreGS 2.0)", values_.shake_cabin * 100.0f));
  out.push_back("Close  (Circle / F2)");
  std::vector<std::string> shown;
  for (int entry : visible()) {
    if (entry == kSectionVr) shown.push_back(expanded_[0] ? "# -  VR" : "# +  VR");
    else if (entry == kSectionHud) shown.push_back(expanded_[3] ? "# -  HUD" : "# +  HUD");
    else if (entry == kSectionGraphics) shown.push_back(expanded_[1] ? "# -  GRAPHICS" : "# +  GRAPHICS");
    else if (entry == kSectionOptimizations) shown.push_back(expanded_[2] ? "# -  OPTIMIZATIONS" : "# +  OPTIMIZATIONS");
    else if (entry == kSectionShake) shown.push_back(expanded_[4] ? "# -  CAMERA SHAKE" : "# +  CAMERA SHAKE");
    else shown.push_back(out[static_cast<std::size_t>(entry)]);
  }
  return shown;
}

}  // namespace gt4::vr::menu
