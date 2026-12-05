/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/d3d12/d3d12_fsr3.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>

#include "xenia/base/logging.h"

// The AMD FidelityFX API declarations.
#include "ffx_api.h"
#include "ffx_framegeneration.h"
#include "ffx_upscale.h"
#include "dx12/ffx_api_dx12.h"
#include "dx12/ffx_api_framegeneration_dx12.h"

namespace xe {
namespace ui {
namespace d3d12 {

namespace {

// The loader DLL re-exports everything the effects need; the upscaler and
// frame generation DLLs are loaded by it on demand.
constexpr const wchar_t* kLoaderLibraryName = L"amd_fidelityfx_loader_dx12.dll";

constexpr const char* kLoaderDllName = "amd_fidelityfx_loader_dx12.dll";

typedef ffxReturnCode_t (*PfnFfxCreateContext)(ffxContext*,
                                               ffxCreateContextDescHeader*,
                                               const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PfnFfxDestroyContext)(ffxContext*,
                                                const ffxAllocationCallbacks*);
typedef ffxReturnCode_t (*PfnFfxConfigure)(ffxContext*,
                                           const ffxConfigureDescHeader*);
typedef ffxReturnCode_t (*PfnFfxQuery)(ffxContext*, ffxQueryDescHeader*);
typedef ffxReturnCode_t (*PfnFfxDispatch)(ffxContext*,
                                          const ffxDispatchDescHeader*);

}  // namespace

D3D12Fsr3::D3D12Fsr3() = default;

D3D12Fsr3::~D3D12Fsr3() {
  if (module_ != nullptr) {
    FreeLibrary(module_);
    module_ = nullptr;
  }
}

bool D3D12Fsr3::ResolveEntryPoints() {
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

bool D3D12Fsr3::LoadRuntime() {
  if (module_ != nullptr) {
    return true;
  }

  // Loaded from the executable directory (the default DLL search order also
  // covers it, but being explicit keeps behaviour predictable when the working
  // directory is somewhere else).
  module_ = LoadLibraryW(kLoaderLibraryName);
  if (module_ == nullptr) {
    XELOGI(
        "FSR3: {} not found next to the executable - FSR3 is unavailable. "
        "Place the AMD FidelityFX runtime DLLs alongside xenia_canary.exe to "
        "enable it.",
        kLoaderDllName);
    availability_ = Availability::kUnavailable;
    SetFsr3GlobalState(Fsr3GlobalState::kUnavailable);
    return false;
  }

  if (!ResolveEntryPoints()) {
    XELOGE("FSR3: {} loaded but the ffx* entry points could not be resolved",
           kLoaderDllName);
    FreeLibrary(module_);
    module_ = nullptr;
    availability_ = Availability::kUnavailable;
    return false;
  }

  // The loader itself reports its version; the effect DLLs are resolved by it
  // on first context creation.
  {
    auto pfn_query = reinterpret_cast<PfnFfxQuery>(functions_.query);
    ffxQueryGetProviderVersion version_query = {};
    version_query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    version_query.versionId = 0;
    if (pfn_query(nullptr, &version_query.header) == FFX_API_RETURN_OK &&
        version_query.versionName != nullptr) {
      loader_version_ = version_query.versionName;
    }
  }

  // The runtime being present is not the same thing as the effects being
  // usable - the adapter still has to satisfy FSR's requirements (typed UAV
  // load, R16G16B16A16_UNORM). Those are checked where the device is known.
  availability_ = Availability::kScaffoldOnly;
  SetFsr3GlobalState(Fsr3GlobalState::kRuntimeOnly);

  if (!loader_version_.empty()) {
    XELOGI("FSR3: AMD FidelityFX runtime loaded ({})", loader_version_);
  } else {
    XELOGI("FSR3: AMD FidelityFX runtime loaded");
  }
  return true;
}

bool D3D12Fsr3::IsUpscalingSupported() {
  // Reported as supported purely on the presence of the loader entry points;
  // an actual context creation is the only authoritative check, and that needs
  // a device, so it happens in the presenter.
  return module_ != nullptr;
}

bool D3D12Fsr3::IsFrameGenerationSupported() { return module_ != nullptr; }

bool D3D12Fsr3::InitializeUpscaling(ID3D12Device* device,
                                    uint32_t max_render_width,
                                    uint32_t max_render_height,
                                    uint32_t max_upscale_width,
                                    uint32_t max_upscale_height) {
  if (module_ == nullptr || device == nullptr) {
    return false;
  }
  if (upscale_context_ != nullptr && upscale_max_render_width_ >= max_render_width &&
      upscale_max_render_height_ >= max_render_height &&
      upscale_max_upscale_width_ >= max_upscale_width &&
      upscale_max_upscale_height_ >= max_upscale_height) {
    return true;
  }
  ShutdownUpscaling();

  auto pfn_create = reinterpret_cast<PfnFfxCreateContext>(functions_.create_context);
  if (pfn_create == nullptr) {
    return false;
  }

  ffxCreateBackendDX12Desc backend_desc = {};
  backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend_desc.device = device;

  ffxCreateContextDescUpscale upscale_desc = {};
  upscale_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  // Linear-space blending is done by Xenia before the guest output, so the
  // colour reaching this stage is already perceptual; depth is 0...1 forward.
  upscale_desc.flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
  upscale_desc.maxRenderSize.width = max_render_width;
  upscale_desc.maxRenderSize.height = max_render_height;
  upscale_desc.maxUpscaleSize.width = max_upscale_width;
  upscale_desc.maxUpscaleSize.height = max_upscale_height;
  upscale_desc.fpMessage = nullptr;

  // Since FSR SDK 2.1 the API version has to be declared explicitly; without
  // this the runtime refuses to create the context, which is why the state used
  // to stay at "runtime loaded" forever. Chain: upscale -> version -> backend.
  ffxCreateContextDescUpscaleVersion version_desc = {};
  version_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
  version_desc.version = FFX_UPSCALER_VERSION;
  version_desc.header.pNext = &backend_desc.header;

  upscale_desc.header.pNext = &version_desc.header;

  ffxContext context = nullptr;
  ffxReturnCode_t result = pfn_create(&context, &upscale_desc.header, nullptr);
  if (result != FFX_API_RETURN_OK || context == nullptr) {
    XELOGE("FSR3: Failed to create the upscaling context (code {})",
           uint32_t(result));
    return false;
  }

  upscale_context_ = context;
  device_ = device;
  upscale_max_render_width_ = max_render_width;
  upscale_max_render_height_ = max_render_height;
  upscale_max_upscale_width_ = max_upscale_width;
  upscale_max_upscale_height_ = max_upscale_height;
  upscale_reset_pending_ = true;
  upscale_dispatch_failed_ = false;
  availability_ = Availability::kUpscalingAvailable;
  SetFsr3GlobalState(Fsr3GlobalState::kActive);
  XELOGI("FSR3: Upscaling context created ({})", GetStatusText());
  return true;
}

void D3D12Fsr3::ResetAuxiliaryTextures() {
  dummy_depth_.Reset();
  dummy_depth_width_ = 0;
  dummy_depth_height_ = 0;
  dummy_motion_vectors_.Reset();
  dummy_motion_vectors_width_ = 0;
  dummy_motion_vectors_height_ = 0;
}

ID3D12Resource* D3D12Fsr3::GetDummyDepth(
    ID3D12GraphicsCommandList* command_list, uint32_t width, uint32_t height) {
  // Stand-in depth for when the caller has none. The runtime only samples it
  // for disocclusion heuristics, so a cleared R32_FLOAT texture is enough.
  if (dummy_depth_ && dummy_depth_width_ >= width &&
      dummy_depth_height_ >= height) {
    return dummy_depth_.Get();
  }
  dummy_depth_.Reset();

  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_R32_FLOAT;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_NONE;

  D3D12_HEAP_PROPERTIES heap = {};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = 1;
  heap.VisibleNodeMask = 1;

  D3D12_CLEAR_VALUE clear = {};
  clear.Format = DXGI_FORMAT_R32_FLOAT;
  clear.DepthStencil.Depth = 1.0f;

  if (FAILED(device_->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COMMON, &clear,
          IID_PPV_ARGS(&dummy_depth_)))) {
    XELOGE("FSR3: Failed to create the stand-in depth texture");
    return nullptr;
  }
  dummy_depth_width_ = width;
  dummy_depth_height_ = height;

  if (command_list != nullptr) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = dummy_depth_.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    command_list->ResourceBarrier(1, &barrier);
  }
  return dummy_depth_.Get();
}

ID3D12Resource* D3D12Fsr3::GetDummyMotionVectors(
    ID3D12GraphicsCommandList* command_list, uint32_t width, uint32_t height) {
  // Zero motion: the temporal pass still accumulates jittered history, which
  // is what an upscaler without motion vectors can legitimately do.
  if (dummy_motion_vectors_ && dummy_motion_vectors_width_ >= width &&
      dummy_motion_vectors_height_ >= height) {
    return dummy_motion_vectors_.Get();
  }
  dummy_motion_vectors_.Reset();

  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = width;
  desc.Height = height;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_R16G16_FLOAT;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_NONE;

  D3D12_HEAP_PROPERTIES heap = {};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  heap.CreationNodeMask = 1;
  heap.VisibleNodeMask = 1;

  if (FAILED(device_->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COMMON, nullptr,
          IID_PPV_ARGS(&dummy_motion_vectors_)))) {
    XELOGE("FSR3: Failed to create the stand-in motion vector texture");
    return nullptr;
  }
  dummy_motion_vectors_width_ = width;
  dummy_motion_vectors_height_ = height;

