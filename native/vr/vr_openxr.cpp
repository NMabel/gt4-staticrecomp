// PC VR through OpenXR: the session, the swapchain and the headset's frame loop (vr_openxr.hpp, docs/VR.md).
#include "vr_openxr.hpp"

#include "vr_menu.hpp"
#include "vr_pose_pairing.hpp"
#include "vr_resolution_change.hpp"
#include "vr_settings.hpp"
#include "vr_stereo.hpp"
#include "../hw_gs/core2/core2_tuning.hpp"

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

namespace gt4::vr {
namespace {

void apply_graphics(const menu::Values &values);  // the F2 menu GRAPHICS section to CoreGS (below)
bool show_newest(bool wait_for_new);  // VR thread: the newest delivered picture into the swapchain (below)
std::uint32_t current_camera_mount();  // the in-car camera in use (below)

constexpr std::uint32_t kSlots = 8;  // the backend uses 3 (frame_slots); a few to spare

struct SlotImage {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  std::uint32_t width = 0, height = 0;
  float display_ratio = 16.0f / 9.0f;  // the shape the picture is shown at
  bool written = false;  // record_picture wrote it in this slot's latest rendering command buffer
  HeadPose pose;         // valid: a head-tracked race picture drawn with this pose
  HeadPose eye_pose[2];  // valid when the eyes were drawn with different heads (alternate eyes): each eye's own
  bool depth_copied = false;  // the scene depth was copied for the depth stereo pass
  // Delivery (under picture_mutex): the number of the picture in this slot (0: none, or being written), and whether the VR thread
  // is reading it now (choosing it, recording its show).
  std::uint64_t number = 0;
  bool reading = false;
};

// A VR picture slot's command buffers: the delivery (GS thread, rendering queue) and the show (VR thread, presentation queue).
struct SlotCommands {
  VkCommandBuffer deliver = VK_NULL_HANDLE;
  VkFence deliver_fence = VK_NULL_HANDLE;  // signalled when the delivery's copy is complete (created signalled)
  VkCommandBuffer show = VK_NULL_HANDLE;
  VkFence show_fence = VK_NULL_HANDLE;
  bool show_submitted = false;  // the show command was submitted and its fence not yet waited for
  VkBuffer staging = VK_NULL_HANDLE;  // pictures composed on the CPU
  VkDeviceMemory staging_memory = VK_NULL_HANDLE;
  void *staging_mapped = nullptr;
  VkDeviceSize staging_bytes = 0;
};

struct State {
  // OpenXR
  XrInstance xr = XR_NULL_HANDLE;
  XrSystemId system = XR_NULL_SYSTEM_ID;
  XrSession session = XR_NULL_HANDLE;
  XrSpace local = XR_NULL_HANDLE;  // seated origin
  XrSpace view = XR_NULL_HANDLE;   // the head
  XrSessionState session_state = XR_SESSION_STATE_UNKNOWN;
  bool running = false;
  PFN_xrGetVulkanGraphicsRequirements2KHR get_requirements = nullptr;
  PFN_xrCreateVulkanInstanceKHR create_instance = nullptr;
  PFN_xrGetVulkanGraphicsDevice2KHR get_device = nullptr;
  PFN_xrCreateVulkanDeviceKHR create_device = nullptr;

  // Vulkan (the backend's)
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;  // the session's queue (the backend's presentation queue)
  std::uint32_t queue_family = 0;
  std::mutex *queue_mutex = nullptr;
  VkQueue draw_queue = VK_NULL_HANDLE;       // the rendering queue, where the pictures are delivered
  std::mutex *draw_queue_mutex = nullptr;    // held around a submit there when other threads submit too (or nullptr)
  VkCommandPool deliver_pool = VK_NULL_HANDLE;  // GS thread only
  VkCommandPool show_pool = VK_NULL_HANDLE;     // VR thread only
  std::mutex picture_mutex;                     // SlotImage::number / reading, delivered, next_slot
  std::condition_variable picture_changed;
  std::uint64_t delivered = 0;   // the number of the newest delivered picture
  std::uint32_t next_slot = 0;   // the slot the next delivery writes
  std::uint64_t shown = 0;       // VR thread: the number of the picture in the swapchain
  std::mutex stereo_mutex;       // the stereo pass is used by the GS thread (copies) and the VR thread (eye pass)
  std::atomic<int> pacing{static_cast<int>(Pacing::game)};
  bool instance_ready = false;

  // The screen swapchain: one picture for both eyes (a quad layer).
  XrSwapchain screen = XR_NULL_HANDLE;
  std::uint32_t screen_width = 0, screen_height = 0;
  std::vector<XrSwapchainImageVulkan2KHR> screen_images;
  bool screen_acquired = false;            // between record_show and after_show_submit
  std::uint32_t pending_width = 0, pending_height = 0;  // the picture being copied (record_show)
  float pending_ratio = 16.0f / 9.0f;
  HeadPose pending_pose;
  HeadPose pending_eye_pose[2];
  std::uint32_t picture_width = 0, picture_height = 0;  // the picture of the last released image (its top-left part)
  float picture_ratio = 16.0f / 9.0f;                   // and the shape it is shown at
  HeadPose picture_pose;                                // and, for a head-tracked picture, the pose it was drawn with
  HeadPose picture_eye_pose[2];                         // and each eye's own, when they differ (alternate eyes)
  HeadPose recent_poses[8];                             // the last poses taken by pictures (under head_mutex), by frame number
  std::uint32_t recent_next = 0;
  bool pending_stereo = false, picture_stereo = false;  // the eye swapchain holds the two eyes of this picture

  // Depth stereo: the pass and the swapchain of the two eyes side by side (2 W x H).
  stereo::Pass *stereo_pass = nullptr;
  XrSwapchain eyes = XR_NULL_HANDLE;
  std::uint32_t eyes_width = 0, eyes_height = 0;
  std::vector<XrSwapchainImageVulkan2KHR> eyes_images;
  XrSwapchain acquired = XR_NULL_HANDLE;  // the swapchain record_show acquired (screen or eyes)
  // The HUD panel (F2 HUD, HudMode::quad): the HUD on its own (the eye pass leaves it out of the eyes), shown as a quad in the seat's
  // space facing the seated head. Grows only, like the eyes swapchain.
  XrSwapchain hud = XR_NULL_HANDLE;
  std::uint32_t hud_width = 0, hud_height = 0;
  std::vector<XrSwapchainImageVulkan2KHR> hud_images;
  bool hud_acquired = false;                 // between record_show and release_shown_picture
  bool pending_hud = false, picture_hud = false;  // the picture being shown / last released has its HUD in the hud swapchain
  std::uint32_t pending_hud_width = 0, pending_hud_height = 0, picture_hud_width = 0, picture_hud_height = 0;  // its size (the picture's)
  std::atomic<bool> hud_has_picture{false};
  std::atomic<int> hud_mode{static_cast<int>(HudMode::quad)};
  std::atomic<float> hud_distance_m{1.0f}, hud_size{0.55f}, hud_x_m{0.0f}, hud_y_m{0.0f};
  std::atomic<bool> shake_on{false};  // the head shake (vr_shake.hpp): on, and its strengths
  std::atomic<float> shake_head{0.6f}, shake_sway{0.6f}, shake_engine{0.6f}, shake_bumps{0.6f};
  std::atomic<float> shake_settle{0.65f}, shake_settle_speed{1.0f}, shake_corner{1.0f}, shake_cabin{1.0f};
  // The shape (tan_right / tan_up) of the last delivered picture when it is head-tracked, else 0: the window shows that picture
  // at it (hw_gs_backend.cpp). Set with the picture's own pose (record_picture), so it changes exactly when the picture does.
  std::atomic<float> shown_view_ratio{0.0f};
  std::atomic<float> view_ratio{0.0f};  // the headset view's tan_right / tan_up (the frame loop; 0 until the first located view)
  std::atomic<std::uint32_t> headset_picture_width{0};  // pixels the game picture needs for the headset's own resolution (0 = unknown)
  // Live render resolution: the per-eye size SteamVR asks for (OpenXR's recommended image size, its resolution setting), the widest
  // swapchain the runtime takes, the headset's refresh rate, the F2 choice, the multiplier in use and the picture size it multiplies.
  std::atomic<std::uint32_t> asked_width{0}, asked_height{0};
  std::atomic<std::uint32_t> max_swapchain_width{0};
  std::atomic<std::uint32_t> refresh_hz{0};
  std::atomic<int> render_percent{100};
  std::atomic<std::uint32_t> multiplier_now{0}, render_ceiling{0};
  std::atomic<std::uint32_t> native_width{640}, native_height{448};
  std::atomic<std::uint32_t> shown_eye_width{0}, shown_eye_height{0};  // each eye's picture the last show sent
  std::atomic<bool> shown_on_screen{false};  // that show was the virtual screen (menus, replays), not the eyes
  // SteamVR's per-eye size as it changes (vr_resolution_change.hpp): the pixels per unit of tangent it gives (the frame loop), a change
  // count and when the last change came, the VR thread's reads of it, and the requests for another read (the extension's event, the
  // backend before its checks).
  std::atomic<float> pixels_per_tan{0.0f};
  std::atomic<std::uint64_t> asked_version{0}, asked_changed_ms{0}, asked_reads{0};
  std::atomic<bool> views_change_supported{false};  // XR_EXT_view_configuration_views_change is on: SteamVR reports changes
  std::atomic<bool> read_asked_again{false};
  // A change being applied: the game's drawing is paused (no picture is shown meanwhile, the last one stays), the frame loop counts
  // the frames SteamVR ends on time and those it held, and the F2 row says so.
  bool render_paused = false;  // under picture_mutex
  std::atomic<std::uint32_t> steady_frames{0};
  std::atomic<std::uint64_t> stalled_frames{0};
  std::atomic<bool> resolution_changing{false};
  std::atomic<std::uint32_t> resolution_too_heavy{0};
  std::atomic<bool> window_fill{false};  // F2 GRAPHICS > Game window: fill its width (window_fills_width)
  std::atomic<float> world_scale{1.0f};  // the menu's world scale: every stereo mode's eye distance is ipd / it
  bool world_scale_changed = false;       // under menu_mutex: the seat is set again when the menu closes

  // Head tracking: the newest predicted pose (VR thread) and the poses the camera hook drew with, oldest first.
  std::mutex head_mutex;
  HeadPose head;                    // under head_mutex
  std::uint64_t pose_pops = 0;       // under head_mutex: pictures that took a pose (a diagnostic)
  std::mutex panel_window_mutex;      // the menu panel's window copy (MenuPanel::window_*)
  std::atomic<std::uint32_t> panel_content_height{660};  // the panel rows the menu uses now (it fits what is open)
  std::atomic<int> pose_lead_ms{Settings::kPoseLeadAuto};
  std::atomic<int> eye_render{static_cast<int>(EyeRender::single_pass)};  // the menu's eye rendering (EyeRender)  // the menu's head pose lead (settings.hpp)
  std::atomic<std::int64_t> measured_lag_ns{0};  // the running mean of "[vr] latency" (GT4_VR_POSE_LEAD=auto)
  std::vector<HeadPose> drawn_poses;  // under head_mutex; at most a few (one per race frame on its way to the GS)
  pairing::State<HeadPose> pairing;   // under head_mutex: which pose each delivered picture is shown with (vr_pose_pairing.hpp)
  std::atomic<bool> screen_has_picture{false};  // a picture was released into the screen swapchain since it was made
  // The same for the eyes swapchain. A camera switch can grow it: the new swapchain has no released image until its first
  // picture, and a projection layer naming it before then is invalid (the frame loop shows nothing for that frame).
  std::atomic<bool> eyes_has_picture{false};
  // Camera calibration (F2 > VR > Calibrate camera): while it runs the panel shows its keys in the view's top-right corner and the
  // game sees a neutral pad. The offsets are per camera mount (settings.hpp), under offset_mutex.
  std::atomic<bool> calibrating{false};
  std::uint16_t calibrate_held = 0;  // under menu_mutex: the pad buttons held at the last VBlank (only a new press ends it)
  bool calibrate_reset_held = false;
  std::uint32_t calibrate_shown_mount = 0xFFFFFFFFu;
  std::atomic<std::uint32_t> camera_mount{0xFFFFFFFFu};  // the in-car camera the hook drew last, and when
  std::atomic<std::int64_t> camera_mount_ms{0};
  std::mutex offset_mutex;
  float camera_offsets[Settings::kCameraMounts][3] = {};
  std::mutex swapchain_change;             // held while the screen swapchain is replaced or used by the frame loop

  SlotImage slots[kSlots];
  SlotCommands commands[kSlots];

  // Seat: the head's position and facing (yaw only) at the last recentre; the screen hangs in front of it.
  std::mutex pose_mutex;
  bool centred = false;
  std::atomic<bool> recentre_requested{false};
  XrPosef seat{{0, 0, 0, 1}, {0, 0, 0}};
  ScreenLayout layout;  // under pose_mutex
  bool cylinder_supported = false;

  // The F2 menu: its rules on the window thread, its picture drawn and shown by the VR thread.
  std::mutex menu_mutex;
  std::unique_ptr<menu::Menu> menu;           // under menu_mutex
  Stereo stereo = Stereo::mono;               // under menu_mutex
  std::atomic<float> fov_correction{1.0f};    // the menu's cockpit view zoom
  std::atomic<bool> menu_open{false};
  std::atomic<std::uint64_t> menu_version{0};  // bumped whenever the menu's picture changes
  bool f2_was_down = false;
  struct MenuPanel {
    static constexpr std::uint32_t kWidth = 760, kHeight = 660;
    // The same panel for the game's window (record_menu_in_window): BGRA bytes as GDI drew them, and a host buffer the window's
    // present copies from (written when the text changed).
    std::vector<std::uint8_t> window_bgra;
    std::uint64_t window_version = 0, window_uploaded = ~std::uint64_t{0};
    VkBuffer window_buffer = VK_NULL_HANDLE;
    VkDeviceMemory window_memory = VK_NULL_HANDLE;
    void *window_mapped = nullptr;
    bool window_rgba = false;  // the mapped bytes are in RGBA order (else BGRA)
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkan2KHR> images;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    std::uint64_t drawn_version = ~0ull;
    bool has_picture = false;
    bool broken = false;  // a resource could not be made: no menu picture, the menu still works blind
    XrPosef pose{{0, 0, 0, 1}, {0, 0, 0}};  // placed in front of the head when the menu opens
    bool place_on_next_frame = false;
  } panel;  // VR thread only

  // The F3 performance HUD in the headset (set_telemetry_panel): the newest panel from the presenting thread, and its swapchain.
  std::mutex telemetry_mutex;
  std::vector<std::uint32_t> telemetry_pixels;              // under telemetry_mutex
  std::uint32_t telemetry_width = 0, telemetry_height = 0;  // under telemetry_mutex
  std::uint64_t telemetry_version = 0;                      // under telemetry_mutex
  std::atomic<std::int64_t> telemetry_ms{0};                // when the last panel arrived (steady clock)
  struct TelemetryPanel {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageVulkan2KHR> images;
    std::uint32_t width = 0, height = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_memory = VK_NULL_HANDLE;
    void *mapped = nullptr;
    std::uint64_t uploaded_version = 0;
    bool has_picture = false;
    bool broken = false;  // a resource could not be made: no panel in the headset (the window keeps its own)
  } telemetry;  // VR thread only

  std::thread thread;
  std::atomic<bool> stop{false};
  std::atomic<bool> active{false};
};

State &state() {
  static State s;
  return s;
}

const char *xr_text(XrResult result) {
  static char text[XR_MAX_RESULT_STRING_SIZE];
  if (state().xr == XR_NULL_HANDLE || XR_FAILED(xrResultToString(state().xr, result, text))) {
    std::snprintf(text, sizeof text, "XrResult %d", static_cast<int>(result));
  }
  return text;
}

bool xr_ok(XrResult result, const char *what) {
  if (XR_SUCCEEDED(result)) return true;
  std::fprintf(stderr, "[vr] %s failed: %s; the game goes on as a flat-screen game\n", what, xr_text(result));
  return false;
}

template <class F>
F xr_function(const char *name) {
  PFN_xrVoidFunction function = nullptr;
  if (XR_FAILED(xrGetInstanceProcAddr(state().xr, name, &function))) return nullptr;
  return reinterpret_cast<F>(function);
}

void give_up() {
  State &s = state();
  if (s.xr != XR_NULL_HANDLE) xrDestroyInstance(s.xr);
  s.xr = XR_NULL_HANDLE;
  s.instance_ready = false;
}

bool memory_type(VkPhysicalDevice physical, std::uint32_t bits, VkMemoryPropertyFlags wanted, std::uint32_t &type) {
  VkPhysicalDeviceMemoryProperties properties{};
  vkGetPhysicalDeviceMemoryProperties(physical, &properties);
  for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & wanted) == wanted) {
      type = i;
      return true;
    }
  }
  return false;
}

