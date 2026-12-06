#include "vr_settings.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

namespace gt4::vr {
namespace {

float parse_float(const char *name, const char *value, float low, float high) {
  char *end = nullptr;
  const float parsed = std::strtof(value, &end);
  if (end == value || *end != '\0' || !(parsed >= low && parsed <= high)) {
    throw std::invalid_argument(std::string(name) + "=" + value + ": expected a number from " + std::to_string(low) +
                                " to " + std::to_string(high));
  }
  return parsed;
}

}  // namespace

float parse_aspect(const char *name, const char *value) {
  if (std::strcmp(value, "auto") == 0) return 0.0f;
  float ratio = 0.0f;
  if (const char *colon = std::strchr(value, ':')) {
    const std::string left(value, colon);
    char *end_w = nullptr, *end_h = nullptr;
    const float w = std::strtof(left.c_str(), &end_w);
    const float h = std::strtof(colon + 1, &end_h);
    if (!left.empty() && *end_w == '\0' && end_h != colon + 1 && *end_h == '\0' && w > 0.0f && h > 0.0f) ratio = w / h;
  } else {
    char *end = nullptr;
    ratio = std::strtof(value, &end);
    if (end == value || *end != '\0') ratio = 0.0f;
  }
  if (!(ratio >= 0.5f && ratio <= 8.0f)) {
    throw std::invalid_argument(std::string(name) + "=" + value + ": expected auto, W:H or a ratio from 0.5 to 8");
  }
  return ratio;
}

Settings parse(const std::function<const char *(const char *)> &lookup) {
  Settings s;
  if (const char *v = lookup("GT4_VR")) {
    if (std::strcmp(v, "1") == 0) {
      s.enabled = true;
    } else if (*v != '\0' && std::strcmp(v, "0") != 0) {
      throw std::invalid_argument(std::string("GT4_VR=") + v + ": expected 0 or 1");
    }
  }
  if (const char *v = lookup("GT4_VR_STEREO"); v && *v) {
    if (std::strcmp(v, "off") == 0) s.stereo = Stereo::off;
    else if (std::strcmp(v, "mono") == 0) s.stereo = Stereo::mono;
    else if (std::strcmp(v, "depth") == 0) s.stereo = Stereo::depth;
    else if (std::strcmp(v, "dual") == 0) s.stereo = Stereo::dual;
    else throw std::invalid_argument(std::string("GT4_VR_STEREO=") + v + ": expected off, mono, depth or dual");
  }
  if (const char *v = lookup("GT4_VR_SCREEN_DISTANCE"); v && *v) s.screen_distance_m = parse_float("GT4_VR_SCREEN_DISTANCE", v, 0.5f, 20.0f);
  if (const char *v = lookup("GT4_VR_SCREEN_WIDTH"); v && *v) s.screen_width_m = parse_float("GT4_VR_SCREEN_WIDTH", v, 0.5f, 40.0f);
  if (const char *v = lookup("GT4_VR_SCREEN_HEIGHT"); v && *v) s.screen_height_m = parse_float("GT4_VR_SCREEN_HEIGHT", v, -3.0f, 3.0f);
  if (const char *v = lookup("GT4_VR_SCREEN_CURVE"); v && *v) s.screen_curve = parse_float("GT4_VR_SCREEN_CURVE", v, 0.0f, 1.0f);
  if (const char *v = lookup("GT4_VR_SCREEN_ASPECT"); v && *v) s.screen_aspect = parse_aspect("GT4_VR_SCREEN_ASPECT", v);
  if (const char *v = lookup("GT4_VR_FOV_CORRECTION"); v && *v) s.fov_correction = parse_float("GT4_VR_FOV_CORRECTION", v, 0.5f, 2.0f);
  // GT4_VR_DEPTH_SCALE (before 2026-11-25) was the eye distance factor, the inverse of the world scale.
  if (const char *v = lookup("GT4_VR_DEPTH_SCALE"); v && *v) {
    const float eye_factor = parse_float("GT4_VR_DEPTH_SCALE", v, 0.0f, 3.0f);
    if (eye_factor > 0.0f) s.world_scale = std::fmin(Settings::kWorldScaleMax, std::fmax(Settings::kWorldScaleMin, 1.0f / eye_factor));
  }
  if (const char *v = lookup("GT4_VR_WORLD_SCALE"); v && *v) {
    s.world_scale = parse_float("GT4_VR_WORLD_SCALE", v, Settings::kWorldScaleMin, Settings::kWorldScaleMax);
  }
  {
    const char *full = lookup("GT4_VR_FULL_EYES");
    if (full != nullptr && *full == '0') s.eye_render = EyeRender::cars_only;
    if (full != nullptr && *full == '1') {
      const char *left = lookup("GT4_VR_REAL_LEFT");
      const char *alternate = lookup("GT4_VR_ALTERNATE_EYES");
      s.eye_render = alternate && *alternate == '1' ? EyeRender::alternate : left && *left == '1' ? EyeRender::left_from_game : EyeRender::full;
    }
  }
  if (const char *v = lookup("GT4_VR_EYE_RENDER"); v && *v) {
    if (std::strcmp(v, "full") == 0) s.eye_render = EyeRender::full;
    else if (std::strcmp(v, "left_from_game") == 0) s.eye_render = EyeRender::left_from_game;
    else if (std::strcmp(v, "alternate") == 0) s.eye_render = EyeRender::alternate;
    else if (std::strcmp(v, "single_pass") == 0) s.eye_render = EyeRender::single_pass;
    else if (std::strcmp(v, "cars_only") == 0) s.eye_render = EyeRender::cars_only;
    else throw std::invalid_argument(std::string("GT4_VR_EYE_RENDER=") + v + ": expected full, left_from_game, alternate, single_pass or cars_only");
  }
  if (const char *v = lookup("GT4_VR_HUD"); v && *v) {
    if (std::strcmp(v, "quad") == 0) s.hud = HudMode::quad;
    else if (std::strcmp(v, "picture") == 0) s.hud = HudMode::picture;
    else if (std::strcmp(v, "off") == 0) s.hud = HudMode::off;
    else throw std::invalid_argument(std::string("GT4_VR_HUD=") + v + ": expected quad, picture or off");
  }
  if (const char *v = lookup("GT4_VR_HUD_DISTANCE"); v && *v) s.hud_distance_m = parse_float("GT4_VR_HUD_DISTANCE", v, 0.3f, 5.0f);
  if (const char *v = lookup("GT4_VR_HUD_WIDTH"); v && *v) s.hud_width_m = parse_float("GT4_VR_HUD_WIDTH", v, 0.3f, 4.0f);
  if (const char *v = lookup("GT4_VR_SHAKE"); v && *v) {
    if (std::strcmp(v, "1") == 0) s.shake = true;
    else if (std::strcmp(v, "0") == 0) s.shake = false;
    else throw std::invalid_argument(std::string("GT4_VR_SHAKE=") + v + ": expected 0 or 1");
  }
  const std::pair<const char *, float *> shake_levels[] = {{"GT4_VR_SHAKE_HEAD", &s.shake_head}, {"GT4_VR_SHAKE_SWAY", &s.shake_sway},
                                                           {"GT4_VR_SHAKE_ENGINE", &s.shake_engine}, {"GT4_VR_SHAKE_BUMPS", &s.shake_bumps}};
  for (const auto &level : shake_levels) {
    if (const char *v = lookup(level.first); v && *v) *level.second = parse_float(level.first, v, 0.0f, 200.0f) / 100.0f;
  }
  if (const char *v = lookup("GT4_VR_SHAKE_CABIN"); v && *v) s.shake_cabin = parse_float("GT4_VR_SHAKE_CABIN", v, 0.0f, 200.0f) / 100.0f;
  if (const char *v = lookup("GT4_VR_SHAKE_SETTLE"); v && *v) s.shake_settle = parse_float("GT4_VR_SHAKE_SETTLE", v, 0.0f, 100.0f) / 100.0f;
  if (const char *v = lookup("GT4_VR_SHAKE_SETTLE_SPEED"); v && *v) s.shake_settle_speed = parse_float("GT4_VR_SHAKE_SETTLE_SPEED", v, 50.0f, 200.0f) / 100.0f;
  if (const char *v = lookup("GT4_VR_SHAKE_CORNER"); v && *v) s.shake_corner = parse_float("GT4_VR_SHAKE_CORNER", v, 50.0f, 200.0f) / 100.0f;
  if (const char *v = lookup("GT4_VR_HUD_X"); v && *v) s.hud_x_m = parse_float("GT4_VR_HUD_X", v, -1.0f, 1.0f);
  if (const char *v = lookup("GT4_VR_HUD_Y"); v && *v) s.hud_y_m = parse_float("GT4_VR_HUD_Y", v, -1.0f, 1.0f);
  if (const char *v = lookup("GT4_VR_ALL_CAMERAS_3D"); v && *v) {
    if (std::strcmp(v, "1") == 0) s.all_cameras_3d = true;
    else if (std::strcmp(v, "0") == 0) s.all_cameras_3d = false;
    else throw std::invalid_argument(std::string("GT4_VR_ALL_CAMERAS_3D=") + v + ": expected 0 or 1");
  }
  if (const char *v = lookup("GT4_VR_GS_THREAD"); v && *v) {
    if (std::strcmp(v, "launcher") == 0) s.gs_thread = -1;
    else if (std::strcmp(v, "on") == 0) s.gs_thread = 1;
    else if (std::strcmp(v, "off") == 0) s.gs_thread = 0;
    else throw std::invalid_argument(std::string("GT4_VR_GS_THREAD=") + v + ": expected launcher, on or off");
  }
  if (const char *v = lookup("GT4_VR_PACING"); v && *v) {
    if (std::strcmp(v, "game") == 0) s.pacing = Pacing::game;
    else if (std::strcmp(v, "refresh") == 0) s.pacing = Pacing::refresh;
    else throw std::invalid_argument(std::string("GT4_VR_PACING=") + v + ": expected game or refresh");
  }
  if (const char *v = lookup("GT4_VR_WINDOW"); v && *v) {
    if (std::strcmp(v, "game") == 0 || std::strcmp(v, "60") == 0) s.window = WindowRate::game;  // 60: the word people try
    else if (std::strcmp(v, "30") == 0) s.window = WindowRate::half;
    else if (std::strcmp(v, "off") == 0) s.window = WindowRate::off;
    else throw std::invalid_argument(std::string("GT4_VR_WINDOW=") + v + ": expected game, 30 or off");
  }
  if (const char *v = lookup("GT4_VR_POSE_LEAD"); v && *v) {
    s.pose_lead_ms = std::strcmp(v, "auto") == 0 ? Settings::kPoseLeadAuto
                                                 : static_cast<int>(std::lround(parse_float("GT4_VR_POSE_LEAD", v, 0.0f, 60.0f)));
  }
  if (const char *v = lookup("GT4_VR_GEN_MIPS"); v && *v) s.gen_mips = parse_float("GT4_VR_GEN_MIPS", v, 0.0f, 1.0f) >= 0.5f ? 1 : 0;
  if (const char *v = lookup("GT4_VR_MIP_BIAS_ROAD"); v && *v) s.mip_bias_road = parse_float("GT4_VR_MIP_BIAS_ROAD", v, -6.0f, 2.0f);
  if (const char *v = lookup("GT4_VR_MIP_BIAS_FOLIAGE"); v && *v) s.mip_bias_foliage = parse_float("GT4_VR_MIP_BIAS_FOLIAGE", v, -6.0f, 2.0f);
  if (const char *v = lookup("GT4_VR_MIP_BIAS_CARS"); v && *v) s.mip_bias_cars = parse_float("GT4_VR_MIP_BIAS_CARS", v, -6.0f, 2.0f);
  if (const char *v = lookup("GT4_VR_WINDOW_FILL"); v && *v) {
    if (std::strcmp(v, "1") == 0) s.window_fill = true;
    else if (std::strcmp(v, "0") == 0) s.window_fill = false;
    else throw std::invalid_argument(std::string("GT4_VR_WINDOW_FILL=") + v + ": expected 0 or 1");
  }
  if (const char *v = lookup("GT4_VR_WINDOW_HUD"); v && *v) {
    if (std::strcmp(v, "fit") == 0) s.window_hud = WindowHud::fit;
    else if (std::strcmp(v, "headset") == 0) s.window_hud = WindowHud::headset;
    else if (std::strcmp(v, "game") == 0) s.window_hud = WindowHud::game;
    else throw std::invalid_argument(std::string("GT4_VR_WINDOW_HUD=") + v + ": expected fit, headset or game");
  }
  if (const char *v = lookup("GT4_VR_CLEAR_WINDOWS"); v && *v) {
    if (std::strcmp(v, "1") == 0) s.clear_windows = true;
    else if (std::strcmp(v, "0") == 0) s.clear_windows = false;
    else throw std::invalid_argument(std::string("GT4_VR_CLEAR_WINDOWS=") + v + ": expected 0 or 1");
  }
  if (const char *v = lookup("GT4_VR_MIP_GROUPS_TINT"); v && *v) s.mip_groups_tint = parse_float("GT4_VR_MIP_GROUPS_TINT", v, 0.0f, 1.0f) >= 0.5f ? 1 : 0;
  if (const char *v = lookup("GT4_VR_ANISO"); v && *v) {
    const int n = static_cast<int>(parse_float("GT4_VR_ANISO", v, 0.0f, 16.0f));
    if (n != 0 && n != 2 && n != 4 && n != 8 && n != 16) throw std::invalid_argument("GT4_VR_ANISO must be 0, 2, 4, 8 or 16");
    s.aniso = n;
  }
  if (const char *v = lookup("GT4_VR_RESOLUTION"); v && *v) {
    if (std::strcmp(v, "match") == 0) {
      s.resolution_max = Settings::kResolutionMatch;
    } else {
      char *end = nullptr;
      const long n = std::strtol(v, &end, 10);
      if (end == v || *end != '\0' || n < 1 || n > Settings::kResolutionMax) {
        throw std::invalid_argument(std::string("GT4_VR_RESOLUTION=") + v + ": expected match or a whole number from 1 to 8");
      }
      s.resolution_max = static_cast<int>(n);
    }
  }
  if (const char *v = lookup("GT4_VR_RENDER_SCALE"); v && *v) {
    if (std::strcmp(v, "launcher") == 0) {
      s.render_scale = Settings::kRenderScaleLauncher;
    } else {
      const int percent = static_cast<int>(std::lround(parse_float("GT4_VR_RENDER_SCALE", v, 50.0f, 200.0f)));
      if (percent % Settings::kRenderScaleStep != 0) {
        throw std::invalid_argument(std::string("GT4_VR_RENDER_SCALE=") + v + ": expected launcher or 50 to 200 in steps of 25");
      }
      s.render_scale = percent;
    }
  }
  for (int mount = 0; mount < Settings::kCameraMounts; ++mount) {
    const std::string name = "GT4_VR_CAMERA_OFFSET_" + std::to_string(mount);
    const char *v = lookup(name.c_str());
    if (v == nullptr || *v == '\0') continue;
    float xyz[3] = {};
    char tail = 0;
    if (std::sscanf(v, "%f,%f,%f%c", &xyz[0], &xyz[1], &xyz[2], &tail) != 3) {
      throw std::invalid_argument(name + "=" + v + ": expected x,y,z in metres");
    }
    for (int i = 0; i < 3; ++i) {
      if (!(std::fabs(xyz[i]) <= Settings::kCameraOffsetMax)) {
        throw std::invalid_argument(name + "=" + v + ": each part within -1 .. 1 m");
      }
      s.camera_offset[mount][i] = xyz[i];
    }
  }
  return s;
}

std::uint32_t render_multiplier(std::uint32_t width, std::uint32_t height, int render_scale, std::uint32_t ceiling) {
  // 100 %: the whole multiplier whose pixel count is nearest (on a log scale) to the picture the headset needs. Rounding each axis up
  // and taking the larger (before 2026-11-27) overshot both ways: the 640 x 448 picture is wider than the eye's view, so the axis
  // that sets the multiplier is the height and the width comes out oversampled; on a Valve Index at SteamVR's 100 % (the picture
  // 2402 x 2192) it chose 5x, 3200 x 2240 per eye: 136 % of the pixels needed, 6400 x 2240 for both eyes. Now 4x, 2560 x 1792 (87 %).
  // The percentage is a share of that pixel count, as SteamVR's own resolution slider (before 2026-11-27 each 25 % step added a whole
  // multiplier: 200 % at SteamVR's 900 x 1000 per eye drew 6x, 3840 x 2688 per eye, and slowed the whole PC).
  const double share = static_cast<double>(std::max(render_scale, 1)) / 100.0;
  const double needed =
      std::sqrt(static_cast<double>(width) * static_cast<double>(height) * share / (640.0 * 448.0));
  std::uint32_t k = std::max<std::uint32_t>(static_cast<std::uint32_t>(needed), 1u);
  if (needed > 0.0 && static_cast<double>(k + 1) / needed < needed / static_cast<double>(k)) ++k;
  return std::clamp<std::uint32_t>(k, 1u, std::max<std::uint32_t>(ceiling, 1u));
}

const char *window_rate_name(WindowRate rate) {
  return rate == WindowRate::game ? "game" : rate == WindowRate::half ? "30" : "off";
}

const char *window_hud_name(WindowHud mode) {
  return mode == WindowHud::fit ? "fit" : mode == WindowHud::headset ? "headset" : "game";
}

const char *eye_render_name(EyeRender mode) {
  switch (mode) {
    case EyeRender::full: return "full";
    case EyeRender::left_from_game: return "left_from_game";
    case EyeRender::alternate: return "alternate";
    case EyeRender::single_pass: return "single_pass";
    case EyeRender::cars_only: return "cars_only";
  }
  return "?";
}

const char *stereo_name(Stereo stereo) {
  switch (stereo) {
    case Stereo::off: return "off";
    case Stereo::mono: return "mono";
    case Stereo::depth: return "depth";
    case Stereo::dual: return "dual";
  }
  return "?";
}

std::function<const char *(const char *)> with_config_file(const std::function<const char *(const char *)> &lookup,
                                                           const std::string &file_text) {
  auto values = std::make_shared<std::map<std::string, std::string>>();
  std::size_t start = 0;
  while (start < file_text.size()) {
    std::size_t end = file_text.find('\n', start);
    if (end == std::string::npos) end = file_text.size();
    std::string line = file_text.substr(start, end - start);
    start = end + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.empty() || line[0] == '#') continue;
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) continue;
    const std::string name = line.substr(0, equals);
    if (name.rfind("GT4_VR_", 0) != 0) continue;  // only the VR settings, never GT4_VR itself or other switches
    (*values)[name] = line.substr(equals + 1);
  }
  return [lookup, values](const char *name) -> const char * {
    if (const char *set = lookup(name)) return set;
    const auto found = values->find(name);
    return found == values->end() ? nullptr : found->second.c_str();
  };
}

