#pragma once
// CORE2 enhancement settings that can change while the game runs (the PC VR F2 menu's GRAPHICS section, docs/VR.md). Each value
// starts unset (the renderer then uses its environment variable, read once); a menu sets it, and the next draw uses it. Every
// enhancement here is off by default, so an unset block leaves the renderer faithful.

#include <atomic>
#include <climits>

namespace hwgs::core2::tuning {

inline constexpr int kUnset = INT_MIN;

// Generated mip levels for textures the game gives none (GT4_CORE2_GEN_MIPS): 0 off, 1 on.
inline std::atomic<int> gen_mips{kUnset};
// Their level bias in sixteenths of a level (GT4_CORE2_GEN_MIPS_BIAS in levels): one per texture group (MipGroup).
enum MipGroup : int { kRoad = 0, kFoliage = 1, kCars = 2, kMipGroups = 3 };
inline std::atomic<int> gen_mips_bias16[kMipGroups] = {kUnset, kUnset, kUnset};
// Tints each group (road red, grass/trees/fences green, cars blue) to check the grouping by eye.
inline std::atomic<int> mip_groups_tint{0};
// The head-tracked view's half-angle tangents times 256 (0: not a headset view). A flat render packs 1 + tan^2 times more pixels
// per degree at its edges, so generated mips there get +log2(1 + tan^2) / 2 levels (as the headset's lens shows them).
inline std::atomic<int> view_tan_x256{0};
inline std::atomic<int> view_tan_y256{0};
// PC VR: the head-tracked on-board (cockpit) view is being drawn (set by the camera hook every scene pass), and the F2 menu's "clear
// windows" choice. Both on: the car's window glass is left out (research 2026-11-26: the glass is the one textured, alpha-blended
// batch of the 640-wide picture that writes depth and has no alpha test; hiding it clears the tint of dark windows).
inline std::atomic<int> cockpit_view{0};
inline std::atomic<int> clear_windows{0};
// PC VR cabin shake: on, and the turn of the player's car against the view in degrees (pitch about the view's right axis, yaw about up,
// roll about the view axis). The renderer moves the car's vertices on the picture by it (core2_cabin.hpp); the camera hook sets it
// every scene pass. Only while cockpit_view is set.
inline std::atomic<int> cabin_shake{0};
inline std::atomic<float> cabin_pitch_deg{0.0f}, cabin_yaw_deg{0.0f}, cabin_roll_deg{0.0f};
// Anisotropic filtering of mipmapped draws as log2 of the samples, 0 off .. 4 = 16 (GT4_CORE2_ANISO).
inline std::atomic<int> aniso_log2{kUnset};
// PC VR single-pass stereo (GT4_VR_EYE_RENDER=single_pass): how far, in native pixels, the right eye's copy of a scene vertex moves
// left of the left eye's when its depth word is the format's largest (the move is linear in the word, which is linear in 1 / d).
// The VR side sets it every headset frame: (320 / tan of the half view) * eye distance / kDepthWordScale. 0: not set.
inline std::atomic<float> sps_px_at_zmax{0.0f};
// CORE2 GPU recording on its own thread (core2_gpu_queue.hpp): kUnset = GT4_CORE2_THREADED decides, 0 off, 1 on. The PC VR F2
// menu's OPTIMIZATIONS section sets it; it takes effect at the next VBlank.
inline std::atomic<int> gpu_thread{kUnset};

}  // namespace hwgs::core2::tuning
