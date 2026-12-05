/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/vulkan/vulkan_fsr3.h"

#include <atomic>

#include "xenia/base/logging.h"
#include "xenia/base/platform.h"

// AMD FidelityFX API declarations. The Vulkan backend descriptor lives in
// vk/ffx_api_vk.h, which pulls in <vulkan/vulkan.h> itself.
#include "ffx_api.h"
#include "ffx_upscale.h"
#include "ffx_framegeneration.h"
#include "vk/ffx_api_vk.h"
#include "vk/ffx_api_framegeneration_vk.h"

#if !XE_PLATFORM_WIN32

// The FidelityFX runtimes are loaded with the Win32 loader; on other platforms
// there is nothing to load, so the whole module compiles to a stub.

namespace xe {
namespace ui {
namespace vulkan {

VulkanFsr3::~VulkanFsr3() = default;
bool VulkanFsr3::ResolveEntryPoints() { return false; }
bool VulkanFsr3::LoadRuntime() { return false; }
bool VulkanFsr3::InitializeUpscaling(VkDevice, VkPhysicalDevice,
                                     PFN_vkGetDeviceProcAddr, uint32_t,
                                     uint32_t, uint32_t, uint32_t) {
  return false;
}
void VulkanFsr3::ShutdownUpscaling() {}
bool VulkanFsr3::InitializeFrameGeneration(
    VkDevice, VkPhysicalDevice, PFN_vkGetDeviceProcAddr, VkSwapchainKHR*,
    const void*, VkQueue, uint32_t, VkQueue, uint32_t) {
  return false;
}
void VulkanFsr3::ShutdownFrameGeneration() {}
bool VulkanFsr3::SetFrameGenerationEnabled(bool) { return false; }
bool VulkanFsr3::DispatchFrameGenerationPrepare(
    VkCommandBuffer, VkImage, VkImage, uint32_t, uint32_t, float, float, float,
    uint64_t, bool) {
  return false;
}
bool VulkanFsr3::DispatchUpscale(VkCommandBuffer, VkImage, VkImage, VkImage,
                                 VkImage, uint32_t, uint32_t, uint32_t,
                                 uint32_t, float, float, float, bool) {
  return false;
}
const char* VulkanFsr3::GetStatusText() const {
  return "FSR3 (Vulkan): unavailable on this platform";
}

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#else  // XE_PLATFORM_WIN32

namespace xe {
namespace ui {
namespace vulkan {

namespace {

constexpr const wchar_t* kLoaderLibraryName = L"amd_fidelityfx_loader_vk.dll";
constexpr const char* kLoaderDllName = "amd_fidelityfx_loader_vk.dll";

typedef ffxReturnCode_t (*PfnFfxCreateContext)(
    ffxContext*, ffxCreateContextDescHeader*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PfnFfxDestroyContext)(
    ffxContext*, const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PfnFfxConfigure)(ffxContext*,
                                           const ffxConfigureDescHeader*);
typedef ffxReturnCode_t (*PfnFfxQuery)(ffxContext*, ffxQueryDescHeader*);
typedef ffxReturnCode_t (*PfnFfxDispatch)(ffxContext*,
                                          const ffxDispatchDescHeader*);

// Process-wide state so the emulator UI can report the Vulkan backend's FSR3
// status the same way it reports the D3D12 one.
std::atomic<bool> g_vk_fsr3_runtime_loaded{false};
std::atomic<bool> g_vk_fsr3_active{false};

}  // namespace

VulkanFsr3::~VulkanFsr3() {
  ShutdownUpscaling();
  if (module_ != nullptr) {
    FreeLibrary(module_);
    module_ = nullptr;
  }
}

bool VulkanFsr3::ResolveEntryPoints() {
  if (module_ == nullptr) {
    return false;
  }
  functions_.create_context =
      reinterpret_cast<void*>(GetProcAddress(module_, "ffxCreateContext"));
  functions_.destroy_context =
      reinterpret_cast<void*>(GetProcAddress(module_, "ffxDestroyContext"));
  functions_.configure =
      reinterpret_cast<void*>(GetProcAddress(module_, "ffxConfigure"));
  functions_.query =
      reinterpret_cast<void*>(GetProcAddress(module_, "ffxQuery"));
  functions_.dispatch =
      reinterpret_cast<void*>(GetProcAddress(module_, "ffxDispatch"));
  return functions_.create_context && functions_.destroy_context &&
         functions_.configure && functions_.query && functions_.dispatch;
}

bool VulkanFsr3::LoadRuntime() {
  if (module_ != nullptr) {
    return true;
  }
  module_ = LoadLibraryW(kLoaderLibraryName);
  if (module_ == nullptr) {
    XELOGI(
        "FSR3 (Vulkan): {} not found next to the executable - FSR3 is "
        "unavailable on the Vulkan backend.",
        kLoaderDllName);
    availability_ = Availability::kUnavailable;
    return false;
  }
  if (!ResolveEntryPoints()) {
    XELOGE(
        "FSR3 (Vulkan): {} loaded but the ffx* entry points could not be "
        "resolved",
        kLoaderDllName);
    FreeLibrary(module_);
    module_ = nullptr;
    availability_ = Availability::kUnavailable;
    return false;
  }
  availability_ = Availability::kRuntimeLoaded;
  g_vk_fsr3_runtime_loaded.store(true, std::memory_order_relaxed);
  XELOGI("FSR3 (Vulkan): AMD FidelityFX runtime loaded");
  return true;
}

bool VulkanFsr3::InitializeUpscaling(VkDevice vulkan_device,
                                     VkPhysicalDevice physical_device,
                                     PFN_vkGetDeviceProcAddr device_proc_addr,
                                     uint32_t max_render_width,
                                     uint32_t max_render_height,
                                     uint32_t max_upscale_width,
                                     uint32_t max_upscale_height) {
  if (module_ == nullptr || vulkan_device == VK_NULL_HANDLE ||
      physical_device == VK_NULL_HANDLE) {
    return false;
  }
  if (upscale_context_ != nullptr &&
      upscale_max_render_width_ >= max_render_width &&
      upscale_max_render_height_ >= max_render_height &&
      upscale_max_upscale_width_ >= max_upscale_width &&
      upscale_max_upscale_height_ >= max_upscale_height) {
    return true;
  }
  ShutdownUpscaling();

  auto pfn_create =
      reinterpret_cast<PfnFfxCreateContext>(functions_.create_context);
  if (pfn_create == nullptr) {
    return false;
  }

  ffxCreateBackendVKDesc backend_desc = {};
  backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
  backend_desc.deviceContext.vkDevice = vulkan_device;
  backend_desc.deviceContext.vkPhysicalDevice = physical_device;
  backend_desc.deviceContext.vkDeviceProcAddr = device_proc_addr;

  ffxCreateContextDescUpscale upscale_desc = {};
  upscale_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  upscale_desc.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
  upscale_desc.maxRenderSize.width = max_render_width;
  upscale_desc.maxRenderSize.height = max_render_height;
  upscale_desc.maxUpscaleSize.width = max_upscale_width;
  upscale_desc.maxUpscaleSize.height = max_upscale_height;
  upscale_desc.fpMessage = nullptr;

  // The API version has to be declared since FSR SDK 2.1; see the D3D12 side.
  ffxCreateContextDescUpscaleVersion version_desc = {};
  version_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
  version_desc.version = FFX_UPSCALER_VERSION;
  version_desc.header.pNext = &backend_desc.header;
  upscale_desc.header.pNext = &version_desc.header;

  ffxContext context = nullptr;
  ffxReturnCode_t result = pfn_create(&context, &upscale_desc.header, nullptr);
  if (result != FFX_API_RETURN_OK || context == nullptr) {
    XELOGE("FSR3 (Vulkan): context creation failed (code {})",
           uint32_t(result));
    return false;
  }

  upscale_context_ = context;
  vulkan_device_ = vulkan_device;
  upscale_max_render_width_ = max_render_width;
  upscale_max_render_height_ = max_render_height;
  upscale_max_upscale_width_ = max_upscale_width;
  upscale_max_upscale_height_ = max_upscale_height;
  upscale_reset_pending_ = true;
  availability_ = Availability::kActive;
  g_vk_fsr3_active.store(true, std::memory_order_relaxed);
  XELOGI("FSR3 (Vulkan): upscaling context created");
  return true;
}

void VulkanFsr3::ShutdownUpscaling() {
  if (upscale_context_ == nullptr) {
    return;
  }
  auto pfn_destroy =
      reinterpret_cast<PfnFfxDestroyContext>(functions_.destroy_context);
  if (pfn_destroy != nullptr) {
    pfn_destroy(&upscale_context_, nullptr);
  }
  upscale_context_ = nullptr;
  vulkan_device_ = VK_NULL_HANDLE;
  if (availability_ == Availability::kActive) {
    availability_ = Availability::kRuntimeLoaded;
  }
  g_vk_fsr3_active.store(false, std::memory_order_relaxed);
}

bool VulkanFsr3::InitializeFrameGeneration(
    VkDevice vulkan_device, VkPhysicalDevice physical_device,
    PFN_vkGetDeviceProcAddr device_proc_addr, VkSwapchainKHR* swap_chain,
    const void* swap_chain_create_info, VkQueue game_queue,
    uint32_t game_queue_family, VkQueue present_queue,
    uint32_t present_queue_family) {
  if (module_ == nullptr || swap_chain == nullptr ||
      swap_chain_create_info == nullptr) {
    return false;
  }
  if (frame_generation_context_ != nullptr) {
    return true;
  }
  auto pfn_create =
      reinterpret_cast<PfnFfxCreateContext>(functions_.create_context);
  if (pfn_create == nullptr) {
    return false;
  }

  ffxCreateBackendVKDesc backend_desc = {};
  backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
  backend_desc.deviceContext.vkDevice = vulkan_device;
  backend_desc.deviceContext.vkPhysicalDevice = physical_device;
  backend_desc.deviceContext.vkDeviceProcAddr = device_proc_addr;

  ffxCreateContextDescFrameGenerationSwapChainVK swap_chain_desc = {};
  swap_chain_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FGSWAPCHAIN_VK;
  swap_chain_desc.physicalDevice = physical_device;
  swap_chain_desc.device = vulkan_device;
  swap_chain_desc.swapchain = swap_chain;
  swap_chain_desc.allocator = nullptr;
  swap_chain_desc.createInfo =
      *static_cast<const VkSwapchainCreateInfoKHR*>(swap_chain_create_info);
  swap_chain_desc.gameQueue.queue = game_queue;
  swap_chain_desc.gameQueue.familyIndex = game_queue_family;
  swap_chain_desc.gameQueue.submitFunc = nullptr;
  // Xenia has a single graphics/present queue, so the runtime gets the same one
  // for the roles it needs. It creates its own async compute queue internally
  // when supported.
  swap_chain_desc.asyncComputeQueue = swap_chain_desc.gameQueue;
  swap_chain_desc.presentQueue.queue = present_queue;
  swap_chain_desc.presentQueue.familyIndex = present_queue_family;
  swap_chain_desc.presentQueue.submitFunc = nullptr;
  swap_chain_desc.imageAcquireQueue = swap_chain_desc.presentQueue;

  ffxCreateContextDescFrameGenerationSwapChainVersionVK version_desc = {};
  version_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_VERSION_VK;
  version_desc.version = FFX_FRAMEGENERATION_SWAPCHAIN_VK_VERSION;
  version_desc.header.pNext = &backend_desc.header;
  swap_chain_desc.header.pNext = &version_desc.header;

  ffxContext swap_chain_context = nullptr;
  ffxReturnCode_t wrap_result =
      pfn_create(&swap_chain_context, &swap_chain_desc.header, nullptr);
  if (wrap_result != FFX_API_RETURN_OK || swap_chain_context == nullptr) {
    XELOGE("FSR3 (Vulkan): Failed to replace the swap chain for frame "
           "generation (code {})",
           uint32_t(wrap_result));
    return false;
  }

  // The frame generation context itself. Its size comes from the swap chain we
  // just created.
  ffxCreateContextDescFrameGeneration frame_generation_desc = {};
  frame_generation_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  frame_generation_desc.flags = 0;
  frame_generation_desc.displaySize.width =
      swap_chain_desc.createInfo.imageExtent.width;
  frame_generation_desc.displaySize.height =
      swap_chain_desc.createInfo.imageExtent.height;
  frame_generation_desc.maxRenderSize = frame_generation_desc.displaySize;
  frame_generation_desc.backBufferFormat =
      ffxApiGetSurfaceFormatVK(swap_chain_desc.createInfo.imageFormat);

  ffxCreateContextDescFrameGenerationVersion frame_generation_version = {};
  frame_generation_version.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
  frame_generation_version.version = FFX_FRAMEGENERATION_VERSION;
  frame_generation_version.header.pNext = &backend_desc.header;
  frame_generation_desc.header.pNext = &frame_generation_version.header;

  ffxContext frame_generation_context = nullptr;
  ffxReturnCode_t result = pfn_create(
      &frame_generation_context, &frame_generation_desc.header, nullptr);
  if (result != FFX_API_RETURN_OK || frame_generation_context == nullptr) {
    XELOGE("FSR3 (Vulkan): Failed to create the frame generation context "
           "(code {})",
           uint32_t(result));
    auto pfn_destroy =
        reinterpret_cast<PfnFfxDestroyContext>(functions_.destroy_context);
    if (pfn_destroy != nullptr) {
      pfn_destroy(&swap_chain_context, nullptr);
    }
    return false;
  }

  frame_generation_context_ = frame_generation_context;
  frame_generation_swap_chain_context_ = swap_chain_context;
  frame_generation_swap_chain_ = swap_chain;
  frame_generation_frame_id_ = 0;
  frame_generation_enabled_ = false;
  XELOGI("FSR3 (Vulkan): Frame generation context created");
  return true;
}

void VulkanFsr3::ShutdownFrameGeneration() {
  if (frame_generation_context_ == nullptr) {
    return;
  }
  if (frame_generation_enabled_) {
    SetFrameGenerationEnabled(false);
  }
  auto pfn_destroy =
      reinterpret_cast<PfnFfxDestroyContext>(functions_.destroy_context);
  if (pfn_destroy != nullptr) {
    pfn_destroy(&frame_generation_context_, nullptr);
    if (frame_generation_swap_chain_context_ != nullptr) {
      pfn_destroy(&frame_generation_swap_chain_context_, nullptr);
    }
  }
  frame_generation_context_ = nullptr;
  frame_generation_swap_chain_context_ = nullptr;
  frame_generation_swap_chain_ = nullptr;
  frame_generation_enabled_ = false;
  XELOGI("FSR3 (Vulkan): Frame generation context released");
}

bool VulkanFsr3::SetFrameGenerationEnabled(bool enabled) {
  if (frame_generation_context_ == nullptr ||
      frame_generation_swap_chain_ == nullptr) {
    return false;
  }
  auto pfn_configure =
      reinterpret_cast<PfnFfxConfigure>(functions_.configure);
  if (pfn_configure == nullptr) {
    return false;
  }
  ffxConfigureDescFrameGeneration configure_desc = {};
  configure_desc.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
  configure_desc.swapChain = *frame_generation_swap_chain_;
  configure_desc.presentCallback = nullptr;
  configure_desc.presentCallbackUserContext = nullptr;
  configure_desc.frameGenerationCallback = nullptr;
  configure_desc.frameGenerationCallbackUserContext = nullptr;
  configure_desc.frameGenerationEnabled = enabled;
  configure_desc.allowAsyncWorkloads = false;
  configure_desc.HUDLessColor = {};
  configure_desc.flags = 0;
  configure_desc.onlyPresentGenerated = false;
  configure_desc.generationRect.left = 0;
  configure_desc.generationRect.top = 0;
  configure_desc.generationRect.width = 0;
  configure_desc.generationRect.height = 0;
  configure_desc.frameID = frame_generation_frame_id_;

  ffxReturnCode_t result =
      pfn_configure(&frame_generation_context_, &configure_desc.header);
  if (result != FFX_API_RETURN_OK) {
    XELOGE("FSR3 (Vulkan): Failed to {} frame generation (code {})",
           enabled ? "enable" : "disable", uint32_t(result));
    return false;
  }
  frame_generation_enabled_ = enabled;
  return true;
}

bool VulkanFsr3::DispatchFrameGenerationPrepare(
    VkCommandBuffer command_buffer, VkImage depth, VkImage motion_vectors,
    uint32_t render_width, uint32_t render_height, float jitter_x,
    float jitter_y, float frame_time_ms, uint64_t frame_id, bool reset) {
  if (frame_generation_context_ == nullptr ||
      command_buffer == VK_NULL_HANDLE) {
    return false;
  }
  auto pfn_dispatch =
      reinterpret_cast<PfnFfxDispatch>(functions_.dispatch);
  if (pfn_dispatch == nullptr) {
    return false;
  }

  ffxDispatchDescFrameGenerationPrepareV2 prepare_desc = {};
  prepare_desc.header.type =
      FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
  prepare_desc.frameID = frame_id;
  prepare_desc.flags = 0;
  prepare_desc.commandList = command_buffer;
  prepare_desc.renderSize.width = render_width;
  prepare_desc.renderSize.height = render_height;
  prepare_desc.jitterOffset.x = jitter_x;
  prepare_desc.jitterOffset.y = jitter_y;
  prepare_desc.motionVectorScale.x = float(render_width);
  prepare_desc.motionVectorScale.y = float(render_height);
  prepare_desc.frameTimeDelta = frame_time_ms;
  prepare_desc.reset = reset;
  prepare_desc.cameraNear = 0.1f;
  prepare_desc.cameraFar = 1000.0f;
  prepare_desc.cameraFovAngleVertical = 0.785398163f;
  prepare_desc.viewSpaceToMetersFactor = 1.0f;
  prepare_desc.depth.resource = reinterpret_cast<void*>(depth);
  prepare_desc.depth.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
  prepare_desc.motionVectors.resource =
      reinterpret_cast<void*>(motion_vectors);
  prepare_desc.motionVectors.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;
  prepare_desc.cameraPosition[0] = 0.0f;
  prepare_desc.cameraPosition[1] = 0.0f;
  prepare_desc.cameraPosition[2] = 0.0f;
  prepare_desc.cameraUp[0] = 0.0f;
  prepare_desc.cameraUp[1] = 1.0f;
  prepare_desc.cameraUp[2] = 0.0f;
  prepare_desc.cameraRight[0] = 1.0f;
  prepare_desc.cameraRight[1] = 0.0f;
  prepare_desc.cameraRight[2] = 0.0f;
  prepare_desc.cameraForward[0] = 0.0f;
  prepare_desc.cameraForward[1] = 0.0f;
  prepare_desc.cameraForward[2] = 1.0f;

  ffxReturnCode_t result =
      pfn_dispatch(&frame_generation_context_, &prepare_desc.header);
  if (result != FFX_API_RETURN_OK) {
    XELOGE("FSR3 (Vulkan): Frame generation prepare failed (code {})",
           uint32_t(result));
    return false;
  }
  frame_generation_frame_id_ = frame_id + 1;
  return true;
}

bool VulkanFsr3::DispatchUpscale(
    VkCommandBuffer command_buffer, VkImage color, VkImage depth,
    VkImage motion_vectors, VkImage output, uint32_t render_width,
    uint32_t render_height, uint32_t upscale_width, uint32_t upscale_height,
    float jitter_x, float jitter_y, float frame_time_ms, bool reset) {
  if (upscale_context_ == nullptr || command_buffer == VK_NULL_HANDLE ||
      color == VK_NULL_HANDLE || output == VK_NULL_HANDLE) {
    return false;
  }
  auto pfn_dispatch =
      reinterpret_cast<PfnFfxDispatch>(functions_.dispatch);
  if (pfn_dispatch == nullptr) {
    return false;
  }

  // The Vulkan API takes FfxApiResource with an explicit description; the SDK
  // helper fills it in from the image's create info. Xenia's images are created
  // with known formats, so the descriptions are built from what the caller
  // passes rather than by querying (VkImage carries no introspectable state).
  FfxApiResource color_resource = {};
  color_resource.resource = reinterpret_cast<void*>(color);
  color_resource.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;

  FfxApiResource depth_resource = {};
  depth_resource.resource = reinterpret_cast<void*>(depth);
  depth_resource.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;

  FfxApiResource motion_resource = {};
  motion_resource.resource = reinterpret_cast<void*>(motion_vectors);
  motion_resource.state = FFX_API_RESOURCE_STATE_COMPUTE_READ;

  FfxApiResource output_resource = {};
  output_resource.resource = reinterpret_cast<void*>(output);
  output_resource.state = FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;

  ffxDispatchDescUpscale dispatch_desc = {};
  dispatch_desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
  dispatch_desc.commandList = command_buffer;
  dispatch_desc.color = color_resource;
  dispatch_desc.depth = depth_resource;
  dispatch_desc.motionVectors = motion_resource;
  dispatch_desc.exposure = {};
  dispatch_desc.reactive = {};
  dispatch_desc.transparencyAndComposition = {};
  dispatch_desc.output = output_resource;
  dispatch_desc.jitterOffset.x = jitter_x;
  dispatch_desc.jitterOffset.y = jitter_y;
  dispatch_desc.motionVectorScale.x = float(render_width);
  dispatch_desc.motionVectorScale.y = float(render_height);
  dispatch_desc.renderSize.width = render_width;
  dispatch_desc.renderSize.height = render_height;
  dispatch_desc.upscaleSize.width = upscale_width;
  dispatch_desc.upscaleSize.height = upscale_height;
  dispatch_desc.enableSharpening = true;
  dispatch_desc.sharpness = 0.2f;
  dispatch_desc.frameTimeDelta = frame_time_ms;
  dispatch_desc.preExposure = 1.0f;
  dispatch_desc.reset = reset || upscale_reset_pending_;
  dispatch_desc.cameraNear = 0.1f;
  dispatch_desc.cameraFar = 1000.0f;
  dispatch_desc.cameraFovAngleVertical = 0.785398163f;
  dispatch_desc.viewSpaceToMetersFactor = 1.0f;
  dispatch_desc.flags = 0;

  ffxReturnCode_t result =
      pfn_dispatch(&upscale_context_, &dispatch_desc.header);
  if (result != FFX_API_RETURN_OK) {
    XELOGE("FSR3 (Vulkan): upscale dispatch failed (code {})",
           uint32_t(result));
    return false;
  }
  upscale_reset_pending_ = false;
  return true;
}

const char* VulkanFsr3::GetStatusText() const {
  if (g_vk_fsr3_active.load(std::memory_order_relaxed)) {
    return "FSR3 (Vulkan): active";
  }
  if (g_vk_fsr3_runtime_loaded.load(std::memory_order_relaxed)) {
    return "FSR3 (Vulkan): runtime loaded, waiting for the first frame";
  }
  return "FSR3 (Vulkan): unavailable (runtime DLLs not found)";
}

}  // namespace vulkan
}  // namespace ui
}  // namespace xe

#endif  // XE_PLATFORM_WIN32