std::string drop_invalid_config_lines(const std::string &file_text, std::vector<std::string> &dropped) {
  std::string kept;
  std::size_t start = 0;
  while (start < file_text.size()) {
    std::size_t end = file_text.find('\n', start);
    const bool has_newline = end != std::string::npos;
    if (!has_newline) end = file_text.size();
    const std::string raw = file_text.substr(start, end - start);
    start = end + 1;
    std::string line = raw;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();  // as with_config_file reads it
    bool keep = true;
    const std::size_t equals = line.find('=');
    if (!line.empty() && line[0] != '#' && equals != std::string::npos && line.rfind("GT4_VR_", 0) == 0) {
      const std::string name = line.substr(0, equals);
      const std::string value = line.substr(equals + 1);
      try {
        parse([&](const char *asked) -> const char * {
          if (name == asked) return value.c_str();
          return std::strcmp(asked, "GT4_VR") == 0 ? "1" : nullptr;
        });
      } catch (const std::invalid_argument &refusal) {
        std::string reason = refusal.what();
        const std::string prefix = line + ": ";
        if (reason.rfind(prefix, 0) == 0) reason = reason.substr(prefix.size());
        dropped.push_back(line + " (" + reason + ")");
        keep = false;
      }
    }
    if (keep) {
      kept += raw;
      if (has_newline) kept += '\n';
    }
  }
  return kept;
}

