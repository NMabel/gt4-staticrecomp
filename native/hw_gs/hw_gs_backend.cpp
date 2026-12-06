// MIT License. Copyright (c) 2026 João Alano and GT4Recomp contributors.
// Written from the TASK-026 specification (docs/hw-renderer-spec), clean room per decision 0069.
// Implements chapter 12.3 (stubs for the GS data path), 12.5 (device, presentation, pacing
// entry), 12.6 (feature report) and 13.6 (swapchain, RDNA4 recreation rule) at milestone M0.

#include "hw_gs_backend.hpp"

// Vulkan create-info structs are initialised with sType only (pNext defaults to null by the spec).
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include "../pacing.hpp"
#include "../perf_hud_toggle.hpp"
#include "hw_gs_present_rect.hpp"
#include "hw_present_latency.hpp"
#include "hw_present_spacing.hpp"

#include "hw_gs_vulkan_loader.hpp" // Vulkan names renamed to gt4_hw_*; pointers loaded at run time
#include "hud/hw_hud_layer.hpp"
#include "writeback/hw_gs_vulkan_device_table.hpp"
#include "writeback/hw_gs_present_scheduler.hpp"
#include "writeback/hw_gs_writeback.hpp"
#ifdef GT4_VR_OPENXR
#include "../gpu_memory_log.hpp"
#include "../vr/vr_openxr.hpp"
#include "../vr/vr_resolution_change.hpp"
#include "../vr/vr_settings.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>
#include <memory>
#include <cstring>
#include <stdexcept>

namespace gt4::hw {
namespace {

constexpr std::uint32_t privileged_base = 0x12000000u;
constexpr std::uint32_t privileged_end = 0x12001FFFu; // inclusive
constexpr std::size_t privileged_slots = (privileged_end - privileged_base + 1) / 8;
constexpr std::uint32_t amd_vendor_id = 0x1002;
// Resource ring (chapter 12.5) and the in-flight presentation limit.
constexpr std::uint32_t frame_slots = 3;
constexpr std::uint32_t presents_in_flight = 2;
constexpr std::uint32_t max_swapchain_images = 8;

const char *vk_result_text(VkResult result) {
  switch (result) {
  case VK_SUCCESS: return "VK_SUCCESS";
  case VK_ERROR_OUT_OF_DATE_KHR: return "VK_ERROR_OUT_OF_DATE_KHR";
  case VK_SUBOPTIMAL_KHR: return "VK_SUBOPTIMAL_KHR";
  case VK_ERROR_SURFACE_LOST_KHR: return "VK_ERROR_SURFACE_LOST_KHR";
  case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
  default: return "VkResult";
  }
}

bool has_extension(const std::vector<VkExtensionProperties> &available, const char *name) {
  return std::any_of(available.begin(), available.end(),
                     [name](const VkExtensionProperties &p) { return std::strcmp(p.extensionName, name) == 0; });
}

bool format_supports(VkPhysicalDevice device, VkFormat format, VkFormatFeatureFlags required, bool optimal) {
  VkFormatProperties props{};
  vkGetPhysicalDeviceFormatProperties(device, format, &props);
  const VkFormatFeatureFlags have = optimal ? props.optimalTilingFeatures : props.linearTilingFeatures;
  return (have & required) == required;
}

// Chapter 12.6 formats: depth D32, R16/R32 uint sampled, RGBA8 and RGBA16 unorm blendable, R32 float attachment.
struct FormatRequirement {
  VkFormat format;
  VkFormatFeatureFlags flags;
  const char *name;
};

constexpr FormatRequirement required_formats[] = {
    {VK_FORMAT_D32_SFLOAT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT, "D32_SFLOAT depth attachment"},
    {VK_FORMAT_R16_UINT, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, "R16_UINT sampled"},
    {VK_FORMAT_R32_UINT, VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT, "R32_UINT sampled"},
    {VK_FORMAT_R8G8B8A8_UNORM,
     VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT,
     "R8G8B8A8_UNORM blendable colour"},
    {VK_FORMAT_R16G16B16A16_UNORM,
     VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT,
     "R16G16B16A16_UNORM blendable colour"},
    {VK_FORMAT_R32_SFLOAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT, "R32_SFLOAT colour attachment"},
};

// 06.3 `normal` half-pixel mode: m = s + 0.2 (s even), s + 0.3 (s odd with bit 1 clear), s + 0.1 (otherwise).
float scale_offset_normal(std::uint32_t scale) {
  if (scale % 2u == 0u) return static_cast<float>(scale) + 0.2f;
  if ((scale & 2u) == 0u) return static_cast<float>(scale) + 0.3f;
  return static_cast<float>(scale) + 0.1f;
}

// The 06.3 vertex shift factor of a scale in the half-pixel mode (native: s, normal: m, off: 1).
float half_pixel_shift(HalfPixel mode, std::uint32_t scale) {
  if (mode == HalfPixel::off) return 1.0f;
  if (mode == HalfPixel::normal) return scale_offset_normal(scale);
  return static_cast<float>(scale);
}

} // namespace

struct Backend::Impl {
  Options options;
  DeviceReport report;
  Stats stats;
  std::uint32_t scale_ceiling = 1;   // the device's largest render multiplier (M12)
  std::uint32_t launcher_scale = 1;  // GT4_HW_SCALE as the launcher sent it (within the ceiling)

  StreamEventHandler stream_handler = nullptr;
  void *stream_context = nullptr;
  std::array<std::uint64_t, privileged_slots> privileged{};
  int gif_path_state[4] = {0, 0, 0, 0};

  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  VkQueue present_queue = VK_NULL_HANDLE;  // IN-516: a second queue of the family, where it has one
  std::uint32_t queue_family = 0;
  VkImage images[max_swapchain_images] = {};
  VkImageLayout image_layouts[max_swapchain_images] = {};
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkCommandBuffer command_buffers[frame_slots] = {};
  VkFence fences[frame_slots] = {};
  VkSemaphore acquire_semaphores[frame_slots] = {};
  std::uint64_t submissions = 0;
  // IN-516: per slot, the picture drawn on the main queue and what the second queue needs to show it.
  // TASK-146: the show commands have their own pool. With frames left out, the presentation thread records them while the GS
  // thread records `command_buffers`, and a command pool may be used by one thread at a time (Vulkan external
  // synchronization): sharing `command_pool` corrupted it on NVIDIA, and a later vkQueueSubmit on the second queue read freed
  // driver memory (owner's laptop, access violation in nvoglv64.dll, 2026-11-03). Only one thread at a time uses this pool:
  // the presentation thread while frames are left out, the GS thread otherwise, with pacer_drain() between them.
  VkCommandPool show_pool = VK_NULL_HANDLE;
  VkCommandBuffer show_commands[frame_slots] = {};
  VkFence draw_fences[frame_slots] = {};
  VkSemaphore picture_ready[frame_slots] = {};
  VkImage pictures[frame_slots] = {};
  VkDeviceMemory picture_memory[frame_slots] = {};
  VkImageLayout picture_layouts[frame_slots] = {};
  std::uint64_t presents_dropped = 0, presents_dropped_reported = 0;

  // 2026-12-03: the fence waits of the present paths, timed, so a stall can be put on its site. Groups: the staging copy's
  // wait for the previous draw ("upload"), the wait for this slot's own draw ("draw"), the waits for the presentation's
  // submissions ("present"). The pacer thread waits too, so the numbers are under a lock (about ten short locks a frame).
  enum WaitGroup { wait_upload = 0, wait_draw = 1, wait_present = 2, wait_groups = 3 };
  struct WaitStat {
    std::uint64_t n = 0;
    double total_ms = 0.0, max_ms = 0.0;
  };
  std::mutex wait_mutex;
  WaitStat wait_stats[wait_groups];
  std::uint32_t slow_waits_logged = 0;  // since the last periodic line (at most 10 per 600 frames)
  std::uint64_t vr_window_skipped = 0;  // 2026-12-03: window presents left out while VR is active (GT4_VR_WINDOW)

  VkResult timed_wait(WaitGroup group, const char *site, const VkFence &fence, std::uint64_t timeout_ns) {
    const auto start = std::chrono::steady_clock::now();
    const VkResult result = vkWaitForFences(device, 1, &fence, VK_TRUE, timeout_ns);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const std::lock_guard<std::mutex> lock(wait_mutex);
    WaitStat &stat = wait_stats[group];
    ++stat.n;
    stat.total_ms += ms;
    if (ms > stat.max_ms) stat.max_ms = ms;
    if (ms > 8.0 && slow_waits_logged < 10) {
      ++slow_waits_logged;
      std::fprintf(stderr, "[present-wait] slow wait at %s: %.1f ms\n", site, ms);
    }
    return result;
  }

  // Called once per composed frame; the periodic line every 600 and the counters start again.
  void report_waits(std::uint64_t composed) {
    if (composed == 0 || composed % 600 != 0) return;
    const std::lock_guard<std::mutex> lock(wait_mutex);
    static constexpr const char *kNames[wait_groups] = {"upload", "draw", "present"};
    char line[320];
    int used = std::snprintf(line, sizeof line, "[present-wait] frames=600");
    for (int g = 0; g < wait_groups && used > 0 && used < static_cast<int>(sizeof line); ++g) {
      const WaitStat &stat = wait_stats[g];
      used += std::snprintf(line + used, sizeof line - static_cast<std::size_t>(used), " %s: n=%llu avg=%.2fms max=%.2fms", kNames[g],
                            static_cast<unsigned long long>(stat.n), stat.n ? stat.total_ms / static_cast<double>(stat.n) : 0.0, stat.max_ms);
    }
    std::fprintf(stderr, "%s vr_window_skipped=%llu\n", line, static_cast<unsigned long long>(vr_window_skipped));
    for (WaitStat &stat : wait_stats) stat = WaitStat{};
    slow_waits_logged = 0;
  }

  // 2026-12-03: the desktop window's rate while VR is active (GT4_VR_WINDOW in vr.ini, F2 OPTIMIZATIONS > Desktop window, live).
  // In VR the headset is what the player looks at; the window's copy, scaling, menu draw and present cost GPU time SteamVR needs,
  // so 30 Hz is the default. "Every game frame" keeps a smooth 60 on the desktop to record, whatever rate SteamVR throttles the
  // headset to. The game's clock does not come from the window (its present never blocks on this path: acquire with timeout 0),
  // so leaving presents out changes nothing about the game's speed.
  std::chrono::steady_clock::time_point vr_window_last{};