void destroy_slot(SlotImage &slot) {
  State &s = state();
  if (slot.image) vkDestroyImage(s.device, slot.image, nullptr);
  if (slot.memory) vkFreeMemory(s.device, slot.memory, nullptr);
  slot = SlotImage{};
}

bool ensure_slot(SlotImage &slot, std::uint32_t width, std::uint32_t height) {
  if (slot.image && slot.width == width && slot.height == height) return true;
  destroy_slot(slot);
  State &s = state();
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = VK_FORMAT_R8G8B8A8_UNORM;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vkCreateImage(s.device, &info, nullptr, &slot.image) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(s.device, slot.image, &req);
  VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  alloc.allocationSize = req.size;
  if (!memory_type(s.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, alloc.memoryTypeIndex) ||
      vkAllocateMemory(s.device, &alloc, nullptr, &slot.memory) != VK_SUCCESS) {
    destroy_slot(slot);
    return false;
  }
  vkBindImageMemory(s.device, slot.image, slot.memory, 0);
  slot.width = width;
  slot.height = height;
  return true;
}

void destroy_screen_locked() {
  State &s = state();
  if (s.screen != XR_NULL_HANDLE) xrDestroySwapchain(s.screen);
  s.screen = XR_NULL_HANDLE;
  s.screen_images.clear();
  s.screen_width = s.screen_height = 0;
  s.screen_has_picture = false;
}

// The screen swapchain at the picture's size: the copy into it is a plain byte copy (RGBA8 UNORM picture into an
// RGBA8 sRGB image), so the runtime decodes the game's gamma-encoded colours as it should.
bool ensure_screen_locked(std::uint32_t width, std::uint32_t height) {
  State &s = state();
  if (s.screen != XR_NULL_HANDLE && s.screen_width == width && s.screen_height == height) return true;
  destroy_screen_locked();
  std::uint32_t count = 0;
  xrEnumerateSwapchainFormats(s.session, 0, &count, nullptr);
  std::vector<std::int64_t> formats(count);
  xrEnumerateSwapchainFormats(s.session, count, &count, formats.data());
  bool srgb = false;
  for (std::int64_t format : formats) srgb |= format == VK_FORMAT_R8G8B8A8_SRGB;
  if (!srgb) {
    std::fprintf(stderr, "[vr] the runtime offers no R8G8B8A8_SRGB swapchain; no picture in the headset\n");
    return false;
  }
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = VK_FORMAT_R8G8B8A8_SRGB;
  info.sampleCount = 1;
  info.width = width;
  info.height = height;
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!xr_ok(xrCreateSwapchain(s.session, &info, &s.screen), "xrCreateSwapchain")) return false;
  xrEnumerateSwapchainImages(s.screen, 0, &count, nullptr);
  s.screen_images.assign(count, XrSwapchainImageVulkan2KHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(s.screen, count, &count,
                             reinterpret_cast<XrSwapchainImageBaseHeader *>(s.screen_images.data()));
  s.screen_width = width;
  s.screen_height = height;
  std::fprintf(stderr, "[vr] screen swapchain %u x %u, %u images\n", width, height, count);
  return true;
}

// --- pose helpers (OpenXR: x right, y up, -z forward) ---

XrQuaternionf yaw_quaternion(float yaw) { return {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)}; }

float yaw_of(const XrQuaternionf &q) {
  // The head's forward vector (rotate -z by q), flattened onto the floor.
  const float fx = -2.0f * (q.x * q.z + q.w * q.y);
  const float fz = -(1.0f - 2.0f * (q.x * q.x + q.y * q.y));
  return std::atan2(-fx, -fz);
}

XrQuaternionf multiply(const XrQuaternionf &a, const XrQuaternionf &b) {
  return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
          a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrQuaternionf conjugate(const XrQuaternionf &q) { return {-q.x, -q.y, -q.z, q.w}; }

XrVector3f rotate(const XrQuaternionf &q, const XrVector3f &v) {
  const XrQuaternionf p{v.x, v.y, v.z, 0.0f};
  const XrQuaternionf r = multiply(multiply(q, p), conjugate(q));
  return {r.x, r.y, r.z};
}

// The head relative to the seat (what the game's camera turns by), from the head in LOCAL space.
void seat_relative(const XrPosef &seat, const XrPosef &head, HeadPose &out) {
  const XrQuaternionf inverse = conjugate(seat.orientation);
  const XrQuaternionf q = multiply(inverse, head.orientation);
  const XrVector3f d = rotate(inverse, {head.position.x - seat.position.x, head.position.y - seat.position.y,
                                        head.position.z - seat.position.z});
  out.orientation[0] = q.x;
  out.orientation[1] = q.y;
  out.orientation[2] = q.z;
  out.orientation[3] = q.w;
  out.position[0] = d.x;
  out.position[1] = d.y;
  out.position[2] = d.z;
}

// Back to LOCAL space for the projection layer.
XrPosef local_from_seat(const XrPosef &seat, const HeadPose &pose) {
  const XrQuaternionf q{pose.orientation[0], pose.orientation[1], pose.orientation[2], pose.orientation[3]};
  const XrVector3f d = rotate(seat.orientation, {pose.position[0], pose.position[1], pose.position[2]});
  return {multiply(seat.orientation, q), {seat.position.x + d.x, seat.position.y + d.y, seat.position.z + d.z}};
}

void centre_on(const XrPosef &head) {
  State &s = state();
  const float yaw = yaw_of(head.orientation);
  std::lock_guard<std::mutex> lock(s.pose_mutex);
  s.seat.orientation = yaw_quaternion(yaw);
  s.seat.position = head.position;
  s.centred = true;
}

// A point `forward` metres in front of the seat and `up` metres above it.
XrVector3f in_front_of_seat(const XrPosef &seat, float forward, float up) {
  const float yaw = yaw_of(seat.orientation);
  return {seat.position.x - std::sin(yaw) * forward, seat.position.y + up, seat.position.z - std::cos(yaw) * forward};
}

// The screen layer: a flat quad, or with a curve a part of a cylinder whose axis is behind the screen at
// distance / curve (curve 1: the cylinder is centred on the head, every point of the screen at the same distance).
// Both have the screen's width along their surface and the picture's shape.
struct ScreenLayers {
  XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
};

const XrCompositionLayerBaseHeader *build_screen_layer(ScreenLayers &out, const XrSwapchainSubImage &image,
                                                       float picture_ratio) {
  State &s = state();
  ScreenLayout layout;
  XrPosef seat;
  {
    std::lock_guard<std::mutex> lock(s.pose_mutex);
    layout = s.layout;
    seat = s.seat;
  }
  const float ratio = layout.aspect > 0.0f ? layout.aspect : picture_ratio;
  if (layout.curve > 0.001f && s.cylinder_supported) {
    const float radius = layout.distance_m / layout.curve;
    auto &c = out.cylinder;
    c.space = s.local;
    c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    c.subImage = image;
    c.pose.orientation = seat.orientation;
    c.pose.position = in_front_of_seat(seat, layout.distance_m - radius, layout.height_m);
    c.radius = radius;
    c.centralAngle = std::min(layout.width_m / radius, 6.2f);
    c.aspectRatio = ratio;
    return reinterpret_cast<const XrCompositionLayerBaseHeader *>(&c);
  }
  auto &q = out.quad;
  q.space = s.local;
  q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  q.subImage = image;
  q.pose.orientation = seat.orientation;
  q.pose.position = in_front_of_seat(seat, layout.distance_m, layout.height_m);
  q.size = {layout.width_m, layout.width_m / ratio};
  return reinterpret_cast<const XrCompositionLayerBaseHeader *>(&q);
}

void handle_events() {
  State &s = state();
  XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(s.xr, &event) == XR_SUCCESS) {
    if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      const auto &changed = *reinterpret_cast<XrEventDataSessionStateChanged *>(&event);
      s.session_state = changed.state;
      if (changed.state == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
        begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        s.running = xr_ok(xrBeginSession(s.session, &begin), "xrBeginSession");
        if (s.running) std::fprintf(stderr, "[vr] session running\n");
      } else if (changed.state == XR_SESSION_STATE_STOPPING) {
        xrEndSession(s.session);
        s.running = false;
        std::fprintf(stderr, "[vr] session stopped by the runtime\n");
      } else if (changed.state == XR_SESSION_STATE_EXITING || changed.state == XR_SESSION_STATE_LOSS_PENDING) {
        s.running = false;
        s.stop = true;
        std::fprintf(stderr, "[vr] the runtime ended the session; the game goes on in its window\n");
      }
    } else if (event.type == XR_TYPE_EVENT_DATA_VIEW_CONFIGURATION_VIEWS_CHANGED_EXT) {
      // SteamVR's resolution setting changed (XR_EXT_view_configuration_views_change): the frame loop reads the new size.
      const auto &changed = *reinterpret_cast<XrEventDataViewConfigurationViewsChangedEXT *>(&event);
      if (changed.viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        s.read_asked_again = true;
        std::fprintf(stderr, "[vr] SteamVR says its resolution setting changed\n");
      }
    }
    event = XrEventDataBuffer{XR_TYPE_EVENT_DATA_BUFFER};
  }
}

// --- the F2 menu panel (VR thread) ---

