// CTest native_vr_settings: the GT4_VR* rules of vr_settings.hpp.
#include "vr_settings.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

int failures = 0;

void check(bool condition, const char *what) {
  if (!condition) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

gt4::vr::Settings parse_with(const std::map<std::string, std::string> &values) {
  return gt4::vr::parse([&](const char *name) -> const char * {
    const auto found = values.find(name);
    return found == values.end() ? nullptr : found->second.c_str();
  });
}

bool refuses(const std::map<std::string, std::string> &values) {
  try {
    parse_with(values);
  } catch (const std::invalid_argument &) {
    return true;
  }
  return false;
}

}  // namespace

int main() {
  using gt4::vr::Stereo;
  const auto unset = parse_with({});
  check(!unset.enabled, "VR is off when GT4_VR is unset");
  check(unset.stereo == Stereo::dual, "Stereo 3D is the default mode (owner, 2026-11-25)");
  check(parse_with({{"GT4_VR_STEREO", "mono"}}).stereo == Stereo::mono, "stereo mono");
  check(parse_with({{"GT4_VR_STEREO", "depth"}}).stereo == Stereo::depth, "stereo depth");
  check(unset.world_scale == 1.2f, "the world scale defaults to 120 % (owner, 2026-11-25)");
  check(unset.screen_distance_m == 2.5f && unset.screen_width_m == 4.0f, "default virtual screen 4 m wide at 2.5 m");
  check(!parse_with({{"GT4_VR", ""}}).enabled, "empty GT4_VR is off");
  check(!parse_with({{"GT4_VR", "0"}}).enabled, "GT4_VR=0 is off");
  check(parse_with({{"GT4_VR", "1"}}).enabled, "GT4_VR=1 is on");
  check(refuses({{"GT4_VR", "yes"}}), "GT4_VR=yes is refused");
  check(parse_with({{"GT4_VR_STEREO", "off"}}).stereo == Stereo::off, "stereo off");
  check(parse_with({{"GT4_VR_STEREO", "dual"}}).stereo == Stereo::dual, "stereo dual");
  check(refuses({{"GT4_VR_STEREO", "sbs"}}), "an unknown stereo mode is refused");
  check(parse_with({{"GT4_VR_SCREEN_DISTANCE", "3.5"}}).screen_distance_m == 3.5f, "screen distance read");
  check(refuses({{"GT4_VR_SCREEN_DISTANCE", "0.1"}}), "screen distance below 0.5 m is refused");
  check(refuses({{"GT4_VR_SCREEN_WIDTH", "4m"}}), "a width with a unit is refused");
  // GRAPHICS (F2 menu): unset by default (CoreGS's own variables decide), read and range-checked when set.
  check(unset.gen_mips == -1 && unset.aniso == -1 && unset.mip_bias_road == gt4::vr::Settings::kUnsetBias &&
        unset.mip_groups_tint == -1, "graphics unset by default");
  check(parse_with({{"GT4_VR_GEN_MIPS", "1"}}).gen_mips == 1, "generated mips read");
  check(parse_with({{"GT4_VR_MIP_BIAS_ROAD", "-2"}}).mip_bias_road == -2.0f, "road mip bias read");
  check(parse_with({{"GT4_VR_MIP_BIAS_FOLIAGE", "-5.5"}}).mip_bias_foliage == -5.5f, "foliage mip bias down to -6");
  check(parse_with({{"GT4_VR_MIP_BIAS_CARS", "1"}}).mip_bias_cars == 1.0f, "cars mip bias read");
  check(refuses({{"GT4_VR_MIP_BIAS_ROAD", "-7"}}), "a mip bias below -6 is refused");
  check(parse_with({{"GT4_VR_ANISO", "8"}}).aniso == 8, "anisotropy read");
  check(refuses({{"GT4_VR_ANISO", "3"}}), "anisotropy other than 0, 2, 4, 8, 16 is refused");
  check(parse_with({{"GT4_VR_WORLD_SCALE", "0.8"}}).world_scale == 0.8f, "world scale read");
  check(!unset.window_fill && parse_with({{"GT4_VR_WINDOW_FILL", "1"}}).window_fill && refuses({{"GT4_VR_WINDOW_FILL", "x"}}) &&
            config_file_text(parse_with({{"GT4_VR_WINDOW_FILL", "1"}})).find("GT4_VR_WINDOW_FILL=1") != std::string::npos,
        "the game window fills its width only when asked, and the choice is saved");
  check(!unset.clear_windows && parse_with({{"GT4_VR_CLEAR_WINDOWS", "1"}}).clear_windows && refuses({{"GT4_VR_CLEAR_WINDOWS", "2"}}) &&
            config_file_text(parse_with({{"GT4_VR_CLEAR_WINDOWS", "1"}})).find("GT4_VR_CLEAR_WINDOWS=1") != std::string::npos,
        "the clear windows choice is off by default, reads and is saved");
  check(unset.resolution_max == 3 && parse_with({{"GT4_VR_RESOLUTION", "5"}}).resolution_max == 5 &&
            parse_with({{"GT4_VR_RESOLUTION", "match"}}).resolution_max == gt4::vr::Settings::kResolutionMatch &&
            refuses({{"GT4_VR_RESOLUTION", "0"}}) && refuses({{"GT4_VR_RESOLUTION", "9"}}) && refuses({{"GT4_VR_RESOLUTION", "3x"}}) &&
            config_file_text(unset).find("GT4_VR_RESOLUTION=3") != std::string::npos &&
            config_file_text(parse_with({{"GT4_VR_RESOLUTION", "match"}})).find("GT4_VR_RESOLUTION=match") != std::string::npos,
        "GT4_VR_RESOLUTION: the largest render multiplier is 3 by default, 1 to 8 or match (no largest) when asked, and it is saved");
  check(unset.all_cameras_3d && !parse_with({{"GT4_VR_ALL_CAMERAS_3D", "0"}}).all_cameras_3d &&
            parse_with({{"GT4_VR_ALL_CAMERAS_3D", "1"}}).all_cameras_3d && refuses({{"GT4_VR_ALL_CAMERAS_3D", "2"}}) &&
            config_file_text(parse_with({{"GT4_VR_ALL_CAMERAS_3D", "0"}})).find("GT4_VR_ALL_CAMERAS_3D=0") != std::string::npos,
        "GT4_VR_ALL_CAMERAS_3D: every race camera in 3D by default, 0 the 2D screen for the others, anything else refused");
  check(unset.gs_thread == -1 && parse_with({{"GT4_VR_GS_THREAD", "on"}}).gs_thread == 1 &&
            parse_with({{"GT4_VR_GS_THREAD", "off"}}).gs_thread == 0 &&
            parse_with({{"GT4_VR_GS_THREAD", "launcher"}}).gs_thread == -1 && refuses({{"GT4_VR_GS_THREAD", "1"}}) &&
            config_file_text(unset).find("GT4_VR_GS_THREAD=launcher") != std::string::npos &&
            config_file_text(parse_with({{"GT4_VR_GS_THREAD", "on"}})).find("GT4_VR_GS_THREAD=on") != std::string::npos,
        "GT4_VR_GS_THREAD: as the launcher by default, on or off when asked, and it is saved");
  check(!unset.shake && std::fabs(unset.shake_head - 0.6f) < 1e-4f && std::fabs(unset.shake_sway - 0.6f) < 1e-4f, "the head shake is off by default, at the Subtle levels (60 %)");
  {
    const gt4::vr::Settings shaken = parse_with({{"GT4_VR_SHAKE", "1"}, {"GT4_VR_SHAKE_HEAD", "50"}, {"GT4_VR_SHAKE_BUMPS", "180"}});
    check(shaken.shake && std::fabs(shaken.shake_head - 0.5f) < 1e-4f && std::fabs(shaken.shake_bumps - 1.8f) < 1e-4f, "the shake switch and levels read (percent)");
    check(unset.shake_cabin == 1.0f && std::fabs(parse_with({{"GT4_VR_SHAKE_CABIN", "150"}}).shake_cabin - 1.5f) < 1e-4f &&
              refuses({{"GT4_VR_SHAKE_CABIN", "300"}}) &&
              config_file_text(parse_with({{"GT4_VR_SHAKE_CABIN", "80"}})).find("GT4_VR_SHAKE_CABIN=80") != std::string::npos,
          "the cabin shake strength starts at 100 %, reads (percent) and is saved");
    check(std::fabs(unset.shake_settle - 0.65f) < 1e-4f && unset.shake_settle_speed == 1.0f && unset.shake_corner == 1.0f,
          "the settling starts at 65 %, normal speed and sensitivity");
    check(std::fabs(parse_with({{"GT4_VR_SHAKE_SETTLE", "40"}, {"GT4_VR_SHAKE_CORNER", "150"}}).shake_corner - 1.5f) < 1e-4f &&
              refuses({{"GT4_VR_SHAKE_SETTLE", "120"}}) && refuses({{"GT4_VR_SHAKE_SETTLE_SPEED", "20"}}),
          "the settling levels read (percent) and out of range ones are refused");
    check(refuses({{"GT4_VR_SHAKE", "yes"}}) && refuses({{"GT4_VR_SHAKE_SWAY", "250"}}), "a bad shake switch or a level above 200 % is refused");
    const gt4::vr::Settings again = parse_with({{"GT4_VR_SHAKE", "1"}, {"GT4_VR_SHAKE_ENGINE", "120"}});
    const std::string text = config_file_text(again);
    check(text.find("GT4_VR_SHAKE=1") != std::string::npos && text.find("GT4_VR_SHAKE_ENGINE=120") != std::string::npos, "the shake is saved in vr.ini");
  }
  check(refuses({{"GT4_VR_WORLD_SCALE", "0.3"}}) && refuses({{"GT4_VR_WORLD_SCALE", "2.5"}}), "a world scale outside 0.5 .. 2 is refused");
  check(std::fabs(parse_with({{"GT4_VR_DEPTH_SCALE", "1.25"}}).world_scale - 0.8f) < 1e-4f, "the older depth scale reads as 1 / world scale");
  check(unset.pose_lead_ms == gt4::vr::Settings::kPoseLeadAuto, "the head pose lead defaults to auto");
  using gt4::vr::EyeRender;
  check(unset.eye_render == EyeRender::single_pass, "dual stereo's eye rendering defaults to single-pass stereo");
  check(parse_with({{"GT4_VR_EYE_RENDER", "alternate"}}).eye_render == EyeRender::alternate &&
            parse_with({{"GT4_VR_EYE_RENDER", "left_from_game"}}).eye_render == EyeRender::left_from_game &&
            parse_with({{"GT4_VR_EYE_RENDER", "cars_only"}}).eye_render == EyeRender::cars_only &&
            parse_with({{"GT4_VR_EYE_RENDER", "single_pass"}}).eye_render == EyeRender::single_pass, "eye rendering read");
  check(refuses({{"GT4_VR_EYE_RENDER", "both"}}), "an unknown eye rendering is refused");
  check(parse_with({{"GT4_VR_FULL_EYES", "1"}, {"GT4_VR_REAL_LEFT", "1"}}).eye_render == EyeRender::left_from_game &&
            parse_with({{"GT4_VR_FULL_EYES", "1"}, {"GT4_VR_ALTERNATE_EYES", "1"}}).eye_render == EyeRender::alternate &&
            parse_with({{"GT4_VR_FULL_EYES", "0"}}).eye_render == EyeRender::cars_only, "the older switches still choose it");
  check(parse_with({{"GT4_VR_POSE_LEAD", "0"}}).pose_lead_ms == 0 && parse_with({{"GT4_VR_POSE_LEAD", "auto"}}).pose_lead_ms == -1 &&
            parse_with({{"GT4_VR_POSE_LEAD", "25"}}).pose_lead_ms == 25, "head pose lead read: off, auto, milliseconds");
  check(refuses({{"GT4_VR_POSE_LEAD", "80"}}) && refuses({{"GT4_VR_POSE_LEAD", "soon"}}), "a head pose lead past 60 ms or not a number is refused");
  check(unset.screen_aspect == 0.0f && unset.screen_curve == 0.0f && unset.screen_height_m == 0.0f,
        "the screen follows the game's shape, flat, at eye height by default");
  check(parse_with({{"GT4_VR_SCREEN_ASPECT", "auto"}}).screen_aspect == 0.0f, "screen aspect auto");
  check(parse_with({{"GT4_VR_SCREEN_ASPECT", "32:9"}}).screen_aspect == 32.0f / 9.0f, "screen aspect 32:9");
  check(parse_with({{"GT4_VR_SCREEN_ASPECT", "2.39"}}).screen_aspect == 2.39f, "screen aspect as a decimal");
  check(refuses({{"GT4_VR_SCREEN_ASPECT", "9:0"}}), "a zero height is refused");
  check(refuses({{"GT4_VR_SCREEN_ASPECT", "wide"}}), "a word other than auto is refused");
  check(refuses({{"GT4_VR_SCREEN_ASPECT", "20:1"}}), "a ratio above 8:1 is refused");
  check(parse_with({{"GT4_VR_SCREEN_CURVE", "0.5"}}).screen_curve == 0.5f, "screen curve read");
  check(refuses({{"GT4_VR_SCREEN_CURVE", "1.5"}}), "a curve above 1 is refused");
  check(parse_with({{"GT4_VR_SCREEN_HEIGHT", "-0.4"}}).screen_height_m == -0.4f, "screen below the eyes");
  // vr.ini: the file gives defaults, the environment wins, GT4_VR itself is never read from it.
  const auto file = gt4::vr::with_config_file([](const char *name) -> const char * {
    return std::string(name) == "GT4_VR_SCREEN_WIDTH" ? "6" : std::string(name) == "GT4_VR" ? "1" : nullptr;
  }, "# comment\r\nGT4_VR_SCREEN_WIDTH=3\r\nGT4_VR_SCREEN_CURVE=0.4\r\nGT4_VR=0\r\nnonsense\r\n");
  const auto from_file = gt4::vr::parse(file);
  check(from_file.screen_curve == 0.4f, "vr.ini gives the curve");
  check(from_file.screen_width_m == 6.0f, "the environment wins over vr.ini");
  check(from_file.enabled, "vr.ini cannot switch VR off (GT4_VR is not read from it)");
  gt4::vr::Settings saved;
  saved.screen_distance_m = 3.0f;
  saved.screen_curve = 0.5f;
  saved.screen_aspect = 32.0f / 9.0f;
  saved.stereo = Stereo::dual;
  saved.world_scale = 0.65f;
  saved.pose_lead_ms = 15;
  saved.eye_render = gt4::vr::EyeRender::alternate;
  saved.camera_offset[18][0] = 0.02f;
  saved.camera_offset[18][1] = -0.035f;
  saved.camera_offset[18][2] = 0.1f;
  const auto round_trip = gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                                   gt4::vr::config_file_text(saved)));
  check(round_trip.screen_distance_m == 3.0f && round_trip.screen_curve == 0.5f && round_trip.stereo == Stereo::dual && std::fabs(round_trip.world_scale - 0.65f) < 1e-4f,
        "config_file_text reads back the same values");
  check(std::fabs(round_trip.screen_aspect - 32.0f / 9.0f) < 1e-4f, "the saved aspect reads back");
  check(round_trip.pose_lead_ms == 15, "the saved head pose lead reads back");
  check(round_trip.eye_render == gt4::vr::EyeRender::alternate, "the saved eye rendering reads back");
  check(std::fabs(round_trip.camera_offset[18][0] - 0.02f) < 1e-4f && std::fabs(round_trip.camera_offset[18][1] + 0.035f) < 1e-4f &&
            std::fabs(round_trip.camera_offset[18][2] - 0.1f) < 1e-4f && round_trip.camera_offset[6][0] == 0.0f,
        "the saved camera calibration reads back, per camera");
  check(gt4::vr::config_file_text(gt4::vr::Settings{}).find("CAMERA_OFFSET") == std::string::npos, "an uncalibrated camera is not written");
  check(parse_with({{"GT4_VR_CAMERA_OFFSET_7", "0,0.05,-0.1"}}).camera_offset[7][1] == 0.05f, "a camera offset read");
  check(refuses({{"GT4_VR_CAMERA_OFFSET_18", "0,2,0"}}) && refuses({{"GT4_VR_CAMERA_OFFSET_18", "1cm"}}), "a camera offset past 1 m or not x,y,z is refused");
  // Render resolution from the headset (the launcher's rule): the owner's Index picture 2402 x 2192 needs 4x across, 5x down.
  using gt4::vr::render_multiplier;
  check(render_multiplier(2402, 2192, 100, 12) == 4,
        "100 %: the multiplier nearest the picture's pixel count (Index at SteamVR 100 %: 4x, 87 %; not 5x, 136 %)");
  check(render_multiplier(1072, 978, 100, 12) == 2, "SteamVR at 900 x 1000 per eye: 2x (was 3x)");
  check(render_multiplier(640, 448, 100, 12) == 1 && render_multiplier(1280, 896, 100, 12) == 2, "an exact multiple is itself");
  check(render_multiplier(2402, 2192, 75, 12) == 4 && render_multiplier(2402, 2192, 150, 12) == 5 &&
            render_multiplier(2402, 2192, 200, 12) == 6,
        "the percentage is a share of the pixel count, as SteamVR's slider (Index: 75 % 4x, 150 % 5x, 200 % 6x)");
  check(render_multiplier(1072, 978, 200, 12) == 3, "SteamVR at 900 x 1000 per eye, 200 %: 3x (it was 6x, 3840 x 2688)");
  check(render_multiplier(2402, 2192, 50, 12) == 3 && render_multiplier(640, 448, 50, 12) == 1, "never below 1x");
  check(render_multiplier(3200, 2920, 200, 6) == 6, "never above the device's ceiling");
  check(unset.pacing == gt4::vr::Pacing::game, "the headset follows the game's pictures by default");
  check(parse_with({{"GT4_VR_PACING", "refresh"}}).pacing == gt4::vr::Pacing::refresh && refuses({{"GT4_VR_PACING", "fast"}}),
        "headset pacing read");
  {
    gt4::vr::Settings chosen;
    chosen.pacing = gt4::vr::Pacing::refresh;
    check(gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                   gt4::vr::config_file_text(chosen))).pacing == gt4::vr::Pacing::refresh,
          "the saved headset pacing reads back");
  }
  // The desktop window while in VR (2026-12-03): 30 Hz by default, game | 30 | off, saved and read back.
  check(unset.window == gt4::vr::WindowRate::half, "the desktop window runs at 30 Hz in VR by default");
  check(unset.window_hud == gt4::vr::WindowHud::fit && parse_with({{"GT4_VR_WINDOW_HUD", "headset"}}).window_hud == gt4::vr::WindowHud::headset &&
            parse_with({{"GT4_VR_WINDOW_HUD", "game"}}).window_hud == gt4::vr::WindowHud::game && refuses({{"GT4_VR_WINDOW_HUD", "panel"}}),
        "GT4_VR_WINDOW_HUD: fit (default), headset or game");
  {
    gt4::vr::Settings chosen;
    chosen.window_hud = gt4::vr::WindowHud::headset;
    check(gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                   gt4::vr::config_file_text(chosen))).window_hud == gt4::vr::WindowHud::headset,
          "the saved window HUD choice reads back");
  }
  check(parse_with({{"GT4_VR_WINDOW", "game"}}).window == gt4::vr::WindowRate::game &&
            parse_with({{"GT4_VR_WINDOW", "off"}}).window == gt4::vr::WindowRate::off && parse_with({{"GT4_VR_WINDOW", "60"}}).window == gt4::vr::WindowRate::game && refuses({{"GT4_VR_WINDOW", "fast"}}),
        "desktop window rate read");
  {
    gt4::vr::Settings chosen;
    chosen.window = gt4::vr::WindowRate::game;
    check(gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                   gt4::vr::config_file_text(chosen))).window == gt4::vr::WindowRate::game,
          "the saved desktop window rate reads back");
  }
  check(unset.hud == gt4::vr::HudMode::quad && unset.hud_distance_m == 1.3f && unset.hud_width_m == 1.5f && unset.hud_x_m == 0.0f &&
            unset.hud_y_m == -0.12f, "the HUD is a panel in the car by default: 1.5 m wide, 1.3 m ahead, 12 cm below eye level");
  check(std::fabs(parse_with({{"GT4_VR_HUD_WIDTH", "2.25"}}).hud_width_m - 2.25f) < 1e-4f && refuses({{"GT4_VR_HUD_WIDTH", "0.1"}}) &&
            refuses({{"GT4_VR_HUD_WIDTH", "5"}}), "the HUD width is read in metres (0.3 .. 4)");
  check(parse_with({{"GT4_VR_HUD_SIZE", "0.20"}}).hud_width_m == 1.5f, "the old HUD size (a share of the view) is no longer read");
  check(parse_with({{"GT4_VR_HUD", "off"}}).hud == gt4::vr::HudMode::off && parse_with({{"GT4_VR_HUD", "picture"}}).hud == gt4::vr::HudMode::picture &&
            refuses({{"GT4_VR_HUD", "head"}}), "HUD mode read (there is no head-locked HUD)");
  check(refuses({{"GT4_VR_HUD_DISTANCE", "0.1"}}) && refuses({{"GT4_VR_HUD_X", "2"}}), "HUD placement outside its ranges is refused");
  {
    gt4::vr::Settings chosen;
    chosen.hud = gt4::vr::HudMode::off;
    chosen.hud_distance_m = 1.4f;
    chosen.hud_width_m = 2.1f;
    chosen.hud_x_m = -0.12f;
    chosen.hud_y_m = 0.08f;
    const auto back = gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                                gt4::vr::config_file_text(chosen)));
    check(back.hud == gt4::vr::HudMode::off && std::fabs(back.hud_distance_m - 1.4f) < 1e-4f && std::fabs(back.hud_width_m - 2.1f) < 1e-4f &&
              std::fabs(back.hud_x_m + 0.12f) < 1e-4f && std::fabs(back.hud_y_m - 0.08f) < 1e-4f,
          "the saved HUD placement reads back");
  }
  check(unset.render_scale == 100, "the render resolution follows the headset at 100 % by default");
  check(parse_with({{"GT4_VR_RENDER_SCALE", "125"}}).render_scale == 125 &&
            parse_with({{"GT4_VR_RENDER_SCALE", "launcher"}}).render_scale == gt4::vr::Settings::kRenderScaleLauncher,
        "render resolution read: a percentage or the launcher's");
  check(refuses({{"GT4_VR_RENDER_SCALE", "110"}}) && refuses({{"GT4_VR_RENDER_SCALE", "250"}}), "a render resolution off the 25 % steps is refused");
  {
    gt4::vr::Settings chosen;
    chosen.render_scale = 75;
    const auto back = gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; },
                                                                gt4::vr::config_file_text(chosen)));
    check(back.render_scale == 75, "the saved render resolution reads back");
  }
  // A bad line in vr.ini is skipped with a reason, the rest is used; the environment stays strict.
  {
    const std::string text = "GT4_VR_PACING=ref\nGT4_VR_SCREEN_DISTANCE=abc\nGT4_VR_SCREEN_CURVE=0.4\r\n# note\nGT4_VR_HUD=picture\n";
    std::vector<std::string> dropped;
    const std::string cleaned = gt4::vr::drop_invalid_config_lines(text, dropped);
    check(dropped.size() == 2, "vr.ini: the two bad lines are dropped");
    const auto lenient = gt4::vr::parse(gt4::vr::with_config_file([](const char *) -> const char * { return nullptr; }, cleaned));
    check(lenient.screen_curve == 0.4f && lenient.hud == gt4::vr::HudMode::picture && lenient.pacing == gt4::vr::Pacing::game &&
              lenient.screen_distance_m == 2.5f && cleaned.find("# note") != std::string::npos,
          "vr.ini: the valid lines keep their values, the bad ones fall back to the defaults");
    std::vector<std::string> none;
    check(gt4::vr::drop_invalid_config_lines("GT4_VR_STEREO=mono\nGT4_VR_HUD_DIST", none).find("GT4_VR_HUD_DIST") != std::string::npos &&
              none.empty(),
          "vr.ini: a truncated last line is ignored without error");
    std::vector<std::string> cut;
    const std::string half = gt4::vr::drop_invalid_config_lines("GT4_VR_STEREO=mono\nGT4_VR_HUD=pic", cut);
    check(cut.size() == 1 && half == "GT4_VR_STEREO=mono\n", "vr.ini: a value cut short that is no longer valid is dropped");
    check(refuses({{"GT4_VR_PACING", "ref"}}), "an invalid environment value still refuses to start");
  }
  // Everything the menu saves passes the filter whole (a line checked on its own must not be refused for want of another), also the
  // owner's vr.ini of 2026-12-03.
  {
    gt4::vr::Settings saved;
    saved.pose_lead_ms = 20;
    saved.gen_mips = 1;
    saved.mip_bias_road = -3.0f;
    saved.aniso = 8;
    saved.camera_offset[18][0] = 0.005f;
    saved.camera_offset[18][2] = 0.0375f;
    std::vector<std::string> from_defaults, from_saved, from_owner;
    gt4::vr::drop_invalid_config_lines(gt4::vr::config_file_text(gt4::vr::Settings{}), from_defaults);
    gt4::vr::drop_invalid_config_lines(gt4::vr::config_file_text(saved), from_saved);
    gt4::vr::drop_invalid_config_lines(
        "GT4_VR_STEREO=dual\nGT4_VR_SCREEN_DISTANCE=2.60\nGT4_VR_SCREEN_WIDTH=4.00\nGT4_VR_SCREEN_HEIGHT=0.00\nGT4_VR_SCREEN_CURVE=0.00\n"
        "GT4_VR_SCREEN_ASPECT=auto\nGT4_VR_FOV_CORRECTION=1.000\nGT4_VR_WORLD_SCALE=1.150\nGT4_VR_EYE_RENDER=full\nGT4_VR_PACING=refresh\n"
        "GT4_VR_HUD=quad\nGT4_VR_HUD_DISTANCE=2.00\nGT4_VR_HUD_SIZE=0.20\nGT4_VR_HUD_X=0.00\nGT4_VR_HUD_Y=0.00\nGT4_VR_SHAKE=0\n"
        "GT4_VR_SHAKE_HEAD=100\nGT4_VR_SHAKE_SWAY=100\nGT4_VR_SHAKE_ENGINE=100\nGT4_VR_SHAKE_BUMPS=100\nGT4_VR_SHAKE_SETTLE=100\n"
        "GT4_VR_SHAKE_SETTLE_SPEED=200\nGT4_VR_SHAKE_CORNER=50\nGT4_VR_SHAKE_CABIN=0\nGT4_VR_POSE_LEAD=auto\nGT4_VR_GEN_MIPS=1\n"
        "GT4_VR_MIP_BIAS_ROAD=-3.00\nGT4_VR_MIP_BIAS_FOLIAGE=0.00\nGT4_VR_MIP_BIAS_CARS=0.00\nGT4_VR_CLEAR_WINDOWS=1\nGT4_VR_WINDOW_FILL=1\n"
        "GT4_VR_MIP_GROUPS_TINT=0\nGT4_VR_ANISO=0\nGT4_VR_RENDER_SCALE=100\nGT4_VR_CAMERA_OFFSET_18=0.0050,-0.0075,0.0375\n",
        from_owner);
    for (const auto *list : {&from_defaults, &from_saved, &from_owner}) {
      for (const std::string &line : *list) std::printf("  dropped: %s\n", line.c_str());
    }
    check(from_defaults.empty() && from_saved.empty() && from_owner.empty(), "vr.ini: every line the menu saves is kept");
  }
  // write_config_file: atomic replace, no temporary file left behind.
  {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "gt4_vr_settings_fixture";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string path = (dir / "vr.ini").string();
    std::string error;
    auto read_all = [&]() {
      std::ifstream in(path, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    check(gt4::vr::write_config_file(path, "GT4_VR_STEREO=mono\n", error) && read_all() == "GT4_VR_STEREO=mono\n",
          "write_config_file writes a file that reads back exactly");
    check(gt4::vr::write_config_file(path, "GT4_VR_STEREO=dual\nGT4_VR_HUD=off\n", error) && read_all() == "GT4_VR_STEREO=dual\nGT4_VR_HUD=off\n",
          "write_config_file replaces an existing file");
    check(!fs::exists(path + ".tmp", ec), "write_config_file leaves no .tmp behind");
    check(!gt4::vr::write_config_file((dir / "missing_dir" / "vr.ini").string(), "x", error) && !error.empty(),
          "write_config_file reports a failure");
    fs::remove_all(dir, ec);
  }
  if (failures == 0) std::printf("PASS: vr settings\n");
  return failures == 0 ? 0 : 1;
}