  bool vr_window_present_due() {
#ifdef GT4_VR_OPENXR
    const gt4::vr::WindowRate rate = gt4::vr::window_rate();
    if (rate == gt4::vr::WindowRate::game) return true;
    if (rate == gt4::vr::WindowRate::off && !gt4::vr::menu_open()) return false;  // Off still shows the F2 menu
    // 30 Hz: a picture when at least most of a 30 Hz period passed since the last one shown, so a steady 60 shows every other
    // picture (an even 30, not a time grid beating against the pictures) and a game at 30 shows them all.
    const auto now = std::chrono::steady_clock::now();
    if (now - vr_window_last < std::chrono::microseconds(27'000)) return false;
    vr_window_last = now;
#endif
    return true;
  }
  // What record_frame and record_black draw into: the swapchain images, or the pictures of IN-516.
  VkImage *draw_images = images;
  VkImageLayout *draw_layouts = image_layouts;
  VkImageLayout draw_final_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

  gt4::pacing::PresentMode present_mode = gt4::pacing::PresentMode::fifo;
  bool fifo_latest_ready = false;  // IN-515: the device has VK_PRESENT_MODE_FIFO_LATEST_READY_KHR and it is enabled

  // GT4_HW_FRAMETIME_LOG=<csv path> (diagnostic, off by default): one line per presentation, the source of the frametime
  // graphs (scripts/coregs2_bench/frametime_plot.py). `present_ms` is when vkQueuePresentKHR was called, what an overlay
  // like RivaTuner draws; `shown_ms` is when the display took the frame (VK_KHR_present_wait2, on a thread of its own, 0
  // where the device lacks it). A frame dropped by the mode gets the time of the frame shown in its place.
  struct FrametimeEntry {
    std::uint64_t id, call;
    double presentMs, callMs;
    VkSwapchainKHR swapchain;
  };
  const char *frametime_path = std::getenv("GT4_HW_FRAMETIME_LOG");
  std::FILE *frametime_file = nullptr;
  // IN-521: the display queue control; it needs the shown times as well. GT4_HW_LATENCY_CONTROL=0: off (A/B).
  const bool latency_control_on = [] {
    const char *text = std::getenv("GT4_HW_LATENCY_CONTROL");
    return text == nullptr || std::strcmp(text, "0") != 0;
  }();
  bool want_shown_times() const { return frametime_path != nullptr || latency_control_on; }
  gt4::hw::PresentLatencyControl latency_control;
  double frametime_last_shown = 0.0;
  bool frametime_shown_possible = false;  // the instance has VK_KHR_get_surface_capabilities2
  bool present_wait_enabled = false;
  PFN_vkWaitForPresent2KHR wait_for_present = nullptr;
  std::thread frametime_thread;
  std::mutex frametime_mutex;
  std::condition_variable frametime_changed;
  std::deque<FrametimeEntry> frametime_queue;
  bool frametime_stop = false, frametime_waiting = false;
  std::uint64_t present_calls = 0, present_ids = 0;
  const std::chrono::steady_clock::time_point frametime_start = std::chrono::steady_clock::now();

  double frametime_now_ms() const {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - frametime_start).count();
  }

  // TASK-146: vkAcquireNextImageKHR, vkQueuePresentKHR and vkWaitForPresent2KHR each need the swapchain to themselves
  // (externsync in the specification). The frametime thread's wait used to block on the swapchain for up to a refresh
  // while the presenting thread acquired and presented on it (the validation layer's thread check: 10 overlaps in 1,000
  // frames of a replay, in every mode). So every call on the swapchain holds this mutex, and the frametime thread asks
  // without waiting (timeout 0) every half millisecond instead of blocking: a present is never held up for more than one
  // such call.
  std::mutex swapchain_mutex;
  // PC VR: OpenXR uses the presentation queue too (xrEndFrame, image release) when the queue family has only two queues, so every
  // submit and present on it holds this (vr_openxr.hpp). Lock order: the graphics queue mutex, this, then vr_queue_mutex, then swapchain_mutex.
  std::mutex present_queue_mutex;
  // PC VR with a third queue in the family (2026-11-27): OpenXR and the VR thread get it alone, under this lock. Before, they shared
  // the presentation queue: xrEndFrame holds its queue's lock for as long as SteamVR's compositor takes (10-17 ms once a minute
  // in normal sessions, seconds at 5x), and the window's present on the GS thread waited behind it; the game missed frames, the
  // frame skip left frames out, and the headset showed repeats (vr_pose_pairing.hpp).
  VkQueue vr_queue = VK_NULL_HANDLE;
  std::mutex vr_queue_mutex;

  static constexpr std::int64_t kShownPollUs = 500;

  VkResult acquire_image(std::uint64_t timeout_ns, VkSemaphore semaphore, std::uint32_t &index) {
    const std::lock_guard<std::mutex> lock(swapchain_mutex);
    return vkAcquireNextImageKHR(device, swapchain, timeout_ns, semaphore, VK_NULL_HANDLE, &index);
  }

  VkResult present_locked(VkQueue on, const VkPresentInfoKHR &present) {
    const std::lock_guard<std::mutex> lock(swapchain_mutex);
    return vkQueuePresentKHR(on, &present);
  }

  // On the frametime thread: when the presentation `id` reached the display, in the log's milliseconds; 0 when it did not
  // within half a second.
  double wait_until_shown(VkSwapchainKHR on, std::uint64_t id, HANDLE timer) {
    VkPresentWait2InfoKHR info{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR};
    info.presentId = id;
    info.timeout = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    for (;;) {
      VkResult result;
      {
        const std::lock_guard<std::mutex> lock(swapchain_mutex);
        result = wait_for_present(device, on, &info);
      }
      if (result == VK_SUCCESS) return frametime_now_ms();
      if (result != VK_TIMEOUT || std::chrono::steady_clock::now() >= deadline) return 0.0;
      if (timer != nullptr) {
        LARGE_INTEGER due{};
        due.QuadPart = -kShownPollUs * 10;  // relative, in 100 ns units
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
      } else {
        std::this_thread::yield();
      }
    }
  }

  void frametime_worker() {
    // A high-resolution timer for the half-millisecond polls (a plain Sleep rounds to the system tick).
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    for (;;) {
      FrametimeEntry entry{};
      {
        std::unique_lock<std::mutex> lock(frametime_mutex);
        frametime_waiting = false;
        frametime_changed.notify_all();
        frametime_changed.wait(lock, [&] { return frametime_stop || !frametime_queue.empty(); });
        if (frametime_queue.empty()) {
          if (timer != nullptr) CloseHandle(timer);
          return;
        }
        entry = frametime_queue.front();
        frametime_queue.pop_front();
        frametime_waiting = true;
      }
      const double shownMs = wait_for_present != nullptr ? wait_until_shown(entry.swapchain, entry.id, timer) : 0.0;
      if (shownMs > 0.0 && latency_control_on) {
        if (frametime_last_shown > 0.0) latency_control.shown(shownMs - entry.presentMs, shownMs - frametime_last_shown);
        frametime_last_shown = shownMs;
      }
      if (frametime_file) {
        std::fprintf(frametime_file, "%llu,%llu,%.3f,%.3f,%.3f\n", static_cast<unsigned long long>(entry.id),
                     static_cast<unsigned long long>(entry.call), entry.presentMs, entry.callMs, shownMs);
        if (entry.id % 300 == 0) std::fflush(frametime_file);
      }
    }
  }

  // Before the swapchain goes: nothing may still wait on it.
  void frametime_drain() {
    if (!frametime_thread.joinable()) return;
    std::unique_lock<std::mutex> lock(frametime_mutex);
    frametime_changed.wait(lock, [&] { return frametime_queue.empty() && !frametime_waiting; });
  }

  void frametime_close() {
    if (!frametime_thread.joinable()) return;
    {
      const std::lock_guard<std::mutex> lock(frametime_mutex);
      frametime_stop = true;
    }
    frametime_changed.notify_all();
    frametime_thread.join();
    if (frametime_file) std::fclose(frametime_file);
    frametime_file = nullptr;
  }

  // TASK-135: the performance HUD (GT4_HW_HUD=1); null when off.
  const bool hud_wanted = [] {
    const char *text = std::getenv("GT4_HW_HUD");
    return text != nullptr && std::strcmp(text, "1") == 0;
  }();
  std::unique_ptr<gt4::hw::hud::Layer> hud_layer;
  std::string hud_device_name;  // for a HUD created later (F3)
  // PC VR: the F3 HUD in the headset too (a panel of its own there, vr_openxr.hpp set_telemetry_panel).
  void attach_hud_to_headset() {
#ifdef GT4_VR_OPENXR
    if (!hud_layer || !gt4::vr::active()) return;
    hud_layer->set_panel_sink([](const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height) {
      gt4::vr::set_telemetry_panel(pixels, width, height);
    }, gt4::vr::kTelemetryFontPixels);
#endif
  }

  // 2026-12-03: in VR the F3 frame graph and the [frame-pace] line time the game's pictures as they go to the headset.
  bool graph_follows_headset() const {
#ifdef GT4_VR_OPENXR
    return present_queue && gt4::vr::active();
#else
    return false;
#endif
  }
  // The rhythm of the pictures sent to the headset (renderer thread): what the F3 graph shows in VR, once per 600 pictures as
  // numbers. "late" counts gaps over 1.5 times the average (a picture left out or a stall), "early" gaps under half of it.
  std::chrono::steady_clock::time_point pace_last{};
  std::uint32_t pace_n = 0, pace_late = 0, pace_early = 0;
  double pace_sum = 0.0, pace_sum_sq = 0.0, pace_min = 0.0, pace_max = 0.0;
  std::vector<double> pace_gaps;
  void note_frame_pace() {
    const auto now = std::chrono::steady_clock::now();
    const bool first = pace_last.time_since_epoch().count() == 0;
    const double ms = std::chrono::duration<double, std::milli>(now - pace_last).count();
    pace_last = now;
    if (first || ms > 1000.0) return;  // the first picture, or after a pause (a load, the menu): no gap to count
    if (pace_gaps.capacity() < 600) pace_gaps.reserve(600);
    pace_gaps.push_back(ms);
    pace_sum += ms;
    pace_sum_sq += ms * ms;
    pace_min = pace_n == 0 ? ms : std::min(pace_min, ms);
    pace_max = std::max(pace_max, ms);
    if (++pace_n < 600) return;
    const double avg = pace_sum / pace_n;
    const double sd = std::sqrt(std::max(0.0, pace_sum_sq / pace_n - avg * avg));
    for (const double gap : pace_gaps) {
      if (gap > 1.5 * avg) ++pace_late;
      if (gap < 0.5 * avg) ++pace_early;
    }
    std::fprintf(stderr, "[frame-pace] %u headset pictures: avg %.2f ms (%.1f fps), sd %.2f ms, min %.2f, max %.2f, late %u, early %u\n",
                 pace_n, avg, 1000.0 / avg, sd, pace_min, pace_max, pace_late, pace_early);
    pace_n = pace_late = pace_early = 0;
    pace_sum = pace_sum_sq = pace_min = pace_max = 0.0;
    pace_gaps.clear();
  }

  // vkQueuePresentKHR with the log's id and times.
  VkResult queue_present(VkQueue on, VkPresentInfoKHR &present) {
    // In VR the F3 graph follows the pictures sent to the headset instead (end_frame, 2026-12-03): the window's present leaves
    // pictures out whenever the monitor is behind (it never waits there), so its times showed a ragged line for a steady game.
    if (hud_layer && !graph_follows_headset()) hud_layer->note_present();
    if (!frametime_path && !present_wait_enabled) return present_locked(on, present);
    if (frametime_path && !frametime_file) {
      frametime_file = std::fopen(frametime_path, "w");
      if (frametime_file) {
        std::fprintf(frametime_file, "id,vblank,present_ms,call_ms,shown_ms\n");
      } else {
        std::fprintf(stderr, "[hw] GT4_HW_FRAMETIME_LOG: cannot open %s\n", frametime_path);
        frametime_path = nullptr;
        if (!present_wait_enabled) return present_locked(on, present);
      }
    }
    if (!frametime_thread.joinable()) frametime_thread = std::thread([this] { frametime_worker(); });
    const std::uint64_t id = ++present_ids;
    VkPresentId2KHR presentId{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR};
    presentId.swapchainCount = 1;
    presentId.pPresentIds = &id;
    if (present_wait_enabled) present.pNext = &presentId;
    const double start = frametime_now_ms();
    const VkResult result = present_locked(on, present);
    const double end = frametime_now_ms();
    {
      const std::lock_guard<std::mutex> lock(frametime_mutex);
      frametime_queue.push_back(FrametimeEntry{id, present_calls, start, end - start, swapchain});
    }
    frametime_changed.notify_all();
    return result;
  }

  bool independent_blend = false;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{};
  std::uint32_t image_count = 0;
  VkSemaphore render_finished[max_swapchain_images] = {};
  HWND window = nullptr;
  std::atomic<bool> resize_pending{false};  // also set by the presentation thread of TASK-082
  // TASK-145: why the swapchain is rebuilt (logged with each rebuild), and a VK_SUBOPTIMAL_KHR seen since the last frame
  // end. A suboptimal swapchain still presents; it is rebuilt only when the surface size changed, since every rebuild
  // makes the compositor show what lies behind the window for a frame.
  enum class Rebuild : int { none, window_size, acquire_out_of_date, present_out_of_date, suboptimal_size };
  std::atomic<int> rebuild_reason{static_cast<int>(Rebuild::none)};
  std::atomic<bool> suboptimal_seen{false};
  std::uint64_t suboptimal_kept = 0;
  void request_rebuild(Rebuild reason) {
    rebuild_reason = static_cast<int>(reason);
    resize_pending = true;
  }
  // An acquire or present result: out of date asks for a rebuild, suboptimal is noted for the frame end.
  void note_present_result(VkResult result, Rebuild if_out_of_date) {
    if (result == VK_ERROR_OUT_OF_DATE_KHR) request_rebuild(if_out_of_date);
    if (result == VK_SUBOPTIMAL_KHR) suboptimal_seen = true;
  }
  bool initialised = false;
  // TASK-080: the race view's display-aspect fill request (pack_display_aspect), set from the EE thread.
  std::atomic<std::uint64_t> display_aspect{0};

  // M4: GS front end, shadow local memory and the GPU write-back drawer (writeback/).
  std::unique_ptr<hwgs::writeback::Renderer> renderer;

  // M6 interface: the frame end composes into `frame`, the scheduler decides whether it reaches the
  // display, and `shownFrame` is what the display currently holds (a hold re-presents exactly this).
  hwgs::present::Scheduler scheduler;
  bool pixel_interlock = false;  // VK_EXT_fragment_shader_interlock enabled on the device (IN-345)
  std::uint64_t presentedVblank = UINT64_MAX;  // flush count of the VBlank whose presentation image is in `frame`
  hwgs::writeback::FrameOutput frame;
  hwgs::writeback::FrameOutput shownFrame;
  bool frameOnGpu = false;  // IN-364: `frame` is the renderer's display image (no pixels on the CPU)
  bool shownOnGpu = false;
  VkImage gpuImage = VK_NULL_HANDLE;
  VkImage sceneDepthImage = VK_NULL_HANDLE;  // PC VR: the shown scene's depth (GpuFrame::sceneDepthImage)
  std::uint32_t sceneDepthWidth = 0, sceneDepthHeight = 0;
#ifdef GT4_VR_OPENXR
  gt4::vr::NearLayers nearLayers;  // PC VR dual stereo: the near-layer passes' snapshots of the shown frame
#endif
  std::uint64_t guestFrames = 0;
  double uploadUs = 0;
  double presentUs = 0;
  double composeTotalUs = 0;        // session sum behind stats().compose_us
  std::uint64_t composedFrames = 0;

  // Present path: staging buffer and RGBA8 image for the composed display frame (recreated on resize).
  struct FrameUpload {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory image_memory = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory buffer_memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t levels = 1;  // IN-375: mip levels for the downscale of an upscaled frame
  } upload;

  ~Impl() { shutdown(); }

  void shutdown() {
    pacer_close();
#ifdef GT4_VR_OPENXR
    gt4::vr::stop();  // the session and its images go before the device
#endif
    if (device) vkDeviceWaitIdle(device);
    frametime_close();
    hud_layer.reset();
    destroy_upload();
    renderer.reset();  // GPU drawer resources are released before the device
    destroy_swapchain();
    if (device) {
      for (std::uint32_t i = 0; i < frame_slots; ++i) {
        if (fences[i]) vkDestroyFence(device, fences[i], nullptr);
        if (acquire_semaphores[i]) vkDestroySemaphore(device, acquire_semaphores[i], nullptr);
        if (draw_fences[i]) vkDestroyFence(device, draw_fences[i], nullptr);
        if (picture_ready[i]) vkDestroySemaphore(device, picture_ready[i], nullptr);
        fences[i] = VK_NULL_HANDLE;
        acquire_semaphores[i] = VK_NULL_HANDLE;
        draw_fences[i] = VK_NULL_HANDLE;
        picture_ready[i] = VK_NULL_HANDLE;
      }
      if (command_pool) vkDestroyCommandPool(device, command_pool, nullptr);
      if (show_pool) vkDestroyCommandPool(device, show_pool, nullptr);
      vkDestroyDevice(device, nullptr);
    }
    if (surface && instance) vkDestroySurfaceKHR(instance, surface, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
    command_pool = VK_NULL_HANDLE;
    show_pool = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE;
    instance = VK_NULL_HANDLE;
    surface = VK_NULL_HANDLE;
    initialised = false;
  }

  bool memory_type(std::uint32_t bits, VkMemoryPropertyFlags wanted, std::uint32_t &chosen) const {
    VkPhysicalDeviceMemoryProperties props{};
    gt4_hwd_vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
      if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) {
        chosen = i;
        return true;
      }
    }
    return false;
  }

  void destroy_upload() {
    if (!device) return;
    if (upload.mapped) gt4_hwd_vkUnmapMemory(device, upload.buffer_memory);
    if (upload.buffer) gt4_hwd_vkDestroyBuffer(device, upload.buffer, nullptr);
    if (upload.buffer_memory) gt4_hwd_vkFreeMemory(device, upload.buffer_memory, nullptr);
    if (upload.image) gt4_hwd_vkDestroyImage(device, upload.image, nullptr);
    if (upload.image_memory) gt4_hwd_vkFreeMemory(device, upload.image_memory, nullptr);
    upload = FrameUpload{};
  }