bool create_panel() {
  State &s = state();
  auto &p = s.panel;
  if (p.swapchain != XR_NULL_HANDLE) return true;
  if (p.broken) return false;
  p.broken = true;  // until everything below exists
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = VK_FORMAT_R8G8B8A8_SRGB;
  info.sampleCount = 1;
  info.width = p.kWidth;
  info.height = p.kHeight;
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!xr_ok(xrCreateSwapchain(s.session, &info, &p.swapchain), "xrCreateSwapchain (menu)")) return false;
  std::uint32_t count = 0;
  xrEnumerateSwapchainImages(p.swapchain, 0, &count, nullptr);
  p.images.assign(count, XrSwapchainImageVulkan2KHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(p.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(p.images.data()));

  VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool.queueFamilyIndex = s.queue_family;
  if (vkCreateCommandPool(s.device, &pool, nullptr, &p.pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool = p.pool;
  alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(s.device, &alloc, &p.cmd) != VK_SUCCESS) return false;
  VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  if (vkCreateFence(s.device, &fence, nullptr, &p.fence) != VK_SUCCESS) return false;
  VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buffer.size = VkDeviceSize{p.kWidth} * p.kHeight * 4;
  buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  if (vkCreateBuffer(s.device, &buffer, nullptr, &p.staging) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(s.device, p.staging, &req);
  VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  memory.allocationSize = req.size;
  if (!memory_type(s.physical, req.memoryTypeBits,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, memory.memoryTypeIndex) ||
      vkAllocateMemory(s.device, &memory, nullptr, &p.staging_memory) != VK_SUCCESS) {
    return false;
  }
  vkBindBufferMemory(s.device, p.staging, p.staging_memory, 0);
  if (vkMapMemory(s.device, p.staging_memory, 0, buffer.size, 0, &p.mapped) != VK_SUCCESS) return false;
  p.broken = false;
  return true;
}

void destroy_panel() {
  State &s = state();
  auto &p = s.panel;
  {
    std::lock_guard<std::mutex> lock(s.panel_window_mutex);
    if (p.window_buffer) vkDestroyBuffer(s.device, p.window_buffer, nullptr);
    if (p.window_memory) vkFreeMemory(s.device, p.window_memory, nullptr);
  }
  if (p.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(p.swapchain);
  if (p.fence) vkDestroyFence(s.device, p.fence, nullptr);
  if (p.pool) vkDestroyCommandPool(s.device, p.pool, nullptr);
  if (p.staging) vkDestroyBuffer(s.device, p.staging, nullptr);
  if (p.staging_memory) vkFreeMemory(s.device, p.staging_memory, nullptr);
  p = State::MenuPanel{};
}

// --- the F3 performance HUD in the headset (VR thread) ---

void destroy_telemetry() {
  State &s = state();
  auto &t = s.telemetry;
  if (t.fence) vkWaitForFences(s.device, 1, &t.fence, VK_TRUE, UINT64_MAX);
  if (t.swapchain != XR_NULL_HANDLE) xrDestroySwapchain(t.swapchain);
  if (t.fence) vkDestroyFence(s.device, t.fence, nullptr);
  if (t.pool) vkDestroyCommandPool(s.device, t.pool, nullptr);
  if (t.staging) vkDestroyBuffer(s.device, t.staging, nullptr);
  if (t.staging_memory) vkFreeMemory(s.device, t.staging_memory, nullptr);
  const bool broken = t.broken;
  t = State::TelemetryPanel{};
  t.broken = broken;
}

// The swapchain, staging buffer and command buffer for a `width` x `height` panel (made again when the panel's size changes: its text
// height is fixed, so only the number of lines changes it).
bool ensure_telemetry(std::uint32_t width, std::uint32_t height) {
  State &s = state();
  auto &t = s.telemetry;
  if (t.broken) return false;
  if (t.swapchain != XR_NULL_HANDLE && t.width == width && t.height == height) return true;
  if (t.swapchain != XR_NULL_HANDLE) {
    {
      std::lock_guard<std::mutex> queue(*s.queue_mutex);
      vkQueueWaitIdle(s.queue);  // a frame may still show the old swapchain's image
    }
    destroy_telemetry();
  }
  t.broken = true;  // until everything below exists
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = VK_FORMAT_R8G8B8A8_SRGB;  // the panel's bytes are the sRGB colours it was drawn with
  info.sampleCount = 1;
  info.width = width;
  info.height = height;
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!xr_ok(xrCreateSwapchain(s.session, &info, &t.swapchain), "xrCreateSwapchain (F3 HUD)")) return false;
  std::uint32_t count = 0;
  xrEnumerateSwapchainImages(t.swapchain, 0, &count, nullptr);
  t.images.assign(count, XrSwapchainImageVulkan2KHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(t.swapchain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(t.images.data()));
  VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool.queueFamilyIndex = s.queue_family;
  if (vkCreateCommandPool(s.device, &pool, nullptr, &t.pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  alloc.commandPool = t.pool;
  alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  alloc.commandBufferCount = 1;
  if (vkAllocateCommandBuffers(s.device, &alloc, &t.cmd) != VK_SUCCESS) return false;
  VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  if (vkCreateFence(s.device, &fence, nullptr, &t.fence) != VK_SUCCESS) return false;
  VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buffer.size = VkDeviceSize{width} * height * 4;
  buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  if (vkCreateBuffer(s.device, &buffer, nullptr, &t.staging) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(s.device, t.staging, &req);
  VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  memory.allocationSize = req.size;
  if (!memory_type(s.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                   memory.memoryTypeIndex) ||
      vkAllocateMemory(s.device, &memory, nullptr, &t.staging_memory) != VK_SUCCESS) {
    return false;
  }
  vkBindBufferMemory(s.device, t.staging, t.staging_memory, 0);
  if (vkMapMemory(s.device, t.staging_memory, 0, buffer.size, 0, &t.mapped) != VK_SUCCESS) return false;
  t.width = width;
  t.height = height;
  t.broken = false;
  std::fprintf(stderr, "[vr] F3 HUD in the headset: %u x %u panel\n", width, height);
  return true;
}

// True while the F3 HUD is shown (a panel arrived in the last half second); the newest panel goes into the swapchain first. Called
// between xrWaitFrame and the frame's layers, outside the queue lock.
bool update_telemetry() {
  State &s = state();
  auto &t = s.telemetry;
  const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  if (s.telemetry_ms.load() == 0 || now - s.telemetry_ms.load() > 500) return false;
  std::uint32_t width = 0, height = 0;
  std::uint64_t version = 0;
  {
    std::lock_guard<std::mutex> lock(s.telemetry_mutex);
    width = s.telemetry_width;
    height = s.telemetry_height;
    version = s.telemetry_version;
  }
  if (width == 0 || height == 0 || !ensure_telemetry(width, height)) return false;
  if (version == t.uploaded_version) return t.has_picture;
  vkWaitForFences(s.device, 1, &t.fence, VK_TRUE, UINT64_MAX);  // the previous copy read the staging buffer
  {
    std::lock_guard<std::mutex> lock(s.telemetry_mutex);
    if (s.telemetry_width != width || s.telemetry_height != height) return t.has_picture;  // a new size: the next frame takes it
    std::memcpy(t.mapped, s.telemetry_pixels.data(), std::size_t{width} * height * 4);
    version = s.telemetry_version;
  }
  std::uint32_t index = 0;
  {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    if (XR_FAILED(xrAcquireSwapchainImage(t.swapchain, nullptr, &index))) return t.has_picture;
  }
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait.timeout = XR_INFINITE_DURATION;
  const bool waited = XR_SUCCEEDED(xrWaitSwapchainImage(t.swapchain, &wait));
  std::lock_guard<std::mutex> queue(*s.queue_mutex);
  if (waited) {
    vkResetFences(s.device, 1, &t.fence);
    vkResetCommandBuffer(t.cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(t.cmd, &begin);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = t.images[index].image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(t.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(t.cmd, t.staging, t.images[index].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(t.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    vkEndCommandBuffer(t.cmd);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &t.cmd;
    vkQueueSubmit(s.queue, 1, &submit, t.fence);
    t.has_picture = true;
    t.uploaded_version = version;
  }
  xrReleaseSwapchainImage(t.swapchain, nullptr);
  return t.has_picture;
}

// Draws the menu with GDI into the staging buffer (RGBA, the sRGB bytes Windows draws).
void draw_panel() {
  State &s = state();
  auto &p = s.panel;
  std::vector<std::string> lines;
  int selected = 0;
  const bool calibrating = s.calibrating.load();
  if (calibrating) {
    const std::uint32_t mount = current_camera_mount();
    float offset[3] = {};
    if (mount < Settings::kCameraMounts) {
      std::lock_guard<std::mutex> lock(s.offset_mutex);
      for (int i = 0; i < 3; ++i) offset[i] = s.camera_offsets[mount][i];
    }
    lines = menu::calibration_lines(mount, offset);
    selected = -1;
  } else {
    std::lock_guard<std::mutex> lock(s.menu_mutex);
    if (!s.menu) return;
    lines = s.menu->lines();
    selected = s.menu->selected_line();
  }
  BITMAPINFO bitmap{};
  bitmap.bmiHeader.biSize = sizeof bitmap.bmiHeader;
  bitmap.bmiHeader.biWidth = static_cast<LONG>(p.kWidth);
  bitmap.bmiHeader.biHeight = -static_cast<LONG>(p.kHeight);  // top-down
  bitmap.bmiHeader.biPlanes = 1;
  bitmap.bmiHeader.biBitCount = 32;
  bitmap.bmiHeader.biCompression = BI_RGB;
  void *bits = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP dib = CreateDIBSection(dc, &bitmap, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!dc || !dib || !bits) {
    if (dib) DeleteObject(dib);
    if (dc) DeleteDC(dc);
    return;
  }
  HGDIOBJ old_bitmap = SelectObject(dc, dib);
  const RECT all{0, 0, static_cast<LONG>(p.kWidth), static_cast<LONG>(p.kHeight)};
  HBRUSH background = CreateSolidBrush(RGB(24, 26, 30));
  FillRect(dc, &all, background);
  DeleteObject(background);
  HFONT title_font = CreateFontW(34, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                 CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  HFONT row_font = CreateFontW(28, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                               CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  SetBkMode(dc, TRANSPARENT);
  HGDIOBJ old_font = SelectObject(dc, title_font);
  SetTextColor(dc, RGB(235, 235, 240));
  if (calibrating) {
    // The calibration's small panel: its title, then plain rows (no cursor, no hint line).
    TextOutA(dc, 28, 18, lines[0].c_str(), static_cast<int>(lines[0].size()));
    SelectObject(dc, row_font);
    const int top = 66, row_height = 38;
    for (std::size_t i = 1; i < lines.size(); ++i) {
      SetTextColor(dc, i <= 2 ? RGB(255, 255, 255) : RGB(170, 170, 180));
      TextOutA(dc, 28, top + static_cast<int>(i - 1) * row_height, lines[i].c_str(), static_cast<int>(lines[i].size()));
    }
    s.panel_content_height = static_cast<std::uint32_t>(top + static_cast<int>(lines.size() - 1) * row_height + 12);
  } else {
  TextOutA(dc, 28, 18, "GT4Recomp VR", 12);
  SelectObject(dc, row_font);
  // The panel fits what is open; past kMaxLines the list scrolls with the cursor (marks show more above / below).
  const int top = 64, row_height = 38, count = static_cast<int>(lines.size());
  const int max_lines = (static_cast<int>(p.kHeight) - top - 56) / row_height;
  const int shown = std::min(count, max_lines);
  const int first = std::clamp(selected - shown / 2, 0, std::max(0, count - shown));
  const int hint_y = top + shown * row_height + 10;
  s.panel_content_height = static_cast<std::uint32_t>(std::min<int>(hint_y + 44, static_cast<int>(p.kHeight)));
  SetTextColor(dc, RGB(150, 150, 160));
  const char *hint = "Up/Down: choose   Right/Left: open, close, change   Circle or F2: close";
  TextOutA(dc, 28, hint_y, hint, static_cast<int>(std::strlen(hint)));
  if (shown < count) {  // scrolled: which entries are on the panel
    char range[32];
    const int n = std::snprintf(range, sizeof range, "%d-%d of %d", first + 1, first + shown, count);
    TextOutA(dc, static_cast<int>(p.kWidth) - 170, 22, range, n);
  }
  for (int i = first; i < first + shown; ++i) {
    const int y = top + (i - first) * row_height;
    if (lines[i].rfind("# ", 0) == 0) {  // a section title ("+" closed, "-" open)
      if (i == selected) {
        const RECT bar{16, y - 2, static_cast<LONG>(p.kWidth) - 16, y + row_height - 6};
        HBRUSH highlight = CreateSolidBrush(RGB(176, 32, 40));
        FillRect(dc, &bar, highlight);
        DeleteObject(highlight);
      }
      SetTextColor(dc, i == selected ? RGB(255, 255, 255) : RGB(230, 150, 60));
      const std::string title = lines[i].substr(2);
      TextOutA(dc, 28, y, title.c_str(), static_cast<int>(title.size()));
      continue;
    }
    if (i == selected) {
      const RECT bar{16, y - 2, static_cast<LONG>(p.kWidth) - 16, y + row_height - 6};
      HBRUSH highlight = CreateSolidBrush(RGB(176, 32, 40));
      FillRect(dc, &bar, highlight);
      DeleteObject(highlight);
    }
    SetTextColor(dc, i == selected ? RGB(255, 255, 255) : RGB(210, 210, 215));
    const std::string text = (i == selected ? "\xBB  " : "    ") + lines[i];  // a guillemet marks the row
    TextOutA(dc, 28, y, text.c_str(), static_cast<int>(text.size()));
  }
  }
  GdiFlush();
  // BGRA (GDI) -> RGBA, opaque.
  const auto *source = static_cast<const std::uint8_t *>(bits);
  {
    std::lock_guard<std::mutex> lock(s.panel_window_mutex);
    p.window_bgra.assign(source, source + std::size_t{p.kWidth} * p.kHeight * 4);
    for (std::size_t i = 3; i < p.window_bgra.size(); i += 4) p.window_bgra[i] = 255;
    ++p.window_version;
  }
  auto *target = static_cast<std::uint8_t *>(p.mapped);
  for (std::uint32_t i = 0; i < p.kWidth * p.kHeight; ++i) {
    target[i * 4 + 0] = source[i * 4 + 2];
    target[i * 4 + 1] = source[i * 4 + 1];
    target[i * 4 + 2] = source[i * 4 + 0];
    target[i * 4 + 3] = 255;
  }
  SelectObject(dc, old_font);
  SelectObject(dc, old_bitmap);
  DeleteObject(title_font);
  DeleteObject(row_font);
  DeleteObject(dib);
  DeleteDC(dc);
}

// Copies the staging buffer into the menu swapchain (VR thread, between xrBeginFrame and xrEndFrame).
void upload_panel() {
  State &s = state();
  auto &p = s.panel;
  vkWaitForFences(s.device, 1, &p.fence, VK_TRUE, UINT64_MAX);  // the previous copy read the staging buffer
  draw_panel();
  std::uint32_t index = 0;
  {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    if (XR_FAILED(xrAcquireSwapchainImage(p.swapchain, nullptr, &index))) return;
  }
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait.timeout = XR_INFINITE_DURATION;
  const bool waited = XR_SUCCEEDED(xrWaitSwapchainImage(p.swapchain, &wait));
  std::lock_guard<std::mutex> queue(*s.queue_mutex);
  if (waited) {
    vkResetFences(s.device, 1, &p.fence);
    vkResetCommandBuffer(p.cmd, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(p.cmd, &begin);
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = p.images[index].image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(p.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &barrier);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {p.kWidth, p.kHeight, 1};
    vkCmdCopyBufferToImage(p.cmd, p.staging, p.images[index].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = 0;
    vkCmdPipelineBarrier(p.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &barrier);
    vkEndCommandBuffer(p.cmd);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &p.cmd;
    vkQueueSubmit(s.queue, 1, &submit, p.fence);
    p.has_picture = true;
  }
  xrReleaseSwapchainImage(p.swapchain, nullptr);
}

std::uint32_t headset_multiplier(int percent, std::uint32_t ceiling);  // below, with the live render resolution
void update_menu_render();

std::uint64_t steady_ms() {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// The width the head-tracked picture needs for SteamVR's per-eye size over the union view's half width `horizontal` (a tangent).
// GT4_VR_PICTURE_MAX: a cap on it (none by default).
std::uint32_t headset_picture_width_for(float horizontal) {
  static const float cap = [] { const char *v = std::getenv("GT4_VR_PICTURE_MAX"); return v ? static_cast<float>(std::atof(v)) : 16384.0f; }();
  const float width = state().pixels_per_tan.load() * 2.0f * horizontal;
  return width > 0.0f ? static_cast<std::uint32_t>(std::min(std::max(width, 1024.0f), cap)) : 0u;
}

// VR thread: SteamVR's per-eye size read again (its resolution setting) with the views located this frame. A change counts in
// asked_version (the backend applies it with the game paused, vr_resolution_change.hpp); the picture width follows before the
// read is counted, so a caller waiting for the read sees both.
void read_asked_size(const XrView *views, float horizontal) {
  State &s = state();
  XrViewConfigurationView config[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
  std::uint32_t count = 0;
  if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(s.xr, s.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, config)) &&
      count == 2) {
    float per_tan = 0.0f;
    for (int e = 0; e < 2; ++e) {
      const float span = std::tan(views[e].fov.angleRight) - std::tan(views[e].fov.angleLeft);
      if (span > 0.1f) per_tan = std::max(per_tan, static_cast<float>(config[e].recommendedImageRectWidth) / span);
    }
    if (per_tan > 0.0f) s.pixels_per_tan = per_tan;
    if (config[0].recommendedImageRectWidth != s.asked_width.load() || config[0].recommendedImageRectHeight != s.asked_height.load()) {
      if (s.asked_width.load() != 0) {
        std::fprintf(stderr, "[vr] SteamVR now asks for %u x %u per eye (was %u x %u)\n", config[0].recommendedImageRectWidth,
                     config[0].recommendedImageRectHeight, s.asked_width.load(), s.asked_height.load());
      }
      s.asked_width = config[0].recommendedImageRectWidth;
      s.asked_height = config[0].recommendedImageRectHeight;
      s.asked_changed_ms = steady_ms();
      ++s.asked_version;
    }
    s.headset_picture_width = headset_picture_width_for(horizontal);
  }
  ++s.asked_reads;
}

// The F3 HUD's panel in the seat's space (metres; x right, y up, a metre ahead): its centre and width.
constexpr float kTelemetryRight = 0.42f, kTelemetryUp = 0.24f, kTelemetryDistance = 1.0f, kTelemetryWidth = 0.40f;

// The headset's frame loop: at the headset's refresh, independent of the game's 60 frames per second.
void frame_loop() {
  State &s = state();
  bool home_was_down = false;
  while (!s.stop) {
    handle_events();
    if (!s.running) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    // Diagnostics only (GT4_VR_RESCALE_TEST=<seconds>): the render resolution steps between 50 and 100 % of SteamVR's every that
    // many seconds, so a validation run exercises the paused change (vr_resolution_change.hpp) without anyone touching SteamVR. Never
    // above SteamVR's own: 150 % (5x on a Valve Index) overloaded an RTX 4060 and slowed the whole PC (2026-11-27).
    static const int rescale_test_s = [] {
      const char *v = std::getenv("GT4_VR_RESCALE_TEST");
      return v ? std::atoi(v) : 0;
    }();
    if (rescale_test_s > 0) {
      static auto next_step = std::chrono::steady_clock::now() + std::chrono::seconds(rescale_test_s);
      static int step = 0;
      if (std::chrono::steady_clock::now() >= next_step) {
        static constexpr int kSteps[] = {50, 100};
        s.render_percent = kSteps[step++ % 2];
        std::fprintf(stderr, "[vr] GT4_VR_RESCALE_TEST: render resolution %d %%\n", s.render_percent.load());
        next_step += std::chrono::seconds(rescale_test_s);
      }
    }
    XrFrameState frame{XR_TYPE_FRAME_STATE};
    // Pacing log (a PC VR slowdown over a long session, 2026-11-26): once a minute, how long xrWaitFrame and xrEndFrame took,
    // the period the runtime predicts (16.7 ms at 60 Hz; 22.2 ms means SteamVR runs the game at 45 Hz), and how many frames
    // the runtime asked to be left empty (shouldRender false).
    static struct {
      std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
      std::uint64_t frames = 0, not_rendered = 0;
      double wait_ms = 0.0, end_ms = 0.0, period_ms = 0.0, wait_max_ms = 0.0, end_max_ms = 0.0, loop_ms = 0.0;
      std::chrono::steady_clock::time_point last_frame{};
    } pace;
    const auto wait_start = std::chrono::steady_clock::now();
    if (XR_FAILED(xrWaitFrame(s.session, nullptr, &frame))) continue;
    const auto wait_done = std::chrono::steady_clock::now();
    double loop_this_ms = 0.0;  // since the previous frame's wait ended (resolution::frame_on_time)
    {
      const double waited = std::chrono::duration<double, std::milli>(wait_done - wait_start).count();
      pace.wait_ms += waited;
      pace.wait_max_ms = std::max(pace.wait_max_ms, waited);
      pace.period_ms += static_cast<double>(frame.predictedDisplayPeriod) * 1.0e-6;
      if (!frame.shouldRender) ++pace.not_rendered;
      if (pace.last_frame.time_since_epoch().count() != 0) {
        loop_this_ms = std::chrono::duration<double, std::milli>(wait_done - pace.last_frame).count();
        pace.loop_ms += loop_this_ms;
      }
      pace.last_frame = wait_done;
    }
    if (frame.predictedDisplayPeriod > 0) {  // the headset's refresh rate (F3 HUD)
      s.refresh_hz = static_cast<std::uint32_t>(1.0e9 / static_cast<double>(frame.predictedDisplayPeriod) + 0.5);
    }
    {
      std::lock_guard<std::mutex> queue(*s.queue_mutex);
      if (XR_FAILED(xrBeginFrame(s.session, nullptr))) continue;
    }

    // The head pose lead (F2 menu, GT4_VR_POSE_LEAD): the head for the game's camera is predicted that much past this headset
    // frame's display time. A race picture is first shown about that long after it (measured below, "[vr] latency"), and the
    // compositor corrects only the head's turn, not its move, so a pose for the wrong time makes the near cockpit swim.
    const int lead_ms = s.pose_lead_ms.load();
    const std::int64_t lead_ns = lead_ms == Settings::kPoseLeadAuto ? std::clamp<std::int64_t>(s.measured_lag_ns.load(), 0, 60'000'000)
                                                                     : std::int64_t{lead_ms} * 1'000'000;
    const XrTime pose_time = frame.predictedDisplayTime + lead_ns;
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    const bool tracked = XR_SUCCEEDED(xrLocateSpace(s.view, s.local, pose_time, &head)) &&
                         (head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                         (head.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    // Home recentres: the screen moves in front of where the player looks now (the key works without window focus,
    // the player wears the headset).
    const bool home_down = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
    const bool recentre_now = (home_down && !home_was_down) || s.recentre_requested.exchange(false) || !s.centred;
    if (tracked && recentre_now) centre_on(head.pose);
    home_was_down = home_down;

    // The head for the game's camera: pose relative to the seat and the field of view both eyes need.
    if (tracked) {
      XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
      locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      locate.displayTime = pose_time;
      locate.space = s.view;
      XrViewState view_state{XR_TYPE_VIEW_STATE};
      XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      std::uint32_t view_count = 0;
      HeadPose pose;
      if (XR_SUCCEEDED(xrLocateViews(s.session, &locate, &view_state, 2, &view_count, views)) && view_count == 2) {
        // Union of both eyes, made symmetric: the game's projection is centred (TASK-080's monitor matrix).
        const float horizontal = std::max({-std::tan(views[0].fov.angleLeft), std::tan(views[0].fov.angleRight),
                                           -std::tan(views[1].fov.angleLeft), std::tan(views[1].fov.angleRight)});
        const float vertical = std::max({std::tan(views[0].fov.angleUp), -std::tan(views[0].fov.angleDown),
                                         std::tan(views[1].fov.angleUp), -std::tan(views[1].fov.angleDown)});
        const float dx = views[1].pose.position.x - views[0].pose.position.x;
        const float dy = views[1].pose.position.y - views[0].pose.position.y;
        const float dz = views[1].pose.position.z - views[0].pose.position.z;
        const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (ipd > 0.04f && ipd < 0.09f) pose.ipd = ipd;
        // The headset's current video resolution (SteamVR's setting changes it): the picture covers both eyes' union view, so it
        // gets the pixels per unit of tangent the headset asks for in each eye, over the union's width. Read again when SteamVR says
        // it changed, when the backend asks (before its checks), and every 120 frames.
        {
          static int rounds = 0;
          const bool told = s.read_asked_again.exchange(false);
          if (rounds++ % 120 == 0 || told) read_asked_size(views, horizontal);
          s.headset_picture_width = headset_picture_width_for(horizontal);
          // The F2 menu's numbers follow SteamVR's resolution.
          static std::uint32_t menu_at_100 = 0;
          const std::uint32_t at_100 = headset_multiplier(100, std::max<std::uint32_t>(s.render_ceiling.load(), 1u));
          if (at_100 != menu_at_100) {
            menu_at_100 = at_100;
            update_menu_render();
          }
        }
        pose.tan_left = -horizontal;
        pose.tan_right = horizontal;
        if (vertical > 0.1f) s.view_ratio = horizontal / vertical;
        // CoreGS's generated mips correct for the flat render's denser pixels towards its edges (core2_tuning.hpp).
        hwgs::core2::tuning::view_tan_x256.store(static_cast<int>(horizontal * 256.0f));
        hwgs::core2::tuning::view_tan_y256.store(static_cast<int>(vertical * 256.0f));
        // Single-pass stereo: the right eye's move of a vertex at the largest depth word, in native pixels (640 across the view):
        // f * ipd / d with f = 320 / tan and d = kDepthWordScale * Zmax / Z.
        if (horizontal > 0.1f) {
          hwgs::core2::tuning::sps_px_at_zmax.store(320.0f / horizontal * (ipd > 0.04f && ipd < 0.09f ? ipd : pose.ipd) /
                                                    (stereo::kDepthWordScale * s.world_scale.load()));
        }
        pose.tan_up = vertical;
        pose.tan_down = -vertical;
      }
      XrPosef seat;
      {
        std::lock_guard<std::mutex> lock(s.pose_mutex);
        seat = s.seat;
      }
      seat_relative(seat, head.pose, pose);
      pose.valid = true;
      pose.display_time = frame.predictedDisplayTime;  // the headset frame's own time (without the lead), for the latency check
      std::lock_guard<std::mutex> lock(s.head_mutex);
      s.head = pose;
    }

    // The menu panel: placed in front of the head when it opens (world-locked, so it stays put while reading it), drawn
    // again when its text changed.
    auto &panel = s.panel;
    const bool menu_shown = s.menu_open && frame.shouldRender && create_panel();
    if (menu_shown) {
      if (panel.place_on_next_frame && tracked) {
        const float yaw = yaw_of(head.pose.orientation);
        panel.pose.orientation = yaw_quaternion(yaw);
        panel.pose.position = {head.pose.position.x - std::sin(yaw) * 0.85f, head.pose.position.y - 0.08f,
                               head.pose.position.z - std::cos(yaw) * 0.85f};
        panel.place_on_next_frame = false;
      }
      const std::uint64_t version = s.menu_version.load();
      if (version != panel.drawn_version) {
        upload_panel();
        panel.drawn_version = version;
      }
    }
    // The newest picture into the swapchain. Pacing::game waits for the game's next picture first (up to 50 ms: menus and loads
    // keep their last picture), so this headset frame ends when the game has a new picture and SteamVR sees the game's own rate.
    // While a resolution change has the game paused, no picture is shown (show_newest) and none waited for.
    if (frame.shouldRender) show_newest(s.pacing.load() == static_cast<int>(Pacing::game));
    const bool telemetry_shown = frame.shouldRender && update_telemetry();  // F3: the performance HUD in the headset too
    XrCompositionLayerQuad menu_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad telemetry_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    ScreenLayers screen_layers;
    const XrCompositionLayerBaseHeader *layers[4] = {};
    XrCompositionLayerQuad hud_layer{XR_TYPE_COMPOSITION_LAYER_QUAD};
    std::uint32_t layer_count = 0;
    // Lock order everywhere: the queue, then the swapchain (after_show_submit runs with the queue held).
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    std::lock_guard<std::mutex> change(s.swapchain_change);
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView eyes[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const bool stereo_picture = s.picture_stereo;
    const bool has_picture = stereo_picture ? s.eyes != XR_NULL_HANDLE && s.eyes_has_picture.load()
                                            : s.screen != XR_NULL_HANDLE && s.screen_has_picture.load();
    if (frame.shouldRender && has_picture) {
      XrSwapchainSubImage image{};
      image.swapchain = stereo_picture ? s.eyes : s.screen;
      image.imageRect = {{0, 0}, {static_cast<std::int32_t>(s.picture_width), static_cast<std::int32_t>(s.picture_height)}};
      if (s.picture_pose.valid) {
        // A head-tracked race picture: the headset's whole view, one picture for both eyes (mono until a stereo mode
        // draws two), placed with the pose and field of view it was drawn with.
        XrPosef seat;
        {
          std::lock_guard<std::mutex> lock(s.pose_mutex);
          seat = s.seat;
        }
        const HeadPose &drawn = s.picture_pose;
        const bool own_eye_poses = s.picture_eye_pose[0].valid && s.picture_eye_pose[1].valid;
        {
          // Latency check: how far past the time its pose was predicted for a picture is first shown (the head the camera used
          // is that much older than the head the headset shows it to; the compositor corrects the turn, not the move).
          static std::int64_t last_time = 0, sum = 0, worst = 0, best = 0;
          static std::uint32_t count = 0;
          if (drawn.display_time != 0 && drawn.display_time != last_time) {
            last_time = drawn.display_time;
            const std::int64_t gap = static_cast<std::int64_t>(frame.predictedDisplayTime) - drawn.display_time;
            sum += gap;
            // A slow running mean for GT4_VR_POSE_LEAD=auto (about 30 pictures).
            const std::int64_t mean = s.measured_lag_ns.load();
            s.measured_lag_ns.store(mean == 0 ? gap : mean + (gap - mean) / 32);
            worst = count == 0 ? gap : std::max(worst, gap);
            best = count == 0 ? gap : std::min(best, gap);
            if (++count == 240) {
              std::fprintf(stderr, "[vr] latency: a picture is first shown %.1f ms (%.1f-%.1f) after the time its head pose was predicted for\n",
                           static_cast<double>(sum) / count / 1e6, static_cast<double>(best) / 1e6, static_cast<double>(worst) / 1e6);
              sum = 0;
              count = 0;
            }
          }
        }
        for (int e = 0; e < 2; ++e) {
          auto &eye = eyes[e];
          eye.pose = local_from_seat(seat, own_eye_poses ? s.picture_eye_pose[e] : drawn);
          eye.fov = {std::atan(drawn.tan_left), std::atan(drawn.tan_right), std::atan(drawn.tan_up),
                     std::atan(drawn.tan_down)};
          eye.subImage = image;
          if (stereo_picture) {
            // The depth stereo pass drew each eye from its own position: half the eye distance either side of the head,
            // along the head's x axis; the left eye is the left half of the eyes image.
            const XrVector3f side = rotate(eye.pose.orientation, {(e == 0 ? -0.5f : 0.5f) * drawn.ipd, 0.0f, 0.0f});
            eye.pose.position = {eye.pose.position.x + side.x, eye.pose.position.y + side.y, eye.pose.position.z + side.z};
            eye.subImage.imageRect.offset.x = e == 0 ? 0 : static_cast<std::int32_t>(s.picture_width);
          }
        }
        projection.space = s.local;
        projection.viewCount = 2;
        projection.views = eyes;
        layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projection);
        if (stereo_picture && s.picture_hud && s.hud != XR_NULL_HANDLE && s.hud_has_picture.load() &&
            s.hud_mode.load() == static_cast<int>(HudMode::quad)) {
          // The HUD panel, in the seat's space (it stays with the car, never with the head): `distance` in front of the seated head,
          // moved right / up, and turned to face the seated head. At size 1 it covers the HUD at the angles the game drew it.
          const float distance = s.hud_distance_m.load(), size = s.hud_size.load();
          const XrVector3f centre{s.hud_x_m.load(), s.hud_y_m.load(), -distance};
          const float length = std::sqrt(centre.x * centre.x + centre.y * centre.y + centre.z * centre.z);
          const XrVector3f to_head{-centre.x / length, -centre.y / length, -centre.z / length};  // the quad's front (+z) faces it
          const float yaw = std::atan2(to_head.x, to_head.z);
          const float pitch = -std::asin(std::clamp(to_head.y, -1.0f, 1.0f));
          const XrQuaternionf facing = multiply(yaw_quaternion(yaw), XrQuaternionf{std::sin(pitch * 0.5f), 0.0f, 0.0f, std::cos(pitch * 0.5f)});
          const XrVector3f offset = rotate(seat.orientation, centre);
          hud_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
          hud_layer.space = s.local;
          hud_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          hud_layer.subImage.swapchain = s.hud;
          hud_layer.subImage.imageRect = {{0, 0}, {static_cast<std::int32_t>(s.picture_hud_width), static_cast<std::int32_t>(s.picture_hud_height)}};
          hud_layer.pose.orientation = multiply(seat.orientation, facing);
          hud_layer.pose.position = {seat.position.x + offset.x, seat.position.y + offset.y, seat.position.z + offset.z};
          hud_layer.size = {size * 2.0f * distance * drawn.tan_right, size * 2.0f * distance * drawn.tan_up};
          layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&hud_layer);
        }
      } else {
        layers[layer_count++] = build_screen_layer(screen_layers, image, s.picture_ratio);
      }
    }
    if (telemetry_shown && s.telemetry.width != 0) {
      // In the seat's space (it stays with the car or the room, never with the head): up and to the right of straight ahead, a metre
      // away, turned to face the seated head, like a monitor's top right corner.
      XrPosef seat;
      {
        std::lock_guard<std::mutex> lock(s.pose_mutex);
        seat = s.seat;
      }
      const XrVector3f centre{kTelemetryRight, kTelemetryUp, -kTelemetryDistance};
      const float length = std::sqrt(centre.x * centre.x + centre.y * centre.y + centre.z * centre.z);
      const XrVector3f to_head{-centre.x / length, -centre.y / length, -centre.z / length};
      const float yaw = std::atan2(to_head.x, to_head.z);
      const float pitch = -std::asin(std::clamp(to_head.y, -1.0f, 1.0f));
      const XrQuaternionf facing = multiply(yaw_quaternion(yaw), XrQuaternionf{std::sin(pitch * 0.5f), 0.0f, 0.0f, std::cos(pitch * 0.5f)});
      const XrVector3f offset = rotate(seat.orientation, centre);
      telemetry_layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;  // premultiplied, as the panel is drawn
      telemetry_layer.space = s.local;
      telemetry_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      telemetry_layer.subImage.swapchain = s.telemetry.swapchain;
      telemetry_layer.subImage.imageRect = {{0, 0}, {static_cast<std::int32_t>(s.telemetry.width), static_cast<std::int32_t>(s.telemetry.height)}};
      telemetry_layer.pose.orientation = multiply(seat.orientation, facing);
      telemetry_layer.pose.position = {seat.position.x + offset.x, seat.position.y + offset.y, seat.position.z + offset.z};
      telemetry_layer.size = {kTelemetryWidth, kTelemetryWidth * static_cast<float>(s.telemetry.height) / static_cast<float>(s.telemetry.width)};
      layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&telemetry_layer);
    }
    if (menu_shown && panel.has_picture) {
      menu_layer.space = s.local;
      menu_layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      menu_layer.subImage.swapchain = panel.swapchain;
      const std::uint32_t used = s.panel_content_height.load();
      menu_layer.subImage.imageRect = {{0, 0}, {static_cast<std::int32_t>(panel.kWidth), static_cast<std::int32_t>(used)}};
      menu_layer.pose = panel.pose;
      float panel_width = 0.62f;
      if (s.calibrating.load()) {
        // Fixed to the head, up and to the right of the centre of view, so the cockpit stays visible while the seat moves.
        menu_layer.space = s.view;
        menu_layer.pose = XrPosef{{0.0f, 0.0f, 0.0f, 1.0f}, {0.17f, 0.12f, -0.65f}};
        panel_width = 0.24f;
      }
      menu_layer.size = {panel_width, panel_width * static_cast<float>(used) / static_cast<float>(panel.kWidth)};
      layers[layer_count++] = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&menu_layer);
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = frame.predictedDisplayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    end.layerCount = layer_count;
    end.layers = layers;
    const auto end_start = std::chrono::steady_clock::now();
    const XrResult ended = xrEndFrame(s.session, &end);
    {
      const auto end_done = std::chrono::steady_clock::now();
      const double took = std::chrono::duration<double, std::milli>(end_done - end_start).count();
      pace.end_ms += took;
      pace.end_max_ms = std::max(pace.end_max_ms, took);
      ++pace.frames;
      // For a resolution change (vr_resolution_change.hpp): frames in a row SteamVR ended on time, and the frames it held.
      if (resolution::frame_on_time(took, loop_this_ms, static_cast<double>(frame.predictedDisplayPeriod) * 1.0e-6)) {
        s.steady_frames.fetch_add(1);
      } else {
        s.steady_frames = 0;
      }
      if (took >= resolution::kStallMs) {
        const std::uint64_t stalls = s.stalled_frames.fetch_add(1) + 1;
        if (stalls <= 20 || stalls % 100 == 0) {
          std::fprintf(stderr, "[vr] SteamVR held frame end %.0f ms (stall %llu: its compositor could not finish its own work in time)\n",
                       took, static_cast<unsigned long long>(stalls));
        }
      }
      if (end_done - pace.since >= std::chrono::seconds(60) && pace.frames > 0) {
        const double n = static_cast<double>(pace.frames);
        std::fprintf(stderr,
                     "[vrpace] %llu frames in %.0f s: loop %.1f ms (%.1f Hz), predicted period %.1f ms, xrWaitFrame %.1f ms (max %.1f), "
                     "xrEndFrame %.1f ms (max %.1f), runtime asked for empty frames %llu\n",
                     static_cast<unsigned long long>(pace.frames), std::chrono::duration<double>(end_done - pace.since).count(),
                     pace.loop_ms / n, n > 0 && pace.loop_ms > 0 ? 1000.0 / (pace.loop_ms / n) : 0.0, pace.period_ms / n, pace.wait_ms / n,
                     pace.wait_max_ms, pace.end_ms / n, pace.end_max_ms, static_cast<unsigned long long>(pace.not_rendered));
        pace.since = end_done;
        pace.frames = pace.not_rendered = 0;
        pace.wait_ms = pace.end_ms = pace.period_ms = pace.wait_max_ms = pace.end_max_ms = pace.loop_ms = 0.0;
      }
    }
    if (XR_FAILED(ended)) {
      static int reported = 0;
      if (reported++ < 20) std::fprintf(stderr, "[vr] xrEndFrame failed (%d) with %u layer(s), stereo %d\n", static_cast<int>(ended), layer_count, stereo_picture ? 1 : 0);
    }
  }
}

}  // namespace

bool create_vulkan_instance(const VkInstanceCreateInfo &info, VkInstance &instance) {
  State &s = state();
  // The loader is delay-loaded (native/hw_gs/CMakeLists.txt): load it here first, so a missing DLL is a message and
  // a flat game instead of a crash at the first OpenXR call.
  if (LoadLibraryW(L"openxr_loader.dll") == nullptr) {
    std::fprintf(stderr, "[vr] openxr_loader.dll is missing beside the game; the game goes on as a flat-screen game\n");
    return false;
  }
  // The curved screen needs XR_KHR_composition_layer_cylinder; without it the screen stays flat.
  std::uint32_t available_count = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &available_count, nullptr);
  std::vector<XrExtensionProperties> available(available_count, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, available_count, &available_count, available.data());
  // SteamVR's resolution setting while the game runs needs XR_EXT_view_configuration_views_change: the OpenXR rule is that a runtime
  // answers xrEnumerateViewConfigurationViews the same for the whole run, so without it a change shows only at the next start.
  bool views_change = false;
  for (const auto &extension : available) {
    s.cylinder_supported |= std::strcmp(extension.extensionName, XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME) == 0;
    views_change |= std::strcmp(extension.extensionName, XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME) == 0;
  }
  std::vector<const char *> extensions{XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
  if (s.cylinder_supported) extensions.push_back(XR_KHR_COMPOSITION_LAYER_CYLINDER_EXTENSION_NAME);
  if (views_change) extensions.push_back(XR_EXT_VIEW_CONFIGURATION_VIEWS_CHANGE_EXTENSION_NAME);
  s.views_change_supported = views_change;
  std::fprintf(stderr, views_change ? "[vr] SteamVR reports changes of its resolution setting while the game runs\n"
                                    : "[vr] this OpenXR runtime does not report resolution changes: SteamVR's setting applies at the next start\n");
  XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
  std::strcpy(create.applicationInfo.applicationName, "GT4Recomp");
  create.applicationInfo.applicationVersion = 1;
  std::strcpy(create.applicationInfo.engineName, "GT4Recomp CoreGS 2.0");
  create.applicationInfo.apiVersion = XR_API_VERSION_1_0;
  create.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
  create.enabledExtensionNames = extensions.data();
  {
    const Settings &settings = gt4::vr::settings();
    std::lock_guard<std::mutex> lock(s.pose_mutex);
    s.layout = {settings.screen_distance_m, settings.screen_width_m, settings.screen_height_m, settings.screen_curve,
                settings.screen_aspect};
  }
  if (!xr_ok(xrCreateInstance(&create, &s.xr), "xrCreateInstance (is SteamVR or another OpenXR runtime installed?)")) {
    s.xr = XR_NULL_HANDLE;
    return false;
  }
  XrInstanceProperties properties{XR_TYPE_INSTANCE_PROPERTIES};
  xrGetInstanceProperties(s.xr, &properties);
  std::fprintf(stderr, "[vr] OpenXR runtime: %s %u.%u.%u\n", properties.runtimeName,
               XR_VERSION_MAJOR(properties.runtimeVersion), XR_VERSION_MINOR(properties.runtimeVersion),
               XR_VERSION_PATCH(properties.runtimeVersion));
  XrSystemGetInfo system{XR_TYPE_SYSTEM_GET_INFO};
  system.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  // While SteamVR starts (the first OpenXR call starts it) the headset is reported unavailable for a few seconds:
  // ask again for up to 20 s before going on flat.
  XrResult found = xrGetSystem(s.xr, &system, &s.system);
  for (int tries = 0; found == XR_ERROR_FORM_FACTOR_UNAVAILABLE && tries < 40; ++tries) {
    if (tries == 0) std::fprintf(stderr, "[vr] waiting for the headset (up to 20 s)...\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    found = xrGetSystem(s.xr, &system, &s.system);
  }
  if (!xr_ok(found, "xrGetSystem (is the headset connected and on?)")) {
    give_up();
    return false;
  }
  {
    // What the headset asks for per eye (SteamVR's resolution setting) and the widest swapchain it takes: the game window takes the
    // eye's shape, and the render resolution never asks for eyes wider than the runtime can show.
    XrSystemProperties system_properties{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_SUCCEEDED(xrGetSystemProperties(s.xr, s.system, &system_properties))) {
      s.max_swapchain_width = system_properties.graphicsProperties.maxSwapchainImageWidth;
      std::fprintf(stderr, "[vr] headset: %s (swapchains up to %u x %u)\n", system_properties.systemName,
                   system_properties.graphicsProperties.maxSwapchainImageWidth,
                   system_properties.graphicsProperties.maxSwapchainImageHeight);
    }
    XrViewConfigurationView config[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    std::uint32_t count = 0;
    if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(s.xr, s.system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count, config)) &&
        count >= 1) {
      s.asked_width = config[0].recommendedImageRectWidth;
      s.asked_height = config[0].recommendedImageRectHeight;
      std::fprintf(stderr, "[vr] SteamVR asks for %u x %u per eye (its resolution setting)\n", config[0].recommendedImageRectWidth,
                   config[0].recommendedImageRectHeight);
    }
  }
  s.get_requirements = xr_function<PFN_xrGetVulkanGraphicsRequirements2KHR>("xrGetVulkanGraphicsRequirements2KHR");
  s.create_instance = xr_function<PFN_xrCreateVulkanInstanceKHR>("xrCreateVulkanInstanceKHR");
  s.get_device = xr_function<PFN_xrGetVulkanGraphicsDevice2KHR>("xrGetVulkanGraphicsDevice2KHR");
  s.create_device = xr_function<PFN_xrCreateVulkanDeviceKHR>("xrCreateVulkanDeviceKHR");
  if (!s.get_requirements || !s.create_instance || !s.get_device || !s.create_device) {
    std::fprintf(stderr, "[vr] the runtime lacks XR_KHR_vulkan_enable2 entry points; the game goes on as a flat-screen game\n");
    give_up();
    return false;
  }
  XrGraphicsRequirementsVulkan2KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
  if (!xr_ok(s.get_requirements(s.xr, s.system, &requirements), "xrGetVulkanGraphicsRequirements2KHR")) {
    give_up();
    return false;
  }
  XrVulkanInstanceCreateInfoKHR vulkan{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
  vulkan.systemId = s.system;
  vulkan.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
  vulkan.vulkanCreateInfo = &info;
  VkResult vulkan_result = VK_SUCCESS;
  if (!xr_ok(s.create_instance(s.xr, &vulkan, &instance, &vulkan_result), "xrCreateVulkanInstanceKHR") ||
      vulkan_result != VK_SUCCESS) {
    if (vulkan_result != VK_SUCCESS) std::fprintf(stderr, "[vr] vkCreateInstance through OpenXR: VkResult %d\n", vulkan_result);
    give_up();
    return false;
  }
  s.instance = instance;
  s.instance_ready = true;
  return true;
}

bool instance_ready() { return state().instance_ready; }

VkPhysicalDevice headset_physical_device(VkInstance instance) {
  State &s = state();
  XrVulkanGraphicsDeviceGetInfoKHR info{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
  info.systemId = s.system;
  info.vulkanInstance = instance;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  if (!xr_ok(s.get_device(s.xr, &info, &physical), "xrGetVulkanGraphicsDevice2KHR")) return VK_NULL_HANDLE;
  VkPhysicalDeviceProperties properties{};
  vkGetPhysicalDeviceProperties(physical, &properties);
  std::fprintf(stderr, "[vr] headset GPU: %s\n", properties.deviceName);
  return physical;
}

bool create_vulkan_device(VkPhysicalDevice physical, const VkDeviceCreateInfo &info, VkDevice &device) {
  State &s = state();
  XrVulkanDeviceCreateInfoKHR create{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
  create.systemId = s.system;
  create.pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
  create.vulkanPhysicalDevice = physical;
  create.vulkanCreateInfo = &info;
  VkResult vulkan_result = VK_SUCCESS;
  if (!xr_ok(s.create_device(s.xr, &create, &device, &vulkan_result), "xrCreateVulkanDeviceKHR") ||
      vulkan_result != VK_SUCCESS) {
    if (vulkan_result != VK_SUCCESS) std::fprintf(stderr, "[vr] vkCreateDevice through OpenXR: VkResult %d\n", vulkan_result);
    s.instance_ready = false;  // the instance stays (the backend owns it); no session will start
    return false;
  }
  return true;
}

bool start(VkInstance instance, VkPhysicalDevice physical, VkDevice device, std::uint32_t family,
           std::uint32_t queue_index, VkQueue queue, std::mutex &queue_mutex, VkQueue draw_queue, std::mutex *draw_queue_mutex) {
  State &s = state();
  s.queue = queue;
  s.queue_family = family;
  if (!s.instance_ready) return false;
  s.instance = instance;
  s.physical = physical;
  s.device = device;
  s.queue_mutex = &queue_mutex;
  s.draw_queue = draw_queue;
  s.draw_queue_mutex = draw_queue_mutex;
  {
    // The pictures' command buffers: one pool per thread (a pool is used by one thread at a time).
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool.queueFamilyIndex = family;
    if (vkCreateCommandPool(device, &pool, nullptr, &s.deliver_pool) != VK_SUCCESS ||
        vkCreateCommandPool(device, &pool, nullptr, &s.show_pool) != VK_SUCCESS) {
      std::fprintf(stderr, "[vr] no command pools for the pictures; VR given up\n");
      s.instance_ready = false;
      return false;
    }
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (SlotCommands &c : s.commands) {
      VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      alloc.commandBufferCount = 1;
      alloc.commandPool = s.deliver_pool;
      vkAllocateCommandBuffers(device, &alloc, &c.deliver);
      alloc.commandPool = s.show_pool;
      vkAllocateCommandBuffers(device, &alloc, &c.show);
      vkCreateFence(device, &fence, nullptr, &c.deliver_fence);
      vkCreateFence(device, &fence, nullptr, &c.show_fence);
    }
  }
  XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
  binding.instance = instance;
  binding.physicalDevice = physical;
  binding.device = device;
  binding.queueFamilyIndex = family;
  binding.queueIndex = queue_index;
  XrSessionCreateInfo create{XR_TYPE_SESSION_CREATE_INFO};
  create.next = &binding;
  create.systemId = s.system;
  if (!xr_ok(xrCreateSession(s.xr, &create, &s.session), "xrCreateSession")) {
    s.instance_ready = false;
    return false;
  }
  XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  space.poseInReferenceSpace.orientation.w = 1.0f;
  space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  xrCreateReferenceSpace(s.session, &space, &s.local);
  space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  xrCreateReferenceSpace(s.session, &space, &s.view);
  const Settings &settings = gt4::vr::settings();
  std::fprintf(stderr,
               "[vr] session created (stereo %s, screen %.1f m wide at %.1f m, height %+.2f m, curve %.2f%s, shape %s); "
               "Home recentres, F2 opens the menu\n",
               stereo_name(settings.stereo), settings.screen_width_m, settings.screen_distance_m, settings.screen_height_m,
               settings.screen_curve, s.cylinder_supported ? "" : " (flat: no cylinder layers)",
               settings.screen_aspect > 0.0f ? std::to_string(settings.screen_aspect).c_str() : "as the game");
  {
    menu::Values values;
    values.distance_m = settings.screen_distance_m;
    values.width_m = settings.screen_width_m;
    values.height_m = settings.screen_height_m;
    values.curve = settings.screen_curve;
    values.aspect_choice = menu::aspect_choice_for(settings.screen_aspect);
    values.stereo = settings.stereo;
    values.world_scale = settings.world_scale;
    values.pose_lead_ms = settings.pose_lead_ms;
    values.eye_render = settings.eye_render;
    values.gs_thread = std::getenv("GT4_CORE2_THREADED") != nullptr && std::strcmp(std::getenv("GT4_CORE2_THREADED"), "0") != 0;
    values.curve_supported = s.cylinder_supported;
    // GRAPHICS: what vr.ini chose, else what CoreGS's own variables start with.
    const auto env_int = [](const char *name, int fallback) {
      const char *v = std::getenv(name);
      return v && *v ? std::atoi(v) : fallback;
    };
    values.gen_mips = settings.gen_mips >= 0 ? settings.gen_mips != 0 : env_int("GT4_CORE2_GEN_MIPS", 0) == 1;
    const float saved[3] = {settings.mip_bias_road, settings.mip_bias_foliage, settings.mip_bias_cars};
    for (int g = 0; g < 3; ++g) {
      if (saved[g] > Settings::kUnsetBias) values.mip_bias[g] = saved[g];
    }
    if (settings.mip_groups_tint >= 0) values.groups_tint = settings.mip_groups_tint != 0;
    values.clear_windows = settings.clear_windows;
    values.window_fill = settings.window_fill;
    values.render_scale = 100;  // SteamVR's resolution, as it is (the F2 row only shows it)
    values.pacing = settings.pacing;
    values.hud = settings.hud;
    values.hud_distance_m = settings.hud_distance_m;
    values.hud_size = settings.hud_size;
    values.hud_x_m = settings.hud_x_m;
    values.hud_y_m = settings.hud_y_m;
    values.shake = settings.shake;
    values.shake_head = settings.shake_head;
    values.shake_sway = settings.shake_sway;
    values.shake_engine = settings.shake_engine;
    values.shake_bumps = settings.shake_bumps;
    values.shake_settle = settings.shake_settle;
    values.shake_settle_speed = settings.shake_settle_speed;
    values.shake_corner = settings.shake_corner;
    values.shake_cabin = settings.shake_cabin;
    values.aniso_choice = menu::aniso_choice_for(settings.aniso >= 0 ? settings.aniso : env_int("GT4_CORE2_ANISO", 0));
    apply_graphics(values);
    std::lock_guard<std::mutex> lock(s.menu_mutex);
    s.menu = std::make_unique<menu::Menu>(values);
    s.stereo = settings.stereo;
    s.fov_correction = settings.fov_correction;
  }
  s.stop = false;
  s.active = true;
  s.stereo_pass = stereo::create(device, physical);
  s.world_scale = settings.world_scale;
  {
    std::lock_guard<std::mutex> lock(s.offset_mutex);
    for (int m = 0; m < Settings::kCameraMounts; ++m)
      for (int i = 0; i < 3; ++i) s.camera_offsets[m][i] = settings.camera_offset[m][i];
  }
  s.pose_lead_ms = settings.pose_lead_ms;
  s.eye_render = static_cast<int>(settings.eye_render);
  s.pacing = static_cast<int>(settings.pacing);
  // The render resolution follows SteamVR's setting only (2026-11-27): an F2 percentage on top of it fought it, and its live
  // changes overloaded the GPU (vr_resolution_change.hpp). A percentage saved in vr.ini before is left out.
  s.render_percent = 100;
  if (settings.render_scale != 100) {
    std::fprintf(stderr, "[vr] GT4_VR_RENDER_SCALE=%d in vr.ini is no longer used: the render resolution follows SteamVR's own "
                         "setting (SteamVR > Settings > Video)\n", settings.render_scale);
  }
  s.hud_mode = static_cast<int>(settings.hud);
  s.hud_distance_m = settings.hud_distance_m;
  s.hud_size = settings.hud_size;
  s.hud_x_m = settings.hud_x_m;
  s.hud_y_m = settings.hud_y_m;
  s.shake_on = settings.shake;
  s.shake_head = settings.shake_head;
  s.shake_sway = settings.shake_sway;
  s.shake_engine = settings.shake_engine;
  s.shake_bumps = settings.shake_bumps;
  s.shake_settle = settings.shake_settle;
  s.shake_settle_speed = settings.shake_settle_speed;
  s.shake_corner = settings.shake_corner;
  s.shake_cabin = settings.shake_cabin;
  std::fprintf(stderr, "[vr] headset pacing: %s\n", settings.pacing == Pacing::game ? "follows the game (SteamVR throttles)" : "every refresh");
  s.thread = std::thread(frame_loop);
  // A window closed in the game ends the process without the renderer's own shutdown (which calls stop()): the VR thread must
  // be joined before the state's destructor runs, or a joinable std::thread ends the process with std::terminate (exit code
  // 0xC0000409 and an error in the launcher). Registered after the state exists, so it runs before the state is destroyed.
  static const int exit_hook = std::atexit([] {
    State &state_now = state();
    if (state_now.thread.joinable()) {
      state_now.stop = true;
      state_now.thread.join();
    }
  });
  (void)exit_hook;
  return true;
}

bool active() { return state().active; }

void record_menu_in_window(VkCommandBuffer cmd, VkImage target, bool target_is_bgra, std::uint32_t width, std::uint32_t height) {
  State &s = state();
  if (!s.active || !s.menu_open) return;
  auto &p = s.panel;
  std::lock_guard<std::mutex> lock(s.panel_window_mutex);
  if (p.window_bgra.empty()) return;
  if (p.window_buffer == VK_NULL_HANDLE) {
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer.size = VkDeviceSize{p.kWidth} * p.kHeight * 4;
    buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(s.device, &buffer, nullptr, &p.window_buffer) != VK_SUCCESS) return;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(s.device, p.window_buffer, &req);
    VkMemoryAllocateInfo memory{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    memory.allocationSize = req.size;
    if (!memory_type(s.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     memory.memoryTypeIndex) ||
        vkAllocateMemory(s.device, &memory, nullptr, &p.window_memory) != VK_SUCCESS) {
      vkDestroyBuffer(s.device, p.window_buffer, nullptr);
      p.window_buffer = VK_NULL_HANDLE;
      return;
    }
    vkBindBufferMemory(s.device, p.window_buffer, p.window_memory, 0);
    if (vkMapMemory(s.device, p.window_memory, 0, buffer.size, 0, &p.window_mapped) != VK_SUCCESS) return;
  }
  if (p.window_mapped == nullptr) return;
  if (p.window_uploaded != p.window_version || p.window_rgba == target_is_bgra) {
    auto *out = static_cast<std::uint8_t *>(p.window_mapped);
    for (std::size_t i = 0; i < p.window_bgra.size(); i += 4) {
      out[i + 0] = target_is_bgra ? p.window_bgra[i + 0] : p.window_bgra[i + 2];
      out[i + 1] = p.window_bgra[i + 1];
      out[i + 2] = target_is_bgra ? p.window_bgra[i + 2] : p.window_bgra[i + 0];
      out[i + 3] = 255;
    }
    p.window_uploaded = p.window_version;
    p.window_rgba = !target_is_bgra;
  }
  // Centred, cut to the window when it is smaller than the panel.
  const std::uint32_t w = std::min(p.kWidth, width), h = std::min(s.panel_content_height.load(), height);
  if (w == 0 || h == 0) return;
  VkMemoryBarrier after_picture{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  after_picture.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  after_picture.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &after_picture, 0, nullptr, 0, nullptr);
  VkBufferImageCopy region{};
  region.bufferOffset = VkDeviceSize{(p.kWidth - w) / 2} * 4;  // the top rows (the used part), centred across
  region.bufferRowLength = p.kWidth;
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageOffset = {static_cast<std::int32_t>((width - w) / 2), static_cast<std::int32_t>((height - h) / 2), 0};
  if (s.calibrating.load()) region.imageOffset = {static_cast<std::int32_t>(width - w), 0, 0};  // the top-right corner
  region.imageExtent = {w, h, 1};
  vkCmdCopyBufferToImage(cmd, p.window_buffer, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

namespace {

// A host-visible buffer of `bytes` for the slot's pictures composed on the CPU (grows only).
bool ensure_staging(SlotCommands &c, VkDeviceSize bytes) {
  State &s = state();
  if (c.staging != VK_NULL_HANDLE && c.staging_bytes >= bytes) return true;
  if (c.staging) vkDestroyBuffer(s.device, c.staging, nullptr);
  if (c.staging_memory) vkFreeMemory(s.device, c.staging_memory, nullptr);
  c.staging = VK_NULL_HANDLE;
  c.staging_memory = VK_NULL_HANDLE;
  c.staging_mapped = nullptr;
  c.staging_bytes = 0;
  VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buffer.size = bytes;
  buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  if (vkCreateBuffer(s.device, &buffer, nullptr, &c.staging) != VK_SUCCESS) return false;
  VkMemoryRequirements req{};
  vkGetBufferMemoryRequirements(s.device, c.staging, &req);
  VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  alloc.allocationSize = req.size;
  if (!memory_type(s.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                   alloc.memoryTypeIndex) ||
      vkAllocateMemory(s.device, &alloc, nullptr, &c.staging_memory) != VK_SUCCESS) {
    return false;
  }
  vkBindBufferMemory(s.device, c.staging, c.staging_memory, 0);
  if (vkMapMemory(s.device, c.staging_memory, 0, bytes, 0, &c.staging_mapped) != VK_SUCCESS) return false;
  c.staging_bytes = bytes;
  return true;
}

void record_picture(VkCommandBuffer cmd, std::uint32_t slot, VkImage picture, const std::uint32_t *pixels, std::uint32_t width,
                    std::uint32_t height, float display_ratio, VkImage scene_depth, std::uint32_t depth_width,
                    std::uint32_t depth_height, const NearLayers *near_layers) {
  State &s = state();
  SlotImage &target = s.slots[slot];
  target.written = false;
  const bool same_image = target.image != VK_NULL_HANDLE && target.width == width && target.height == height;
  if (!ensure_slot(target, width, height)) return;
  // A new slot image (the picture's size changed: a camera switch) may get the old one's handle back from the driver, so the eye
  // pass's view of the old image is dropped here rather than matched by handle (a stale view read freed memory: device lost).
  // Nothing uses this slot now: deliver_picture waited for its delivery and its show.
  if (!same_image) {
    std::lock_guard<std::mutex> lock(s.stereo_mutex);
    stereo::forget_picture(s.stereo_pass, slot);
  }
  target.display_ratio = display_ratio > 0.0f ? display_ratio : 16.0f / 9.0f;
  {
    // The pose this picture is shown with (vr_pose_pairing.hpp): its frame's queued pose by number, the same pose again when it
    // shows the last head-tracked frame again (a frame left out, a slow list), or none (the flat screen: menus, other cameras).
    std::lock_guard<std::mutex> lock(s.head_mutex);
    const std::uint32_t wanted = near_layers != nullptr ? near_layers->frame_id : 0u;
    const pairing::Result<HeadPose> paired = pairing::pair_picture(wanted, s.drawn_poses, s.recent_poses, 8, s.pairing);
    target.pose = paired.pose;
    if (paired.source == pairing::Source::queued) {
      ++s.pose_pops;
      s.recent_poses[s.recent_next++ % 8] = target.pose;
    }
    s.shown_view_ratio = target.pose.valid && target.pose.tan_up > 0.1f ? target.pose.tan_right / target.pose.tan_up : 0.0f;
    {
      // Diagnostic: how pictures got their pose, every 1200 pictures (20 s of race).
      static std::uint64_t counts[5] = {};
      ++counts[static_cast<int>(paired.source)];
      static std::uint64_t pictures = 0;
      if (++pictures % 1200 == 0) {
        std::fprintf(stderr, "[vr] picture poses: %llu queued, %llu same frame again, %llu recent, %llu kept, %llu flat screen; "
                             "%llu queued poses dropped\n",
                     static_cast<unsigned long long>(counts[0]), static_cast<unsigned long long>(counts[1]),
                     static_cast<unsigned long long>(counts[2]), static_cast<unsigned long long>(counts[3]),
                     static_cast<unsigned long long>(counts[4]), static_cast<unsigned long long>(s.pairing.dropped));
      }
    }
    // Alternate eyes: each eye image has its own frame (one frame apart), so its own head pose.
    target.eye_pose[0] = target.eye_pose[1] = HeadPose{};
    if (near_layers != nullptr && near_layers->frame_left != 0 && near_layers->frame_right != 0 &&
        near_layers->frame_left != near_layers->frame_right) {
      const std::uint32_t frames[2] = {near_layers->frame_left, near_layers->frame_right};
      for (int e = 0; e < 2; ++e) {
        for (const HeadPose &p : s.recent_poses) {
          if (p.valid && p.frame_id == frames[e]) target.eye_pose[e] = p;
        }
      }
      if (!target.eye_pose[0].valid || !target.eye_pose[1].valid) target.eye_pose[0] = target.eye_pose[1] = HeadPose{};
    }
  }
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = target.image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &barrier);
  if (picture != VK_NULL_HANDLE) {
    // The renderer's display image, written by its compose kernel in an earlier submission on this queue (layout GENERAL).
    VkMemoryBarrier composed{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    composed.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    composed.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &composed, 0, nullptr, 0,
                         nullptr);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {width, height, 1};
    vkCmdCopyImage(cmd, picture, VK_IMAGE_LAYOUT_GENERAL, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  } else {
    SlotCommands &c = s.commands[slot];
    const VkDeviceSize bytes = VkDeviceSize{width} * height * 4;
    if (pixels == nullptr || !ensure_staging(c, bytes)) return;
    std::memcpy(c.staging_mapped, pixels, static_cast<std::size_t>(bytes));
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyBufferToImage(cmd, c.staging, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  }
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &barrier);
  target.written = true;
  // Depth stereo: a head-tracked picture keeps its scene depth for the eye pass on the presentation queue.
  target.depth_copied = false;
  if (target.pose.valid && s.stereo_pass != nullptr && scene_depth != VK_NULL_HANDLE) {
    bool depth_mode = false;
    {
      std::lock_guard<std::mutex> lock(s.menu_mutex);
      depth_mode = s.stereo == Stereo::depth || s.stereo == Stereo::dual;
    }
    if (depth_mode) {
      std::lock_guard<std::mutex> stereo_lock(s.stereo_mutex);
      target.depth_copied = stereo::record_depth_copy(s.stereo_pass, cmd, slot, scene_depth, depth_width, depth_height);
      if (target.depth_copied && near_layers != nullptr && near_layers->hud_pre != VK_NULL_HANDLE &&
          near_layers->hud_final != VK_NULL_HANDLE) {
        stereo::record_hud_copy(s.stereo_pass, cmd, slot, near_layers->hud_width, near_layers->hud_height, near_layers->hud_pre,
                                near_layers->hud_final);
      }
      const bool with_eyes = target.depth_copied && near_layers != nullptr && near_layers->count == 3;
      if (with_eyes) {
        stereo::record_near_copy(s.stereo_pass, cmd, slot, near_layers->width, near_layers->height, near_layers->colour,
                                 near_layers->depth);
      }
      // Diagnostic: head-tracked pictures that carried the eye passes (each eye its own render) and those that did not.
      static std::uint64_t pictures = 0, pictures_with_eyes = 0;
      ++pictures;
      if (with_eyes) ++pictures_with_eyes;
      if (pictures % 240 == 0) {
        std::fprintf(stderr, "[vr] eye passes in %llu of %llu head-tracked pictures\n", static_cast<unsigned long long>(pictures_with_eyes),
                     static_cast<unsigned long long>(pictures));
      }
    }
  }
}

}  // namespace

void deliver_picture(VkImage picture, const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height, float display_ratio,
                     VkImage scene_depth, std::uint32_t depth_width, std::uint32_t depth_height, const NearLayers *near_layers) {
  State &s = state();
  if (!s.active || width == 0 || height == 0 || (picture == VK_NULL_HANDLE && pixels == nullptr)) return;
  std::uint32_t slot = 0;
  {
    // The next slot: the VR thread no longer chooses it (number 0) and finishes reading it first.
    std::unique_lock<std::mutex> lock(s.picture_mutex);
    slot = s.next_slot;
    s.next_slot = (slot + 1) % kSlots;
    s.slots[slot].number = 0;
    s.picture_changed.wait(lock, [&] { return !s.slots[slot].reading; });
  }
  SlotCommands &c = s.commands[slot];
  if (c.show_submitted) {
    vkWaitForFences(s.device, 1, &c.show_fence, VK_TRUE, UINT64_MAX);
    c.show_submitted = false;
  }
  vkWaitForFences(s.device, 1, &c.deliver_fence, VK_TRUE, UINT64_MAX);
  vkResetCommandBuffer(c.deliver, 0);
  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(c.deliver, &begin);
  record_picture(c.deliver, slot, picture, pixels, width, height, display_ratio, scene_depth, depth_width, depth_height, near_layers);
  vkEndCommandBuffer(c.deliver);
  if (!s.slots[slot].written) return;  // nothing recorded worth showing (the fence stays signalled)
  vkResetFences(s.device, 1, &c.deliver_fence);
  VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &c.deliver;
  {
    std::unique_lock<std::mutex> queue_lock;
    if (s.draw_queue_mutex != nullptr) queue_lock = std::unique_lock<std::mutex>(*s.draw_queue_mutex);
    vkQueueSubmit(s.draw_queue, 1, &submit, c.deliver_fence);
  }
  {
    std::lock_guard<std::mutex> lock(s.picture_mutex);
    s.slots[slot].number = ++s.delivered;
  }
  s.picture_changed.notify_all();
}

namespace {

// The eyes swapchain: 2 W x H, sRGB (the eye pass copies its RGBA8 bytes, as the screen does). Grows only.
bool ensure_eyes_locked(std::uint32_t width, std::uint32_t height) {
  State &s = state();
  if (s.eyes != XR_NULL_HANDLE && width <= s.eyes_width && height <= s.eyes_height) return true;
  if (s.eyes != XR_NULL_HANDLE) {
    vkQueueWaitIdle(s.queue);  // the caller holds the queue lock
    xrDestroySwapchain(s.eyes);
    s.eyes = XR_NULL_HANDLE;
    s.eyes_has_picture = false;  // the frame loop (also under the queue lock) shows nothing until the new one has a picture
  }
  width = std::max(width, s.eyes_width);
  height = std::max(height, s.eyes_height);
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = VK_FORMAT_R8G8B8A8_SRGB;
  info.sampleCount = 1;
  info.width = width;
  info.height = height;
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!xr_ok(xrCreateSwapchain(s.session, &info, &s.eyes), "xrCreateSwapchain (eyes)")) return false;
  std::uint32_t count = 0;
  xrEnumerateSwapchainImages(s.eyes, 0, &count, nullptr);
  s.eyes_images.assign(count, XrSwapchainImageVulkan2KHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(s.eyes, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(s.eyes_images.data()));
  s.eyes_width = width;
  s.eyes_height = height;
  std::fprintf(stderr, "[vr] eyes swapchain %u x %u (depth stereo)\n", width, height);
  return true;
}

// The HUD swapchain: W x H, sRGB with alpha (the HUD's pixels, see-through elsewhere). Grows only.
bool ensure_hud_locked(std::uint32_t width, std::uint32_t height) {
  State &s = state();
  if (s.hud != XR_NULL_HANDLE && width <= s.hud_width && height <= s.hud_height) return true;
  if (s.hud != XR_NULL_HANDLE) {
    vkQueueWaitIdle(s.queue);  // the caller holds the queue lock
    xrDestroySwapchain(s.hud);
    s.hud = XR_NULL_HANDLE;
    s.hud_has_picture = false;
  }
  width = std::max(width, s.hud_width);
  height = std::max(height, s.hud_height);
  XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  info.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
  info.format = VK_FORMAT_R8G8B8A8_SRGB;
  info.sampleCount = 1;
  info.width = width;
  info.height = height;
  info.faceCount = 1;
  info.arraySize = 1;
  info.mipCount = 1;
  if (!xr_ok(xrCreateSwapchain(s.session, &info, &s.hud), "xrCreateSwapchain (HUD)")) return false;
  std::uint32_t count = 0;
  xrEnumerateSwapchainImages(s.hud, 0, &count, nullptr);
  s.hud_images.assign(count, XrSwapchainImageVulkan2KHR{XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
  xrEnumerateSwapchainImages(s.hud, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(s.hud_images.data()));
  s.hud_width = width;
  s.hud_height = height;
  std::fprintf(stderr, "[vr] HUD swapchain %u x %u (the HUD as a panel in the car)\n", width, height);
  return true;
}

bool record_show_eyes(VkCommandBuffer cmd, std::uint32_t slot, const SlotImage &source) {
  State &s = state();
  // Each eye at the size the runtime asks for (SteamVR's resolution per eye), resampled from the picture as the game drew it.
  std::uint32_t eye_width = s.asked_width.load(), eye_height = s.asked_height.load();
  if (eye_width == 0 || eye_height == 0) {
    eye_width = source.width;
    eye_height = source.height;
  }
  std::uint32_t index = 0;
  {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    std::lock_guard<std::mutex> change(s.swapchain_change);
    if (!ensure_eyes_locked(2 * eye_width, eye_height)) return false;
    if (XR_FAILED(xrAcquireSwapchainImage(s.eyes, nullptr, &index))) return false;
  }
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait.timeout = XR_INFINITE_DURATION;
  const bool waited = XR_SUCCEEDED(xrWaitSwapchainImage(s.eyes, &wait));
  stereo::Parameters parameters;
  {
    static const int debug = [] { const char *v = std::getenv("GT4_VR_DEBUG"); return v ? std::atoi(v) : 0; }();
    parameters.debug = debug;
    parameters.full_eyes = eye_render() != EyeRender::cars_only ? 1 : 0;
  }
  // Physical depth: the move between the eyes of a point at distance d is f * ipd / d (f = half the picture width / tan of
  // the half field of view), and the GS depth word is Zmax * kDepthWordScale / d (measured, vr_stereo.hpp), so the
  // shader's `strength * W * Z / Zmax` equals it for strength = ipd / (2 * tan * kDepthWordScale).
  const HeadPose &pose = source.pose;
  const float half_tan = pose.tan_right > 0.1f ? pose.tan_right : 1.0f;
  const float eye_factor = 1.0f / s.world_scale.load();  // the world scale: a smaller world is seen with wider-apart eyes
  parameters.strength = eye_factor * pose.ipd / (2.0f * half_tan * stereo::kDepthWordScale);
  // The largest move searched: the real move of a point 0.25 m from the eyes (the steering wheel), f * ipd / d in picture widths.
  // A fixed 3 % of the width (the earlier value) cut the cockpit's depth to under half (measured with full eyes: 132 px at
  // 1920 wide, against a 58 px cap), so the cockpit and the player in it looked too far away, the world too big.
  parameters.max_shift_fraction = std::clamp(eye_factor * pose.ipd / (2.0f * half_tan * 0.25f), 0.03f, 0.12f);
  // The HUD: left in the eyes (HudMode::picture), or out of them and, as a panel (HudMode::quad), into its own swapchain.
  const HudMode hud_mode = static_cast<HudMode>(s.hud_mode.load());
  parameters.hud_out = hud_mode != HudMode::picture ? 1 : 0;
  VkImage hud_target = VK_NULL_HANDLE;
  std::uint32_t hud_index = 0;
  if (waited && hud_mode == HudMode::quad) {
    bool acquired = false;
    {
      std::lock_guard<std::mutex> queue(*s.queue_mutex);
      std::lock_guard<std::mutex> change(s.swapchain_change);
      acquired = ensure_hud_locked(source.width, source.height) && XR_SUCCEEDED(xrAcquireSwapchainImage(s.hud, nullptr, &hud_index));
    }
    if (acquired) {
      XrSwapchainImageWaitInfo hud_wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      hud_wait.timeout = XR_INFINITE_DURATION;
      s.hud_acquired = true;
      if (XR_SUCCEEDED(xrWaitSwapchainImage(s.hud, &hud_wait))) hud_target = s.hud_images[hud_index].image;
    }
  }
  bool recorded = false, hud_written = false;
  if (waited) {
    std::lock_guard<std::mutex> stereo_lock(s.stereo_mutex);
    recorded = stereo::record_eyes(s.stereo_pass, cmd, slot, source.image, source.width, source.height, s.eyes_images[index].image,
                                   parameters, hud_target, &hud_written, eye_width, eye_height);
  }
  s.pending_hud = recorded && hud_written;
  s.pending_hud_width = source.width;  // the HUD panel keeps the picture's size (a quad; the eyes are resampled)
  s.pending_hud_height = source.height;
  if (!recorded && s.hud_acquired) {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    xrReleaseSwapchainImage(s.hud, nullptr);
    s.hud_acquired = false;
  }
  if (!recorded) {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    xrReleaseSwapchainImage(s.eyes, nullptr);
    return false;
  }
  s.screen_acquired = true;
  s.acquired = s.eyes;
  s.pending_stereo = true;
  s.pending_width = eye_width;  // each eye's rectangle in the eyes swapchain (the runtime's per-eye size)
  s.pending_height = eye_height;
  s.shown_eye_width = eye_width;  // F3 HUD: each eye as sent to the headset, side by side in the eyes swapchain
  s.shown_eye_height = eye_height;
  s.shown_on_screen = false;
  s.pending_ratio = source.display_ratio;
  s.pending_pose = source.pose;
  s.pending_eye_pose[0] = source.eye_pose[0];
  s.pending_eye_pose[1] = source.eye_pose[1];
  return true;
}

// VR thread, in the slot's show command buffer: the picture of `slot` into the next OpenXR swapchain image (the eye pass for a
// head-tracked picture with its depth, else a copy into the screen swapchain). True when it recorded one; then
// release_shown_picture() follows the submit.
bool record_show(VkCommandBuffer cmd, std::uint32_t slot) {
  State &s = state();
  if (!s.active || !s.running || slot >= kSlots || !s.slots[slot].written) return false;
  const SlotImage &source = s.slots[slot];
  if (source.depth_copied && source.pose.valid && s.stereo_pass != nullptr && record_show_eyes(cmd, slot, source)) {
    return true;
  }
  // OpenXR may submit work on the session's queue inside xrAcquireSwapchainImage and xrReleaseSwapchainImage, and the
  // frame loop uses it in xrEndFrame: the queue lock first, then the swapchain lock (the order of the whole file).
  std::uint32_t index = 0;
  {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    std::lock_guard<std::mutex> change(s.swapchain_change);
    // The swapchain only grows (the picture follows the window size): a smaller picture uses its top-left corner.
    // Replacing it waits for the queue, so no copy into the old images is still on its way.
    if (s.screen == XR_NULL_HANDLE || source.width > s.screen_width || source.height > s.screen_height) {
      if (s.screen != XR_NULL_HANDLE) vkQueueWaitIdle(s.queue);
      if (!ensure_screen_locked(std::max(source.width, s.screen_width), std::max(source.height, s.screen_height))) {
        return false;
      }
    }
    if (XR_FAILED(xrAcquireSwapchainImage(s.screen, nullptr, &index))) return false;
  }
  // Outside the locks: the frame loop must be able to end its frames (and the compositor to give images back) meanwhile.
  // Only this thread replaces the swapchain, so it stays valid here.
  XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wait.timeout = XR_INFINITE_DURATION;  // the compositor gives an image back within a refresh or two
  if (XR_FAILED(xrWaitSwapchainImage(s.screen, &wait))) {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    xrReleaseSwapchainImage(s.screen, nullptr);
    return false;
  }
  s.screen_acquired = true;
  s.acquired = s.screen;
  s.pending_stereo = false;
  s.pending_hud = false;
  s.pending_width = source.width;
  s.pending_height = source.height;
  s.shown_eye_width = source.width;  // F3 HUD: the virtual screen's picture (both eyes see the same quad)
  s.shown_eye_height = source.height;
  s.shown_on_screen = true;
  s.pending_ratio = source.display_ratio;
  s.pending_pose = source.pose;
  s.pending_eye_pose[0] = source.eye_pose[0];
  s.pending_eye_pose[1] = source.eye_pose[1];
  const VkImage target = s.screen_images[index].image;
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = target;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                       &barrier);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {source.width, source.height, 1};
  vkCmdCopyImage(cmd, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                 &region);
  // OpenXR expects a colour swapchain image back in COLOR_ATTACHMENT_OPTIMAL.
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = 0;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr,
                       1, &barrier);
  return true;
}

void release_shown_picture() {
  State &s = state();
  if (!s.screen_acquired) return;
  std::lock_guard<std::mutex> change(s.swapchain_change);  // the caller holds the queue lock
  xrReleaseSwapchainImage(s.acquired, nullptr);
  s.screen_acquired = false;
  if (s.hud_acquired) {
    xrReleaseSwapchainImage(s.hud, nullptr);
    s.hud_acquired = false;
  }
  s.picture_hud = s.pending_hud;
  s.picture_hud_width = s.pending_hud_width;
  s.picture_hud_height = s.pending_hud_height;
  if (s.pending_hud) s.hud_has_picture = true;
  s.picture_stereo = s.pending_stereo;
  s.picture_width = s.pending_width;
  s.picture_height = s.pending_height;
  s.picture_ratio = s.pending_ratio;
  s.picture_pose = s.pending_pose;
  s.picture_eye_pose[0] = s.pending_eye_pose[0];
  s.picture_eye_pose[1] = s.pending_eye_pose[1];
  (s.pending_stereo ? s.eyes_has_picture : s.screen_has_picture) = true;
}

bool show_newest(bool wait_for_new) {
  State &s = state();
  int slot = -1;
  std::uint64_t number = 0;
  {
    std::unique_lock<std::mutex> lock(s.picture_mutex);
    if (s.render_paused) return false;  // a resolution change: the last picture stays (pause_rendering)
    const auto newest = [&] {
      slot = -1;
      number = s.shown;
      for (std::uint32_t i = 0; i < kSlots; ++i) {
        if (s.slots[i].number > number) {
          number = s.slots[i].number;
          slot = static_cast<int>(i);
        }
      }
      return slot >= 0;
    };
    if (!newest() && wait_for_new) {
      s.picture_changed.wait_for(lock, std::chrono::milliseconds(50), [&] { return s.render_paused || newest(); });
    }
    // Paused meanwhile: no show starts once pause_rendering set it (both under picture_mutex, so a show either started before, and
    // the pause waits for it, or does not start).
    if (s.render_paused || slot < 0) return false;
    s.slots[slot].reading = true;
  }
  SlotCommands &c = s.commands[slot];
  bool shown = false;
  // The delivery's copy is complete before the presentation queue reads the picture (a copy: well under a millisecond).
  if (vkWaitForFences(s.device, 1, &c.deliver_fence, VK_TRUE, 100'000'000) == VK_SUCCESS) {
    if (c.show_submitted) {
      vkWaitForFences(s.device, 1, &c.show_fence, VK_TRUE, UINT64_MAX);
      c.show_submitted = false;
    }
    vkResetCommandBuffer(c.show, 0);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(c.show, &begin);
    const bool recorded = record_show(c.show, static_cast<std::uint32_t>(slot));
    vkEndCommandBuffer(c.show);
    if (recorded) {
      vkResetFences(s.device, 1, &c.show_fence);
      VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
      submit.commandBufferCount = 1;
      submit.pCommandBuffers = &c.show;
      std::lock_guard<std::mutex> queue(*s.queue_mutex);
      vkQueueSubmit(s.queue, 1, &submit, c.show_fence);
      c.show_submitted = true;
      release_shown_picture();
      shown = true;
    }
  }
  {
    std::lock_guard<std::mutex> lock(s.picture_mutex);
    s.slots[slot].reading = false;
    s.shown = number;  // a picture that could not be shown is not tried again: a newer one follows
  }
  s.picture_changed.notify_all();
  return shown;
}

}  // namespace

HeadPose current_head() {
  State &s = state();
  std::lock_guard<std::mutex> lock(s.head_mutex);
  return s.head;
}

void use_head_for_next_picture(const HeadPose &pose) {
  State &s = state();
  std::lock_guard<std::mutex> lock(s.head_mutex);
  // A few frames at most are between the camera and the GS; more means pictures were left out: drop the oldest.
  if (s.drawn_poses.size() >= 4) s.drawn_poses.erase(s.drawn_poses.begin());
  s.drawn_poses.push_back(pose);
  {
    static std::uint64_t pushes = 0;
    ++pushes;
    if (pushes % 240 == 0) std::fprintf(stderr, "[vr] pose queue: %llu pushed, %llu popped, %zu waiting\n", static_cast<unsigned long long>(pushes), static_cast<unsigned long long>(s.pose_pops), s.drawn_poses.size());
  }
}

void note_scene_not_head_tracked() {
  State &s = state();
  std::lock_guard<std::mutex> lock(s.head_mutex);
  pairing::note_other_camera(s.pairing);
}

float shown_picture_ratio() {
  State &s = state();
  return s.active ? s.shown_view_ratio.load() : 0.0f;
}

bool window_fills_width() {
  const State &s = state();
  return s.active && s.window_fill.load();
}

float fov_correction() { return state().fov_correction.load(); }

float world_scale() { return state().world_scale.load(); }

ShakeLevels shake_levels() {
  const State &s = state();
  return {s.shake_on.load(),    s.shake_head.load(),   s.shake_sway.load(),          s.shake_engine.load(),
          s.shake_bumps.load(), s.shake_settle.load(), s.shake_settle_speed.load(), s.shake_corner.load(), s.shake_cabin.load()};
}

void camera_offset(std::uint32_t mount, float out[3]) {
  State &s = state();
  out[0] = out[1] = out[2] = 0.0f;
  if (mount >= Settings::kCameraMounts) return;
  s.camera_mount = mount;
  s.camera_mount_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  std::lock_guard<std::mutex> lock(s.offset_mutex);
  for (int i = 0; i < 3; ++i) out[i] = s.camera_offsets[mount][i];
}

std::uint32_t picture_width() { return state().headset_picture_width.load(); }

namespace {

// The largest multiplier: the renderer's `ceiling`, and eyes no wider than the widest swapchain the runtime takes.
std::uint32_t multiplier_limit(std::uint32_t ceiling) {
  State &s = state();
  std::uint32_t limit = std::max<std::uint32_t>(ceiling, 1u);
  const std::uint32_t widest = s.max_swapchain_width.load(), native = std::max<std::uint32_t>(s.native_width.load(), 1u);
  if (widest >= 2u * native) limit = std::min(limit, widest / (2u * native));
  return limit;
}

// The multiplier `percent` asks for at the headset's current picture size, within multiplier_limit; 0 while the picture size is
// not known.
std::uint32_t headset_multiplier(int percent, std::uint32_t ceiling) {
  State &s = state();
  const std::uint32_t width = s.headset_picture_width.load();
  const float ratio = s.view_ratio.load();
  if (width == 0 || ratio <= 0.0f) return 0;
  const std::uint32_t height = static_cast<std::uint32_t>(static_cast<float>(width) / ratio + 0.5f);
  return render_multiplier(width, height, percent, multiplier_limit(ceiling));
}

// The F2 menu's numbers: the multiplier at 100 % (SteamVR's resolution), the one in use, the largest and the picture they multiply.
void update_menu_render() {
  State &s = state();
  const std::uint32_t ceiling = std::max<std::uint32_t>(s.render_ceiling.load(), 1u);
  const std::uint32_t headset = headset_multiplier(100, ceiling);
  std::lock_guard<std::mutex> lock(s.menu_mutex);
  if (s.menu) {
    const std::uint32_t picture_width = s.headset_picture_width.load();
    const float ratio = s.view_ratio.load();
    const std::uint32_t picture_height = ratio > 0.0f ? static_cast<std::uint32_t>(static_cast<float>(picture_width) / ratio + 0.5f) : 0u;
    s.menu->set_render(headset, s.multiplier_now.load(), multiplier_limit(ceiling), s.native_width.load(), s.native_height.load(),
                       picture_width, picture_height, s.asked_width.load(), s.asked_height.load());
    s.menu->set_render_change(s.resolution_changing.load(), s.resolution_too_heavy.load(), s.views_change_supported.load());
  }
  ++s.menu_version;  // the panel shows the new numbers
}

}  // namespace

std::uint32_t choose_render_multiplier(std::uint32_t launcher_scale, std::uint32_t ceiling, int wait_ms) {
  State &s = state();
  s.render_ceiling = ceiling;
  const int percent = s.render_percent.load();
  if (!s.active) return launcher_scale;
  // The frame loop knows the picture once the session runs and the first view is located (a fraction of a second after start).
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
  while ((s.headset_picture_width.load() == 0 || s.view_ratio.load() <= 0.0f) && std::chrono::steady_clock::now() < until) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  const std::uint32_t chosen = headset_multiplier(percent, ceiling);
  if (chosen == 0) {
    std::fprintf(stderr, "[vr] render resolution: the headset's picture size is not known yet; the launcher's %ux until it is\n",
                 launcher_scale);
    return launcher_scale;
  }
  std::fprintf(stderr, "[vr] render resolution: headset picture %u wide needs %ux; %d %% -> %ux, %u x %u per eye (the launcher asked %ux)\n",
               s.headset_picture_width.load(), headset_multiplier(100, ceiling), percent, chosen, 640u * chosen, 448u * chosen,
               launcher_scale);
  return chosen;
}

std::uint32_t wanted_render_multiplier(std::uint32_t launcher_scale, std::uint32_t ceiling) {
  State &s = state();
  if (!s.active) return 0;
  s.render_ceiling = ceiling;
  (void)launcher_scale;  // the launcher's multiplier counts only at start, before the headset's size is known
  return headset_multiplier(s.render_percent.load(), ceiling);
}

void note_render_multiplier(std::uint32_t multiplier, std::uint32_t native_width, std::uint32_t native_height) {
  State &s = state();
  const bool changed = multiplier != s.multiplier_now.load() || native_width != s.native_width.load() ||
                       native_height != s.native_height.load();
  s.multiplier_now = multiplier;
  if (native_width != 0 && native_height != 0) {
    s.native_width = native_width;
    s.native_height = native_height;
  }
  if (changed) update_menu_render();
}

ResolutionReport resolution_report() {
  State &s = state();
  ResolutionReport out;
  if (!s.active) return out;
  out.eye_width = s.shown_eye_width.load();
  out.eye_height = s.shown_eye_height.load();
  out.screen = s.shown_on_screen.load();
  out.asked_width = s.asked_width.load();
  out.asked_height = s.asked_height.load();
  out.refresh_hz = s.refresh_hz.load();
  return out;
}

void pause_rendering(bool paused) {
  State &s = state();
  if (!s.active) return;
  std::unique_lock<std::mutex> lock(s.picture_mutex);
  s.render_paused = paused;
  s.steady_frames = 0;  // steady counts from the pause on: the frames before had the game's work on the GPU
  s.picture_changed.notify_all();  // a frame loop waiting for a picture stops waiting
  if (!paused) return;
  // A show that started before the pause ends first (prepare_swapchains may replace the swapchain it uses). One show is a copy
  // and the eye pass, but SteamVR may hold the swapchain image when the GPU is overloaded: at most 2 s.
  const bool done = s.picture_changed.wait_for(lock, std::chrono::seconds(2), [&] {
    for (std::uint32_t i = 0; i < kSlots; ++i) {
      if (s.slots[i].reading) return false;
    }
    return true;
  });
  if (!done) std::fprintf(stderr, "[vr] resolution change: the headset's last show did not end within 2 s\n");
}

std::uint32_t steady_headset_frames() { return state().steady_frames.load(); }

std::uint64_t stalled_headset_frames() { return state().stalled_frames.load(); }

bool session_running() {
  const State &s = state();
  return s.active && s.running;
}

std::uint64_t asked_size_version() { return state().asked_version.load(); }

std::uint64_t asked_size_age_ms() {
  const std::uint64_t changed = state().asked_changed_ms.load();
  return changed == 0 ? ~std::uint64_t{0} : steady_ms() - changed;
}

bool requery_asked_size(int wait_ms) {
  State &s = state();
  if (!s.active || !s.running) return false;
  const std::uint64_t before = s.asked_reads.load();
  s.read_asked_again = true;  // the frame loop reads it with the views it located (not while the headset is not tracked)
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
  while (s.asked_reads.load() == before) {
    if (std::chrono::steady_clock::now() >= until) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return true;
}

bool prepare_swapchains(std::uint32_t picture_width, std::uint32_t picture_height) {
  State &s = state();
  if (!s.active || !s.running) return false;
  const std::uint32_t eye_width = s.asked_width.load(), eye_height = s.asked_height.load();
  if (eye_width == 0 || eye_height == 0) return false;
  // As record_show_eyes would on the next picture; the pause made sure no show is using them.
  bool made = false;
  {
    std::lock_guard<std::mutex> queue(*s.queue_mutex);
    std::lock_guard<std::mutex> change(s.swapchain_change);
    made = ensure_eyes_locked(2 * eye_width, eye_height);
    if (s.hud_mode.load() == static_cast<int>(HudMode::quad)) made = ensure_hud_locked(picture_width, picture_height) && made;
    vkQueueWaitIdle(s.queue);  // the last show done: the images every slot shared are free to go
  }
  std::lock_guard<std::mutex> stereo_lock(s.stereo_mutex);
  const std::size_t freed = stereo::free_retired(s.stereo_pass);
  if (freed != 0) std::fprintf(stderr, "[vr] resolution change: %zu replaced eye-pass image(s) freed\n", freed);
  return made;
}

ResolutionState resolution_state(std::uint32_t launcher_scale, std::uint32_t ceiling) {
  State &s = state();
  ResolutionState out;
  if (!s.active) return out;
  out.asked_width = s.asked_width.load();
  out.asked_height = s.asked_height.load();
  out.wanted = wanted_render_multiplier(launcher_scale, ceiling);
  out.live_changes = s.views_change_supported.load();
  out.hud_panel = s.hud_mode.load() == static_cast<int>(HudMode::quad);
  std::lock_guard<std::mutex> queue(*s.queue_mutex);
  std::lock_guard<std::mutex> change(s.swapchain_change);
  if (s.eyes != XR_NULL_HANDLE) {
    out.eyes_width = s.eyes_width;
    out.eyes_height = s.eyes_height;
  }
  if (s.hud != XR_NULL_HANDLE) {
    out.hud_width = s.hud_width;
    out.hud_height = s.hud_height;
  }
  return out;
}

void note_resolution_change(bool changing, std::uint32_t too_heavy) {
  State &s = state();
  if (!s.active) return;
  s.resolution_changing = changing;
  s.resolution_too_heavy = too_heavy;
  update_menu_render();
}

void set_telemetry_panel(const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height) {
  State &s = state();
  if (!s.active || pixels == nullptr || width == 0 || height == 0) return;
  {
    std::lock_guard<std::mutex> lock(s.telemetry_mutex);
    s.telemetry_pixels.assign(pixels, pixels + std::size_t{width} * height);
    s.telemetry_width = width;
    s.telemetry_height = height;
    ++s.telemetry_version;
  }
  s.telemetry_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool recommended_eye_size(std::uint32_t &width, std::uint32_t &height) {
  State &s = state();
  width = s.asked_width.load();
  height = s.asked_height.load();
  return width != 0 && height != 0;
}

EyeRender eye_render() { return static_cast<EyeRender>(state().eye_render.load()); }

bool dual_wanted() {
  State &s = state();
  if (!s.active || !s.running) return false;
  std::lock_guard<std::mutex> lock(s.menu_mutex);
  return s.stereo == Stereo::dual;
}

bool immersive_wanted() {
  State &s = state();
  if (!s.active || !s.running) return false;
  std::lock_guard<std::mutex> lock(s.menu_mutex);
  return s.stereo != Stereo::off;
}

ScreenLayout screen_layout() {
  State &s = state();
  std::lock_guard<std::mutex> lock(s.pose_mutex);
  return s.layout;
}

void set_screen_layout(const ScreenLayout &layout) {
  State &s = state();
  std::lock_guard<std::mutex> lock(s.pose_mutex);
  s.layout = layout;
}

bool curved_screen_supported() { return state().cylinder_supported; }

void recentre() { state().recentre_requested = true; }

namespace {

// The menu's values as settings (for the screen layout and vr.ini).
// The GRAPHICS section to CoreGS (core2_tuning.hpp): the next draws use it.
void apply_graphics(const menu::Values &values) {
  namespace tuning = hwgs::core2::tuning;
  tuning::gen_mips.store(values.gen_mips ? 1 : 0);
  tuning::gpu_thread.store(values.gs_thread ? 1 : 0);  // CoreGS follows it at its next VBlank
  for (int g = 0; g < tuning::kMipGroups; ++g) tuning::gen_mips_bias16[g].store(static_cast<int>(std::lround(values.mip_bias[g] * 16.0f)));
  tuning::mip_groups_tint.store(values.groups_tint ? 1 : 0);
  tuning::clear_windows.store(values.clear_windows ? 1 : 0);
  state().window_fill = values.window_fill;
  const int samples = menu::kAnisoChoices[values.aniso_choice];
  tuning::aniso_log2.store(samples >= 16 ? 4 : samples >= 8 ? 3 : samples >= 4 ? 2 : samples >= 2 ? 1 : 0);
}

Settings settings_from_menu(const menu::Values &values) {
  Settings out = gt4::vr::settings();
  out.screen_distance_m = values.distance_m;
  out.screen_width_m = values.width_m;
  out.screen_height_m = values.height_m;
  out.screen_curve = values.curve;
  out.screen_aspect = menu::kAspectChoices[values.aspect_choice].ratio;
  out.stereo = values.stereo;
  out.world_scale = values.world_scale;
  out.pose_lead_ms = values.pose_lead_ms;
  out.eye_render = values.eye_render;
  out.gen_mips = values.gen_mips ? 1 : 0;
  out.mip_bias_road = values.mip_bias[0];
  out.mip_bias_foliage = values.mip_bias[1];
  out.mip_bias_cars = values.mip_bias[2];
  out.mip_groups_tint = values.groups_tint ? 1 : 0;
  out.clear_windows = values.clear_windows;
  out.window_fill = values.window_fill;
  out.aniso = menu::kAnisoChoices[values.aniso_choice];
  out.render_scale = values.render_scale;
  out.pacing = values.pacing;
  out.hud = values.hud;
  out.hud_distance_m = values.hud_distance_m;
  out.hud_size = values.hud_size;
  out.hud_x_m = values.hud_x_m;
  out.hud_y_m = values.hud_y_m;
  out.shake = values.shake;
  out.shake_head = values.shake_head;
  out.shake_sway = values.shake_sway;
  out.shake_engine = values.shake_engine;
  out.shake_bumps = values.shake_bumps;
  out.shake_settle = values.shake_settle;
  out.shake_settle_speed = values.shake_settle_speed;
  out.shake_corner = values.shake_corner;
  out.shake_cabin = values.shake_cabin;
  State &s = state();
  std::lock_guard<std::mutex> lock(s.offset_mutex);
  for (int m = 0; m < Settings::kCameraMounts; ++m)
    for (int i = 0; i < 3; ++i) out.camera_offset[m][i] = s.camera_offsets[m][i];
  return out;
}

// The in-car camera drawn in the last tenth of a second, else none (0xFFFFFFFF: another camera, a menu or a replay).
std::uint32_t current_camera_mount() {
  State &s = state();
  const std::int64_t now =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  return now - s.camera_mount_ms.load() < 100 ? s.camera_mount.load() : 0xFFFFFFFFu;
}

void save_menu_values(const Settings &values);

// One VBlank of the camera calibration (the caller holds menu_mutex). Returns true: the game sees a neutral pad meanwhile.
bool calibration_input(std::uint16_t pressed_buttons, bool f2_pressed) {
  State &s = state();
  const std::uint16_t fresh = static_cast<std::uint16_t>(pressed_buttons & ~s.calibrate_held);
  s.calibrate_held = pressed_buttons;
  // The keys are read without the window's focus (the player wears the headset), as F2 is.
  const auto down = [](int key) { return (GetAsyncKeyState(key) & 0x8000) != 0; };
  std::uint32_t keys = 0;
  // Two sets (owner, 2026-11-25): W/S A/D E/Q, and I/K J/L O/U for a keyboard whose left-hand keys drive the car.
  if (down('W') || down('I')) keys |= menu::kCalForward;
  if (down('S') || down('K')) keys |= menu::kCalBack;
  if (down('A') || down('J')) keys |= menu::kCalLeft;
  if (down('D') || down('L')) keys |= menu::kCalRight;
  if (down('E') || down('O')) keys |= menu::kCalUp;
  if (down('Q') || down('U')) keys |= menu::kCalDown;
  if (down(VK_SHIFT)) keys |= menu::kCalFast;
  const bool reset_down = down('R');
  const bool reset = reset_down && !s.calibrate_reset_held;
  s.calibrate_reset_held = reset_down;
  // Cross or Circle ends it, but not while a calibration key is held: the keyboard bindings may give those keys pad buttons (the
  // owner's W is Cross, the throttle), and W then ended the calibration at once and drove the car (2026-11-25).
  const bool calibration_key = keys != 0 || reset_down;
  if (f2_pressed || ((fresh & (menu::kCross | menu::kCircle)) && !calibration_key)) {
    s.calibrating = false;
    s.menu_open = false;
    ++s.menu_version;
    const std::uint32_t mount = current_camera_mount();
    if (mount < Settings::kCameraMounts) {
      std::lock_guard<std::mutex> lock(s.offset_mutex);
      const float *o = s.camera_offsets[mount];
      std::fprintf(stderr, "[vr] camera calibration done: mount %u right %+.1f up %+.1f forward %+.1f cm\n", mount, o[0] * 100.0f,
                   o[1] * 100.0f, -o[2] * 100.0f);
    }
    save_menu_values(settings_from_menu(s.menu->values()));
    return true;
  }
  const std::uint32_t mount = current_camera_mount();
  bool changed = mount != s.calibrate_shown_mount;
  s.calibrate_shown_mount = mount;
  if (mount < Settings::kCameraMounts && ((keys & ~menu::kCalFast) != 0 || reset)) {
    std::lock_guard<std::mutex> lock(s.offset_mutex);
    float *o = s.camera_offsets[mount];
    if (reset) o[0] = o[1] = o[2] = 0.0f;
    else menu::calibration_step(o, keys);
    changed = true;
  }
  if (changed) ++s.menu_version;  // the panel shows the new numbers
  s.menu_open = true;
  return true;
}

void save_menu_values(const Settings &values) {
  const char *path = std::getenv("GT4_VR_CONFIG_FILE");
  if (path == nullptr || *path == '\0') {
    std::fprintf(stderr, "[vr] menu values not saved (no GT4_VR_CONFIG_FILE in this start)\n");
    return;
  }
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << config_file_text(values);
  std::fprintf(stderr, "[vr] menu values saved to %s\n", path);
}

}  // namespace

bool handle_menu_input(std::uint16_t pressed_buttons) {
  State &s = state();
  if (!s.active) return false;
  // F2 toggles the menu without the window's focus (the player wears the headset).
  const bool f2_down = (GetAsyncKeyState(VK_F2) & 0x8000) != 0;
  const bool f2_pressed = f2_down && !s.f2_was_down;
  s.f2_was_down = f2_down;

  std::lock_guard<std::mutex> lock(s.menu_mutex);
  if (!s.menu) return false;
  if (s.calibrating.load()) return calibration_input(pressed_buttons, f2_pressed);
  const int selected_before = s.menu->selected();
  menu::Change change = menu::Change::none;
  if (f2_pressed && !s.menu->is_open()) {
    s.menu->open();
    s.panel.place_on_next_frame = true;
    std::fprintf(stderr, "[vr] menu open\n");
  } else if (f2_pressed) {
    s.menu->close();
    change = menu::Change::closed;
  } else {
    change = s.menu->vblank(pressed_buttons);
  }
  const Settings values = settings_from_menu(s.menu->values());
  if (s.world_scale.load() != values.world_scale) s.world_scale_changed = true;
  s.world_scale = values.world_scale;  // live: the next race frame and eye pass use it
  s.pose_lead_ms = values.pose_lead_ms;  // live: the next headset frame's head uses it
  s.eye_render = static_cast<int>(values.eye_render);  // live: the next frame's eye passes use it
  switch (change) {
    case menu::Change::layout:
      set_screen_layout({values.screen_distance_m, values.screen_width_m, values.screen_height_m, values.screen_curve,
                         values.screen_aspect});
      break;
    case menu::Change::stereo:
      s.stereo = values.stereo;
      std::fprintf(stderr, "[vr] cockpit stereo: %s\n", stereo_name(values.stereo));
      break;
    case menu::Change::recentre: recentre(); break;
    case menu::Change::hud:
      s.hud_mode = static_cast<int>(values.hud);  // live: the next picture and headset frame use them
      s.hud_distance_m = values.hud_distance_m;
      s.hud_size = values.hud_size;
      s.hud_x_m = values.hud_x_m;
      s.hud_y_m = values.hud_y_m;
      break;
    case menu::Change::shake:
      s.shake_on = values.shake;  // live: the next race frame uses them
      s.shake_head = values.shake_head;
      s.shake_sway = values.shake_sway;
      s.shake_engine = values.shake_engine;
      s.shake_bumps = values.shake_bumps;
      s.shake_settle = values.shake_settle;
      s.shake_settle_speed = values.shake_settle_speed;
      s.shake_corner = values.shake_corner;
      s.shake_cabin = values.shake_cabin;
      break;
    case menu::Change::pacing:
      s.pacing = static_cast<int>(values.pacing);
      std::fprintf(stderr, "[vr] headset pacing: %s\n", values.pacing == Pacing::game ? "follows the game" : "every refresh");
      break;
    case menu::Change::calibrate:
      s.calibrate_held = pressed_buttons;  // the Cross that chose it is not the one that ends it
      s.calibrate_reset_held = true;
      s.calibrate_shown_mount = current_camera_mount();
      s.calibrating = true;
      std::fprintf(stderr, "[vr] camera calibration started (%s)\n",
                   s.calibrate_shown_mount < Settings::kCameraMounts ? "in-car camera" : "no in-car camera in use");
      ++s.menu_version;
      s.menu_open = true;
      return true;
    case menu::Change::eye_render: std::fprintf(stderr, "[vr] eye rendering: %s\n", eye_render_name(values.eye_render)); break;
    case menu::Change::layout_menu: break;  // a section opened or closed: only the panel changes
    case menu::Change::graphics:
      apply_graphics(s.menu->values());
      std::fprintf(stderr, "[vr] graphics: generated mips %s, bias road %+.2f foliage %+.2f cars %+.2f, groups tint %s, anisotropic %dx\n",
                   s.menu->values().gen_mips ? "on" : "off", s.menu->values().mip_bias[0], s.menu->values().mip_bias[1],
                   s.menu->values().mip_bias[2], s.menu->values().groups_tint ? "on" : "off", menu::kAnisoChoices[s.menu->values().aniso_choice]);
      break;
    case menu::Change::closed:
      std::fprintf(stderr, "[vr] menu closed: screen %.1f m wide at %.1f m, height %+.2f m, curve %.2f, shape %s, stereo %s\n",
                   values.screen_width_m, values.screen_distance_m, values.screen_height_m, values.screen_curve,
                   menu::kAspectChoices[s.menu->values().aspect_choice].label, stereo_name(values.stereo));
      save_menu_values(values);
      if (s.world_scale_changed) {
        // The scale moves the camera by the head's distance from the seat times (1 / scale - 1): sit in the seat again.
        s.world_scale_changed = false;
        std::fprintf(stderr, "[vr] world scale %.0f %%: seat set again\n", values.world_scale * 100.0f);
        recentre();
      }
      break;
    case menu::Change::none: break;
  }
  const bool open = s.menu->is_open();
  // The panel is drawn again only when what it shows changed.
  if (change != menu::Change::none || f2_pressed || s.menu->selected() != selected_before) ++s.menu_version;
  s.menu_open = open;
  return open;
}

void stop() {
  State &s = state();
  if (s.thread.joinable()) {
    s.stop = true;
    s.thread.join();
  }
  s.active = false;
  if (s.session != XR_NULL_HANDLE) {
    if (s.device) vkDeviceWaitIdle(s.device);
    {
      std::lock_guard<std::mutex> change(s.swapchain_change);
      destroy_screen_locked();
    }
    for (SlotImage &slot : s.slots) destroy_slot(slot);
    for (SlotCommands &c : s.commands) {
      if (c.deliver_fence) vkDestroyFence(s.device, c.deliver_fence, nullptr);
      if (c.show_fence) vkDestroyFence(s.device, c.show_fence, nullptr);
      if (c.staging) vkDestroyBuffer(s.device, c.staging, nullptr);
      if (c.staging_memory) vkFreeMemory(s.device, c.staging_memory, nullptr);
      c = SlotCommands{};
    }
    if (s.deliver_pool) vkDestroyCommandPool(s.device, s.deliver_pool, nullptr);
    if (s.show_pool) vkDestroyCommandPool(s.device, s.show_pool, nullptr);
    s.deliver_pool = s.show_pool = VK_NULL_HANDLE;
    destroy_panel();
    destroy_telemetry();
    stereo::destroy(s.stereo_pass);
    s.stereo_pass = nullptr;
    if (s.eyes != XR_NULL_HANDLE) xrDestroySwapchain(s.eyes);
    s.eyes = XR_NULL_HANDLE;
    if (s.hud != XR_NULL_HANDLE) xrDestroySwapchain(s.hud);
    s.hud = XR_NULL_HANDLE;
    if (s.running) xrEndSession(s.session);
    xrDestroySession(s.session);
    s.session = XR_NULL_HANDLE;
    s.running = false;
  }
  give_up();
}

}  // namespace gt4::vr
