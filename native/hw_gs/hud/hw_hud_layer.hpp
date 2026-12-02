// MIT License. Copyright (c) 2026 João Alano and GT4Recomp contributors.
//
// TASK-135: puts the HUD on screen. Backend-internal: this header includes Vulkan. The panel is drawn on the CPU (hw_hud.hpp) into one
// staging buffer per frame slot, copied to an image, and blended over the finished picture in the top right corner of the window. The
// image only ever receives the rows that changed: the graph on every presentation, the text twice a second.
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../hw_gs_vulkan_loader.hpp"
#include "hw_hud.hpp"
#include "hw_hud_system.hpp"

namespace gt4::hw::hud {

class Layer {
public:
  // `slots`: the frame slots the backend records in turn; `window`: the HWND of the game's window.
  Layer(VkPhysicalDevice physical, VkDevice device, std::uint32_t slots, void *window, std::string gpu_name, std::string scale);
  ~Layer();
  Layer(const Layer &) = delete;
  Layer &operator=(const Layer &) = delete;

  // From whichever thread presents.
  void note_present();

  // PC VR: the live facts of a session with a headset (any thread; the text shows them at its next refresh). The first call adds the
  // two VR lines to the panel.
  void set_scale(std::string scale);
  void set_vr(std::uint32_t eye_width, std::uint32_t eye_height, bool screen, std::uint32_t asked_width, std::uint32_t asked_height,
              std::uint32_t refresh_hz);
  // PC VR: the same panel for the headset, drawn at its own text height (`font_pixels`, so it stays sharp whatever the window's size)
  // and handed to `sink` about 20 times a second while the HUD is shown: 0xAABBGGRR premultiplied pixels, row by row. Set before the
  // first record (the sink runs on the presenting thread).
  using PanelSink = std::function<void(const std::uint32_t *pixels, std::uint32_t width, std::uint32_t height)>;
  void set_panel_sink(PanelSink sink, int font_pixels);

  // Draws the HUD over `target`, which is in TRANSFER_DST_OPTIMAL before and after. Recorded outside a render pass. A failure turns
  // the HUD off for the session with a line in the log: the game goes on.
  void record(VkCommandBuffer cmd, std::uint32_t slot, VkImage target, VkFormat format, VkExtent2D extent);

  // The swapchain and the pictures are going; the device is idle.
  void targets_gone();

private:
  struct Target {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
  };
  struct Staging {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::uint32_t *mapped = nullptr;
  };

  bool ensure_resources(VkFormat format, VkExtent2D extent);
  bool create_pipeline(VkFormat format);
  bool create_panel_resources();
  void destroy_pipeline();
  void destroy_panel_resources();
  void destroy_targets();
  Target *target_for(VkImage image, VkExtent2D extent);
  bool memory_type(std::uint32_t bits, VkMemoryPropertyFlags wanted, std::uint32_t &chosen) const;
  double now_ms() const;

  VkPhysicalDevice physical_;
  VkDevice device_;
  std::uint32_t slots_;
  void *window_;
  SessionFacts facts_;

  std::mutex mutex_;  // times_, reading_ and facts_: the presenting thread, the sampler thread and the setters
  FrameTimes times_;
  SystemReading reading_;
  const std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
  std::unique_ptr<SystemSampler> sampler_;

  bool failed_ = false;
  std::unique_ptr<Canvas> canvas_;
  int font_pixels_ = 0;
  std::size_t canvas_line_count_ = 0;
  // The headset's copy (set_panel_sink): its own canvas, the text last drawn, and when it is next handed over.
  PanelSink panel_sink_;
  int sink_font_pixels_ = 0;
  std::unique_ptr<Canvas> sink_canvas_;
  std::size_t sink_line_count_ = 0;
  std::vector<Line> last_lines_;
  double next_sink_ms_ = 0.0;
  double next_text_ms_ = 0.0;
  std::vector<float> intervals_;
  bool image_ready_ = false;
  // What the panel costs the thread that presents, for the log every 1200 presentations (the game may end without destructors).
  double record_us_ = 0.0;
  std::uint64_t records_ = 0;

  VkFormat format_ = VK_FORMAT_UNDEFINED;
  VkRenderPass render_pass_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout_ = VK_NULL_HANDLE;
  VkPipeline pipeline_ = VK_NULL_HANDLE;
  VkSampler sampler_object_ = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set_ = VK_NULL_HANDLE;
  VkImage image_ = VK_NULL_HANDLE;
  VkDeviceMemory image_memory_ = VK_NULL_HANDLE;
  VkImageView image_view_ = VK_NULL_HANDLE;
  std::vector<Staging> staging_;
  std::vector<Target> targets_;
};

}  // namespace gt4::hw::hud