  // Creates the staging buffer and the RGBA8 image for a width x height frame (no-op when they fit).
  bool ensure_upload(std::uint32_t width, std::uint32_t height) {
    if (upload.image && upload.width == width && upload.height == height) return true;
    if (upload.image) {
      // The previous frames' commands may still copy from the old image (a size change: the PC VR cockpit view starting, a window
      // resize). Only this slot's fence was waited for, so the queue finishes first (rare). Vulkan validation, 2026-11-25.
      const std::lock_guard<std::mutex> queue_lock(hwgs::gpu::GraphicsQueueMutex());
      vkQueueWaitIdle(queue);
    }
    destroy_upload();
    upload.width = width;
    upload.height = height;
    const VkDeviceSize bytes = static_cast<VkDeviceSize>(width) * height * 4;

    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = bytes;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (gt4_hwd_vkCreateBuffer(device, &buffer, nullptr, &upload.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    gt4_hwd_vkGetBufferMemoryRequirements(device, upload.buffer, &req);
    std::uint32_t type = 0;
    if (!memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     type)) {
      return false;
    }
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(device, &alloc, nullptr, &upload.buffer_memory) != VK_SUCCESS) return false;
    gt4_hwd_vkBindBufferMemory(device, upload.buffer, upload.buffer_memory, 0);
    if (gt4_hwd_vkMapMemory(device, upload.buffer_memory, 0, bytes, 0, &upload.mapped) != VK_SUCCESS) return false;

    VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image.imageType = VK_IMAGE_TYPE_2D;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.extent = {width, height, 1};
    // IN-375: an upscaled frame larger than the window is reduced by 2x2 box steps (linear half-size blits) before
    // the final linear blit, so the final blit never skips source pixels (a single linear blit of a 6x frame into a
    // 1440p window samples only 4 of about 7 x 7 source pixels per output pixel and aliases).
    std::uint32_t levels = 1;
    while (levels < 4 && (width >> levels) >= 320 && (height >> levels) >= 224) ++levels;
    upload.levels = levels;
    image.mipLevels = levels;
    image.arrayLayers = 1;
    image.samples = VK_SAMPLE_COUNT_1_BIT;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (gt4_hwd_vkCreateImage(device, &image, nullptr, &upload.image) != VK_SUCCESS) return false;
    gt4_hwd_vkGetImageMemoryRequirements(device, upload.image, &req);
    if (!memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) return false;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = type;
    if (gt4_hwd_vkAllocateMemory(device, &alloc, nullptr, &upload.image_memory) != VK_SUCCESS) return false;
    gt4_hwd_vkBindImageMemory(device, upload.image, upload.image_memory, 0);
    return true;
  }

  void destroy_swapchain() {
    if (!swapchain) return;
    frametime_drain();
    if (hud_layer) hud_layer->targets_gone();
    for (std::uint32_t i = 0; i < image_count; ++i) {
      if (render_finished[i]) vkDestroySemaphore(device, render_finished[i], nullptr);
      render_finished[i] = VK_NULL_HANDLE;
    }
    vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
    image_count = 0;
    destroy_pictures();
  }

  void destroy_pictures() {
    for (std::uint32_t i = 0; i < frame_slots; ++i) {
      if (pictures[i]) gt4_hwd_vkDestroyImage(device, pictures[i], nullptr);
      if (picture_memory[i]) gt4_hwd_vkFreeMemory(device, picture_memory[i], nullptr);
      pictures[i] = VK_NULL_HANDLE;
      picture_memory[i] = VK_NULL_HANDLE;
    }
  }

  // IN-516: one window-sized picture per slot, in the swapchain's format.
  bool create_pictures() {
    for (std::uint32_t i = 0; i < frame_slots; ++i) {
      VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      image.imageType = VK_IMAGE_TYPE_2D;
      image.format = swapchain_format;
      image.extent = {extent.width, extent.height, 1};
      image.mipLevels = 1;
      image.arrayLayers = 1;
      image.samples = VK_SAMPLE_COUNT_1_BIT;
      image.tiling = VK_IMAGE_TILING_OPTIMAL;
      // Always drawable: F3 can turn the performance HUD on in mid-game (perf_hud_toggle.hpp), and it draws into these
      // pictures; a picture made without COLOR_ATTACHMENT is undefined to draw into (Vulkan validation, 2026-11-25).
      image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      image.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (gt4_hwd_vkCreateImage(device, &image, nullptr, &pictures[i]) != VK_SUCCESS) return false;
      VkMemoryRequirements req{};
      gt4_hwd_vkGetImageMemoryRequirements(device, pictures[i], &req);
      std::uint32_t type = 0;
      if (!memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, type)) return false;
      VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      alloc.allocationSize = req.size;
      alloc.memoryTypeIndex = type;
      if (gt4_hwd_vkAllocateMemory(device, &alloc, nullptr, &picture_memory[i]) != VK_SUCCESS) return false;
      gt4_hwd_vkBindImageMemory(device, pictures[i], picture_memory[i], 0);
      picture_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    return true;
  }

  // Feature report and device choice (chapter 12.6). Returns false with `error` set when no device qualifies.
  bool create_instance(std::string &error) {
    if (!vulkan_loader::load_loader(error)) return false;
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME};
    // The frametime log's shown times need the third one (the log goes on without them).
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
        vulkan_loader::instance_proc(nullptr, "vkEnumerateInstanceExtensionProperties"));
    bool surface_capabilities2 = false;
    if (want_shown_times() && enumerate != nullptr) {
      std::uint32_t count = 0;
      enumerate(nullptr, &count, nullptr);
      std::vector<VkExtensionProperties> available(count);
      enumerate(nullptr, &count, available.data());
      surface_capabilities2 = has_extension(available, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    }
    frametime_shown_possible = surface_capabilities2;
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "GT4Recomp HWR";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = surface_capabilities2 ? 3u : 2u;
    info.ppEnabledExtensionNames = extensions;
#ifdef GT4_VR_OPENXR
    // PC VR (docs/VR.md): OpenXR creates the instance with what the runtime needs; when it cannot, the game goes on flat.
    if (gt4::vr::settings().enabled && gt4::vr::create_vulkan_instance(info, instance)) {
      std::fprintf(stderr, "[hw] Vulkan instance created through OpenXR\n");
    } else
#endif
    if (const VkResult result = vkCreateInstance(&info, nullptr, &instance); result != VK_SUCCESS) {
      error = std::string("vkCreateInstance failed: ") + vk_result_text(result);
      return false;
    }
    std::vector<std::string> missing;
    if (!vulkan_loader::load_instance_entry_points(instance, missing)) {
      error = "Vulkan entry points missing from the loader:";
      for (const std::string &name : missing) error += " " + name;
      return false;
    }
    return true;
  }

  // Requirements check for one physical device; fills `missing` with refusal lines.
  void inspect_device(VkPhysicalDevice candidate, std::vector<std::string> &missing,
                      DeviceReport &found) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(candidate, &props);
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &v12;
    vkGetPhysicalDeviceFeatures2(candidate, &features2);
    const VkPhysicalDeviceFeatures &core = features2.features;

    found.device_name = props.deviceName;
    found.vendor_id = props.vendorID;
    found.amd = props.vendorID == amd_vendor_id;
    found.max_image_dimension_2d = props.limits.maxImageDimension2D;
    found.max_compute_workgroup_count_x = props.limits.maxComputeWorkGroupCount[0];

    if (props.apiVersion < VK_API_VERSION_1_2) missing.push_back("Vulkan 1.2 core");
    if (!v12.timelineSemaphore) missing.push_back("timelineSemaphore");
    if (!core.dualSrcBlend) missing.push_back("dualSrcBlend");
    if (!core.fragmentStoresAndAtomics) missing.push_back("fragmentStoresAndAtomics");
    for (const auto &requirement : required_formats) {
      if (!format_supports(candidate, requirement.format, requirement.flags, true))
        missing.push_back(requirement.name);
    }

    std::uint32_t extension_count = 0;
    vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extension_count, nullptr);
    std::vector<VkExtensionProperties> available(extension_count);
    vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extension_count, available.data());
    if (!has_extension(available, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) missing.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

    bool has_graphics = false;
    std::uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(candidate, &family_count, families.data());
    for (const auto &family : families) has_graphics |= (family.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
    if (!has_graphics) missing.push_back("graphics queue");

    // Optional items (chapter 12.6): reported, not enabled in M0.
    const std::pair<const char *, bool> optional_features[] = {
        {"samplerAnisotropy", core.samplerAnisotropy != VK_FALSE},
        {"wideLines", core.wideLines != VK_FALSE},
        {"largePoints", core.largePoints != VK_FALSE},
        {"textureCompressionBC", core.textureCompressionBC != VK_FALSE},
    };
    const char *optional_extensions[] = {
        "VK_KHR_dynamic_rendering", "VK_EXT_rasterization_order_attachment_access",
        "VK_EXT_attachment_feedback_loop_layout", "VK_KHR_push_descriptor", "VK_EXT_memory_budget",
        "VK_EXT_provoking_vertex", "VK_EXT_line_rasterization", "VK_EXT_swapchain_maintenance1",
    };
    found.optional_found.clear();
    found.optional_missing.clear();
    for (const auto &[name, present] : optional_features) {
      (present ? found.optional_found : found.optional_missing).push_back(name);
    }
    for (const char *name : optional_extensions) {
      (has_extension(available, name) ? found.optional_found : found.optional_missing).push_back(name);
    }
    queue_family = 0;
    for (std::uint32_t i = 0; i < family_count; ++i) {
      if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        queue_family = i;
        break;
      }
    }
  }

  bool choose_device(std::string &error) {
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    if (count == 0) {
      error = "no Vulkan physical device";
      return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(instance, &count, devices.data());

    VkPhysicalDevice best = VK_NULL_HANDLE;
    int best_score = -1;
    std::vector<std::string> first_refusal;
    for (VkPhysicalDevice candidate : devices) {
      std::vector<std::string> missing;
      DeviceReport found;
      inspect_device(candidate, missing, found);
      if (!missing.empty()) {
        if (first_refusal.empty()) first_refusal = missing;
        continue;
      }
      VkPhysicalDeviceProperties props{};
      vkGetPhysicalDeviceProperties(candidate, &props);
      // The launcher's Graphics card row, by name (GT4_HW_ADAPTER); no card with that name: the best one as usual.
      const char *wanted_card = std::getenv("GT4_HW_ADAPTER");
      const int score = wanted_card != nullptr && std::strcmp(wanted_card, props.deviceName) == 0 ? 3
                        : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU                ? 2
                                                                                                  : 1;
      if (score > best_score) {
        best_score = score;
        best = candidate;
      }
    }
    if (best == VK_NULL_HANDLE) {
      error = "no device has the required features; first refusal:";
      for (const auto &item : first_refusal) error += " " + item + ";";
      return false;
    }
    physical = best;
#ifdef GT4_VR_OPENXR
    // The headset's GPU, when it has what the renderer needs (it is the one the runtime composes on).
    if (gt4::vr::instance_ready()) {
      const VkPhysicalDevice headset = gt4::vr::headset_physical_device(instance);
      std::vector<std::string> headset_missing;
      DeviceReport headset_found;
      if (headset != VK_NULL_HANDLE) inspect_device(headset, headset_missing, headset_found);
      if (headset != VK_NULL_HANDLE && headset_missing.empty()) physical = headset;
      else std::fprintf(stderr, "[vr] the headset's GPU lacks what CoreGS 2.0 needs; using the chosen card\n");
    }
#endif
    // Re-inspect the chosen device so queue_family and the report describe it.
    std::vector<std::string> missing;
    inspect_device(physical, missing, report);
    return true;
  }

  bool create_device(std::string &error) {
    const float priorities[3] = {1.0f, 1.0f, 1.0f};
    std::uint32_t family_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families.data());
    const char *present_queue_switch = std::getenv("GT4_HW_PRESENT_QUEUE");
    bool own_present_queue = families[queue_family].queueCount >= 2 &&
                             !(present_queue_switch != nullptr && std::strcmp(present_queue_switch, "0") == 0);
    bool vr_own_queue = false;
#ifdef GT4_VR_OPENXR
    // VR needs the presentation queue (second); with a third queue in the family OpenXR gets that one alone, so the headset's
    // compositor never holds up the window's present (vr_queue). GT4_VR_OWN_QUEUE=0 shares the presentation queue as before.
    if (gt4::vr::instance_ready() && families[queue_family].queueCount >= 2) own_present_queue = true;
    const bool vr_device = gt4::vr::instance_ready() && own_present_queue;
    if (gt4::vr::instance_ready() && !own_present_queue)
      std::fprintf(stderr, "[vr] the graphics queue family has one queue; VR needs two, the game goes on flat\n");
    const char *vr_queue_switch = std::getenv("GT4_VR_OWN_QUEUE");
    vr_own_queue = vr_device && families[queue_family].queueCount >= 3 &&
                   !(vr_queue_switch != nullptr && std::strcmp(vr_queue_switch, "0") == 0);
#endif
    VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue_info.queueFamilyIndex = queue_family;
    queue_info.queueCount = vr_own_queue ? 3u : own_present_queue ? 2u : 1u;
    queue_info.pQueuePriorities = priorities;

    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    v12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features2.pNext = &v12;
    features2.features.dualSrcBlend = VK_TRUE;
    features2.features.fragmentStoresAndAtomics = VK_TRUE;
    independent_blend = false;
    // CORE2 B4: pipeline statistics (fragment and primitive counts in the timing lines) where the device has them.
    VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physical, &supported);
    features2.features.pipelineStatisticsQuery = supported.features.pipelineStatisticsQuery;
    features2.features.independentBlend = supported.features.independentBlend;  // IN-481
    independent_blend = supported.features.independentBlend == VK_TRUE;

    // IN-345: pixel interlock lets the GPU path draw a batch of triangles in one draw (no barriers).
    // GT4_HW_INTERLOCK=0 leaves it off on a device that has it: the path of GPUs without it (most mobile GPUs), for
    // measuring what that path costs (diagnostics).
    const char *interlockSwitch = std::getenv("GT4_HW_INTERLOCK");
    pixel_interlock = gt4::hw::vulkan_loader::pixel_interlock_supported(physical) &&
                      !(interlockSwitch != nullptr && std::strcmp(interlockSwitch, "0") == 0);
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT};
    interlock.fragmentShaderPixelInterlock = VK_TRUE;
    if (pixel_interlock) v12.pNext = &interlock;
    std::vector<const char *> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (pixel_interlock) extensions.push_back(VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
    // IN-515: the present mode that keeps no old frames in the queue, on request (choose_present_mode).
    std::uint32_t extension_count = 0;
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extension_count, nullptr);
    std::vector<VkExtensionProperties> available(extension_count);
    vkEnumerateDeviceExtensionProperties(physical, nullptr, &extension_count, available.data());
    const char *latest_ready_name = has_extension(available, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)
                                        ? VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
                                    : has_extension(available, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)
                                        ? VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
                                        : nullptr;
    const char *latest_ready_switch = std::getenv("GT4_HW_FIFO_LATEST_READY");
    if (latest_ready_switch == nullptr || std::strcmp(latest_ready_switch, "1") != 0) latest_ready_name = nullptr;
    VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR latest_ready{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR};
    if (latest_ready_name != nullptr) {
      VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      query.pNext = &latest_ready;
      vkGetPhysicalDeviceFeatures2(physical, &query);
      fifo_latest_ready = latest_ready.presentModeFifoLatestReady == VK_TRUE;
    }
    if (fifo_latest_ready) {
      extensions.push_back(latest_ready_name);
      latest_ready.pNext = features2.pNext;
      features2.pNext = &latest_ready;
    }
    VkPhysicalDevicePresentId2FeaturesKHR present_id2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR};
    VkPhysicalDevicePresentWait2FeaturesKHR present_wait2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR};
    if (want_shown_times() && frametime_shown_possible && has_extension(available, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) &&
        has_extension(available, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME)) {
      present_id2.presentId2 = VK_TRUE;
      present_wait2.presentWait2 = VK_TRUE;
      present_id2.pNext = &present_wait2;
      present_wait2.pNext = features2.pNext;
      features2.pNext = &present_id2;
      extensions.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
      extensions.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
      present_wait_enabled = true;
    }
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    info.pNext = &features2;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue_info;
    info.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