  if (command_list != nullptr) {
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = dummy_motion_vectors_.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    command_list->ResourceBarrier(1, &barrier);
  }
  return dummy_motion_vectors_.Get();
}

void D3D12Fsr3::ShutdownUpscaling() {
  if (upscale_context_ == nullptr) {
    return;
  }
  auto pfn_destroy =
      reinterpret_cast<PfnFfxDestroyContext>(functions_.destroy_context);
  if (pfn_destroy != nullptr) {
    pfn_destroy(&upscale_context_, nullptr);
  }
  upscale_context_ = nullptr;
  ResetAuxiliaryTextures();
  device_ = nullptr;
  if (availability_ == Availability::kUpscalingAvailable) {
    availability_ = Availability::kScaffoldOnly;
    SetFsr3GlobalState(Fsr3GlobalState::kRuntimeOnly);
  }
}

uint32_t D3D12Fsr3::SurfaceFormatForDxgiFormat(uint32_t dxgi_format) {
  // The SDK helper is available here; the presenter only needs the number.
  return ffxApiGetSurfaceFormatDX12(DXGI_FORMAT(dxgi_format));
}

bool D3D12Fsr3::InitializeFrameGeneration(ID3D12Device* device,                                          ID3D12CommandQueue* game_queue,
                                          IDXGISwapChain4** swap_chain,
                                          uint32_t display_width,
                                          uint32_t display_height,
                                          uint32_t back_buffer_format) {
  if (module_ == nullptr || device == nullptr || swap_chain == nullptr ||
      *swap_chain == nullptr) {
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

  ffxCreateBackendDX12Desc backend_desc = {};
  backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
  backend_desc.device = device;

  // The swap chain has to be wrapped first: the runtime intercepts its
  // Present() and injects interpolated frames.
  ffxCreateContextDescFrameGenerationSwapChainWrapDX12 wrap_desc = {};
  wrap_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATIONSWAPCHAIN_WRAP_DX12;
  wrap_desc.swapchain = swap_chain;
  wrap_desc.gameQueue = game_queue;

  ffxContext swap_chain_context = nullptr;
  ffxReturnCode_t wrap_result =
      pfn_create(&swap_chain_context, &wrap_desc.header, nullptr);
  if (wrap_result != FFX_API_RETURN_OK || swap_chain_context == nullptr) {
    XELOGE("FSR3: Failed to wrap the swap chain for frame generation "
           "(code {})",
           uint32_t(wrap_result));
    return false;
  }

  ffxCreateContextDescFrameGeneration frame_generation_desc = {};
  frame_generation_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
  frame_generation_desc.flags = 0;
  frame_generation_desc.displaySize.width = display_width;
  frame_generation_desc.displaySize.height = display_height;
  frame_generation_desc.maxRenderSize.width = display_width;
  frame_generation_desc.maxRenderSize.height = display_height;
  frame_generation_desc.backBufferFormat = back_buffer_format;

  ffxCreateContextDescFrameGenerationVersion version_desc = {};
  version_desc.header.type =
      FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
  version_desc.version = FFX_FRAMEGENERATION_VERSION;
  version_desc.header.pNext = &backend_desc.header;
  frame_generation_desc.header.pNext = &version_desc.header;

  ffxContext frame_generation_context = nullptr;
  ffxReturnCode_t result = pfn_create(
      &frame_generation_context, &frame_generation_desc.header, nullptr);
  if (result != FFX_API_RETURN_OK || frame_generation_context == nullptr) {
    XELOGE("FSR3: Failed to create the frame generation context (code {})",
           uint32_t(result));
    auto pfn_destroy =
        reinterpret_cast<PfnFfxDestroyContext>(functions_.destroy_context);
    if (pfn_destroy != nullptr) {
      pfn_destroy(&swap_chain_context, nullptr);
    }
    return false;
  }

  frame_generation_context_ = frame_generation_context;
  frame_generation_swap_chain_ = *swap_chain;
  frame_generation_device_ = device;
  frame_generation_queue_ = game_queue;
  frame_generation_frame_id_ = 0;
  frame_generation_enabled_ = false;
  XELOGI("FSR3: Frame generation context created");
  return true;
}

void D3D12Fsr3::ShutdownFrameGeneration() {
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
  }
  frame_generation_context_ = nullptr;
  frame_generation_swap_chain_ = nullptr;
  frame_generation_device_ = nullptr;
  frame_generation_queue_ = nullptr;
  frame_generation_enabled_ = false;
  XELOGI("FSR3: Frame generation context released");
}

bool D3D12Fsr3::SetFrameGenerationEnabled(bool enabled) {
  if (frame_generation_context_ == nullptr) {
    return false;
  }
  auto pfn_configure =
      reinterpret_cast<PfnFfxConfigure>(functions_.configure);
  if (pfn_configure == nullptr) {
    return false;
  }
  ffxConfigureDescFrameGeneration configure_desc = {};
  configure_desc.header.type =
      FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
  configure_desc.swapChain = frame_generation_swap_chain_;
  configure_desc.presentCallback = nullptr;
  configure_desc.presentCallbackUserContext = nullptr;
  // No callback: the application drives the dispatch itself, which is what
  // xenia needs because its Present() happens on the paint thread.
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
    XELOGE("FSR3: Failed to {} frame generation (code {})",
           enabled ? "enable" : "disable", uint32_t(result));
    return false;
  }
  frame_generation_enabled_ = enabled;
  return true;
}

