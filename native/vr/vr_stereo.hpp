#pragma once
// PC VR depth stereo (docs/VR.md): the GPU pass that turns one picture and its scene depth into two eye pictures
// side by side (vr_stereo.comp). Owned by the VR bridge (vr_openxr.cpp); every call is on the thread that records the
// command buffer it is given.

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>

namespace gt4::vr::stereo {

struct Pass;

// Creates the pipeline; nullptr (and a printed reason) when it cannot.
Pass *create(VkDevice device, VkPhysicalDevice physical);
void destroy(Pass *pass);

// Rendering queue, after the picture copy of `slot`: copies the scene depth (layout GENERAL, R32_UINT, its top-left
// width x height pixels) into the slot's own depth image, so the next frame's drawing cannot change it.
bool record_depth_copy(Pass *pass, VkCommandBuffer cmd, std::uint32_t slot, VkImage scene_depth, std::uint32_t width,
                       std::uint32_t height);

// Dual stereo: copies the three near-layer snapshots (centre, left eye, right eye; R32_UINT GS words, layout GENERAL, width x
// height) into the slot's own images, so the next frame's drawing cannot change them. colour[0] is unused (the centre pass only
// gives its depth, the mask of what the far picture leaves out). False when it could not.
bool record_near_copy(Pass *pass, VkCommandBuffer cmd, std::uint32_t slot, std::uint32_t width, std::uint32_t height,
                      const VkImage colour[3], const VkImage depth[3]);

// Copies the display buffer before and after the HUD (R32_UINT, layout GENERAL, width x height) into the slot's own images.
bool record_hud_copy(Pass *pass, VkCommandBuffer cmd, std::uint32_t slot, std::uint32_t width, std::uint32_t height, VkImage pre,
                     VkImage final_image);

// The GS depth word is Zmax * kDepthWordScale / d (d = metres along the view axis; 0 = infinitely far). Measured
// 2026-11-24 (Spec II cockpit, flat road): the word rises linearly with the screen row below the horizon, 0.0684 of Zmax
// per unit of tan; for an eye height of 1.1 - 1.4 m that is 0.075 - 0.095, and the dashboard (0.18 of Zmax) then sits
// 0.4 - 0.5 m from the eye. Calibrated 2026-11-25 against true stereo: with GT4_VR_FULL_EYES each eye is its own render from
// half the headset's eye distance (64.3 mm) either side, and the shift of matched points between the two renders
// (work/bin/stereo_check.py, about 1250 matches per picture, Nurburgring cockpit) fits shift = k * Z with k = 0.865 and
// 0.876 (two runs) of what 0.08 predicts, so the word is Zmax * 0.092 / d (an eye height of about 1.35 m). Depth stereo built
// with 0.08 had about 15 % too much depth.
inline constexpr float kDepthWordScale = 0.092f;

struct Parameters {
  float z_max = 16777215.0f;  // Z24
  float strength = 0.10f;     // the nearest possible pixel's move in picture widths (physical: ipd / (2 tan near))
  float max_shift_fraction = 0.03f;
  std::int32_t full_eyes = 0;        // the eye passes hold the whole scene: they win wherever they drew (GT4_VR_FULL_EYES)
  std::int32_t debug = 0;            // GT4_VR_DEBUG (see vr_stereo.comp)
  std::int32_t near_clear_word = 0;  // the near layers' depth word where nothing was drawn
  std::int32_t hud_out = 0;          // the HUD is left out of the eyes (and written for `hud_target` when there is one)
};

// Presentation queue: from the slot's picture (`picture`, RGBA8 UNORM, TRANSFER_SRC_OPTIMAL, width x height) and its
// depth, writes the two eyes into the slot's eye image (2 width x height) and copies it into `target` (an RGBA8 image
// of at least 2 width x height, any layout; left in COLOR_ATTACHMENT_OPTIMAL as OpenXR wants it back).
// The slot's picture image was replaced (destroyed and made again): its view is destroyed now and made again for the next
// picture. The caller makes sure no command buffer still uses the slot. A new image can have the old one's handle.
void forget_picture(Pass *pass, std::uint32_t slot);
// Frees the replaced images every slot shared (a slot's own are freed when replaced). The caller makes sure no command buffer
// that used the pass is still on its way (the resolution change's pause, with the queues idle). Returns how many were freed.
std::size_t free_retired(Pass *pass);

// `hud_target` (or VK_NULL_HANDLE): with parameters.hud_out, the HUD on its own (RGBA8, the HUD's pixels and alpha 1, the rest
// alpha 0) is copied into it (at least width x height, left in COLOR_ATTACHMENT_OPTIMAL). True in `hud_written` when it was.
// `eye_width` x `eye_height` (0: the picture's size): each eye's size in `target`, the per-eye size the runtime asks for (SteamVR's
// resolution setting). The eyes are drawn at the picture's size and resampled into it (bilinear), so the headset gets exactly the
// resolution it asked for whatever multiplier the game renders at (2026-11-27; before, each eye was the picture's 640 x 448 times the
// multiplier, never SteamVR's size). `target` is then at least 2 eye_width x eye_height.
bool record_eyes(Pass *pass, VkCommandBuffer cmd, std::uint32_t slot, VkImage picture, std::uint32_t width,
                 std::uint32_t height, VkImage target, const Parameters &parameters, VkImage hud_target = VK_NULL_HANDLE,
                 bool *hud_written = nullptr, std::uint32_t eye_width = 0, std::uint32_t eye_height = 0);

}  // namespace gt4::vr::stereo