#ifdef GT4_VR_OPENXR
    if (vr_device && gt4::vr::create_vulkan_device(physical, info, device)) result = VK_SUCCESS;
    else
#endif
    result = vkCreateDevice(physical, &info, nullptr, &device);
    if (result != VK_SUCCESS) {
      error = std::string("vkCreateDevice failed: ") + vk_result_text(result);
      return false;
    }
    if (present_wait_enabled) {
      wait_for_present = reinterpret_cast<PFN_vkWaitForPresent2KHR>(
          vulkan_loader::instance_proc(instance, "vkWaitForPresent2KHR"));
    }
    vkGetDeviceQueue(device, queue_family, 0, &queue);
    if (own_present_queue) vkGetDeviceQueue(device, queue_family, 1, &present_queue);
    std::fprintf(stderr, "[hw] presentation queue: %s\n", own_present_queue ? "its own (IN-516)" : "the rendering queue");
#ifdef GT4_VR_OPENXR
    if (vr_own_queue) {
      vkGetDeviceQueue(device, queue_family, 2, &vr_queue);
      std::fprintf(stderr, "[vr] OpenXR queue: its own (the window's present never waits for the headset's compositor)\n");
      gt4::vr::start(instance, physical, device, queue_family, 2, vr_queue, vr_queue_mutex, queue,
                     &hwgs::gpu::GraphicsQueueMutex());  // CORE2's GPU thread submits on `queue` too
    } else if (vr_device) {
      std::fprintf(stderr, "[vr] OpenXR queue: the presentation queue, shared with the window\n");
      gt4::vr::start(instance, physical, device, queue_family, 1, present_queue, present_queue_mutex, queue,
                     &hwgs::gpu::GraphicsQueueMutex());
    }
#endif

    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = queue_family;
    vkCreateCommandPool(device, &pool_info, nullptr, &command_pool);

    VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    alloc.commandPool = command_pool;
    alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    alloc.commandBufferCount = frame_slots;
    vkAllocateCommandBuffers(device, &alloc, command_buffers);
    if (present_queue) {
      vkCreateCommandPool(device, &pool_info, nullptr, &show_pool);  // TASK-146: never the GS thread's pool
      alloc.commandPool = show_pool;
      vkAllocateCommandBuffers(device, &alloc, show_commands);
    }

    for (std::uint32_t i = 0; i < frame_slots; ++i) {
      VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      vkCreateFence(device, &fence_info, nullptr, &fences[i]);
      VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      vkCreateSemaphore(device, &semaphore_info, nullptr, &acquire_semaphores[i]);
      if (present_queue) {
        vkCreateFence(device, &fence_info, nullptr, &draw_fences[i]);
        vkCreateSemaphore(device, &semaphore_info, nullptr, &picture_ready[i]);
      }
    }
    return true;
  }

  // A surface without the wanted mode takes the nearest one instead of refusing the game (the HD 620's Vulkan has no
  // mailbox, which the launcher's "Fast" vsync asks for).
  bool choose_present_mode(VkPresentModeKHR &chosen) {
    std::uint32_t count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, nullptr);
    std::vector<VkPresentModeKHR> modes(count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes.data());
    const auto has = [&](VkPresentModeKHR mode) { return std::find(modes.begin(), modes.end(), mode) != modes.end(); };
    const gt4::pacing::PresentMode available = gt4::pacing::available_present_mode(
        present_mode, has(VK_PRESENT_MODE_MAILBOX_KHR), has(VK_PRESENT_MODE_IMMEDIATE_KHR));
    if (available != present_mode) {
      std::fprintf(stderr, "[hw] present mode %s is not available on this surface: using %s\n",
                   gt4::pacing::present_mode_name(present_mode), gt4::pacing::present_mode_name(available));
      present_mode = available;
    }
    chosen = available == gt4::pacing::PresentMode::mailbox     ? VK_PRESENT_MODE_MAILBOX_KHR
             : available == gt4::pacing::PresentMode::immediate ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                                                : VK_PRESENT_MODE_FIFO_KHR;
    // IN-515 (not the default): this mode shows the newest ready frame at each flip and drops the older ones, so the queue
    // empties by itself. It did not remove the waits of IN-516 on the virtual display (11.04 against 10.96 ms in the showroom),
    // and with presentations near the flip it would skip and repeat frames where FIFO keeps them all, so plain FIFO stays.
    // GT4_HW_FIFO_LATEST_READY=1 asks for it (A/B).
    if (chosen == VK_PRESENT_MODE_FIFO_KHR && fifo_latest_ready && has(VK_PRESENT_MODE_FIFO_LATEST_READY_KHR)) {
      chosen = VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
    }
    return true;
  }

  // Creates the swapchain for the current window size. oldSwapchain is never passed (chapter 13.6):
  // the caller destroys the old swapchain after waiting for its presents.
  bool create_swapchain(std::string &error) {
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps);
    RECT client{};
    GetClientRect(window, &client);
    const auto width = static_cast<std::uint32_t>(client.right - client.left);
    const auto height = static_cast<std::uint32_t>(client.bottom - client.top);
    if (caps.currentExtent.width != 0xFFFFFFFFu) {
      extent = caps.currentExtent;
    } else {
      extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
      extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) {
      // Minimised window: keep no swapchain; the next present retries after a resize.
      resize_pending = true;
      return true;
    }

    std::uint32_t format_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &format_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(format_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &format_count, formats.data());
    // UNORM only: the PS2 output is display-referred (chapter 12.5).
    bool format_found = false;
    for (const auto &format : formats) {
      if (format.format == VK_FORMAT_B8G8R8A8_UNORM || format.format == VK_FORMAT_R8G8B8A8_UNORM) {
        swapchain_format = format.format;
        format_found = true;
        break;
      }
    }
    if (!format_found) {
      error = "surface has no UNORM B8G8R8A8 or R8G8B8A8 format";
      return false;
    }

    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    choose_present_mode(mode);

    // IN-511: vsync with two images: the present's submission waits for the image on screen to be released, so all the
    // renderer's GPU work queued after it waits for the display too (a window at 6x: GS thread 8.47 ms against 6.47 with
    // three, the same as no vsync). GT4_HW_SWAPCHAIN_IMAGES=2 is the A/B.
    std::uint32_t wanted_images = mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? 2 : 3;
    if (const char *forced = std::getenv("GT4_HW_SWAPCHAIN_IMAGES")) wanted_images = static_cast<std::uint32_t>(std::atoi(forced));
    if (caps.maxImageCount != 0) wanted_images = std::min(wanted_images, caps.maxImageCount);
    wanted_images = std::max(wanted_images, caps.minImageCount);
    if (wanted_images > max_swapchain_images) wanted_images = max_swapchain_images;

    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = surface;
    info.minImageCount = wanted_images;
    info.imageFormat = swapchain_format;
    info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                              ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                              : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    info.presentMode = mode;
    if (present_wait_enabled) {
      // The device has the extensions; the surface must take them too.
      const auto capabilities2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
          vulkan_loader::instance_proc(instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
      VkSurfaceCapabilitiesPresentWait2KHR wait2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR};
      VkSurfaceCapabilitiesPresentId2KHR id2{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR};
      id2.pNext = &wait2;
      VkSurfaceCapabilities2KHR queried{VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR};
      queried.pNext = &id2;
      VkPhysicalDeviceSurfaceInfo2KHR surface_info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR};
      surface_info.surface = surface;
      if (capabilities2 == nullptr || capabilities2(physical, &surface_info, &queried) != VK_SUCCESS || !id2.presentId2Supported ||
          !wait2.presentWait2Supported) {
        present_wait_enabled = false;
        wait_for_present = nullptr;
      }
    }
    if (present_wait_enabled) {
      info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    }
    info.clipped = VK_TRUE;
    info.oldSwapchain = VK_NULL_HANDLE;  // RDNA4 rule (chapter 13.6): never pass the old swapchain

    const VkResult result = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
    if (result != VK_SUCCESS) {
      error = std::string("vkCreateSwapchainKHR failed: ") + vk_result_text(result);
      return false;
    }
    vkGetSwapchainImagesKHR(device, swapchain, &image_count, nullptr);
    if (image_count > max_swapchain_images) image_count = max_swapchain_images;
    VkImage all_images[max_swapchain_images] = {};
    std::uint32_t fetched = image_count;
    vkGetSwapchainImagesKHR(device, swapchain, &fetched, all_images);
    image_count = fetched;
    std::fprintf(stderr, "[hw] swapchain: %u images (asked for %u, surface minimum %u), present mode %d\n", image_count,
                 wanted_images, caps.minImageCount, static_cast<int>(mode));
    for (std::uint32_t i = 0; i < image_count; ++i) {
      images[i] = all_images[i];
      image_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
      VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      vkCreateSemaphore(device, &semaphore_info, nullptr, &render_finished[i]);
    }
    if (present_queue && !create_pictures()) {
      error = "could not create the presentation pictures";
      return false;
    }
    hud_device_name = report.device_name;
    if (hud_wanted && !hud_layer) {
      const char *scale = std::getenv("GT4_HW_SCALE");
      hud_layer = std::make_unique<gt4::hw::hud::Layer>(physical, device, frame_slots, window, report.device_name, scale != nullptr ? scale : "");
      attach_hud_to_headset();
      gt4::perf_hud::visible = true;
    }
    resize_pending = false;
    return true;
  }