namespace {
// The path as settings() reads it (std::ifstream of the getenv string: the system code page on Windows), so the file written is
// the one read at the next start, also in a folder whose name has non-ASCII characters.
std::filesystem::path path_from_utf8(const std::string &text) { return std::filesystem::path(text); }
}  // namespace

bool write_config_file(const std::string &path, const std::string &text, std::string &error) {
  const std::filesystem::path target = path_from_utf8(path);
  const std::filesystem::path temporary = path_from_utf8(path + ".tmp");
  std::error_code ignored;
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      error = "cannot create " + path + ".tmp";
      return false;
    }
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
    const bool written = static_cast<bool>(out);
    out.close();
    if (!written || out.fail()) {
      error = "cannot write " + path + ".tmp (disk full?)";
      out.clear();
      std::filesystem::remove(temporary, ignored);
      return false;
    }
  }
  std::error_code rename_error;
  std::filesystem::rename(temporary, target, rename_error);  // replaces an existing file (also on Windows)
  if (rename_error) {
    error = "cannot replace " + path + ": " + rename_error.message();
    std::filesystem::remove(temporary, ignored);
    return false;
  }
  return true;
}

std::string config_file_text(const Settings &s) {
  char text[900];
  std::snprintf(text, sizeof text,
                "# GT4Recomp PC VR settings, saved by the in-headset menu (F2). Delete this file for the defaults.\n"
                "GT4_VR_STEREO=%s\nGT4_VR_SCREEN_DISTANCE=%.2f\nGT4_VR_SCREEN_WIDTH=%.2f\nGT4_VR_SCREEN_HEIGHT=%.2f\n"
                "GT4_VR_SCREEN_CURVE=%.2f\nGT4_VR_SCREEN_ASPECT=%s\nGT4_VR_FOV_CORRECTION=%.3f\nGT4_VR_WORLD_SCALE=%.3f\n",
                stereo_name(s.stereo), s.screen_distance_m, s.screen_width_m, s.screen_height_m, s.screen_curve,
                s.screen_aspect > 0.0f ? std::to_string(s.screen_aspect).c_str() : "auto", s.fov_correction, s.world_scale);
  std::string out = text;
  char line[64];
  out += std::string("GT4_VR_EYE_RENDER=") + eye_render_name(s.eye_render) + "\n";
  out += std::string("GT4_VR_PACING=") + (s.pacing == Pacing::game ? "game" : "refresh") + "\n";
  out += s.all_cameras_3d ? "GT4_VR_ALL_CAMERAS_3D=1\n" : "GT4_VR_ALL_CAMERAS_3D=0\n";
  out += std::string("GT4_VR_GS_THREAD=") + (s.gs_thread < 0 ? "launcher" : s.gs_thread ? "on" : "off") + "\n";
  out += std::string("GT4_VR_WINDOW=") + window_rate_name(s.window) + "\n";
  out += std::string("GT4_VR_HUD=") + (s.hud == HudMode::quad ? "quad" : s.hud == HudMode::picture ? "picture" : "off") + "\n";
  std::snprintf(line, sizeof line, "GT4_VR_HUD_DISTANCE=%.2f\nGT4_VR_HUD_WIDTH=%.2f\n", s.hud_distance_m, s.hud_width_m);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_HUD_X=%.2f\nGT4_VR_HUD_Y=%.2f\n", s.hud_x_m, s.hud_y_m);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_SHAKE=%d\nGT4_VR_SHAKE_HEAD=%.0f\n", s.shake ? 1 : 0, s.shake_head * 100.0f);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_SHAKE_SWAY=%.0f\nGT4_VR_SHAKE_ENGINE=%.0f\n", s.shake_sway * 100.0f, s.shake_engine * 100.0f);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_SHAKE_BUMPS=%.0f\n", s.shake_bumps * 100.0f);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_SHAKE_SETTLE=%.0f\nGT4_VR_SHAKE_SETTLE_SPEED=%.0f\n", s.shake_settle * 100.0f, s.shake_settle_speed * 100.0f);
  out += line;
  std::snprintf(line, sizeof line, "GT4_VR_SHAKE_CORNER=%.0f\nGT4_VR_SHAKE_CABIN=%.0f\n", s.shake_corner * 100.0f, s.shake_cabin * 100.0f);
  out += line;
  if (s.pose_lead_ms == Settings::kPoseLeadAuto) {
    out += "GT4_VR_POSE_LEAD=auto\n";
  } else {
    std::snprintf(line, sizeof line, "GT4_VR_POSE_LEAD=%d\n", s.pose_lead_ms);
    out += line;
  }
  if (s.gen_mips >= 0) {
    std::snprintf(line, sizeof line, "GT4_VR_GEN_MIPS=%d\n", s.gen_mips);
    out += line;
  }
  const std::pair<const char *, float> biases[] = {
      {"GT4_VR_MIP_BIAS_ROAD", s.mip_bias_road}, {"GT4_VR_MIP_BIAS_FOLIAGE", s.mip_bias_foliage}, {"GT4_VR_MIP_BIAS_CARS", s.mip_bias_cars}};
  for (const auto &[name, value] : biases) {
    if (value > Settings::kUnsetBias) {
      std::snprintf(line, sizeof line, "%s=%.2f\n", name, value);
      out += line;
    }
  }
  out += s.clear_windows ? "GT4_VR_CLEAR_WINDOWS=1\n" : "GT4_VR_CLEAR_WINDOWS=0\n";
  out += s.window_fill ? "GT4_VR_WINDOW_FILL=1\n" : "GT4_VR_WINDOW_FILL=0\n";
  out += std::string("GT4_VR_WINDOW_HUD=") + window_hud_name(s.window_hud) + "\n";
  if (s.mip_groups_tint >= 0) {
    std::snprintf(line, sizeof line, "GT4_VR_MIP_GROUPS_TINT=%d\n", s.mip_groups_tint);
    out += line;
  }
  if (s.aniso >= 0) {
    std::snprintf(line, sizeof line, "GT4_VR_ANISO=%d\n", s.aniso);
    out += line;
  }
  if (s.resolution_max == Settings::kResolutionMatch) {
    out += "GT4_VR_RESOLUTION=match\n";
  } else {
    std::snprintf(line, sizeof line, "GT4_VR_RESOLUTION=%d\n", s.resolution_max);
    out += line;
  }
  if (s.render_scale == Settings::kRenderScaleLauncher) {
    out += "GT4_VR_RENDER_SCALE=launcher\n";
  } else {
    std::snprintf(line, sizeof line, "GT4_VR_RENDER_SCALE=%d\n", s.render_scale);
    out += line;
  }
  for (int mount = 0; mount < Settings::kCameraMounts; ++mount) {
    const float *o = s.camera_offset[mount];
    if (o[0] == 0.0f && o[1] == 0.0f && o[2] == 0.0f) continue;
    std::snprintf(line, sizeof line, "GT4_VR_CAMERA_OFFSET_%d=%.4f,%.4f,%.4f\n", mount, o[0], o[1], o[2]);
    out += line;
  }
  return out;
}

const Settings &settings() {
  static const Settings read = [] {
    try {
      std::string file_text;
      if (const char *path = std::getenv("GT4_VR_CONFIG_FILE"); path && *path) {
        // A file that cannot be opened reads as empty (the defaults); a bad line in it is skipped with a warning. Only the
        // environment is strict.
        std::ifstream file(path, std::ios::binary);
        file_text.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        std::vector<std::string> dropped;
        file_text = drop_invalid_config_lines(file_text, dropped);
        for (const std::string &line : dropped) {
          std::fprintf(stderr, "[vr] vr.ini: ignored %s; the default is used\n", line.c_str());
        }
      }
      return parse(with_config_file([](const char *name) { return std::getenv(name); }, file_text));
    } catch (const std::invalid_argument &refusal) {
      std::fprintf(stderr, "[vr] %s\n", refusal.what());
      std::exit(1);
    }
  }();
  return read;
}

}  // namespace gt4::vr
