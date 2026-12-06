#pragma once
// PC VR through OpenXR (SteamVR and any runtime with XR_KHR_vulkan_enable2), for the CoreGS 2.0 backend (docs/VR.md).
//
// Only hw_gs_backend.cpp calls these, and only when settings().enabled. The backend asks OpenXR to create its Vulkan
// instance and device (the runtime adds what it needs), then starts the session on the backend's second queue (the
// presentation queue, IN-516). From then on:
//
//   * the GS thread hands each composed picture to VR once it is composed (deliver_picture): a command buffer of VR's own,
//     on the rendering queue, copies it (and the stereo inputs) into a VR picture slot. This does not depend on the window:
//     a picture the monitor leaves out (the display behind, VSync) still reaches the headset;
//   * a VR thread runs the headset's frame loop (xrWaitFrame / xrBeginFrame / xrEndFrame). It takes the newest delivered
//     picture into the OpenXR swapchain (the eye pass or a copy) on the presentation queue. With Pacing::game it waits for the
//     game's next picture before ending a frame, so SteamVR sees the game's own rate (its throttling and motion smoothing
//     apply); with Pacing::refresh it ends a frame every refresh, re-showing the last picture.
//
// Every use of the presentation queue (the backend's submits and presents, OpenXR's xrEndFrame and image release) holds
// the queue mutex the backend passes to start(): Vulkan requires a queue to be used by one thread at a time.
//
// When anything fails (no runtime, no headset, a refused extension), the reason is printed with the "[vr]" prefix and
// the game goes on as a flat-screen game.

#include <vulkan/vulkan.h>

#include "vr_settings.hpp"  // EyeRender

#include <cstdint>
#include <mutex>
#include <string>