#ifdef GT4_VR_OPENXR
  // PC VR live render resolution: the multiplier SteamVR's resolution setting asks for, applied on the GS thread before a frame is
  // composed, with the game's drawing paused (the rules and why: vr/vr_resolution_change.hpp).
  std::uint32_t vr_wanted_scale = 0;
  std::chrono::steady_clock::time_point vr_wanted_since{};
  // A raise being watched (undone when SteamVR cannot keep up with it): the multiplier before it, when the game resumed, and the
  // headset's stalls then. The multiplier found too heavy (0: none) and SteamVR's size count it was found at.
  std::uint32_t vr_raised_from = 0;
  std::chrono::steady_clock::time_point vr_resumed_at{};
  std::uint64_t vr_stalls_at_resume = 0;
  std::uint32_t vr_too_heavy = 0;
  std::uint64_t vr_too_heavy_version = 0;

  static std::uint64_t ms_between(std::chrono::steady_clock::time_point from, std::chrono::steady_clock::time_point to) {
    return static_cast<std::uint64_t>(std::max<long long>(
        0, std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count()));
  }

  void follow_vr_render_scale() {
    namespace resolution = gt4::vr::resolution;
    if (!renderer || !gt4::vr::active()) return;
    const std::uint32_t now = renderer->Scale();
    const auto clock = std::chrono::steady_clock::now();
    if (vr_raised_from != 0) {
      const std::uint64_t since = ms_between(vr_resumed_at, clock);
      const std::uint64_t stalls = gt4::vr::stalled_headset_frames() - vr_stalls_at_resume;
      if (resolution::undo_raise(since, stalls)) {
        const std::uint32_t back = vr_raised_from;
        vr_raised_from = 0;
        vr_too_heavy = now;
        vr_too_heavy_version = gt4::vr::asked_size_version();
        std::fprintf(stderr, "[vr] resolution: SteamVR could not keep up with %ux (%llu frames held %.0f ms or more in %.1f s): back to %ux; "
                             "%ux is not tried again until SteamVR's resolution changes\n",
                     now, static_cast<unsigned long long>(stalls), resolution::kStallMs, static_cast<double>(since) / 1000.0, back, now);
        change_vr_render_scale(now, back, false);
        return;
      }
      if (since > resolution::kWatchMs) vr_raised_from = 0;
    }
    if (vr_too_heavy != 0 && gt4::vr::asked_size_version() != vr_too_heavy_version) {
      vr_too_heavy = 0;  // SteamVR's resolution changed: every multiplier may be tried again
      gt4::vr::note_resolution_change(false, 0);
    }
    const std::uint32_t wanted =
        resolution::within_what_kept_up(gt4::vr::wanted_render_multiplier(launcher_scale, scale_ceiling), vr_too_heavy);
    if (wanted == 0 || wanted == now) {
      vr_wanted_scale = 0;
      return;
    }
    if (wanted != vr_wanted_scale) {
      vr_wanted_scale = wanted;
      vr_wanted_since = clock;
      return;
    }
    if (!resolution::ready_to_change(ms_between(vr_wanted_since, clock), gt4::vr::asked_size_age_ms())) return;
    vr_wanted_scale = 0;
    change_vr_render_scale(now, wanted, wanted > now);
  }

  // The rendering and presentation queues idle: everything that reads the renderer's images (its own work, the window's copy, the
  // headset's copy of each picture) is on them. Not the headset's own queue: the VR thread never reads the renderer's images, and
  // SteamVR holds that queue inside xrEndFrame for as long as its compositor takes (up to 4.9 s with the GPU overloaded at 5x,
  // which the rescale used to wait for).
  void render_queues_wait_idle() {
    {
      // The GS work, the window's present without its own queue and the headset's copy, and CORE2's GPU thread (its lock).
      const std::lock_guard<std::mutex> graphics(hwgs::gpu::GraphicsQueueMutex());
      vkQueueWaitIdle(queue);
    }
    if (present_queue && present_queue != queue) {
      const std::lock_guard<std::mutex> present(present_queue_mutex);
      vkQueueWaitIdle(present_queue);
    }
  }

  // `from` -> `to`, with the game's drawing paused until every number is right (vr_resolution_change.hpp). `watch`: a raise, watched
  // after the game resumes.
  void change_vr_render_scale(std::uint32_t from, std::uint32_t to, bool watch) {
    namespace resolution = gt4::vr::resolution;
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    std::uint64_t version = gt4::vr::asked_size_version();
    // The picture each multiplier multiplies (640 x 448 for the race), from the last frame drawn at `from`.
    std::uint32_t native_width = frame.valid && from != 0 ? frame.width / from : 0u;
    std::uint32_t native_height = frame.valid && from != 0 ? frame.height / from : 0u;
    if (native_width == 0 || native_height == 0) {
      native_width = 640u;
      native_height = 448u;
    }
    std::fprintf(stderr, "[vr] resolution change %ux -> %ux: the game pauses\n", from, to);
    gt4::vr::note_resolution_change(true, vr_too_heavy);
    // 1. Pause: the headset shows the last picture and takes no new one; the game's GPU work finishes.
    gt4::vr::pause_rendering(true);
    pacer_drain();
    render_queues_wait_idle();
    const auto idle = clock::now();
    // 2. The headset steady again: with nothing of the game's on the GPU, SteamVR's compositor gets the GPU back.
    bool steady = !gt4::vr::session_running();
    while (!steady && ms_between(idle, clock::now()) < resolution::kSettleMs) {
      steady = gt4::vr::steady_headset_frames() >= resolution::kSteadyFrames;
      if (!steady) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const auto settled = clock::now();
    // 3. SteamVR's numbers read again, the rescale, the headset's swapchains for the new sizes; 4. the checks. Again (at most three
    // rounds) when SteamVR's numbers changed meanwhile or the card's memory is over its budget.
    gt4::vr::requery_asked_size(300);
    std::uint32_t target = to;
    std::string failure;
    double rescale_ms = 0.0;
    resolution::Check check;
    for (int round = 0; round < 3; ++round) {
      if (renderer->Scale() != target) {
        const auto rescale_start = clock::now();
        std::string error;
        if (!renderer->Rescale(target, half_pixel_shift(options.half_pixel, target), error)) {
          std::fprintf(stderr, "[hw] render scale %ux -> %ux failed: %s\n", renderer->Scale(), target, error.c_str());
          failure = "the rescale failed: " + error;
          break;
        }
        rescale_ms += std::chrono::duration<double, std::milli>(clock::now() - rescale_start).count();
      }
      const std::uint32_t scale = renderer->Scale();
      const bool prepared = gt4::vr::prepare_swapchains(native_width * scale, native_height * scale);
      const gt4::vr::ResolutionState headset = gt4::vr::resolution_state(launcher_scale, scale_ceiling);
      check = resolution::Check{};
      check.renderer_scale = scale;
      check.wanted = resolution::within_what_kept_up(headset.wanted, vr_too_heavy);
      check.native_width = native_width;
      check.native_height = native_height;
      check.asked_width = headset.asked_width;
      check.asked_height = headset.asked_height;
      check.asked_version_before = version;
      check.asked_version_after = gt4::vr::asked_size_version();
      check.eyes_width = headset.eyes_width;
      check.eyes_height = headset.eyes_height;
      check.hud_panel = headset.hud_panel;
      check.hud_width = headset.hud_width;
      check.hud_height = headset.hud_height;
      gt4::gpu_memory_log::card_memory_mb(check.card_used_mb, check.card_budget_mb);
      failure = resolution::failed_check(check);
      if (!prepared && failure.empty()) failure = "a headset swapchain could not be made";
      if (failure.empty()) break;
      std::fprintf(stderr, "[vr] resolution change: check failed (%s)\n", failure.c_str());
      if (resolution::over_memory(check) && scale > 1) {
        target = scale - 1;  // a step down rather than spilling into system memory
      } else if (check.asked_version_after != version || (check.wanted != 0 && check.wanted != scale)) {
        version = check.asked_version_after;  // SteamVR's numbers moved on: their multiplier
        target = check.wanted != 0 ? check.wanted : scale;
      } else {
        break;  // nothing a rescale can mend: the game resumes, and the log says what is wrong
      }
    }
    const std::uint32_t scale = renderer->Scale();
    _putenv_s("GT4_HW_SCALE", std::to_string(scale).c_str());
    if (hud_layer) hud_layer->set_scale(std::to_string(scale));
    gt4::vr::pause_rendering(false);
    gt4::vr::note_resolution_change(false, vr_too_heavy);
    const auto resumed = clock::now();
    std::fprintf(stderr,
                 "[vr] resolution change %ux -> %ux: SteamVR %ux%u per eye, game %ux%u, eyes swapchain %ux%u; paused %.0f ms (GPU work "
                 "done in %.0f, headset %s in %.0f more, rescale %.0f); card memory %.0f of %.0f MB; %s\n",
                 from, scale, check.asked_width, check.asked_height, native_width * scale, native_height * scale, check.eyes_width,
                 check.eyes_height, std::chrono::duration<double, std::milli>(resumed - start).count(),
                 std::chrono::duration<double, std::milli>(idle - start).count(), steady ? "steady" : "NOT steady",
                 std::chrono::duration<double, std::milli>(settled - idle).count(), rescale_ms, check.card_used_mb,
                 check.card_budget_mb, failure.empty() ? "every check passed, the game resumes" : ("resumed with: " + failure).c_str());
    if (watch && scale > from) {
      vr_raised_from = from;
      vr_resumed_at = resumed;
      vr_stalls_at_resume = gt4::vr::stalled_headset_frames();
    }
  }
#endif

  // Waits for the old swapchain's presents, destroys it, creates the new one (chapter 13.6).
  // vkDeviceWaitIdle uses every queue of the device: it must not run while another thread submits (CORE2's GPU thread, the VR
  // frame loop). Vulkan validation caught it at a window resize with the GPU thread on (2026-11-25).
  void device_wait_idle_locked() {
    const std::lock_guard<std::mutex> graphics(hwgs::gpu::GraphicsQueueMutex());
    const std::lock_guard<std::mutex> present(present_queue_mutex);
    std::unique_lock<std::mutex> vr;  // VR's own queue (the VR thread may be inside xrEndFrame)
    if (vr_queue != VK_NULL_HANDLE) vr = std::unique_lock<std::mutex>(vr_queue_mutex);
    vkDeviceWaitIdle(device);
  }

  bool recreate_swapchain(std::string &error) {
    pacer_drain();
    device_wait_idle_locked();
    destroy_swapchain();
    stats.swapchain_recreations++;
    return create_swapchain(error);
  }

  void record_black(VkCommandBuffer cmd, std::uint32_t index) {
    VkImageMemoryBarrier to_clear{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_clear.oldLayout = draw_layouts[index];
    to_clear.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_clear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.image = draw_images[index];
    to_clear.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_clear.srcAccessMask = 0;
    to_clear.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_clear);
    VkClearColorValue black{};
    vkCmdClearColorImage(cmd, draw_images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                         &to_clear.subresourceRange);
    VkImageMemoryBarrier to_present = to_clear;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = draw_final_layout;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_present);
    draw_layouts[index] = draw_final_layout;
  }

  // Records one presentation: the swapchain image is cleared to black, then the composed display frame
  // is blitted into the centred rectangle that keeps its aspect ratio (chapter 12.5; the fragment output
  // stage that replaces this blit is M6).
  void record_frame(VkCommandBuffer cmd, std::uint32_t index, const hwgs::writeback::FrameOutput &frame) {
    (void)frame;
    record_black_then(cmd, index, [&] {
      VkImageMemoryBarrier to_copy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      to_copy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      to_copy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_copy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_copy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      to_copy.image = upload.image;
      to_copy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, upload.levels, 0, 1};
      to_copy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &to_copy);
      if (shownOnGpu && gpuImage) {
        // IN-364: the renderer's display image (written by its compose kernel in an earlier submission on this
        // queue) is copied into the upload image (same 32-bit texel size, RGBA8 bytes).
        VkMemoryBarrier composed{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        composed.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        composed.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &composed,
                             0, nullptr, 0, nullptr);
        VkImageCopy region{};
        region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.extent = {upload.width, upload.height, 1};
        gt4_hwd_vkCmdCopyImage(cmd, gpuImage, VK_IMAGE_LAYOUT_GENERAL, upload.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      } else {
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {upload.width, upload.height, 1};
        gt4_hwd_vkCmdCopyBufferToImage(cmd, upload.buffer, upload.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                       &region);
      }
      to_copy.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      to_copy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      to_copy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      to_copy.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      to_copy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                           nullptr, 1, &to_copy);
      // Chapter 13.6 (fixed 16:9, the presentation contract of the default renderer and gt4-gs): the composed
      // frame (640 x 448 for GT4, an anamorphic 16:9 picture with the game's forced widescreen, TASK-079) is
      // stretched into the largest centred 16:9 rectangle. Keeping the frame's own 640:448 ratio showed the
      // 16:9 game squeezed into 4:3 with side bars (owner test 3). TASK-080: when the race view was projected for
      // another display ratio (ultrawide, 32:9, 16:10) the game asks for the fill and the frame goes into the
      // largest centred rectangle of that ratio instead, as the default renderer and gt4-gs do (owner test 6 showed
      // the widened race squeezed into the 16:9 pillarbox).
      const std::uint64_t aspect = display_aspect.load(std::memory_order_relaxed);
      const bool fill = display_aspect_fill(aspect);
#ifdef GT4_VR_OPENXR
      // PC VR cockpit: the picture is drawn for the headset's view (nearly square), so the window shows it at that shape,
      // not stretched over the monitor's.
      const float head_ratio = gt4::vr::shown_picture_ratio();
      gt4::vr::note_window_size(extent.width, extent.height);
      PresentRect rect = head_ratio > 0.0f ? present_rect_for(extent.width, extent.height, true, head_ratio)
                                            : present_rect_for(extent.width, extent.height, fill, display_aspect_ratio(aspect));
      // F2 GRAPHICS > Game window: Fill the width. The picture covers the whole window and its top and bottom are cut (the
      // share of the picture's height the window's shape leaves, centred), a closer look instead of bars at the sides.
      float keep_height = 1.0f;
      const float window_ratio = extent.height != 0 ? static_cast<float>(extent.width) / static_cast<float>(extent.height) : 0.0f;
      if (head_ratio > 0.0f && gt4::vr::window_fills_width() && window_ratio > head_ratio) {
        keep_height = head_ratio / window_ratio;
        rect = PresentRect{0, 0, extent.width, extent.height};
      }
#else
      const PresentRect rect = present_rect_for(extent.width, extent.height, fill, display_aspect_ratio(aspect));
#endif
      stats.present_fill = fill ? 1u : 0u;
      stats.present_fill_millionths = static_cast<std::uint32_t>(aspect >> 32);
      const std::uint32_t dw = rect.width, dh = rect.height;
      const std::int32_t left = static_cast<std::int32_t>(rect.left);
      const std::int32_t top = static_cast<std::int32_t>(rect.top);
      stats.present_left = rect.left;
      stats.present_top = rect.top;
      stats.present_width = rect.width;
      stats.present_height = rect.height;
      // IN-375, IN-406: halve with 2x2 box blits while the halved level still covers the destination rectangle, then
      // one bilinear reduction (present_box_halvings).
      std::uint32_t level = 0;
      std::uint32_t lw = upload.width, lh = upload.height;
      const std::uint32_t halvings = present_box_halvings(upload.width, upload.height, dw, dh, upload.levels);
      while (level < halvings) {
        VkImageBlit half{};
        half.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
        half.srcOffsets[1] = {static_cast<std::int32_t>(lw), static_cast<std::int32_t>(lh), 1};
        half.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level + 1, 0, 1};
        half.dstOffsets[1] = {static_cast<std::int32_t>(lw >> 1), static_cast<std::int32_t>(lh >> 1), 1};
        gt4_hwd_vkCmdBlitImage(cmd, upload.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, upload.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &half, VK_FILTER_LINEAR);
        VkImageMemoryBarrier toSource = to_copy;
        toSource.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, level + 1, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toSource);
        ++level;
        lw >>= 1;
        lh >>= 1;
      }
      stats.present_downscale_levels = level;
      stats.present_source_width = upload.width;
      stats.present_source_height = upload.height;
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1};
      blit.srcOffsets[1] = {static_cast<std::int32_t>(lw), static_cast<std::int32_t>(lh), 1};
#ifdef GT4_VR_OPENXR
      if (keep_height < 1.0f) {
        const std::int32_t cut = static_cast<std::int32_t>(static_cast<float>(lh) * (1.0f - keep_height) * 0.5f);
        blit.srcOffsets[0].y = cut;
        blit.srcOffsets[1].y = static_cast<std::int32_t>(lh) - cut;
      }
