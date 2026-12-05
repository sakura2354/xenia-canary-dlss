/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_VULKAN_VULKAN_FSR3_H_
#define XENIA_UI_VULKAN_VULKAN_FSR3_H_

#include <cstdint>

#include "xenia/base/platform.h"
#include "xenia/ui/fsr3_settings.h"

// The FSR3 runtime is loaded with the Win32 loader on Windows. On other
// platforms the module compiles to a stub.
#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif  // XE_PLATFORM_WIN32

#include "third_party/Vulkan-Headers/include/vulkan/vulkan.h"

// AMD FidelityFX Super Resolution 3 integration for the Vulkan backend.
//
// This mirrors the Direct3D 12 side (ui/d3d12/d3d12_fsr3.h): the runtime is
// loaded from AMD's redistributable DLLs next to the executable, every entry
// point is resolved dynamically, and the emulator behaves exactly as before
// when they are missing.
//
// The Vulkan runtime is a separate set of binaries - amd_fidelityfx_loader_vk.dll
// and amd_fidelityfx_upscaler_vk.dll - so a machine can have one backend
// supported and not the other.

namespace xe {
namespace ui {
namespace vulkan {

class VulkanFsr3 {
 public:
  enum class Availability {
    kUnavailable,
    kRuntimeLoaded,
    kActive,
  };

  VulkanFsr3() = default;
  ~VulkanFsr3();

  VulkanFsr3(const VulkanFsr3& fsr3) = delete;
  VulkanFsr3& operator=(const VulkanFsr3& fsr3) = delete;

  // Loads amd_fidelityfx_loader_vk.dll from next to the executable and resolves
  // the ffx* entry points. Safe to call repeatedly; the result is cached.
  bool LoadRuntime();
  bool is_runtime_loaded() const { return module_ != nullptr; }

  Availability availability() const { return availability_; }
  const char* GetStatusText() const;

  // Creates the upscaling context for the given Vulkan device. vulkan_device
  // and physical_device must stay valid for the lifetime of the context
  // (they belong to the emulator, so they do).
  bool InitializeUpscaling(VkDevice vulkan_device,
                           VkPhysicalDevice physical_device,
                           PFN_vkGetDeviceProcAddr device_proc_addr,
                           uint32_t max_render_width, uint32_t max_render_height,
                           uint32_t max_upscale_width,
                           uint32_t max_upscale_height);
  void ShutdownUpscaling();
  bool is_upscaling_ready() const { return upscale_context_ != nullptr; }

  // Records one FSR3 upscale. All images must be in a layout/state the runtime
  // expects; the caller is responsible for the transitions, exactly as on the
  // D3D12 side. depth and motion_vectors may be null, in which case the
  // runtime gets its neutral stand-ins.
  bool DispatchUpscale(VkCommandBuffer command_buffer, VkImage color,
                       VkImage depth, VkImage motion_vectors, VkImage output,
                       uint32_t render_width, uint32_t render_height,
                       uint32_t upscale_width, uint32_t upscale_height,
                       float jitter_x, float jitter_y, float frame_time_ms,
                       bool reset);

  void SetResetPending() { upscale_reset_pending_ = true; }

  // Frame generation. Vulkan does it by replacing the swap chain with the
  // runtime's own, which then intercepts present and injects interpolated
  // frames. create_info describes the swap chain Xenia wanted; on success
  // *swap_chain is replaced.
  bool InitializeFrameGeneration(
      VkDevice vulkan_device, VkPhysicalDevice physical_device,
      PFN_vkGetDeviceProcAddr device_proc_addr, VkSwapchainKHR* swap_chain,
      const void* swap_chain_create_info, VkQueue game_queue,
      uint32_t game_queue_family, VkQueue present_queue,
      uint32_t present_queue_family);
  void ShutdownFrameGeneration();
  bool is_frame_generation_ready() const {
    return frame_generation_context_ != nullptr;
  }
  bool SetFrameGenerationEnabled(bool enabled);
  bool DispatchFrameGenerationPrepare(VkCommandBuffer command_buffer,
                                      VkImage depth, VkImage motion_vectors,
                                      uint32_t render_width,
                                      uint32_t render_height, float jitter_x,
                                      float jitter_y, float frame_time_ms,
                                      uint64_t frame_id, bool reset);

 private:
  bool ResolveEntryPoints();

#if XE_PLATFORM_WIN32
  HMODULE module_ = nullptr;
#else
  void* module_ = nullptr;
#endif  // XE_PLATFORM_WIN32

  void* upscale_context_ = nullptr;
  VkDevice vulkan_device_ = VK_NULL_HANDLE;
  uint32_t upscale_max_render_width_ = 0;
  uint32_t upscale_max_render_height_ = 0;
  uint32_t upscale_max_upscale_width_ = 0;
  uint32_t upscale_max_upscale_height_ = 0;
  bool upscale_reset_pending_ = true;

  // Frame generation context and the swap chain it owns.
  void* frame_generation_context_ = nullptr;
  void* frame_generation_swap_chain_context_ = nullptr;
  VkSwapchainKHR* frame_generation_swap_chain_ = nullptr;
  uint64_t frame_generation_frame_id_ = 0;
  bool frame_generation_enabled_ = false;

  Availability availability_ = Availability::kUnavailable;

  struct Functions {
    void* create_context = nullptr;
    void* destroy_context = nullptr;
    void* configure = nullptr;
    void* query = nullptr;
    void* dispatch = nullptr;
  } functions_;
};

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_VULKAN_VULKAN_FSR3_H_
