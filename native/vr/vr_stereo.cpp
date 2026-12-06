#include "vr_stereo.hpp"

#include "vr_resample_spv.h"  // vr_resample.comp, likewise
#include "vr_stereo_spv.h"  // vr_stereo.comp compiled by glslangValidator (native/hw_gs/CMakeLists.txt)
#include "vr_window_spv.h"  // vr_window.comp, likewise

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace gt4::vr::stereo {

namespace {

constexpr std::uint32_t kSlots = kMaxSlots;  // kMaxSlots (vr_stereo.hpp) is the one number the callers size their rings by
// GT4_VR_TRACE=1: the scene depth words down the middle of the picture, read back a few frames later (rows 0.30 .. 0.885
// of the picture height), to measure how the GS depth relates to metres on the flat road (docs/VR.md).
constexpr std::uint32_t kProbeRows = 40;

struct OwnImage {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  std::uint32_t width = 0, height = 0;
};

struct Push {
  std::int32_t width, height, depth_width, depth_height;
  float z_max, strength;
  std::int32_t max_shift, has_near;
  std::int32_t near_width, near_height, near_clear, has_hud;
  std::int32_t hud_width, hud_height, debug, full_eyes;
  std::int32_t hud_out;
  float overlay_x0, overlay_y0, overlay_x1, overlay_y1;  // set_overlay's rectangle (0..1 of the picture; x1 <= x0: none)
  float overlay_squeeze;  // Parameters::overlay_squeeze
};
constexpr std::uint32_t kBindings = 12;

struct ResamplePush {
  std::int32_t width, height, eye_width, eye_height;
};

struct WindowPush {
  std::int32_t width, height, hud_width, hud_height;
  std::int32_t has_scene, draw_hud, pad0, pad1;
  float rows[12];  // three vec4 rows (xyz used)
};
constexpr std::uint32_t kWindowBindings = 5;

}  // namespace

struct Pass {
  VkDevice device = VK_NULL_HANDLE;
  VkPhysicalDevice physical = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool pool = VK_NULL_HANDLE;
  VkDescriptorSet sets[kSlots] = {};
  OwnImage depth[kSlots];
  // Scratch that record_eyes writes and copies into the swapchain target within the same command buffer, so nothing has to survive
  // until the slot's next show: one image for all slots, the shows run one after another on one queue (like hud_image).
  // Before 2026-12-03 each slot had its own eyes and resampled images: 8 x 73 MB at the 4x render scale.
  OwnImage eyes;  // both eyes side by side (2W x H)
  OwnImage resampled;  // the eyes at the runtime's per-eye size (record_eyes' eye_width x eye_height), when it differs
  OwnImage hud_image;  // the HUD on its own (W x H): one for all slots, the shows run one after another on one queue
  OwnImage near_colour_centre[kSlots], near_depth_centre[kSlots], near_colour[kSlots][2], near_depth[kSlots][2];  // [eye]: 0 left, 1 right
  bool near_written[kSlots] = {};
  OwnImage hud_pre[kSlots], hud_final[kSlots];
  bool hud_written[kSlots] = {};
  OwnImage hud_scene[kSlots];  // the display buffer before the HUD (record_hud_copy's `scene`), for the window's picture
  bool hud_scene_written[kSlots] = {};
  // The game window's picture (vr_window.comp, record_window): one image for all slots (each delivery is copied out by the window's
  // present before the next delivery's shader writes it, both on the rendering queue).
  VkDescriptorSetLayout window_set_layout = VK_NULL_HANDLE;
  VkPipelineLayout window_layout = VK_NULL_HANDLE;
  VkPipeline window_pipeline = VK_NULL_HANDLE;
  VkDescriptorPool window_pool = VK_NULL_HANDLE;
  VkDescriptorSet window_sets[kSlots] = {};  // one per slot, updated only while the slot's earlier deliveries are done
  OwnImage window_image;
  bool hud_layers[kSlots] = {};  // the slot's HUD images are the HUD layers (white, black), not the buffer before and after
  float overlay[kSlots][4] = {};  // set_overlay: the slot's picture part shown with the HUD (the rear-view mirror)
  bool depth_written[kSlots] = {};
  VkImage picture_of_view[kSlots] = {};  // the picture image `picture_views[slot]` was made for
  VkImageView picture_views[kSlots] = {};
  // 2026-12-03: eyes -> swapchain image in one compute pass (vr_resample.comp), through a UNORM storage view of the sRGB image.
  VkDescriptorSetLayout resample_set_layout = VK_NULL_HANDLE;
  VkPipelineLayout resample_layout = VK_NULL_HANDLE;
  VkPipeline resample_pipeline = VK_NULL_HANDLE;
  VkDescriptorPool resample_pool = VK_NULL_HANDLE;
  VkDescriptorSet resample_sets[kSlots] = {};  // one per slot, updated only while the slot's earlier submissions are done
  struct TargetView { VkImage image; VkImageView view; };
  std::vector<TargetView> target_views;  // per swapchain image, destroyed by forget_targets or destroy
  bool resample_failed_logged = false;
  std::vector<OwnImage> retired;  // replaced shared images (ensure_image), freed by free_retired or with the pass
  bool probe = false;
  VkBuffer probe_buffer[kSlots] = {};
  VkDeviceMemory probe_memory[kSlots] = {};
  std::uint32_t* probe_mapped[kSlots] = {};
  bool probe_filled[kSlots] = {};
  std::uint32_t probe_count = 0;
};

namespace {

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

void destroy_image(VkDevice device, OwnImage &image) {
  if (image.view) vkDestroyImageView(device, image.view, nullptr);
  if (image.image) vkDestroyImage(device, image.image, nullptr);
  if (image.memory) vkFreeMemory(device, image.memory, nullptr);
  image = OwnImage{};
}

// `shared`: the image serves every slot (hud_image). A slot's own images are replaced at once: before a slot's next delivery or
// show is recorded, its earlier ones have finished (deliver_picture and show_newest wait for both of the slot's fences), as the
// slot pictures themselves (vr_openxr.cpp ensure_slot). A shared one may still be read by another slot's show on its way, so it
// waits in `retired` until free_retired (the resolution change's pause, with the queues idle).
// Before 2026-11-27 every replaced image waited there until the game ended: with live resolution changes (and SteamVR nudging its
// per-eye size every second or so) each change left a whole set behind, 2.4 GB in a minute of one test, and the images of a
// 5x episode stayed in the card's memory after going back to 3x.
// Allocation failures used to be silent: the headset just dropped to the flat screen. First 5, then every 600th.
void log_no_memory(std::uint32_t width, std::uint32_t height, VkResult result) {
  static std::atomic<unsigned> count{0};
  const unsigned n = count.fetch_add(1);
  if (n < 5 || n % 600 == 0) {
    std::fprintf(stderr, "[vr] stereo pass: no video memory for a %u x %u image (VkResult %d); this picture goes on the flat screen\n",
                 static_cast<unsigned>(width), static_cast<unsigned>(height), static_cast<int>(result));
  }
}

bool ensure_image(Pass &p, OwnImage &image, std::uint32_t width, std::uint32_t height, VkFormat format,
                  VkImageUsageFlags usage, bool shared = false) {
  if (image.image && image.width == width && image.height == height) return true;
  if (image.image) {
    if (shared) {
      p.retired.push_back(image);
      if (p.retired.size() % 8 == 0) {
        std::fprintf(stderr, "[vr] stereo pass: %zu replaced shared image(s) wait for the next resolution change to be freed\n",
                     p.retired.size());
      }
    } else {
      destroy_image(p.device, image);
    }
  }
  image = OwnImage{};
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = format;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage = usage;
  VkResult result = vkCreateImage(p.device, &info, nullptr, &image.image);
  if (result != VK_SUCCESS) {
    image = OwnImage{};
    log_no_memory(width, height, result);
    return false;
  }
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(p.device, image.image, &req);
  VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  alloc.allocationSize = req.size;
  if (!memory_type(p.physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, alloc.memoryTypeIndex)) {
    destroy_image(p.device, image);
    log_no_memory(width, height, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    return false;
  }
  result = vkAllocateMemory(p.device, &alloc, nullptr, &image.memory);
  if (result != VK_SUCCESS) {
    destroy_image(p.device, image);
    log_no_memory(width, height, result);
    return false;
  }
  result = vkBindImageMemory(p.device, image.image, image.memory, 0);
  if (result != VK_SUCCESS) {
    destroy_image(p.device, image);
    log_no_memory(width, height, result);
    return false;
  }
  VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.image = image.image;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = format;
  view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  result = vkCreateImageView(p.device, &view, nullptr, &image.view);
  if (result != VK_SUCCESS) {
    destroy_image(p.device, image);
    log_no_memory(width, height, result);
    return false;
  }
  image.width = width;
  image.height = height;
  return true;
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
             VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

namespace {

// The resample pipeline and its per-slot sets. Failure only costs the optimisation (logged once).
void create_resample(Pass &p) {
  VkDescriptorSetLayoutBinding bindings[2] = {};
  for (std::uint32_t i = 0; i < 2; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = 2;
  set_info.pBindings = bindings;
  VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ResamplePush)};
  VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &range;
  VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  module_info.codeSize = sizeof(vr_resample_spv);
  module_info.pCode = vr_resample_spv;
  VkShaderModule module = VK_NULL_HANDLE;
  VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = kSlots;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  bool ok = vkCreateDescriptorSetLayout(p.device, &set_info, nullptr, &p.resample_set_layout) == VK_SUCCESS;
  layout_info.pSetLayouts = &p.resample_set_layout;
  ok = ok && vkCreatePipelineLayout(p.device, &layout_info, nullptr, &p.resample_layout) == VK_SUCCESS;
  ok = ok && vkCreateShaderModule(p.device, &module_info, nullptr, &module) == VK_SUCCESS;
  if (ok) {
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = module;
    pipeline.stage.pName = "main";
    pipeline.layout = p.resample_layout;
    ok = vkCreateComputePipelines(p.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &p.resample_pipeline) == VK_SUCCESS;
  }
  if (module) vkDestroyShaderModule(p.device, module, nullptr);
  ok = ok && vkCreateDescriptorPool(p.device, &pool_info, nullptr, &p.resample_pool) == VK_SUCCESS;
  if (ok) {
    VkDescriptorSetLayout layouts[kSlots];
    std::fill(std::begin(layouts), std::end(layouts), p.resample_set_layout);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = p.resample_pool;
    alloc.descriptorSetCount = kSlots;
    alloc.pSetLayouts = layouts;
    ok = vkAllocateDescriptorSets(p.device, &alloc, p.resample_sets) == VK_SUCCESS;
  }
  if (!ok) {
    std::fprintf(stderr, "[vr] eye resample pass could not be created; the eyes go through the blit and copy\n");
    if (p.resample_pipeline) vkDestroyPipeline(p.device, p.resample_pipeline, nullptr);
    p.resample_pipeline = VK_NULL_HANDLE;  // the pool, layouts stay for destroy()
  }
}

// The game window's pipeline and its per-slot sets. Failure only costs the window's own HUD (logged once).
void create_window(Pass &p) {
  VkDescriptorSetLayoutBinding bindings[kWindowBindings] = {};
  for (std::uint32_t i = 0; i < kWindowBindings; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = kWindowBindings;
  set_info.pBindings = bindings;
  VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(WindowPush)};
  VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &range;
  VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  module_info.codeSize = sizeof(vr_window_spv);
  module_info.pCode = vr_window_spv;
  VkShaderModule module = VK_NULL_HANDLE;
  VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kWindowBindings * kSlots};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = kSlots;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  bool ok = vkCreateDescriptorSetLayout(p.device, &set_info, nullptr, &p.window_set_layout) == VK_SUCCESS;
  layout_info.pSetLayouts = &p.window_set_layout;
  ok = ok && vkCreatePipelineLayout(p.device, &layout_info, nullptr, &p.window_layout) == VK_SUCCESS;
  ok = ok && vkCreateShaderModule(p.device, &module_info, nullptr, &module) == VK_SUCCESS;
  if (ok) {
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = module;
    pipeline.stage.pName = "main";
    pipeline.layout = p.window_layout;
    ok = vkCreateComputePipelines(p.device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &p.window_pipeline) == VK_SUCCESS;
  }
  if (module) vkDestroyShaderModule(p.device, module, nullptr);
  ok = ok && vkCreateDescriptorPool(p.device, &pool_info, nullptr, &p.window_pool) == VK_SUCCESS;
  if (ok) {
    VkDescriptorSetLayout layouts[kSlots];
    std::fill(std::begin(layouts), std::end(layouts), p.window_set_layout);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = p.window_pool;
    alloc.descriptorSetCount = kSlots;
    alloc.pSetLayouts = layouts;
    ok = vkAllocateDescriptorSets(p.device, &alloc, p.window_sets) == VK_SUCCESS;
  }
  if (!ok) {
    std::fprintf(stderr, "[vr] window HUD pass could not be created; the game window shows the HUD as the game drew it\n");
    if (p.window_pipeline) vkDestroyPipeline(p.device, p.window_pipeline, nullptr);
    p.window_pipeline = VK_NULL_HANDLE;  // the pool, layouts stay for destroy()
  }
}

// The slot picture's storage view (cached per slot, made again when the slot's image changed); VK_NULL_HANDLE when it cannot be made.
VkImageView picture_view(Pass &p, std::uint32_t slot, VkImage picture) {
  if (p.picture_of_view[slot] == picture && p.picture_views[slot] != VK_NULL_HANDLE) return p.picture_views[slot];
  if (p.picture_views[slot]) vkDestroyImageView(p.device, p.picture_views[slot], nullptr);
  VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.image = picture;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = VK_FORMAT_R8G8B8A8_UNORM;
  view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (vkCreateImageView(p.device, &view, nullptr, &p.picture_views[slot]) != VK_SUCCESS) {
    p.picture_views[slot] = VK_NULL_HANDLE;
    p.picture_of_view[slot] = VK_NULL_HANDLE;
    return VK_NULL_HANDLE;
  }
  p.picture_of_view[slot] = picture;
  return p.picture_views[slot];
}

// The UNORM storage view of a swapchain image (cached); VK_NULL_HANDLE when it cannot be made (the caller falls back).
VkImageView target_view(Pass &p, VkImage target) {
  for (const Pass::TargetView &v : p.target_views) {
    if (v.image == target) return v.view;
  }
  // The swapchain's usage may be wider than storage on the image's own format; this view only needs storage.
  VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
  usage.usage = VK_IMAGE_USAGE_STORAGE_BIT;
  VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view.pNext = &usage;
  view.image = target;
  view.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view.format = VK_FORMAT_R8G8B8A8_UNORM;
  view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkImageView made = VK_NULL_HANDLE;
  if (vkCreateImageView(p.device, &view, nullptr, &made) != VK_SUCCESS) return VK_NULL_HANDLE;
  p.target_views.push_back({target, made});
  return made;
}

}  // namespace

Pass *create(VkDevice device, VkPhysicalDevice physical) {
  auto *p = new Pass;
  p->device = device;
  p->physical = physical;
  VkDescriptorSetLayoutBinding bindings[kBindings] = {};
  for (std::uint32_t i = 0; i < kBindings; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = kBindings;
  set_info.pBindings = bindings;
  VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &range;
  VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  module_info.codeSize = sizeof(vr_stereo_spv);
  module_info.pCode = vr_stereo_spv;
  VkShaderModule module = VK_NULL_HANDLE;
  VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kBindings * kSlots};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = kSlots;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  bool ok = vkCreateDescriptorSetLayout(device, &set_info, nullptr, &p->set_layout) == VK_SUCCESS;
  layout_info.pSetLayouts = &p->set_layout;
  ok = ok && vkCreatePipelineLayout(device, &layout_info, nullptr, &p->layout) == VK_SUCCESS;
  ok = ok && vkCreateShaderModule(device, &module_info, nullptr, &module) == VK_SUCCESS;
  if (ok) {
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = module;
    pipeline.stage.pName = "main";
    pipeline.layout = p->layout;
    ok = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &p->pipeline) == VK_SUCCESS;
  }
  if (module) vkDestroyShaderModule(device, module, nullptr);
  ok = ok && vkCreateDescriptorPool(device, &pool_info, nullptr, &p->pool) == VK_SUCCESS;
  if (ok) {
    VkDescriptorSetLayout layouts[kSlots];
    std::fill(std::begin(layouts), std::end(layouts), p->set_layout);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = p->pool;
    alloc.descriptorSetCount = kSlots;
    alloc.pSetLayouts = layouts;
    ok = vkAllocateDescriptorSets(device, &alloc, p->sets) == VK_SUCCESS;
  }
  if (ok) create_resample(*p);  // optional: without it the callers' target_storage path falls back to the blit and copy
  if (ok) create_window(*p);    // optional: without it the game window shows the HUD as the game drew it
  if (!ok) {
    std::fprintf(stderr, "[vr] depth stereo pass could not be created; the cockpit stays mono\n");
    destroy(p);
    return nullptr;
  }
  if (const char *trace = std::getenv("GT4_VR_TRACE"); trace && *trace == '1') {
    p->probe = true;
    for (std::uint32_t i = 0; i < kSlots; ++i) {
      VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      buffer.size = kProbeRows * sizeof(std::uint32_t);
      buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      VkMemoryRequirements req{};
      VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      void *mapped = nullptr;
      if (vkCreateBuffer(device, &buffer, nullptr, &p->probe_buffer[i]) != VK_SUCCESS) { p->probe = false; break; }
      vkGetBufferMemoryRequirements(device, p->probe_buffer[i], &req);
      alloc.allocationSize = req.size;
      if (!memory_type(physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       alloc.memoryTypeIndex) ||
          vkAllocateMemory(device, &alloc, nullptr, &p->probe_memory[i]) != VK_SUCCESS ||
          vkBindBufferMemory(device, p->probe_buffer[i], p->probe_memory[i], 0) != VK_SUCCESS ||
          vkMapMemory(device, p->probe_memory[i], 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        p->probe = false;
        break;
      }
      p->probe_mapped[i] = static_cast<std::uint32_t *>(mapped);
    }
  }
  std::fprintf(stderr, "[vr] depth stereo pass ready\n");
  return p;
}

void destroy(Pass *p) {
  if (p == nullptr) return;
  for (OwnImage &image : p->retired) destroy_image(p->device, image);
  destroy_image(p->device, p->hud_image);
  destroy_image(p->device, p->eyes);
  destroy_image(p->device, p->resampled);
  destroy_image(p->device, p->window_image);
  for (std::uint32_t i = 0; i < kSlots; ++i) {
    destroy_image(p->device, p->hud_scene[i]);
    destroy_image(p->device, p->depth[i]);
    destroy_image(p->device, p->near_depth_centre[i]);
    destroy_image(p->device, p->near_colour_centre[i]);
    destroy_image(p->device, p->hud_pre[i]);
    destroy_image(p->device, p->hud_final[i]);
    for (int e = 0; e < 2; ++e) {
      destroy_image(p->device, p->near_colour[i][e]);
      destroy_image(p->device, p->near_depth[i][e]);
    }
    if (p->picture_views[i]) vkDestroyImageView(p->device, p->picture_views[i], nullptr);
  }
  for (std::uint32_t i = 0; i < kSlots; ++i) {
    if (p->probe_buffer[i]) vkDestroyBuffer(p->device, p->probe_buffer[i], nullptr);
    if (p->probe_memory[i]) vkFreeMemory(p->device, p->probe_memory[i], nullptr);
  }
  forget_targets(p);
  if (p->resample_pool) vkDestroyDescriptorPool(p->device, p->resample_pool, nullptr);
  if (p->resample_pipeline) vkDestroyPipeline(p->device, p->resample_pipeline, nullptr);
  if (p->resample_layout) vkDestroyPipelineLayout(p->device, p->resample_layout, nullptr);
  if (p->resample_set_layout) vkDestroyDescriptorSetLayout(p->device, p->resample_set_layout, nullptr);
  if (p->window_pool) vkDestroyDescriptorPool(p->device, p->window_pool, nullptr);
  if (p->window_pipeline) vkDestroyPipeline(p->device, p->window_pipeline, nullptr);
  if (p->window_layout) vkDestroyPipelineLayout(p->device, p->window_layout, nullptr);
  if (p->window_set_layout) vkDestroyDescriptorSetLayout(p->device, p->window_set_layout, nullptr);
  if (p->pool) vkDestroyDescriptorPool(p->device, p->pool, nullptr);
  if (p->pipeline) vkDestroyPipeline(p->device, p->pipeline, nullptr);
  if (p->layout) vkDestroyPipelineLayout(p->device, p->layout, nullptr);
  if (p->set_layout) vkDestroyDescriptorSetLayout(p->device, p->set_layout, nullptr);
  delete p;
}

bool record_depth_copy(Pass *p, VkCommandBuffer cmd, std::uint32_t slot, VkImage scene_depth, std::uint32_t width,
                       std::uint32_t height) {
  if (p == nullptr || slot >= kSlots) return false;
  p->depth_written[slot] = false;
  p->near_written[slot] = false;  // the near layers and the HUD are set again after the depth, when the frame has them
  p->hud_written[slot] = false;
  p->hud_scene_written[slot] = false;
  if (scene_depth == VK_NULL_HANDLE || width == 0 || height == 0) return false;
  OwnImage &target = p->depth[slot];
  if (!ensure_image(*p, target, width, height, VK_FORMAT_R32_UINT,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
    return false;
  }
  // The renderer's draws and fills wrote the depth target earlier on this queue.
  VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  written.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, nullptr,
                       0, nullptr);
  barrier(cmd, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  if (p->probe) {
    // The slot's earlier probe (a full ring of frames ago, long finished) is printed now, then overwritten.
    if (p->probe_filled[slot] && ++p->probe_count % 20 == 0) {
      std::fprintf(stderr, "[vr] depth probe (rows 0.300 step 0.015, centre column, words / 2^24):");
      for (std::uint32_t i = 0; i < kProbeRows; ++i) std::fprintf(stderr, " %.4f", p->probe_mapped[slot][i] / 16777215.0);
      std::fprintf(stderr, "\n");
    }
    VkBufferImageCopy rows[kProbeRows];
    for (std::uint32_t i = 0; i < kProbeRows; ++i) {
      rows[i] = {};
      rows[i].bufferOffset = i * sizeof(std::uint32_t);
      rows[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      rows[i].imageOffset = {static_cast<std::int32_t>(width / 2),
                             std::min(static_cast<std::int32_t>(height) - 1,
                                      static_cast<std::int32_t>((0.30 + 0.015 * i) * static_cast<double>(height)))};
      rows[i].imageExtent = {1, 1, 1};
    }
    vkCmdCopyImageToBuffer(cmd, scene_depth, VK_IMAGE_LAYOUT_GENERAL, p->probe_buffer[slot], kProbeRows, rows);
    p->probe_filled[slot] = true;
  }
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {width, height, 1};
  vkCmdCopyImage(cmd, scene_depth, VK_IMAGE_LAYOUT_GENERAL, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  barrier(cmd, target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  p->depth_written[slot] = true;
  return true;
}

void set_overlay(Pass *p, std::uint32_t slot, const float rect[4]) {
  if (p == nullptr || slot >= kSlots) return;
  for (int i = 0; i < 4; ++i) p->overlay[slot][i] = rect != nullptr ? std::clamp(rect[i], 0.0f, 1.0f) : 0.0f;
}

bool record_hud_copy(Pass *p, VkCommandBuffer cmd, std::uint32_t slot, std::uint32_t width, std::uint32_t height, VkImage pre,
                     VkImage final_image, bool layers, VkImage scene) {
  if (p == nullptr || slot >= kSlots || width == 0 || height == 0) return false;
  p->hud_written[slot] = false;
  p->hud_scene_written[slot] = false;
  p->hud_layers[slot] = layers;
  struct Copy { VkImage from; OwnImage *to; };
  const bool with_scene = layers && scene != VK_NULL_HANDLE;
  const Copy copies[3] = {{pre, &p->hud_pre[slot]}, {final_image, &p->hud_final[slot]}, {scene, &p->hud_scene[slot]}};
  const int count = with_scene ? 3 : 2;
  for (int i = 0; i < count; ++i) {
    if (!ensure_image(*p, *copies[i].to, width, height, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
      return false;
    }
  }
  VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  written.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, nullptr, 0,
                       nullptr);
  for (int i = 0; i < count; ++i) {
    const Copy &copy = copies[i];
    barrier(cmd, copy.to->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {width, height, 1};
    vkCmdCopyImage(cmd, copy.from, VK_IMAGE_LAYOUT_GENERAL, copy.to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(cmd, copy.to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }
  p->hud_written[slot] = true;
  p->hud_scene_written[slot] = with_scene;
  return true;
}

VkImage record_window(Pass *p, VkCommandBuffer cmd, std::uint32_t slot, VkImage picture, std::uint32_t width, std::uint32_t height,
                      bool draw_hud, const float to_hud[9]) {
  if (p == nullptr || slot >= kSlots || picture == VK_NULL_HANDLE || width == 0 || height == 0) return VK_NULL_HANDLE;
  if (p->window_pipeline == VK_NULL_HANDLE || !p->hud_written[slot] || !p->hud_layers[slot] || !p->hud_scene_written[slot]) {
    return VK_NULL_HANDLE;
  }
  // Shared by the slots: a size change retires the old image (a present's copy may still be on its way).
  if (!ensure_image(*p, p->window_image, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true)) {
    return VK_NULL_HANDLE;
  }
  const VkImageView picture_storage = picture_view(*p, slot, picture);
  if (picture_storage == VK_NULL_HANDLE) return VK_NULL_HANDLE;
  VkDescriptorImageInfo images[kWindowBindings] = {{VK_NULL_HANDLE, picture_storage, VK_IMAGE_LAYOUT_GENERAL},
                                                   {VK_NULL_HANDLE, p->hud_pre[slot].view, VK_IMAGE_LAYOUT_GENERAL},
                                                   {VK_NULL_HANDLE, p->hud_final[slot].view, VK_IMAGE_LAYOUT_GENERAL},
                                                   {VK_NULL_HANDLE, p->hud_scene[slot].view, VK_IMAGE_LAYOUT_GENERAL},
                                                   {VK_NULL_HANDLE, p->window_image.view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet writes[kWindowBindings] = {};
  for (std::uint32_t i = 0; i < kWindowBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = p->window_sets[slot];
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[i].pImageInfo = &images[i];
  }
  vkUpdateDescriptorSets(p->device, kWindowBindings, writes, 0, nullptr);
  barrier(cmd, picture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  // The window's present copied the previous delivery's picture out of it (an earlier submission on this queue): write after read.
  barrier(cmd, p->window_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
          VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->window_pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->window_layout, 0, 1, &p->window_sets[slot], 0, nullptr);
  WindowPush push{};
  push.width = static_cast<std::int32_t>(width);
  push.height = static_cast<std::int32_t>(height);
  push.hud_width = static_cast<std::int32_t>(p->hud_pre[slot].width);
  push.hud_height = static_cast<std::int32_t>(p->hud_pre[slot].height);
  push.has_scene = 1;
  push.draw_hud = draw_hud ? 1 : 0;
  for (int r = 0; r < 3; ++r) {
    for (int k = 0; k < 3; ++k) push.rows[4 * r + k] = to_hud != nullptr ? to_hud[3 * r + k] : 0.0f;
  }
  vkCmdPushConstants(cmd, p->window_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
  vkCmdDispatch(cmd, (width + 7) / 8, (height + 7) / 8, 1);
  barrier(cmd, p->window_image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  // The picture back to the layout the slot copy leaves it in (the show's eye pass expects it).
  barrier(cmd, picture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  return p->window_image.image;
}

bool record_near_copy(Pass *p, VkCommandBuffer cmd, std::uint32_t slot, std::uint32_t width, std::uint32_t height,
                      const VkImage colour[3], const VkImage depth[3]) {
  if (p == nullptr || slot >= kSlots) return false;
  p->near_written[slot] = false;
  if (width == 0 || height == 0) return false;
  for (int i = 0; i < 3; ++i) {
    if (depth[i] == VK_NULL_HANDLE || colour[i] == VK_NULL_HANDLE) return false;
  }
  struct Copy { VkImage from; OwnImage *to; };
  const Copy copies[6] = {{colour[0], &p->near_colour_centre[slot]}, {depth[0], &p->near_depth_centre[slot]}, {colour[1], &p->near_colour[slot][0]}, {depth[1], &p->near_depth[slot][0]},
                          {colour[2], &p->near_colour[slot][1]}, {depth[2], &p->near_depth[slot][1]}};
  for (const Copy &copy : copies) {
    if (!ensure_image(*p, *copy.to, width, height, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
      return false;
    }
  }
  VkMemoryBarrier written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
  written.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &written, 0, nullptr, 0,
                       nullptr);
  for (const Copy &copy : copies) {
    barrier(cmd, copy.to->image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {width, height, 1};
    vkCmdCopyImage(cmd, copy.from, VK_IMAGE_LAYOUT_GENERAL, copy.to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(cmd, copy.to->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }
  p->near_written[slot] = true;
  return true;
}

void forget_targets(Pass *p) {
  if (p == nullptr) return;
  for (const Pass::TargetView &v : p->target_views) vkDestroyImageView(p->device, v.view, nullptr);
  p->target_views.clear();
}

std::size_t free_retired(Pass *p) {
  if (p == nullptr) return 0;
  const std::size_t count = p->retired.size();
  for (OwnImage &image : p->retired) destroy_image(p->device, image);
  p->retired.clear();
  return count;
}

void forget_picture(Pass *p, std::uint32_t slot) {
  if (p == nullptr || slot >= kSlots) return;
  if (p->picture_views[slot]) vkDestroyImageView(p->device, p->picture_views[slot], nullptr);
  p->picture_views[slot] = VK_NULL_HANDLE;
  p->picture_of_view[slot] = VK_NULL_HANDLE;
}

bool record_eyes(Pass *p, VkCommandBuffer cmd, std::uint32_t slot, VkImage picture, std::uint32_t width,
                 std::uint32_t height, VkImage target, const Parameters &parameters, VkImage hud_target, bool *hud_written,
                 std::uint32_t eye_width, std::uint32_t eye_height) {
  if (eye_width == 0 || eye_height == 0) {
    eye_width = width;
    eye_height = height;
  }
  const bool resample = eye_width != width || eye_height != height;
  if (hud_written != nullptr) *hud_written = false;
  if (p == nullptr || slot >= kSlots || !p->depth_written[slot]) return false;
  // Shared by the slots (see Pass::eyes): a size change retires the old image, a previous show may still be reading it.
  OwnImage &eyes = p->eyes;
  if (!ensure_image(*p, eyes, 2 * width, height, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true) ||
      !ensure_image(*p, p->hud_image, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, true)) {
    return false;
  }
  if (picture_view(*p, slot, picture) == VK_NULL_HANDLE) return false;
  const bool has_near = p->near_written[slot];
  const bool has_hud = p->hud_written[slot];
  const VkImageView none = p->depth[slot].view;  // bound for the near bindings when the frame has no near layers
  VkDescriptorImageInfo images[kBindings] = {{VK_NULL_HANDLE, p->picture_views[slot], VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, p->depth[slot].view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, eyes.view, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_depth_centre[slot].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_colour[slot][0].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_depth[slot][0].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_colour[slot][1].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_depth[slot][1].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_hud ? p->hud_pre[slot].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_hud ? p->hud_final[slot].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, has_near ? p->near_colour_centre[slot].view : none, VK_IMAGE_LAYOUT_GENERAL},
                                             {VK_NULL_HANDLE, p->hud_image.view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet writes[kBindings] = {};
  for (std::uint32_t i = 0; i < kBindings; ++i) {
    writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[i].dstSet = p->sets[slot];
    writes[i].dstBinding = i;
    writes[i].descriptorCount = 1;
    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[i].pImageInfo = &images[i];
  }
  vkUpdateDescriptorSets(p->device, kBindings, writes, 0, nullptr);

  // The rear-view mirror (set_overlay) is read from the picture itself, which holds it as the game drew it.
  float overlay[4] = {p->overlay[slot][0], p->overlay[slot][1], p->overlay[slot][2], p->overlay[slot][3]};
  barrier(cmd, picture, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  // The eyes image is shared by the slots too: the previous show's copy/blit out of it (an earlier submission on this queue) must
  // have read it before the shader overwrites it. Only an execution dependency is needed (write after read), kept explicit like
  // the HUD image's below. The old contents are discarded, hence UNDEFINED.
  barrier(cmd, eyes.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
          VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  // The HUD image is shared by the slots: the previous show's copy out of it (an earlier submission) comes first.
  barrier(cmd, p->hud_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
          VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->sets[slot], 0, nullptr);
  const Push push{static_cast<std::int32_t>(width), static_cast<std::int32_t>(height),
                  static_cast<std::int32_t>(p->depth[slot].width), static_cast<std::int32_t>(p->depth[slot].height),
                  parameters.z_max, parameters.strength,
                  std::max(1, static_cast<std::int32_t>(std::lround(parameters.max_shift_fraction * static_cast<float>(width)))), has_near ? 1 : 0,
                  has_near ? static_cast<std::int32_t>(p->near_depth_centre[slot].width) : 0,
                  has_near ? static_cast<std::int32_t>(p->near_depth_centre[slot].height) : 0, parameters.near_clear_word,
                  has_hud ? (p->hud_layers[slot] ? 2 : 1) : 0, has_hud ? static_cast<std::int32_t>(p->hud_pre[slot].width) : 0,
                  has_hud ? static_cast<std::int32_t>(p->hud_pre[slot].height) : 0, parameters.debug, parameters.full_eyes,
                  parameters.hud_out, overlay[0], overlay[1], overlay[2], overlay[3], parameters.hud_out != 0 ? parameters.overlay_squeeze : 1.0f};
  vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
  vkCmdDispatch(cmd, (2 * width + 63) / 64, height, 1);
  // One compute pass from the eyes into the swapchain image (2026-12-03), when the caller made the swapchain storage-capable and
  // the size differs (at the same size the plain copy below is as cheap). Any failure here falls back to the blit and copy.
  bool resampled_direct = false;
  if (resample && parameters.target_storage != 0 && p->resample_pipeline != VK_NULL_HANDLE) {
    const VkImageView target_storage = target_view(*p, target);
    if (target_storage == VK_NULL_HANDLE) {
      if (!p->resample_failed_logged) {
        p->resample_failed_logged = true;
        std::fprintf(stderr, "[vr] eye resample: no UNORM storage view of the swapchain image; using the blit and copy\n");
      }
    } else {
      // The set is this slot's own, and the slot's earlier submissions have finished (as for p->sets[slot]).
      VkDescriptorImageInfo infos[2] = {{VK_NULL_HANDLE, eyes.view, VK_IMAGE_LAYOUT_GENERAL},
                                        {VK_NULL_HANDLE, target_storage, VK_IMAGE_LAYOUT_GENERAL}};
      VkWriteDescriptorSet resample_writes[2] = {};
      for (std::uint32_t i = 0; i < 2; ++i) {
        resample_writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        resample_writes[i].dstSet = p->resample_sets[slot];
        resample_writes[i].dstBinding = i;
        resample_writes[i].descriptorCount = 1;
        resample_writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        resample_writes[i].pImageInfo = &infos[i];
      }
      vkUpdateDescriptorSets(p->device, 2, resample_writes, 0, nullptr);
      // The eyes stay in GENERAL: the stereo shader's writes must be visible to this pass's reads. The target's old contents are
      // discarded (UNDEFINED); the previous use of the image was handed back to the runtime, so nothing of ours still reads it.
      VkMemoryBarrier eyes_written{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      eyes_written.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      eyes_written.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &eyes_written, 0,
                           nullptr, 0, nullptr);
      barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->resample_pipeline);
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->resample_layout, 0, 1, &p->resample_sets[slot], 0, nullptr);
      const ResamplePush rp{static_cast<std::int32_t>(width), static_cast<std::int32_t>(height),
                            static_cast<std::int32_t>(eye_width), static_cast<std::int32_t>(eye_height)};
      vkCmdPushConstants(cmd, p->resample_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof rp, &rp);
      vkCmdDispatch(cmd, (2 * eye_width + 7) / 8, (eye_height + 7) / 8, 1);
      barrier(cmd, target, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT, 0,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
      // The next show's stereo shader overwrites the eyes: it waits for this pass's reads (its own barrier names the transfer
      // stage only, so make the compute-read to compute-write dependency explicit here).
      VkMemoryBarrier eyes_read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      eyes_read.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
      eyes_read.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &eyes_read, 0,
                           nullptr, 0, nullptr);
      resampled_direct = true;
    }
  }
  if (!resampled_direct) {
  barrier(cmd, eyes.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  barrier(cmd, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkImage source = eyes.image;
  if (resample) {
    // Each eye resampled to the runtime's per-eye size in an RGBA8 image of our own (the bytes stay as drawn: a blit straight into
    // the sRGB swapchain would encode them again), then copied byte for byte like the unscaled eyes.
    // Shared by the slots like the eyes: the previous show's copy out of it is an earlier submission on this queue, so the barrier
    // waits for that transfer read (write after read) instead of starting from TOP_OF_PIPE.
    OwnImage &scaled = p->resampled;
    if (!ensure_image(*p, scaled, 2 * eye_width, eye_height, VK_FORMAT_R8G8B8A8_UNORM,
                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, true)) {
      return false;
    }
    barrier(cmd, scaled.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageBlit blits[2] = {};
    for (std::uint32_t e = 0; e < 2; ++e) {
      blits[e].srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blits[e].srcOffsets[0] = {static_cast<std::int32_t>(e * width), 0, 0};
      blits[e].srcOffsets[1] = {static_cast<std::int32_t>((e + 1) * width), static_cast<std::int32_t>(height), 1};
      blits[e].dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blits[e].dstOffsets[0] = {static_cast<std::int32_t>(e * eye_width), 0, 0};
      blits[e].dstOffsets[1] = {static_cast<std::int32_t>((e + 1) * eye_width), static_cast<std::int32_t>(eye_height), 1};
    }
    vkCmdBlitImage(cmd, eyes.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scaled.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, blits,
                   VK_FILTER_LINEAR);
    barrier(cmd, scaled.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    source = scaled.image;
  }
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {2 * eye_width, eye_height, 1};
  vkCmdCopyImage(cmd, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                 &region);
  barrier(cmd, target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  }  // !resampled_direct
  if (parameters.hud_out != 0 && hud_target != VK_NULL_HANDLE) {
    barrier(cmd, p->hud_image.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(cmd, hud_target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy hud_region{};
    hud_region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    hud_region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    hud_region.extent = {width, height, 1};
    vkCmdCopyImage(cmd, p->hud_image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hud_target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &hud_region);
    barrier(cmd, hud_target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    if (hud_written != nullptr) *hud_written = p->hud_written[slot];
  }
  // The picture back to the layout the slot copy leaves it in.
  barrier(cmd, picture, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  return true;
}

}  // namespace gt4::vr::stereo