namespace gt4::vr {

// Instance: creates the OpenXR instance and finds the headset, then the Vulkan instance through OpenXR. Returns false
// (and prints why) when VR cannot start; the caller then creates its own instance as usual.
bool create_vulkan_instance(const VkInstanceCreateInfo &info, VkInstance &instance);
// True once create_vulkan_instance succeeded and VR has not been given up since.
bool instance_ready();
// The GPU the headset is attached to (only after create_vulkan_instance succeeded).
VkPhysicalDevice headset_physical_device(VkInstance instance);
// Device through OpenXR. False (and VR given up) when the runtime refuses; the caller then creates the device itself.
bool create_vulkan_device(VkPhysicalDevice physical, const VkDeviceCreateInfo &info, VkDevice &device);

// Starts the session on `queue` (family `family`, index `queue_index`) and the VR thread. False: VR given up.
// `draw_queue` is the rendering queue (the same family) the pictures are delivered on; `draw_queue_mutex` (or nullptr) is held
// around each submit there when other threads submit on it too.
bool start(VkInstance instance, VkPhysicalDevice physical, VkDevice device, std::uint32_t family,
           std::uint32_t queue_index, VkQueue queue, std::mutex &queue_mutex, VkQueue draw_queue, std::mutex *draw_queue_mutex);
// True while a session exists (between start and stop).
bool active();
// The desktop window's rate while VR is active (GT4_VR_WINDOW, the F2 menu changes it live). Any thread.
WindowRate window_rate();
// True while the F2 menu is open: the window keeps updating (30 Hz) even with Desktop window Off, so it can be used from there.
bool menu_open();
// The F2 menu's "Other race cameras" (settings.hpp all_cameras_3d, live): every race camera head-tracked, or only the in-car ones.
bool all_cameras_3d();

// The F2 menu over the game's window too (the same panel as in the headset, centred): recorded by the window's present after the
// picture, `target` in TRANSFER_DST_OPTIMAL. Nothing while the menu is closed.
void record_menu_in_window(VkCommandBuffer cmd, VkImage target, bool target_is_bgra, std::uint32_t width, std::uint32_t height);

// Dual stereo: the near-layer passes' snapshots of the frame, in pass order (centre, left eye, right eye): R32_UINT GS words
// (colour RGBA8 packed, red low; depth Z24), layout GENERAL, width x height pixels.
struct NearLayers {
  std::uint32_t count = 0;  // 3 when complete
  std::uint32_t width = 0, height = 0;
  VkImage colour[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkImage depth[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
  // The 16-bit display buffer before and after the HUD was drawn into it (R32_UINT, layout GENERAL): the pixels that differ are
  // the HUD's, which the eye pictures keep flat. VK_NULL_HANDLE when not known.
  VkImage hud_pre = VK_NULL_HANDLE, hud_final = VK_NULL_HANDLE;
  std::uint32_t hud_width = 0, hud_height = 0;
  // True: hud_pre and hud_final are the HUD drawn on its own over white and over black (the renderer's HUD layers): exact colours
  // and see-through parts, no comparison needed.
  bool hud_layers = false;
  // With hud_layers: the display buffer just before the HUD (R32_UINT, layout GENERAL, hud_width x hud_height), the picture
  // without its HUD: the game window draws the HUD again where it wants it (WindowHud). VK_NULL_HANDLE when not known.
  VkImage hud_scene = VK_NULL_HANDLE;
  // Single-pass stereo: the rear-view mirror's rectangle (x0, y0, x1, y1 as 0..1 of the picture, y down; x1 > x0 when there is
  // one). The eye images leave it out; the eye pass shows the picture there as part of the HUD.
  float overlay[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  std::uint32_t frame_id = 0;  // the hook's frame number of the eye images, else of the frame drawn last (HeadPose::frame_id); 0 unknown
  std::uint32_t frame_left = 0, frame_right = 0;  // each eye image's own frame number (alternate eyes: one frame apart); 0 unknown
};

// GS thread, once per composed picture, after the renderer's submissions that wrote it: `picture` (RGBA8, layout GENERAL, written
// by a compute pass) or `pixels` (RGBA8 rows on the CPU, when the picture was composed there) goes into a VR picture slot with
// VR's own command buffer on the rendering queue. `display_ratio` is the shape the picture is shown at on the monitor (the race
// view at the display ratio of TASK-080, everything else 16:9). `scene_depth` (or VK_NULL_HANDLE): the depth of the 3D scene
// behind the picture (R32_UINT GS words, layout GENERAL, depth_width x depth_height), for the stereo eye pass.
void deliver_picture(VkImage picture, const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height, float display_ratio,
                     VkImage scene_depth, std::uint32_t depth_width, std::uint32_t depth_height, const NearLayers *near_layers);

// The virtual screen, changeable while the game runs (the F2 menu). Starts from settings().
struct ScreenLayout {
  float distance_m = 2.5f;
  float width_m = 4.0f;
  float height_m = 0.0f;  // centre above (+) or below (-) the eyes
  float curve = 0.0f;     // 0 flat .. 1 a cylinder centred on the head (needs XR_KHR_composition_layer_cylinder)
  float aspect = 0.0f;    // 0 = the game's shape, otherwise width / height
};
ScreenLayout screen_layout();
void set_screen_layout(const ScreenLayout &layout);
// True when the runtime can draw a curved screen.
bool curved_screen_supported();
// Moves the screen in front of where the player looks now (the Home key does the same).
void recentre();

// --- Immersive (head-tracked) race view ---
//
// The game's camera hook (the cockpit camera, docs/VR.md) asks for the head pose to draw the next race frame with and
// tells the bridge it used it; that picture is then shown as a projection layer (the headset's whole view) with the pose
// it was drawn from, so the runtime's reprojection keeps head turns smooth between the game's 60 and the headset's 90
// pictures a second. Pictures drawn without a pose (menus, replays, other cameras) stay on the virtual screen.

// Head pose relative to the seat (the last recentre): metres, OpenXR axes (x right, y up, -z forward).
struct HeadPose {
  bool valid = false;
  float orientation[4] = {0, 0, 0, 1};  // x, y, z, w
  float position[3] = {0, 0, 0};
  // The field of view the picture covers, as tangents of the half angles (left and down negative). The union of both
  // eyes' views, made symmetric so the game's own centred projection can draw it.
  float tan_left = -1, tan_right = 1, tan_up = 1, tan_down = -1;
  float ipd = 0.064f;  // the distance between the eyes the runtime reports (metres)
  // The camera hook's number of a stereo frame whose eye passes it announced in the GS stream (1..2^24-1, wrapping), or 0.
  // The renderer hands the number of the frame its eye images came from to record_picture (NearLayers::frame_id), which
  // takes this pose by number, so a picture left out or a stall never pairs later pictures with an older pose.
  std::uint32_t frame_id = 0;
  std::int64_t display_time = 0;  // the XrTime (ns) the runtime predicted this pose for
};
// The newest predicted head pose and field of view (any thread; invalid while VR is not running).
HeadPose current_head();
// Game thread, from the camera hook: the next race picture is drawn with `pose`.
void use_head_for_next_picture(const HeadPose &pose);
// True when the camera hook should draw head-tracked pictures: a running session and cockpit stereo not off.
bool immersive_wanted();
// True when the stereo mode is dual: the hook also draws the near-layer passes of the cockpit (centre, left eye, right eye).
bool dual_wanted();
// Dual stereo's eye rendering now (the F2 menu's OPTIMIZATIONS, live; settings.hpp EyeRender). Any thread.
EyeRender eye_render();

// The shape (width / height) of the last picture delivered to the headset when it is shown head-tracked (the tangent of its
// half horizontal view over the vertical one), or 0 when it is not (menus, other cameras: the flat screen). The game window
// shows that picture at this shape instead of stretching it over the monitor. It follows the picture's own pose
// (vr_pose_pairing.hpp), so the window and the headset agree on every picture; before 2026-11-27 it was a 100 ms timer on the
// camera hook, which slow frames (16 FPS, 60-90 ms) crossed and the window flickered to 16:9.
float shown_picture_ratio();
// F2 GRAPHICS > Game window: the window fills its width with the head-tracked picture (cut at the top and bottom) instead of
// fitting its height (bars at the sides). Only the window; the headset always gets the whole picture.
bool window_fills_width();
// The game window's size (the backend, when it presents): the window's own HUD (GT4_VR_WINDOW_HUD fit) fits in what it shows.
void note_window_size(std::uint32_t width, std::uint32_t height);
// GS thread, right after deliver_picture: the window's picture that delivery made (the picture with the game's HUD taken out and
// drawn again for the window, GT4_VR_WINDOW_HUD; RGBA8, the delivered picture's size, layout GENERAL, written by a compute shader in
// that delivery's submission on the rendering queue), or VK_NULL_HANDLE (the window shows the delivered picture as it is). Valid
// until the next deliver_picture.
VkImage window_picture();
// Game thread, from the camera hook: a scene was drawn with a camera that is not head-tracked (a replay or chase camera); a
// picture with no pose of its own then goes on the flat screen instead of keeping the last head-tracked pose.
void note_scene_not_head_tracked();
// The F2 menu's field-of-view correction for the head-tracked view (1 = the computed field of view).
float fov_correction();
// The F2 menu's world scale (settings.hpp, live): the camera hook moves each eye and the body by 1 / it.
float world_scale();
// The F2 menu's head shake (settings.hpp, live): on, and the strengths (1 = 100 %) of the whole shake, the road sway, the engine
// vibration and the bumps. The camera hook turns the head-tracked view by what vr_shake.hpp makes of them.
struct ShakeLevels {
  bool on = false;
  float head = 1.0f, sway = 1.0f, engine = 1.0f, bumps = 1.0f;
  float settle = 0.65f, settle_speed = 1.0f, corner = 1.0f;
  float cabin = 1.0f;
};
ShakeLevels shake_levels();
// The F2 menu's camera calibration of an in-car camera mount (metres in the camera's axes: x right, y up, z back; zero when not
// calibrated). The camera hook calls it for each head-tracked frame, which also tells the calibration which camera is in use.
void camera_offset(std::uint32_t mount, float out[3]);
// The width in pixels the head-tracked picture needs to match the headset's current video resolution (SteamVR's setting); 0 until
// the headset reported it.
std::uint32_t picture_width();
// The renderer's multiplier with VR on (settings.hpp GT4_VR_RENDER_SCALE) at start: `launcher_scale` (GT4_HW_SCALE) when VR is off,
// the render scale is "launcher" or the headset's picture size is not known within `wait_ms`. Logs the choice and tells the F2 menu.
std::uint32_t choose_render_multiplier(std::uint32_t launcher_scale, std::uint32_t ceiling, int wait_ms);
// --- Live render resolution (SteamVR's own resolution setting; the F2 menu shows it) ---
// The game draws at 640 x 448 times the multiplier; each eye goes to the headset resampled to SteamVR's per-eye size. The multiplier
// SteamVR's current resolution asks for (the one nearest the headset's picture, vr_settings.hpp render_multiplier), within
// 1 .. `ceiling` and the largest swapchain the runtime takes; 0 while the headset's picture size is not known. Any thread: the
// backend applies a change with the game's drawing paused (change_vr_render_scale, vr_resolution_change.hpp).
std::uint32_t wanted_render_multiplier(std::uint32_t launcher_scale, std::uint32_t ceiling);
// GS thread: the multiplier in use and the native size of the picture it multiplies (640 x 448), for the F2 menu's numbers.
void note_render_multiplier(std::uint32_t multiplier, std::uint32_t native_width, std::uint32_t native_height);
// What the F3 HUD shows with a headset: each eye's picture as sent to OpenXR (0 until one was shown), the per-eye size SteamVR's
// resolution setting asks for (OpenXR's recommended image size), and the headset's refresh rate (0 while not known).
struct ResolutionReport {
  std::uint32_t eye_width = 0, eye_height = 0;
  bool screen = false;  // the last picture went to the virtual screen (menus, replays): one picture both eyes see on the quad
  std::uint32_t asked_width = 0, asked_height = 0;
  std::uint32_t refresh_hz = 0;
};
ResolutionReport resolution_report();
// --- Applying a change of the render resolution (vr_resolution_change.hpp; the backend's change_vr_render_scale) ---
// The render resolution follows SteamVR's resolution setting only; SteamVR says when it changes (XR_EXT_view_configuration_views_change,
// without which a runtime keeps its first answer for the whole run). The backend applies a change with the game's drawing paused:
// GS thread: true waits until the VR thread finished any picture it was showing and starts no other; it then shows the last one
// and stops waiting for new ones. False resumes.
void pause_rendering(bool paused);
// Headset frames in a row that SteamVR ended on time (resolution::frame_on_time); 0 after any late one and at a pause.
std::uint32_t steady_headset_frames();
// Headset frames whose xrEndFrame took resolution::kStallMs or more, since the start.
std::uint64_t stalled_headset_frames();
// The session runs (frames are being shown); false while the runtime has it idle or stopped.
bool session_running();
// SteamVR's per-eye size: a count that grows with each change, and the milliseconds since the last (a large number when it never
// changed). requery_asked_size asks the VR thread to read it again and waits for that, up to `wait_ms` (false: not read).
std::uint64_t asked_size_version();
std::uint64_t asked_size_age_ms();
bool requery_asked_size(int wait_ms);
// GS thread, during the pause: the headset's swapchains for a picture of `picture_width` x `picture_height` (the eyes at SteamVR's
// per-eye size, the HUD panel at the picture's), so the first picture after the pause needs nothing new. False when one failed.
bool prepare_swapchains(std::uint32_t picture_width, std::uint32_t picture_height);
// What the checks before resuming compare (resolution::Check): SteamVR's per-eye size, the multiplier it gives, the swapchains.
struct ResolutionState {
  std::uint32_t asked_width = 0, asked_height = 0;
  std::uint32_t wanted = 0;
  std::uint32_t eyes_width = 0, eyes_height = 0;
  bool hud_panel = false;
  std::uint32_t hud_width = 0, hud_height = 0;
  bool live_changes = false;  // SteamVR tells the game when its resolution setting changes
};
ResolutionState resolution_state(std::uint32_t launcher_scale, std::uint32_t ceiling);
// The F2 menu's resolution row: `changing` while a change is being applied, `too_heavy` the multiplier SteamVR could not keep up
// with at its current size (0: none).
void note_resolution_change(bool changing, std::uint32_t too_heavy);
// The F3 performance HUD in the headset too: the presenting thread hands its panel (0xAABBGGRR premultiplied pixels, row by row)
// whenever it redraws it. The VR thread shows it as a panel in the seat's space (up and to the right of straight ahead, facing the
// seated head; never attached to the head), and hides it half a second after the last one (F3 hides the HUD).
void set_telemetry_panel(const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height);
// The text height the headset's copy of the panel is drawn at (sharp at the panel's size in the headset).
inline constexpr int kTelemetryFontPixels = 28;
// The per-eye size SteamVR asks for, known as soon as create_vulkan_instance found the headset (the game window takes its shape).
// False before that, or without a headset.
bool recommended_eye_size(std::uint32_t &width, std::uint32_t &height);

// The in-headset menu (F2, vr_menu.hpp). Window thread, once per guest VBlank, with the buttons the pad and keyboard
// hold (PadState::buttons). Returns true while the menu is open: the caller then gives the game a neutral pad.
// Does nothing (false) while VR is not active.
bool handle_menu_input(std::uint16_t pressed_buttons);

// Ends the VR thread, the session and the instance. Before the backend destroys its device.
void stop();

}  // namespace gt4::vr