bool D3D12Fsr3::DispatchFrameGenerationPrepare(
    ID3D12GraphicsCommandList* command_list, ID3D12Resource* depth,
    ID3D12Resource* motion_vectors, uint32_t render_width,
    uint32_t render_height, float jitter_x, float jitter_y,
    float frame_time_ms, uint64_t frame_id, bool reset) {
  if (frame_generation_context_ == nullptr || command_list == nullptr) {
    return false;
  }
  auto pfn_dispatch =
      reinterpret_cast<PfnFfxDispatch>(functions_.dispatch);
  if (pfn_dispatch == nullptr) {
    return false;
  }
  if (depth == nullptr) {
    depth = GetDummyDepth(command_list, render_width, render_height);
  }
  if (motion_vectors == nullptr) {
    motion_vectors =
        GetDummyMotionVectors(command_list, render_width, render_height);
  }
  if (depth == nullptr || motion_vectors == nullptr) {
    return false;
  }

  ffxDispatchDescFrameGenerationPrepareV2 prepare_desc = {};
  prepare_desc.header.type =
      FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
  prepare_desc.frameID = frame_id;
  prepare_desc.flags = 0;
  prepare_desc.commandList = command_list;
  prepare_desc.renderSize.width = render_width;
  prepare_desc.renderSize.height = render_height;
  prepare_desc.jitterOffset.x = jitter_x;
  prepare_desc.jitterOffset.y = jitter_y;
  prepare_desc.motionVectorScale.x = float(render_width);
  prepare_desc.motionVectorScale.y = float(render_height);
  prepare_desc.frameTimeDelta = frame_time_ms;
  prepare_desc.reset = reset;
  // No camera matrices reach this stage; the same neutral values as the
  // upscaler keep the heuristics from misbehaving.
  prepare_desc.cameraNear = 0.1f;
  prepare_desc.cameraFar = 1000.0f;
  prepare_desc.cameraFovAngleVertical = 0.785398163f;
  prepare_desc.viewSpaceToMetersFactor = 1.0f;
  prepare_desc.depth =
      ffxApiGetResourceDX12(depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  prepare_desc.motionVectors = ffxApiGetResourceDX12(
      motion_vectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);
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
    XELOGE("FSR3: Frame generation prepare failed (code {})",
           uint32_t(result));
    return false;
  }
  frame_generation_frame_id_ = frame_id + 1;
  return true;
}

