// CTest native_vr_menu: the F2 menu rules of vr_menu.hpp.
#include "vr_menu.hpp"

#include <cmath>
#include <cstdio>
#include <string>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

using namespace gt4::vr::menu;

bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

// A press: one VBlank down, one VBlank up.
Change press(Menu &menu, std::uint16_t button) {
  const Change change = menu.vblank(button);
  menu.vblank(0);
  return change;
}

// Opens both sections (the menu starts with them closed) and puts the cursor on the first VR row (Screen distance), so the checks
// below walk the rows as before.
void open_all(Menu &m) {
  press(m, kRight);                                   // VR title (entry 0): open
  for (int i = 0; i < 13; ++i) press(m, kDown);       // the GRAPHICS title: after VR's title, its 11 rows and the HUD title
  press(m, kRight);                                   // open
  for (int i = 0; i < 12; ++i) press(m, kUp);         // back to entry 1, Screen distance
}

}  // namespace

int main() {
  Menu menu(Values{});
  check(!menu.is_open(), "the menu starts closed");
  check(menu.vblank(kRight) == Change::none, "a closed menu ignores the pad");
  menu.open();
  check(menu.vblank(kCross) == Change::none, "a button held while opening is not a menu press");
  menu.vblank(0);
  open_all(menu);
  check(press(menu, kRight) == Change::layout && near(menu.values().distance_m, 2.6f), "right adds 0.1 m to the distance");
  check(press(menu, kLeft) == Change::layout && near(menu.values().distance_m, 2.5f), "left takes it back exactly");
  for (int i = 0; i < 40; ++i) press(menu, kLeft);
  check(near(menu.values().distance_m, 0.5f), "the distance stops at 0.5 m");

  // Holding a direction repeats after the delay.
  menu.vblank(0);
  int changes = 0;
  for (int i = 0; i < 1 + 18 + 3 * 5; ++i) changes += menu.vblank(kRight) == Change::layout ? 1 : 0;
  menu.vblank(0);
  check(changes == 1 + 6, "a held direction: one step, then one every 3 VBlanks after 0.3 s");

  press(menu, kDown);
  check(menu.selected() == 2, "down selects the next row");
  press(menu, kUp);
  press(menu, kUp);
  press(menu, kUp);
  check(menu.selected() == static_cast<int>(menu.visible().size()) - 1, "up from the first entry wraps to the last");

  // Shape cycles through the choices.
  Menu shapes(Values{});
  shapes.open();
  shapes.vblank(0);
  open_all(shapes);
  for (int i = 0; i < static_cast<int>(Row::shape); ++i) press(shapes, kDown);
  press(shapes, kRight);
  check(shapes.values().aspect_choice == 1, "right on the shape row picks 16:9");
  press(shapes, kLeft);
  press(shapes, kLeft);
  check(shapes.values().aspect_choice == kAspectChoiceCount - 1, "the shape choices wrap");
  check(aspect_choice_for(32.0f / 9.0f) == 3 && aspect_choice_for(0.0f) == 0, "aspect_choice_for finds 32:9 and Game");

  // Stereo row reports a stereo change.
  press(shapes, kDown);
  check(shapes.values().stereo == gt4::vr::Stereo::dual, "Stereo 3D is the default");
  check(press(shapes, kRight) == Change::stereo && shapes.values().stereo == gt4::vr::Stereo::off, "stereo dual wraps to off");
  check(press(shapes, kRight) == Change::stereo && shapes.values().stereo == gt4::vr::Stereo::mono, "off -> mono");
  check(press(shapes, kRight) == Change::stereo && shapes.values().stereo == gt4::vr::Stereo::dual, "mono -> dual (depth is no longer offered)");
  // Other race cameras: 3D (head-tracked, as the cockpit) by default; one press makes them the 2D screen, another brings 3D back.
  press(shapes, kDown);
  check(shapes.values().all_cameras_3d &&
            shapes.lines()[static_cast<std::size_t>(shapes.selected_line())] == "Other race cameras:  3D, head-tracked (as the cockpit)",
        "every race camera is 3D by default");
  check(press(shapes, kRight) == Change::layout && !shapes.values().all_cameras_3d &&
            shapes.lines()[static_cast<std::size_t>(shapes.selected_line())] == "Other race cameras:  2D screen",
        "the other race cameras can be the 2D screen");
  check(press(shapes, kLeft) == Change::layout && shapes.values().all_cameras_3d, "and 3D again");
  press(shapes, kDown);
  check(press(shapes, kLeft) == Change::layout && std::fabs(shapes.values().world_scale - 1.15f) < 1e-4f, "the world scale starts at 120 % and steps by 5 %");
  for (int i = 0; i < 20; ++i) press(shapes, kLeft);
  check(std::fabs(shapes.values().world_scale - 0.5f) < 1e-4f, "the world scale stops at 50 %");
  check(shapes.lines()[static_cast<std::size_t>(shapes.selected_line())].rfind("World scale:  50 %", 0) == 0, "the row shows the world scale");
  {
    Values old;
    old.stereo = gt4::vr::Stereo::depth;  // from an older settings file
    Menu depth(old);
    depth.open();
    depth.vblank(0);
    open_all(depth);
    for (int i = 0; i < static_cast<int>(Row::stereo); ++i) press(depth, kDown);
    check(press(depth, kRight) == Change::stereo && depth.values().stereo == gt4::vr::Stereo::mono, "a step from depth goes into the offered modes");
  }
  // Head pose lead: starts at Auto, right gives 5 ms, left twice goes back past Auto to Off and stops there.
  press(shapes, kDown);
  check(shapes.values().pose_lead_ms == gt4::vr::Settings::kPoseLeadAuto, "the head pose lead starts at Auto");
  check(press(shapes, kRight) == Change::layout && shapes.values().pose_lead_ms == 5, "right on Auto gives a 5 ms lead");
  press(shapes, kLeft);
  check(press(shapes, kLeft) == Change::layout && shapes.values().pose_lead_ms == 0, "left from Auto turns the lead off");
  check(press(shapes, kLeft) == Change::none && shapes.values().pose_lead_ms == 0, "Off is the first choice");
  {
    Values odd;
    odd.pose_lead_ms = 22;  // from the settings file, not a menu choice
    Menu lead(odd);
    lead.open();
    lead.vblank(0);
    open_all(lead);
    for (int i = 0; i < static_cast<int>(Row::pose_lead); ++i) press(lead, kDown);
    press(lead, kRight);
    check(lead.values().pose_lead_ms == 30, "a lead of 22 ms from the file steps up to 30 (from 25, the nearest choice above)");
    check(lead.lines()[static_cast<std::size_t>(lead.selected_line())] == "Head pose lead:  30 ms", "the lead row shows its milliseconds");
  }

  // Curve stays put when the runtime cannot draw it.
  Values flat_only;
  flat_only.curve_supported = false;
  Menu flat(flat_only);
  flat.open();
  flat.vblank(0);
  open_all(flat);
  for (int i = 0; i < static_cast<int>(Row::curve); ++i) press(flat, kDown);
  check(press(flat, kRight) == Change::none && flat.values().curve == 0.0f, "no curve without the runtime's support");

  // Actions.
  for (int i = static_cast<int>(Row::curve); i < static_cast<int>(Row::recentre); ++i) press(flat, kDown);
  check(press(flat, kCross) == Change::recentre && flat.is_open(), "Cross on Recentre recentres and keeps the menu");
  press(flat, kDown);  // Calibrate camera
  press(flat, kDown);  // the HUD title (closed)
  // GRAPHICS: generated mips toggle, the bias steps by a quarter level, anisotropy walks its choices; all report Change::graphics.
  press(flat, kDown);  // the GRAPHICS title
  press(flat, kDown);  // Render resolution (shown only: SteamVR's setting decides)
  const auto resolution_row = [&] { return flat.lines()[static_cast<std::size_t>(flat.selected_line())]; };
  check(resolution_row() == "Resolution (SteamVR):  waiting for the headset's size",
        "the render resolution row before the renderer reported its numbers");
  flat.set_render(5, 5, 12, 640, 448);
  check(resolution_row() == "Resolution (SteamVR):  game 3200x2240 per eye", "the render resolution row shows what the game draws");
  check(press(flat, kLeft) == Change::none && press(flat, kRight) == Change::none && flat.values().render_scale == 100,
        "Left and Right change nothing on it (SteamVR's resolution setting decides)");
  flat.set_render(5, 4, 12, 640, 448);
  check(resolution_row() == "Resolution (SteamVR):  game 2560x1792 per eye  ...",
        "the game at another multiplier than SteamVR's resolution asks for is marked");
  flat.set_render(5, 5, 12, 640, 448);
  {
    // With the headset's numbers (Index at SteamVR 100 %): the renderer's own rule, and what each eye gets.
    Menu index(Values{});
    index.open();
    index.vblank(0);
    open_all(index);  // the GRAPHICS section holds the row
    index.set_render(4, 4, 12, 640, 448, 2402, 2192, 2016, 2240);
    check(render_multiplier_at(index.values(), 100) == 4, "the menu's multiplier is the renderer's (Index at SteamVR 100 %: 4x)");
    const auto row = [&] {
      for (const std::string &line : index.lines()) {
        if (line.rfind("Resolution", 0) == 0) return line;
      }
      return std::string();
    };
    check(row() == "Resolution (SteamVR):  game 2560x1792 -> headset 2016x2240 per eye", "what the game draws and each eye gets");
    index.set_render_change(true, 0, true);
    check(row() == "Resolution (SteamVR):  game 2560x1792 -> headset 2016x2240 per eye  (changing: game paused)",
          "a change being applied says the game is paused");
    index.set_render(5, 5, 12, 640, 448, 2690, 2455, 2258, 2509);
    index.set_render_change(false, 5, true);
    index.set_render(5, 4, 12, 640, 448, 2690, 2455, 2258, 2509);
    check(row() == "Resolution (SteamVR):  game 2560x1792 -> headset 2258x2509 per eye  (5x too heavy for the GPU)",
          "a multiplier the GPU could not keep up with is named, and the one in use is not marked as pending");
    index.set_render_change(false, 0, false);
    check(row().rfind("Resolution (SteamVR, at start):", 0) == 0, "without SteamVR's change reports it applies at the next start");
  }
  press(flat, kDown);
  check(press(flat, kRight) == Change::graphics && flat.values().gen_mips, "right turns generated mips on");
  press(flat, kDown);
  check(press(flat, kRight) == Change::graphics && std::fabs(flat.values().mip_bias[0] - -1.75f) < 1e-4f, "the road mip bias steps by 0.25");
  press(flat, kDown);
  press(flat, kDown);
  press(flat, kDown);
  check(press(flat, kRight) == Change::graphics && flat.values().groups_tint, "the texture groups tint turns on");
  press(flat, kDown);
  check(press(flat, kRight) == Change::graphics && kAnisoChoices[flat.values().aniso_choice] == 2, "anisotropy off -> 2x");
  press(flat, kDown);
  check(!flat.values().clear_windows && flat.lines()[static_cast<std::size_t>(flat.selected_line())].rfind("Car windows:  As the game", 0) == 0,
        "the car windows stay as the game draws them by default");
  check(press(flat, kRight) == Change::graphics && flat.values().clear_windows, "the clear windows choice turns on");
  press(flat, kDown);
  check(!flat.values().window_fill && flat.lines()[static_cast<std::size_t>(flat.selected_line())].rfind("Game window:  Fit the height", 0) == 0,
        "the game window fits the VR picture's height by default");
  check(press(flat, kRight) == Change::graphics && flat.values().window_fill, "the game window can fill its width");
  press(flat, kDown);
  check(flat.values().window_hud == gt4::vr::WindowHud::fit &&
            flat.lines()[static_cast<std::size_t>(flat.selected_line())].rfind("Window HUD:  Fit the window", 0) == 0,
        "the game window fits the whole HUD in by default");
  check(press(flat, kRight) == Change::graphics && flat.values().window_hud == gt4::vr::WindowHud::headset, "fit -> as in the headset");
  check(press(flat, kRight) == Change::graphics && flat.values().window_hud == gt4::vr::WindowHud::game, "-> as the game drew it");
  check(press(flat, kRight) == Change::graphics && flat.values().window_hud == gt4::vr::WindowHud::fit, "-> fit again");
  check(press(flat, kLeft) == Change::graphics && flat.values().window_hud == gt4::vr::WindowHud::game, "and back");
  press(flat, kDown);  // the OPTIMIZATIONS title (closed)
  press(flat, kDown);  // the CAMERA SHAKE title (closed)
  press(flat, kDown);
  check(press(flat, kCross) == Change::closed && !flat.is_open(), "Cross on Close closes");
  flat.open();
  flat.vblank(0);
  check(press(flat, kCircle) == Change::closed && !flat.is_open(), "Circle closes from any row");
  {
    Menu fresh(Values{});
    fresh.open();
    fresh.vblank(0);
    check(fresh.lines().size() == 6, "the menu opens small: five section titles and Close");
    check(press(fresh, kRight) == Change::layout_menu && fresh.lines().size() == 6 + 11, "Right on VR opens its 11 rows");
    check(press(fresh, kLeft) == Change::layout_menu && fresh.lines().size() == 6, "Left on VR closes it");
    // HUD: the second title; its rows place the panel in the car, and report Change::hud.
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "# +  HUD", "the second title is HUD");
    check(press(fresh, kRight) == Change::layout_menu && fresh.lines().size() == 6 + 5, "Right on HUD opens its 5 rows");
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "HUD:  In the car (a panel facing you)", "the HUD is a panel in the car");
    check(press(fresh, kRight) == Change::hud && fresh.values().hud == gt4::vr::HudMode::picture, "then in the picture");
    check(press(fresh, kRight) == Change::hud && fresh.values().hud == gt4::vr::HudMode::off, "then off");
    check(press(fresh, kRight) == Change::hud && fresh.values().hud == gt4::vr::HudMode::quad, "and back to the panel");
    press(fresh, kDown);
    check(press(fresh, kRight) == Change::hud && std::fabs(fresh.values().hud_distance_m - 1.35f) < 1e-4f, "the distance steps by 5 cm");
    press(fresh, kDown);
    check(press(fresh, kLeft) == Change::hud && std::fabs(fresh.values().hud_width_m - 1.45f) < 1e-4f &&
              fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "HUD width:  1.45 m", "the width steps by 5 cm");
    press(fresh, kDown);
    check(press(fresh, kRight) == Change::hud && std::fabs(fresh.values().hud_x_m - 0.01f) < 1e-4f &&
              fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "HUD horizontal:  +1 cm", "the horizontal move steps by 1 cm");
    press(fresh, kDown);
    check(press(fresh, kLeft) == Change::hud && std::fabs(fresh.values().hud_y_m + 0.13f) < 1e-4f, "the vertical move steps by 1 cm");
    for (int i = 0; i < 5; ++i) press(fresh, kUp);
    check(press(fresh, kLeft) == Change::layout_menu && fresh.lines().size() == 6, "Left on HUD closes it");
    // OPTIMIZATIONS: one row, the eye rendering, which walks full -> left from game -> alternate -> cars only and reports its change.
    press(fresh, kDown);
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "# +  OPTIMIZATIONS", "the fourth title is OPTIMIZATIONS");
    check(press(fresh, kRight) == Change::layout_menu && fresh.lines().size() == 10, "Right on OPTIMIZATIONS opens its rows");
    press(fresh, kDown);
    check(fresh.values().eye_render == gt4::vr::EyeRender::single_pass, "the eye rendering starts at single-pass stereo");
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].find("Single-pass stereo (recommended)") != std::string::npos, "single pass is the recommended one");
    // Shown only: the heavy modes are chosen in vr.ini (GT4_VR_EYE_RENDER), never live from the menu.
    check(press(fresh, kRight) == Change::none && fresh.values().eye_render == gt4::vr::EyeRender::single_pass, "Right leaves the eye rendering alone");
    check(press(fresh, kLeft) == Change::none && fresh.values().eye_render == gt4::vr::EyeRender::single_pass, "and so does Left");
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].find("GT4_VR_EYE_RENDER") != std::string::npos, "the row says where to change it");
    {
      Values heavy;
      heavy.eye_render = gt4::vr::EyeRender::full;
      Menu from_ini(heavy);
      check(from_ini.lines().size() == 6 && from_ini.values().eye_render == gt4::vr::EyeRender::full, "a mode chosen in vr.ini is kept");
    }
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].rfind("Headset pacing:  Follow the game", 0) == 0,
          "the headset pacing follows the game by default");
    check(press(fresh, kRight) == Change::none && fresh.values().pacing == gt4::vr::Pacing::game, "the pacing is shown only, vr.ini changes it");
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].find("GT4_VR_PACING") != std::string::npos, "and the row says where");
    // The desktop window while in VR (2026-12-03): 30 Hz by default; Right walks to every game frame, then off.
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].rfind("Desktop window:  30 Hz", 0) == 0 &&
              fresh.values().window == gt4::vr::WindowRate::half,
          "the desktop window runs at 30 Hz in VR by default");
    check(press(fresh, kRight) == Change::window && fresh.values().window == gt4::vr::WindowRate::game &&
              fresh.lines()[static_cast<std::size_t>(fresh.selected_line())].find("Every game frame") != std::string::npos,
          "30 Hz -> every game frame (smooth, to record)");
    check(press(fresh, kRight) == Change::window && fresh.values().window == gt4::vr::WindowRate::off, "-> off");
    check(press(fresh, kLeft) == Change::window && fresh.values().window == gt4::vr::WindowRate::game, "and back");
    // CAMERA SHAKE: off by default; a preset sets the levels, a level changed by hand makes it Custom.
    press(fresh, kDown);  // the GS GPU thread row
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "# +  CAMERA SHAKE", "the fifth title is CAMERA SHAKE");
    check(press(fresh, kRight) == Change::layout_menu && fresh.lines().size() == 10 + 10, "Right on CAMERA SHAKE opens its 10 rows");
    press(fresh, kDown);
    check(!fresh.values().shake, "the head shake starts off");
    check(press(fresh, kRight) == Change::shake && fresh.values().shake, "the head shake turns on");
    press(fresh, kDown);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Shake preset:  Subtle", "the shake starts at the Subtle preset (owner, 2026-11-26)");
    check(press(fresh, kRight) == Change::shake && fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Shake preset:  Road", "Subtle -> Road");
    check(press(fresh, kRight) == Change::shake && fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Shake preset:  Rally" &&
              std::fabs(fresh.values().shake_bumps - 1.8f) < 1e-4f,
          "the next preset is Rally and sets the levels");
    press(fresh, kDown);
    press(fresh, kDown);
    check(press(fresh, kRight) == Change::shake && std::fabs(fresh.values().shake_sway - 1.25f) < 1e-4f, "a level steps by 5 %");
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line() - 1)] == "Shake strength (all):  130 %" &&
              fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Road sway:  125 %",
          "the levels show in percent");
    press(fresh, kUp);
    press(fresh, kUp);
    check(fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Shake preset:  Custom", "a hand-set level makes the preset Custom");
    check(press(fresh, kLeft) == Change::shake && fresh.lines()[static_cast<std::size_t>(fresh.selected_line())] == "Shake preset:  Earthquake",
          "back from Custom goes to the last preset");
  }

  {
    // Calibrate camera: Cross closes the menu and asks for the calibration.
    Menu calibrate(Values{});
    calibrate.open();
    calibrate.vblank(0);
    press(calibrate, kRight);
    for (int i = 0; i < static_cast<int>(Row::calibrate) + 1; ++i) press(calibrate, kDown);
    check(calibrate.lines()[static_cast<std::size_t>(calibrate.selected_line())].find("Calibrate camera") != std::string::npos, "the VR section ends with Calibrate camera");
    check(press(calibrate, kCross) == Change::calibrate && !calibrate.is_open(), "Cross on Calibrate camera closes the menu and starts it");
    float offset[3] = {};
    calibration_step(offset, kCalForward);
    check(near(offset[2], -kCalibrationStep) && offset[0] == 0.0f && offset[1] == 0.0f, "W moves the camera forward (-z)");
    calibration_step(offset, kCalBack);
    check(offset[2] == 0.0f, "S moves it back to exactly where it was");
    calibration_step(offset, kCalRight | kCalUp | kCalFast);
    check(near(offset[0], 4.0f * kCalibrationStep) && near(offset[1], 4.0f * kCalibrationStep), "D and E with Shift: right and up, four times faster");
    calibration_step(offset, kCalLeft | kCalDown);
    check(near(offset[0], 3.0f * kCalibrationStep) && near(offset[1], 3.0f * kCalibrationStep), "A and Q: left and down");
    for (int i = 0; i < 2000; ++i) calibration_step(offset, kCalDown | kCalFast);
    check(near(offset[1], -gt4::vr::Settings::kCameraOffsetMax), "the offset stops at 1 m");
    const float zero[3] = {0.0f, 0.02f, -0.015f};
    const auto lines = calibration_lines(18, zero);
    check(lines.size() == 6 && lines[1] == "Camera:  Cockpit" && lines[2] == "Right +0.0 cm   Up +2.0 cm   Forward +1.5 cm",
          "the panel names the camera and its offset (forward is -z)");
    check(calibration_lines(0xFFFFFFFFu, zero)[1].rfind("Switch to an in-car camera", 0) == 0, "without an in-car camera it says so");
  }

  if (failures == 0) std::printf("PASS: vr menu\n");
  return failures == 0 ? 0 : 1;
}