#endif
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.dstOffsets[0] = {left, top, 0};
      blit.dstOffsets[1] = {left + static_cast<std::int32_t>(dw), top + static_cast<std::int32_t>(dh), 1};
      gt4_hwd_vkCmdBlitImage(cmd, upload.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, draw_images[index],
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
      // F3 shows the HUD (created on its first show) and hides it again (perf_hud_toggle.hpp).
      if (gt4::perf_hud::visible && !hud_layer) {
        const char *scale = std::getenv("GT4_HW_SCALE");
        hud_layer = std::make_unique<gt4::hw::hud::Layer>(physical, device, frame_slots, window, hud_device_name, scale != nullptr ? scale : "");
        attach_hud_to_headset();
      }
      if (hud_layer && gt4::perf_hud::visible) {
        hud_layer->record(cmd, static_cast<std::uint32_t>(submissions % frame_slots), draw_images[index], swapchain_format, extent);
      }
#ifdef GT4_VR_OPENXR
      gt4::vr::record_menu_in_window(cmd, draw_images[index], swapchain_format == VK_FORMAT_B8G8R8A8_UNORM, extent.width, extent.height);
#endif
    });
  }

  // Transition to TRANSFER_DST, clear to black, run `body`, transition to PRESENT_SRC.
  template <typename Body> void record_black_then(VkCommandBuffer cmd, std::uint32_t index, Body body) {
    VkImageMemoryBarrier to_clear{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_clear.oldLayout = draw_layouts[index];
    to_clear.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_clear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.image = draw_images[index];
    to_clear.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_clear.srcAccessMask = 0;
    to_clear.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_clear);
    VkClearColorValue black{};
    vkCmdClearColorImage(cmd, draw_images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                         &to_clear.subresourceRange);
    body();
    VkImageMemoryBarrier to_present = to_clear;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = draw_final_layout;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_present);
    draw_layouts[index] = draw_final_layout;
  }

  // The commands of the second queue for one presentation: the swapchain image takes the picture.
  void record_show(std::uint32_t slot, std::uint32_t index) {
    VkCommandBuffer show = show_commands[slot];
    vkResetCommandBuffer(show, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(show, &begin);
    VkImageMemoryBarrier to_copy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    to_copy.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_copy.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_copy.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_copy.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_copy.image = images[index];
    to_copy.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_copy.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(show, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_copy);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {extent.width, extent.height, 1};
    gt4_hwd_vkCmdCopyImage(show, pictures[slot], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[index],
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    VkImageMemoryBarrier to_present = to_copy;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    vkCmdPipelineBarrier(show, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &to_present);
    vkEndCommandBuffer(show);
  }

  // IN-516: on the virtual display of a game stream, with vsync, a presentation holds its queue until the display takes the
  // frame (with VK_PRESENT_MODE_FIFO_LATEST_READY_KHR too), and everything submitted after it waits on that queue: GS thread
  // waits of about 11 ms per VBlank in the showroom on the owner's desktop, with waits of one or two whole refreshes (17.7 and
  // 33 ms) in races, the spikes in the frametime graph; without vsync 0.9 ms. The real monitor at 144 Hz showed none of this.
  // So the rendering queue draws the frame into a window-sized picture, and a second queue of the
  // family waits for the display, copies the picture and presents. Nothing here waits for the display: when the second
  // queue is two presentations behind, or no swapchain image is free, this frame is not shown. A device with one queue
  // keeps the path below. GT4_HW_PRESENT_QUEUE=0: that path (A/B).
  void present_on_own_queue(const hwgs::writeback::FrameOutput *frame) {
    const std::uint32_t slot = static_cast<std::uint32_t>(submissions % frame_slots);
    if (submissions >= presents_in_flight) {
      const std::uint32_t older = static_cast<std::uint32_t>((submissions - presents_in_flight) % frame_slots);
      if (timed_wait(wait_present, "own-queue older present", fences[older], 0) != VK_SUCCESS) {
        ++presents_dropped;
        return;
      }
    }
    timed_wait(wait_present, "own-queue slot present", fences[slot], UINT64_MAX);  // older than `older`: already done
    std::uint32_t index = 0;
    const VkResult acquired = acquire_image(0, acquire_semaphores[slot], index);
    note_present_result(acquired, Rebuild::acquire_out_of_date);
    if (acquired == VK_ERROR_OUT_OF_DATE_KHR) return;
    if (acquired == VK_NOT_READY || acquired == VK_TIMEOUT) {
      ++presents_dropped;
      return;
    }
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) return;  // suboptimal: the image is acquired (TASK-145)
    vkResetFences(device, 1, &fences[slot]);
    timed_wait(wait_draw, "own-queue draw", draw_fences[slot], UINT64_MAX);
    vkResetFences(device, 1, &draw_fences[slot]);

    // The rendering queue: the picture.
    VkCommandBuffer cmd = command_buffers[slot];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    draw_images = pictures;
    draw_layouts = picture_layouts;
    draw_final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    const auto upload_start = std::chrono::steady_clock::now();
    if (frame && frame->valid && ensure_upload(frame->width, frame->height)) {
      if (!shownOnGpu) {
        // The staging buffer is reused across presents: the previous picture's copy finishes first.
        const std::uint32_t previous = (slot + frame_slots - 1u) % frame_slots;
        timed_wait(wait_upload, "own-queue staging", draw_fences[previous], UINT64_MAX);
        std::memcpy(upload.mapped, frame->pixels.data(), frame->pixels.size() * sizeof(std::uint32_t));
      }
      record_frame(cmd, slot, *frame);
    } else {
      record_black(cmd, slot);
    }
    uploadUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - upload_start).count();
    vkEndCommandBuffer(cmd);
    VkSubmitInfo draw{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    draw.commandBufferCount = 1;
    draw.pCommandBuffers = &cmd;
    draw.signalSemaphoreCount = 1;
    draw.pSignalSemaphores = &picture_ready[slot];
    {
      const std::lock_guard<std::mutex> queue_lock(hwgs::gpu::GraphicsQueueMutex());
      vkQueueSubmit(queue, 1, &draw, draw_fences[slot]);
    }

    // The second queue: waits for the swapchain image, copies the picture, presents.
    record_show(slot, index);
    VkCommandBuffer show = show_commands[slot];
    const VkSemaphore waits[2] = {acquire_semaphores[slot], picture_ready[slot]};
    const VkPipelineStageFlags wait_stages[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 2;
    submit.pWaitSemaphores = waits;
    submit.pWaitDstStageMask = wait_stages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &show;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &render_finished[index];
    std::unique_lock<std::mutex> present_queue_lock(present_queue_mutex);
    vkQueueSubmit(present_queue, 1, &submit, fences[slot]);
    ++submissions;
    if (submissions % 600 == 0 && presents_dropped != presents_dropped_reported) {
      std::fprintf(stderr, "[hw] presentations not shown (the display was behind): %llu\n", static_cast<unsigned long long>(presents_dropped));
      presents_dropped_reported = presents_dropped;
    }

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &render_finished[index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;
    const VkResult result = queue_present(present_queue, present);
    present_queue_lock.unlock();
    note_present_result(result, Rebuild::present_out_of_date);
    if (frame == nullptr) stats.black_presents++;  // presented without a composed image (chapter 12.4)
  }

  // TASK-082: with frames being left out, pictures arrive at uneven times, and showing them from the GS thread would hold up the
  // next one. So the GS thread only draws the picture, and this thread shows it at its place (hw_present_spacing.hpp), on the second
  // queue of the family. Only then: at 60 frames per second the path above stays as it is.
  struct PacedPicture {
    std::uint32_t slot;
    std::chrono::steady_clock::time_point arrival;
  };
  std::thread pacer_thread;
  std::mutex pacer_mutex;
  std::condition_variable pacer_changed;
  std::deque<PacedPicture> pacer_queue;
  bool pacer_busy = false, pacer_stop = false;
  gt4::hw::PresentSpacing pacer_spacing;
  static constexpr std::size_t kPacedPictures = 2;

  void pacer_worker() {
    for (;;) {
      PacedPicture picture{};
      std::int64_t whenUs = 0;
      {
        std::unique_lock<std::mutex> lock(pacer_mutex);
        pacer_busy = false;
        pacer_changed.notify_all();
        pacer_changed.wait(lock, [&] { return pacer_stop || !pacer_queue.empty(); });
        if (pacer_queue.empty()) return;
        picture = pacer_queue.front();
        pacer_queue.pop_front();
        pacer_busy = true;
        whenUs = pacer_spacing.place(std::chrono::duration_cast<std::chrono::microseconds>(picture.arrival.time_since_epoch()).count(),
                                     !pacer_queue.empty());
      }
      const auto when = std::chrono::steady_clock::time_point(std::chrono::microseconds(whenUs));
      // The system's sleep is too coarse for this: the last stretch spins.
      std::this_thread::sleep_until(when - std::chrono::milliseconds(2));
      while (std::chrono::steady_clock::now() < when) std::this_thread::yield();
      show_paced_picture(picture.slot);
    }
  }

  // Nothing may be on its way while the swapchain changes, or when the other path takes over.
  void pacer_drain() {
    if (!pacer_thread.joinable()) return;
    std::unique_lock<std::mutex> lock(pacer_mutex);
    pacer_changed.wait(lock, [&] { return pacer_queue.empty() && !pacer_busy; });
  }

  void pacer_close() {
    if (!pacer_thread.joinable()) return;
    {
      const std::lock_guard<std::mutex> lock(pacer_mutex);
      pacer_stop = true;
    }
    pacer_changed.notify_all();
    pacer_thread.join();
  }

  // On the presentation thread: waits for a swapchain image and shows the picture of `slot`. Its semaphore was signalled by the
  // drawing, so it is waited on even when nothing can be shown.
  void show_paced_picture(std::uint32_t slot) {
    timed_wait(wait_present, "paced show", fences[slot], UINT64_MAX);
    vkResetFences(device, 1, &fences[slot]);
    std::uint32_t index = 0;
    const VkResult acquired = acquire_image(100000000, acquire_semaphores[slot], index);
    note_present_result(acquired, Rebuild::acquire_out_of_date);
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {  // suboptimal: the image is acquired (TASK-145)
      const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      VkSubmitInfo release{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      release.waitSemaphoreCount = 1;
      release.pWaitSemaphores = &picture_ready[slot];
      release.pWaitDstStageMask = &stage;
      const std::lock_guard<std::mutex> present_queue_lock(present_queue_mutex);
      vkQueueSubmit(present_queue, 1, &release, fences[slot]);
      return;
    }
    record_show(slot, index);
    const VkSemaphore waits[2] = {acquire_semaphores[slot], picture_ready[slot]};
    const VkPipelineStageFlags wait_stages[2] = {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT};
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 2;
    submit.pWaitSemaphores = waits;
    submit.pWaitDstStageMask = wait_stages;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &show_commands[slot];
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &render_finished[index];
    std::unique_lock<std::mutex> present_queue_lock(present_queue_mutex);
    vkQueueSubmit(present_queue, 1, &submit, fences[slot]);
    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &render_finished[index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;
    const VkResult result = queue_present(present_queue, present);
    note_present_result(result, Rebuild::present_out_of_date);
  }

  // On the GS thread: draws the picture and hands it over. The display being behind costs a picture here, before any drawing.
  void present_paced(const hwgs::writeback::FrameOutput *frame) {
    if (!pacer_thread.joinable()) pacer_thread = std::thread([this] { pacer_worker(); });
    {
      const std::lock_guard<std::mutex> lock(pacer_mutex);
      pacer_spacing.note_arrival(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
      if (pacer_queue.size() >= kPacedPictures) {
        ++presents_dropped;
        return;
      }
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(submissions % frame_slots);
    timed_wait(wait_draw, "paced draw", draw_fences[slot], UINT64_MAX);
    vkResetFences(device, 1, &draw_fences[slot]);
    VkCommandBuffer cmd = command_buffers[slot];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    draw_images = pictures;
    draw_layouts = picture_layouts;
    draw_final_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (frame && frame->valid && ensure_upload(frame->width, frame->height)) {
      if (!shownOnGpu) {
        const std::uint32_t previous = (slot + frame_slots - 1u) % frame_slots;
        timed_wait(wait_upload, "paced staging", draw_fences[previous], UINT64_MAX);
        std::memcpy(upload.mapped, frame->pixels.data(), frame->pixels.size() * sizeof(std::uint32_t));
      }
      record_frame(cmd, slot, *frame);
    } else {
      record_black(cmd, slot);
    }
    vkEndCommandBuffer(cmd);
    VkSubmitInfo draw{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    draw.commandBufferCount = 1;
    draw.pCommandBuffers = &cmd;
    draw.signalSemaphoreCount = 1;
    draw.pSignalSemaphores = &picture_ready[slot];
    {
      const std::lock_guard<std::mutex> queue_lock(hwgs::gpu::GraphicsQueueMutex());
      vkQueueSubmit(queue, 1, &draw, draw_fences[slot]);
    }
    ++submissions;
    {
      const std::lock_guard<std::mutex> lock(pacer_mutex);
      pacer_queue.push_back(PacedPicture{slot, std::chrono::steady_clock::now()});
    }
    pacer_changed.notify_all();
    if (frame == nullptr) stats.black_presents++;
  }

  // One presentation per guest VBlank: the composed display frame, or black without one (chapter 12.5).
  void present_frame(const hwgs::writeback::FrameOutput *frame) {
    if (!swapchain) return;
    ++present_calls;
    if (latency_control_on) {
      if (const std::int32_t shift = latency_control.take_grid_shift_us()) {
        gt4::pacing::grid_shift_us.fetch_add(shift, std::memory_order_relaxed);
        std::fprintf(stderr, "[hw] latency control: frames miss the flip, grid %+.1f ms at call %llu\n", shift / 1000.0,
                     static_cast<unsigned long long>(present_calls));
      }
    }
    // TASK-082: with frames being left out the queue does not grow: one frame in, at most one out.
    const bool frames_left_out = gt4::pacing::frame_skip_recent.load(std::memory_order_relaxed);
    if (latency_control_on && latency_control.leave_out() && !frames_left_out) {
      std::fprintf(stderr, "[hw] latency control: a presentation left out at call %llu (%llu so far), %.1f ms to the display, target %.1f ms\n",
                   static_cast<unsigned long long>(present_calls), static_cast<unsigned long long>(latency_control.left_out()),
                   latency_control.last_lag_ms(), latency_control.target_ms());
      return;
    }
    if (present_queue && frames_left_out) {
      present_paced(frame);
      return;
    }
    pacer_drain();
    if (present_queue) {
      present_on_own_queue(frame);
      return;
    }
    const std::uint32_t slot = static_cast<std::uint32_t>(submissions % frame_slots);
    // At most presents_in_flight submissions outstanding: wait for the one issued two ago.
    if (submissions >= presents_in_flight) {
      const std::uint32_t older = static_cast<std::uint32_t>((submissions - presents_in_flight) % frame_slots);
      timed_wait(wait_present, "single-queue older present", fences[older], UINT64_MAX);
    }
    timed_wait(wait_present, "single-queue slot present", fences[slot], UINT64_MAX);

    std::uint32_t index = 0;
    const VkResult acquired = acquire_image(UINT64_MAX, acquire_semaphores[slot], index);
    note_present_result(acquired, Rebuild::acquire_out_of_date);
    // Out of date: nothing was submitted, so the slot fence stays signalled and the slot stays reusable. Suboptimal: the
    // image is acquired and still presentable (TASK-145).
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) return;
    vkResetFences(device, 1, &fences[slot]);

    VkCommandBuffer cmd = command_buffers[slot];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin);
    const auto upload_start = std::chrono::steady_clock::now();
    if (frame && frame->valid && ensure_upload(frame->width, frame->height)) {
      if (!shownOnGpu) {
        // The staging buffer is reused across presents: the previous present's copy finishes first (its fence;
        // IN-355: not the whole device, which would also wait for the frame the renderer just submitted).
        if (submissions > 0) {
          const std::uint32_t previous = static_cast<std::uint32_t>((submissions - 1) % frame_slots);
          timed_wait(wait_upload, "single-queue staging", fences[previous], UINT64_MAX);
        }
        std::memcpy(upload.mapped, frame->pixels.data(), frame->pixels.size() * sizeof(std::uint32_t));
      }
      record_frame(cmd, index, *frame);
    } else {
      record_black(cmd, index);
    }
    uploadUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - upload_start).count();
    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = 1;
    submit.pWaitSemaphores = &acquire_semaphores[slot];
    submit.pWaitDstStageMask = &wait_stage;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    submit.signalSemaphoreCount = 1;
    submit.pSignalSemaphores = &render_finished[index];
    {
      const std::lock_guard<std::mutex> queue_lock(hwgs::gpu::GraphicsQueueMutex());
      vkQueueSubmit(queue, 1, &submit, fences[slot]);
    }
    ++submissions;

    VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present.waitSemaphoreCount = 1;
    present.pWaitSemaphores = &render_finished[index];
    present.swapchainCount = 1;
    present.pSwapchains = &swapchain;
    present.pImageIndices = &index;
    const VkResult result = queue_present(queue, present);
    note_present_result(result, Rebuild::present_out_of_date);
    if (frame == nullptr) stats.black_presents++;  // presented without a composed image (chapter 12.4)
  }
};

Backend::Backend() : impl_(std::make_unique<Impl>()) {}
Backend::~Backend() = default;

bool Backend::init(const Options &options, std::string &error) {
  Impl &s = *impl_;
  if (s.initialised) {
    error = "HWR backend already initialised";
    return false;
  }
  s.options = options;
  try {
    s.present_mode = gt4::pacing::parse_present_mode(std::getenv("GT4_PRESENT_MODE"));
  } catch (const std::invalid_argument &problem) {
    error = std::string("GT4_PRESENT_MODE: ") + problem.what();
    return false;
  }
  if (!s.create_instance(error)) return false;
  if (!s.choose_device(error)) {
    s.shutdown();
    return false;
  }
  if (!s.create_device(error)) {
    s.shutdown();
    return false;
  }
  // M4: the GS front end and the write-back drawer run on this device (no silent fallback on failure).
  s.renderer = std::make_unique<hwgs::writeback::Renderer>();
  hwgs::gpu::VulkanHandles handles{s.instance, s.physical, s.device, s.queue, s.queue_family};
  handles.pixelInterlock = s.pixel_interlock;
  handles.independentBlend = s.independent_blend;
  handles.dualSourceBlend = true;  // a required feature of this backend
  {
    // M12 (06.1, IN-371): GT4_HW_SCALE clamped to the device ceiling s_max = max(1, floor(maxImageDimension2D /
    // 1280)); the 06.3 half-pixel mode sets the vertex shift factor (native: s, normal: m, off: 1).
    const std::uint32_t ceiling = std::max<std::uint32_t>(1u, s.report.max_image_dimension_2d / 1280u);
    s.scale_ceiling = ceiling;
    s.launcher_scale = std::min(options.scale, ceiling);
    std::uint32_t scale = options.scale;
#ifdef GT4_VR_OPENXR
    // PC VR: the multiplier follows the headset's picture (F2 > GRAPHICS > Render resolution; the launcher's GT4_HW_SCALE without VR),
    // and from then on the menu and SteamVR's resolution (follow_vr_render_scale).
    scale = gt4::vr::choose_render_multiplier(scale, ceiling, 3000);
    _putenv_s("GT4_HW_SCALE", std::to_string(scale).c_str());  // the F3 HUD and the log show the multiplier in use
#endif
    if (scale > ceiling) {
      std::fprintf(stderr, "[hw] GT4_HW_SCALE=%u is above this device's ceiling %u; using %u\n", scale, ceiling,
                   ceiling);
      scale = ceiling;
    }
    s.renderer->SetScale(scale, half_pixel_shift(options.half_pixel, scale));
  }
  if (!s.renderer->Init(handles, error)) {
    s.shutdown();
    return false;
  }
  // Output stage options (13.4 GT4_HW_DEINTERLACE, 13.2 GT4_HW_ANTIBLUR).
  hwgs::writeback::OutputSettings output;
  switch (options.deinterlace.algorithm) {
    case DeinterlaceAlgorithm::automatic: output.deinterlace = hwgs::display::DeinterlaceMode::Auto; break;
    case DeinterlaceAlgorithm::off: output.deinterlace = hwgs::display::DeinterlaceMode::Off; break;
    case DeinterlaceAlgorithm::weave: output.deinterlace = hwgs::display::DeinterlaceMode::Weave; break;
    case DeinterlaceAlgorithm::bob: output.deinterlace = hwgs::display::DeinterlaceMode::Bob; break;
    case DeinterlaceAlgorithm::blend: output.deinterlace = hwgs::display::DeinterlaceMode::Blend; break;
    case DeinterlaceAlgorithm::adaptive: output.deinterlace = hwgs::display::DeinterlaceMode::Adaptive; break;
  }
  output.bottomFieldFirst = options.deinterlace.bottom_field_first;
  output.antiBlur = options.antiblur;
  s.renderer->SetOutputSettings(output);
  // GT4_HW_SYNC_MODE (12.8): `cache` keeps resident targets on the GPU (M7, IN-340), `writeback` is the
  // reference mode.
  s.renderer->SetSyncMode(options.sync_mode == SyncMode::cache);
  // GT4_HW_GLM (12.8, chapter 04.9): textures over GPU-newer targets decode from the GPU memory mirror.
  s.renderer->SetGlm(options.glm);
  // GT4_HW_GPU_TIMING (12.8): GPU timestamps per category, reported on the GT4_HW_PROFILE_EVERY line.
  s.renderer->SetGpuTiming(options.gpu_timing);
  s.renderer->SetDecodeReuse(options.decode_reuse);
  // 13.5 GT4_HW_POSTFX=fxaa (IN-376): progressive presentation frames (races) pass through the edge-only FXAA.
  s.renderer->SetFxaa((options.postfx & postfx_fxaa) != 0);
  // IN-433: GT4_HW_FILTER=forced / forced_no_sprite (core 2).
  s.renderer->SetForcedBilinear(options.filter == Filter::forced ? 1u : options.filter == Filter::forced_no_sprite ? 2u : 0u);
  s.renderer->SetClutDefer(options.clut_defer);
  // IN-383 (parity plan item 2): GT4's tone-sequence strip batches run as one dispatch per page; GT4_HW_VERIFY_SHUFFLE
  // runs both paths and compares the written pages (09.4).
  s.renderer->SetToneHle(options.tone_hle);
  s.renderer->SetVerifyShuffle(options.verify_shuffle);
  // IN-358 diagnostic (not a 12.8 option): GT4_HW_CHUNKS_PER_SUBMIT=<n> mid-frame submission interval (0 = off).
  if (const char *chunks = std::getenv("GT4_HW_CHUNKS_PER_SUBMIT")) {
    s.renderer->SetChunksPerSubmission(static_cast<std::uint32_t>(std::strtoul(chunks, nullptr, 10)));
  }
  s.initialised = true;
  return true;
}

void Backend::set_stream_event_handler(StreamEventHandler handler, void *context) {
  impl_->stream_handler = handler;
  impl_->stream_context = context;
}

bool Backend::prepare_shaders(const std::function<void(std::size_t, std::size_t)> &progress, std::string &error) {
  return impl_->renderer->PrepareCore2Shaders(progress, error);
}

bool Backend::gif_transfer(int path, const std::uint8_t *bytes, std::size_t byte_count) {
  if (path < 1 || path > 3) return false;
  impl_->stats.gif_bytes += byte_count;
  return impl_->renderer && impl_->renderer->GifTransfer(static_cast<std::uint32_t>(path), bytes, byte_count);
}

bool Backend::gif_busy(int path) const {
  return path >= 1 && path <= 3 && impl_->renderer &&
         impl_->renderer->GifBusy(static_cast<std::uint32_t>(path));
}

void Backend::reset_gif_paths() {
  if (impl_->renderer) impl_->renderer->GifReset(0x7u);
}

bool Backend::write_privileged(std::uint32_t address, std::uint64_t value) {
  if (address < privileged_base || address > privileged_end || (address & 7u) != 0) {
    impl_->stats.faults++;
    return false;
  }
  impl_->privileged[(address - privileged_base) / 8] = value;
  impl_->stats.privileged_writes++;
  // Display registers feed the composed frame (chapter 12.4); other addresses are the donor's.
  if (impl_->renderer) impl_->renderer->WritePrivileged(address, value);
  return true;
}

std::uint64_t Backend::read_privileged(std::uint32_t address) const {
  if (address < privileged_base || address > privileged_end || (address & 7u) != 0) return 0;
  return impl_->privileged[(address - privileged_base) / 8];
}

void Backend::reset_context() {
  if (impl_->renderer) impl_->renderer->ResetGs();
}

void Backend::clear_vram() {
  if (impl_->renderer) impl_->renderer->ClearVram();
}

std::size_t Backend::read_transfer_fifo(void *destination, std::size_t qwords) {
  // LOCAL->HOST data of the most recent TRXDIR = 1 transfer (chapter 10.2); zeros beyond it.
  const std::size_t bytes = impl_->renderer ? impl_->renderer->ReadFifo(destination, qwords * 16) : 0;
  std::memset(static_cast<std::uint8_t *>(destination) + bytes, 0, qwords * 16 - bytes);
  return qwords;
}

const std::uint8_t *Backend::map_vram(std::uint32_t offset, std::uint32_t size) {
  if (!impl_->renderer || static_cast<std::uint64_t>(offset) + size > 4u * 1024u * 1024u) return nullptr;
  impl_->renderer->Flush();  // coherent with the recorded work (chapter 12.3)
  return impl_->renderer->Slm() + offset;
}

void Backend::flush() {
  impl_->stats.flushes++;
  if (impl_->renderer) impl_->renderer->Flush();  // VBlank commit and batch flush (chapter 02.8)
}

void Backend::next_frame() { impl_->stats.frames++; }

void Backend::set_display_field(bool odd) {
  if (impl_->renderer) impl_->renderer->SetDisplayField(odd);
}

bool Backend::has_own_present_queue() const { return impl_->present_queue != VK_NULL_HANDLE; }

void Backend::set_age_targets(bool age) {
  if (impl_->renderer) impl_->renderer->SetAgeTargets(age);
}

void Backend::wait_idle() {
  if (impl_->device) impl_->device_wait_idle_locked();
}

void Backend::expect_near_layer(std::uint32_t passes) {
  if (impl_->renderer) impl_->renderer->ExpectNearLayer(passes);
}

bool Backend::near_layer(std::uint32_t index, std::vector<std::uint32_t> &colour, std::vector<std::uint32_t> &depth, std::uint32_t &width,
                         std::uint32_t &height) {
  return impl_->renderer && impl_->renderer->ReadNearLayer(index, colour, depth, width, height);
}

bool Backend::scanout(ScanoutRequest &request) {
  request.width = 0;
  request.height = 0;
  request.pixels.clear();
  if (!impl_->renderer) return false;
  // 12.9: `vram` (default) is the reference image the donor's decode matches; `scanout` is the presentation
  // image (field offset and deinterlace). The deinterlacer is stateful, so a windowed session reuses the
  // image it presented this VBlank instead of composing the presentation a second time.
  Impl &s = *impl_;
  if (s.options.dump_source == DumpSource::upscaled) {
    // IN-372: the GPU presentation compose at the internal scale (progressive frames); other frames fall back to
    // the CPU presentation compose at 1x.
    hwgs::writeback::GpuFrame gpuFrame;
    if (s.renderer->ComposeFrameGpu(gpuFrame) && s.renderer->ReadGpuFrame(gpuFrame, request.pixels)) {
      request.width = gpuFrame.width;
      request.height = gpuFrame.height;
      return true;
    }
  }
  if (s.options.dump_source == DumpSource::scanout) {
    if (s.window && s.presentedVblank == s.stats.flushes && s.frame.valid) {
      request.width = s.frame.width;
      request.height = s.frame.height;
      request.pixels = s.frame.pixels;
      return true;
    }
  }
  const hwgs::writeback::ComposeKind kind = s.options.dump_source != DumpSource::vram
                                                ? hwgs::writeback::ComposeKind::Presentation
                                                : hwgs::writeback::ComposeKind::Reference;
  hwgs::writeback::FrameOutput frame = impl_->renderer->Compose(kind);
  if (!frame.valid) return false;  // no known video mode: no image (chapter 12.4)
  request.width = frame.width;
  request.height = frame.height;
  request.pixels = std::move(frame.pixels);
  return true;
}

bool Backend::attach_window(void *hwnd, std::string &error) {
  Impl &s = *impl_;
  if (!s.initialised) {
    error = "attach_window before init";
    return false;
  }
  s.window = static_cast<HWND>(hwnd);
  VkWin32SurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
  info.hinstance = GetModuleHandleW(nullptr);
  info.hwnd = s.window;
  const VkResult result = vkCreateWin32SurfaceKHR(s.instance, &info, nullptr, &s.surface);
  if (result != VK_SUCCESS) {
    error = std::string("vkCreateWin32SurfaceKHR failed: ") + vk_result_text(result);
    return false;
  }
  VkBool32 supported = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(s.physical, s.queue_family, s.surface, &supported);
  if (!supported) {
    error = "graphics queue cannot present to this surface";
    return false;
  }
  if (!s.create_swapchain(error)) return false;
  // IN-355: with a window the presentation shows the previous VBlank's display, downloaded asynchronously, so
  // the CPU never waits for the frame it just submitted. GT4_HW_ASYNC_PRESENT=0 (diagnostic, not a 12.8 option)
  // composes synchronously.
  const char *async = std::getenv("GT4_HW_ASYNC_PRESENT");
  if (s.renderer) s.renderer->SetAsyncPresentation(!(async && std::string(async) == "0"));
  return true;
}

void Backend::detach_window() {
  Impl &s = *impl_;
  if (!s.device) return;
  if (s.renderer) s.renderer->SetAsyncPresentation(false);
  s.pacer_drain();
  s.device_wait_idle_locked();
  s.destroy_swapchain();
  if (s.surface) vkDestroySurfaceKHR(s.instance, s.surface, nullptr);
  s.surface = VK_NULL_HANDLE;
  s.window = nullptr;
}

void Backend::resize_window(std::uint32_t width, std::uint32_t height) {
  // The window procedure passes a size message on only when the client size changed (TASK-145); the new swapchain
  // takes the size from the surface.
  (void)width;
  (void)height;
  impl_->request_rebuild(Impl::Rebuild::window_size);
}

void Backend::present(PresentPhase phase) {
  // One guest VBlank on the default policy: the frame end and one present slot (chapter 12.5 parity).
  if (end_frame(phase)) present_slot();
}

bool Backend::end_frame(PresentPhase phase) {
  Impl &s = *impl_;
  s.stats.presents++;
  if (!s.window) return false; // headless: counted, nothing displayed
  // TASK-145: a suboptimal swapchain is rebuilt only when the surface size differs from it.
  if (!s.resize_pending && s.swapchain && s.suboptimal_seen.exchange(false)) {
    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s.physical, s.surface, &caps);
    const bool size_changed = caps.currentExtent.width != 0xFFFFFFFFu &&
                              (caps.currentExtent.width != s.extent.width || caps.currentExtent.height != s.extent.height);
    if (size_changed) {
      s.request_rebuild(Impl::Rebuild::suboptimal_size);
    } else if (++s.suboptimal_kept <= 3 || s.suboptimal_kept % 100 == 0) {
      std::fprintf(stderr, "[hw] swapchain suboptimal at the same size %ux%u, kept (%llu so far)\n", s.extent.width,
                   s.extent.height, static_cast<unsigned long long>(s.suboptimal_kept));
    }
  }
  if (s.resize_pending || !s.swapchain) {
    static constexpr const char *kReasons[] = {"first or after a minimised window", "window size changed",
                                               "acquire out of date", "present out of date",
                                               "suboptimal at a new surface size"};
    const int reason = s.rebuild_reason.exchange(static_cast<int>(Impl::Rebuild::none));
    if (s.swapchain) {
      std::fprintf(stderr, "[hw] swapchain rebuilt: %s (was %ux%u)\n", kReasons[std::clamp(reason, 0, 4)], s.extent.width,
                   s.extent.height);
    }
    std::string error;
    if (!s.recreate_swapchain(error)) {
      s.resize_pending = false;
      return false;
    }
  }
  if (!s.swapchain || !s.renderer) return false;

  // Frame end (chapter 12.5) with the present decision separated from it (M6 interface, IN-331): compose
  // the presentation image once into the reusable buffer and hand its stamp to the scheduler.
  s.renderer->SetDisplayField(phase == PresentPhase::field_odd);
  {
    // IN-432: core 2 resamples the frame to the rectangle the present below shows it in.
    const std::uint64_t aspect = s.display_aspect.load(std::memory_order_relaxed);
    const PresentRect rect = present_rect_for(s.extent.width, s.extent.height, display_aspect_fill(aspect),
                                              display_aspect_ratio(aspect));
#ifdef GT4_VR_OPENXR
    // PC VR: the headset gets the picture as the renderer drew it (640 x 448 times the multiplier; the eye pass resamples each eye to
    // SteamVR's per-eye size); the window shows it scaled down. The multiplier follows SteamVR's resolution setting first, with the
    // game paused while it changes (follow_vr_render_scale).
    if (gt4::vr::active()) {
      s.follow_vr_render_scale();
      s.renderer->SetPresentSize(0, 0);
    } else {
      s.renderer->SetPresentSize(rect.width, rect.height);
    }
#else
    s.renderer->SetPresentSize(rect.width, rect.height);
#endif
  }
  hwgs::writeback::GpuFrame gpuFrame;
  if (s.renderer->ComposeFrameGpu(gpuFrame)) {
    // IN-364: composed on the GPU; the present copies the display image (no CPU pixels, no upload).
    s.frameOnGpu = true;
    s.gpuImage = reinterpret_cast<VkImage>(gpuFrame.image);
    s.sceneDepthImage = reinterpret_cast<VkImage>(gpuFrame.sceneDepthImage);  // PC VR depth stereo
    s.sceneDepthWidth = gpuFrame.sceneDepthWidth;
    s.sceneDepthHeight = gpuFrame.sceneDepthHeight;
#ifdef GT4_VR_OPENXR
    s.nearLayers = gt4::vr::NearLayers{};
    s.nearLayers.hud_pre = reinterpret_cast<VkImage>(gpuFrame.hudPreImage);
    s.nearLayers.hud_final = reinterpret_cast<VkImage>(gpuFrame.hudFinalImage);
    s.nearLayers.hud_width = gpuFrame.hudWidth;
    s.nearLayers.hud_height = gpuFrame.hudHeight;
    s.nearLayers.hud_layers = gpuFrame.hudLayers;
    s.nearLayers.hud_scene = reinterpret_cast<VkImage>(gpuFrame.hudSceneImage);
    s.nearLayers.overlay[0] = gpuFrame.overlayX0;
    s.nearLayers.overlay[1] = gpuFrame.overlayY0;
    s.nearLayers.overlay[2] = gpuFrame.overlayX1;
    s.nearLayers.overlay[3] = gpuFrame.overlayY1;
    s.nearLayers.frame_id = gpuFrame.nearFrameId;
    s.nearLayers.frame_left = gpuFrame.nearFrameIdLeft;
    s.nearLayers.frame_right = gpuFrame.nearFrameIdRight;
    if (gpuFrame.nearCount == 3) {
      s.nearLayers.count = 3;
      s.nearLayers.width = gpuFrame.nearWidth;
      s.nearLayers.height = gpuFrame.nearHeight;
      for (int i = 0; i < 3; ++i) {
        s.nearLayers.colour[i] = reinterpret_cast<VkImage>(gpuFrame.nearColourImage[i]);
        s.nearLayers.depth[i] = reinterpret_cast<VkImage>(gpuFrame.nearDepthImage[i]);
      }
    }
#endif
    s.frame.valid = true;
    s.frame.width = gpuFrame.width;
    s.frame.height = gpuFrame.height;
    s.frame.pixels.clear();
  } else {
    s.frameOnGpu = false;
    s.renderer->ComposeFrame(s.frame, hwgs::writeback::ComposeKind::Presentation);
  }
#ifdef GT4_VR_OPENXR
  // PC VR: every composed picture goes to the headset now, whether or not the window shows it (the window's present leaves pictures
  // out when the display is behind; the headset paces itself, vr_openxr.hpp).
  if (s.present_queue && gt4::vr::active() && s.frame.valid) {
    // The F2 menu's resolution numbers and the F3 HUD's VR lines.
    const std::uint32_t multiplier = std::max<std::uint32_t>(s.renderer->Scale(), 1u);
    if (s.frameOnGpu) gt4::vr::note_render_multiplier(multiplier, s.frame.width / multiplier, s.frame.height / multiplier);
    if (s.hud_layer && s.composedFrames % 30 == 0) {
      const gt4::vr::ResolutionReport report = gt4::vr::resolution_report();
      s.hud_layer->set_vr(report.eye_width, report.eye_height, report.screen, report.asked_width, report.asked_height, report.refresh_hz);
    }
    const std::uint64_t aspect = s.display_aspect.load(std::memory_order_relaxed);
    const float ratio = display_aspect_fill(aspect) ? static_cast<float>(display_aspect_ratio(aspect)) : 16.0f / 9.0f;
    if (s.frameOnGpu) {
      gt4::vr::deliver_picture(s.gpuImage, nullptr, s.frame.width, s.frame.height, ratio, s.sceneDepthImage, s.sceneDepthWidth,
                               s.sceneDepthHeight, &s.nearLayers);
      // The window's own HUD (GT4_VR_WINDOW_HUD): the picture that delivery made for the window, when it made one.
      if (const VkImage window = gt4::vr::window_picture(); window != VK_NULL_HANDLE) s.gpuImage = window;
    } else if (s.frame.pixels.size() >= std::size_t{s.frame.width} * s.frame.height) {
      gt4::vr::deliver_picture(VK_NULL_HANDLE, s.frame.pixels.data(), s.frame.width, s.frame.height, ratio, VK_NULL_HANDLE, 0, 0,
                               nullptr);
    }
    if (s.hud_layer) s.hud_layer->note_present();  // the F3 graph's point in VR (queue_present)
    s.note_frame_pace();
  }
#endif
  s.presentedVblank = s.stats.flushes;
  s.composeTotalUs += s.renderer->Timings().composeUs;
  ++s.composedFrames;
  s.report_waits(s.composedFrames);  // 2026-12-03: the fence-wait timers, one line per 600 composed frames
  hwgs::present::FrameStamp stamp;
  stamp.guestFrame = ++s.guestFrames;
  stamp.phase = phase == PresentPhase::field_odd    ? hwgs::present::Phase::FieldOdd
                : phase == PresentPhase::field_even ? hwgs::present::Phase::FieldEven
                                                    : hwgs::present::Phase::Progressive;
  stamp.hasImage = s.frame.valid;
  s.scheduler.SubmitFrame(stamp);
  return true;
}

void Backend::present_slot() {
  // One host present opportunity: the scheduler decides new, held or nothing. A host clock running faster
  // than the guest (VRR, 120/144 Hz; TASK-082/TASK-045) calls this more often than end_frame(); it must be
  // called from the thread that owns the queue (today the EE thread at VBlank).
  Impl &s = *impl_;
  if (!s.window || !s.swapchain || !s.renderer) return;
  const hwgs::present::Action action = s.scheduler.Tick();
  if (action == hwgs::present::Action::none) return;  // holding: the display keeps what it has
  if (action == hwgs::present::Action::presentNew) {
    // Keep the presented image: a later hold re-presents exactly these pixels.
    s.shownFrame.valid = s.frame.valid;
    s.shownFrame.width = s.frame.width;
    s.shownFrame.height = s.frame.height;
    s.shownFrame.pixels.assign(s.frame.pixels.begin(), s.frame.pixels.end());
    s.shownOnGpu = s.frameOnGpu;
  }
#ifdef GT4_VR_OPENXR
  // 2026-12-03: in VR the window follows GT4_VR_WINDOW (F2 Desktop window). Left out here, after the scheduler's decision and the
  // shownFrame update above, so its held/dropped counts and a later hold are as before; no swapchain image is acquired, no
  // fence is reset and nothing is submitted for a skipped picture. Only with the own presentation queue (VR always has it): there
  // the window's present never blocks, so the game's clock (the audio, host_io.cpp, and the headset's pacing) is untouched.
  if (s.present_queue && gt4::vr::active() && !s.vr_window_present_due()) {
    ++s.vr_window_skipped;
    return;
  }
#endif
  const auto start = std::chrono::steady_clock::now();
  s.present_frame(s.shownFrame.valid ? &s.shownFrame : nullptr);
  const std::chrono::duration<double, std::micro> elapsed = std::chrono::steady_clock::now() - start;
  s.presentUs = elapsed.count();
}

RenderCounters Backend::render_counters() const {
  RenderCounters out;
  if (!impl_->renderer) return out;
  const hwgs::writeback::Counters &c = impl_->renderer->GetCounters();
  out.batches = c.batches;
  out.primitives = c.primitives;
  out.primitives_skipped_texture = c.primitivesSkippedTexture;
  out.batches_empty = c.batchesEmpty;
  out.textures = c.texturesDecoded;
  out.texels = c.texelsDecoded;
  out.gpu_draws = c.gpuDraws;
  out.writeback_pixels = c.writebackPixels;
  out.flat_deindexed = c.flatDeindexedPrimitives;
  out.sprites = c.spritesExpanded;
  out.presentation_frames = c.presentationFrames;
  out.blank_frames = c.blankFrames;
  out.deinterlaced_frames = c.deinterlacedFrames;
  out.interlace_offset_frames = c.interlaceOffsetFrames;
  out.merge_alpha_from_texel = c.mergeAlphaFromTexel;
  out.writeback_depth_words = c.writebackDepthWords;
  out.fifo_overruns = c.fifoOverruns;
  const hwgs::writeback::PassTimings &totals = impl_->renderer->TimingTotals();
  out.translate_us = totals.translateUs;
  out.execute_us = totals.executeUs;
  out.decode_us = c.textureDecodeUs;
  out.cache_writeback_us = c.cacheWritebackUs;
  out.cache_load_us = c.cacheLoadUs;
  out.gif_us = c.gifUs;
  out.upload_us = c.uploadUs;
  out.textures_cached = c.texturesCached;
  out.cache_writebacks = c.cacheWritebacks;
  out.cache_loads = c.cacheLoads;
  out.gpu_chunks = c.gpuChunks;
  const hwgs::gpu::GpuStats &gpu = impl_->renderer->GpuCounters();
  out.gpu_submissions = gpu.submissions;
  out.gpu_barriers = gpu.barriers;
  out.gpu_render_passes = gpu.renderPasses;
  out.gpu_upload_bytes = gpu.uploadBytes;
  out.gpu_readback_bytes = gpu.readbackBytes;
  out.gpu_scaled_image_bytes = gpu.scaledImageBytes;
  out.gpu_busy_ns = gpu.gpuBusyNs;
  for (int i = 0; i < 8; ++i) out.gpu_ns[i] = gpu.gpuNs[i];
  out.gpu_early_submissions = gpu.earlySubmissions;
  out.vblanks_interlaced = c.vblanksInterlaced;
  out.vblanks_progressive = c.vblanksProgressive;
  out.scale = impl_->renderer->Scale();
  out.scaled_draws = gpu.scaledDraws;
  out.scaled_passes = gpu.scaledPasses;
  out.scaled_refreshes = gpu.scaledRefreshes;
  out.scaled_refresh_pixels = gpu.scaledRefreshPixels;
  out.scaled_composes = c.scaledComposedFrames;
  out.scaled_circuits_from_slots = c.scaledCircuitsFromSlots;
  out.scaled_circuits_from_glm = c.scaledCircuitsFromGlm;
  out.scaled_circuits_from_shadows = c.scaledCircuitsFromShadows;
  out.scaled_shadow_saves = c.scaledShadowSaves;
  out.tone_runs = c.toneRuns;
  out.tone_carries = c.toneCarries;
  out.tone_strip_pages = c.toneStripPages;
  out.tone_strip_batches = c.toneStripBatches;
  out.tone_verify_mismatch_bytes = c.toneVerifyMismatchBytes;
  out.gpu_composed_frames = c.gpuComposedFrames;
  for (int i = 0; i < 4; ++i) out.gpu_compose_skips[i] = c.gpuComposeSkips[i];
  for (int i = 0; i < 9; ++i) out.writeback_reasons[i] = c.cacheWritebackByReason[i];
  return out;
}

bool Backend::has_window() const { return impl_->window != nullptr; }

void Backend::set_display_aspect(bool fill, std::uint32_t ratio_millionths) {
  impl_->display_aspect.store(pack_display_aspect(fill, ratio_millionths), std::memory_order_relaxed);
}

const Options &Backend::options() const { return impl_->options; }

const DeviceReport &Backend::device_report() const { return impl_->report; }

Stats Backend::stats() const {
  Stats out = impl_->stats;
  if (impl_->renderer) {
    // Averages per frame: a single last-frame number is too noisy to compare with the roadmap budget.
    const hwgs::writeback::PassTimings &totals = impl_->renderer->TimingTotals();
    const std::uint64_t frames = impl_->renderer->TimedFrames();
    if (frames != 0) {
      out.translate_us = totals.translateUs / static_cast<double>(frames);
      out.execute_us = totals.executeUs / static_cast<double>(frames);
    }
    if (impl_->composedFrames != 0) {
      out.compose_us = impl_->composeTotalUs / static_cast<double>(impl_->composedFrames);
    }
    out.auxiliary_frames = impl_->renderer->GetCounters().auxiliaryFrames;
  }
  out.held_presents = impl_->scheduler.presentedHeld();
  out.dropped_frames = impl_->scheduler.dropped();
  out.upload_us = impl_->uploadUs;
  out.present_us = impl_->presentUs;
  return out;
}

} // namespace gt4::hw