bool D3D12Fsr3::DispatchUpscale(
    ID3D12GraphicsCommandList* command_list, ID3D12Resource* color,
    ID3D12Resource* depth, ID3D12Resource* motion_vectors,
    ID3D12Resource* output, uint32_t render_width, uint32_t render_height,
    uint32_t upscale_width, uint32_t upscale_height, float jitter_x,
    float jitter_y, float frame_time_ms, bool reset) {
  if (upscale_context_ == nullptr || command_list == nullptr ||
      color == nullptr || output == nullptr) {
    return false;
  }
  auto pfn_dispatch =
      reinterpret_cast<PfnFfxDispatch>(functions_.dispatch);
  if (pfn_dispatch == nullptr) {
    return false;
  }

  // The guest output stage has no access to the EDRAM depth buffer or to
  // motion vectors, so stand-in inputs are used unless the caller supplies
  // real ones.
  if (depth == nullptr) {
    depth = GetDummyDepth(command_list, render_width, render_height);
  }
  if (motion_vectors == nullptr) {
    motion_vectors =
        GetDummyMotionVectors(command_list, render_width, render_height);
  }
  if (depth == nullptr || motion_vectors == nullptr) {
    return false;
  }

  // FfxApiResource carries the resource pointer plus its description; the
  // helper fills the format/usage from the D3D12 resource itself.
  FfxApiResource color_resource = ffxApiGetResourceDX12(
      color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  FfxApiResource depth_resource = ffxApiGetResourceDX12(
      depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
  FfxApiResource output_resource = ffxApiGetResourceDX12(
      output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
  FfxApiResource motion_resource = {};
  motion_resource = ffxApiGetResourceDX12(
      motion_vectors, FFX_API_RESOURCE_STATE_COMPUTE_READ);

  ffxDispatchDescUpscale dispatch_desc = {};
  dispatch_desc.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
  dispatch_desc.commandList = command_list;
  dispatch_desc.color = color_resource;
  dispatch_desc.depth = depth_resource;
  dispatch_desc.motionVectors = motion_resource;
  dispatch_desc.exposure = {};
  dispatch_desc.reactive = {};
  dispatch_desc.transparencyAndComposition = {};
  dispatch_desc.output = output_resource;
  dispatch_desc.jitterOffset.x = jitter_x;
  dispatch_desc.jitterOffset.y = jitter_y;
  // Motion vectors are supplied in normalised UV space.
  dispatch_desc.motionVectorScale.x = float(render_width);
  dispatch_desc.motionVectorScale.y = float(render_height);
  dispatch_desc.renderSize.width = render_width;
  dispatch_desc.renderSize.height = render_height;
  dispatch_desc.upscaleSize.width = upscale_width;
  dispatch_desc.upscaleSize.height = upscale_height;
  dispatch_desc.enableSharpening = true;
  dispatch_desc.sharpness = GetFsr3Settings().sharpness;
  dispatch_desc.frameTimeDelta = frame_time_ms;
  dispatch_desc.preExposure = 1.0f;
  // With no motion vectors, letting history accumulate smears anything that
  // moves independently of the camera. The dialog exposes this so the
  // accumulation can be turned on deliberately.
  dispatch_desc.reset =
      reset || upscale_reset_pending_ || GetFsr3Settings().reset_every_frame;
  // No camera matrices are available at the guest output stage. FSR3 uses these
  // for its depth-relative disocclusion heuristics; neutral values keep the
  // temporal pass working without them.
  dispatch_desc.cameraNear = 0.1f;
  dispatch_desc.cameraFar = 1000.0f;
  dispatch_desc.cameraFovAngleVertical = 0.785398163f;
  dispatch_desc.viewSpaceToMetersFactor = 1.0f;
  dispatch_desc.flags = 0;

  ffxReturnCode_t result = pfn_dispatch(&upscale_context_, &dispatch_desc.header);
  if (result != FFX_API_RETURN_OK) {
    if (!upscale_dispatch_failed_) {
      XELOGE("FSR3: Upscale dispatch failed (code {}), disabling", uint32_t(result));
      upscale_dispatch_failed_ = true;
    }
    return false;
  }
  upscale_reset_pending_ = false;
  return true;
}

void D3D12Fsr3::LogAvailableVersions() {
  if (module_ == nullptr) {
    XELOGI("FSR3: runtime not loaded, no versions to report");
    return;
  }
  auto pfn_query = reinterpret_cast<PfnFfxQuery>(functions_.query);
  if (pfn_query == nullptr) {
    return;
  }

  uint64_t count = 0;
  ffxQueryDescGetVersions versions = {};
  versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
  versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
  versions.outputCount = &count;
  versions.versionIds = nullptr;
  versions.versionNames = nullptr;
  if (pfn_query(nullptr, &versions.header) != FFX_API_RETURN_OK || !count) {
    return;
  }
  if (count > 8) {
    count = 8;
  }

  uint64_t ids[8] = {};
  const char* names[8] = {};
  versions.outputCount = &count;
  versions.versionIds = ids;
  versions.versionNames = names;
  if (pfn_query(nullptr, &versions.header) != FFX_API_RETURN_OK) {
    return;
  }
  for (uint64_t i = 0; i < count; ++i) {
    XELOGI("FSR3: upscaler version {} = {} (id 0x{:x})", i,
           names[i] ? names[i] : "<unnamed>", ids[i]);
  }
}

std::string D3D12Fsr3::GetStatusText() const {
  switch (availability_) {
    case Availability::kUnavailable:
      return "FSR3 unavailable";
    case Availability::kScaffoldOnly:
      return "FSR3 runtime loaded, inputs not wired";
    case Availability::kUpscalingAvailable:
      return "FSR3 upscaling active";
    default:
      return "FSR3 unknown";
  }
}

}  // namespace d3d12
}  // namespace ui
}  // namespace xe
