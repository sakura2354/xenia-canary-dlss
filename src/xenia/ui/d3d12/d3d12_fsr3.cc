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

namespace {

// Process-wide FSR3 state, read by the emulator menu. Atomic so that the
// presentation thread can publish it without the UI thread locking anything.
std::atomic<Fsr3GlobalState> g_fsr3_global_state{Fsr3GlobalState::kUnknown};

// Whether the guest output should be presented through FSR3. Mirrors the
// --d3d12_fsr3 cvar so the menu can flip it without touching cvar internals.
std::atomic<bool> g_fsr3_guest_output_enabled{false};

// Last reason the FSR3 path declined to run, for the UI.
std::mutex g_fsr3_last_refusal_mutex;
std::string g_fsr3_last_refusal;

// User-tunable settings from the configuration dialog.
std::atomic<float> g_fsr3_sharpness{0.2f};
std::atomic<bool> g_fsr3_reset_every_frame{true};

// Frame generation request, plus whether it actually came up.
std::atomic<bool> g_fsr3_frame_generation_requested{false};
std::atomic<bool> g_fsr3_frame_generation_active{false};

}  // namespace

bool IsFsr3FrameGenerationEnabled() {
  return g_fsr3_frame_generation_requested.load(std::memory_order_relaxed);
}

void SetFsr3FrameGenerationEnabled(bool enabled) {
  g_fsr3_frame_generation_requested.store(enabled, std::memory_order_relaxed);
}

bool IsFsr3FrameGenerationActive() {
  return g_fsr3_frame_generation_active.load(std::memory_order_relaxed);
}

Fsr3Settings GetFsr3Settings() {
  Fsr3Settings settings;
  settings.sharpness = g_fsr3_sharpness.load(std::memory_order_relaxed);
  settings.reset_every_frame =
      g_fsr3_reset_every_frame.load(std::memory_order_relaxed);
  return settings;
}

void SetFsr3Settings(const Fsr3Settings& settings) {
  // Parenthesised so the Windows min/max macros can't break std::min/std::max.
  float sharpness = settings.sharpness;
  if (sharpness < 0.0f) {
    sharpness = 0.0f;
  } else if (sharpness > 1.0f) {
    sharpness = 1.0f;
  }
  g_fsr3_sharpness.store(sharpness, std::memory_order_relaxed);
  g_fsr3_reset_every_frame.store(settings.reset_every_frame,
                                 std::memory_order_relaxed);
}

void SetFsr3LastRefusal(const std::string& reason) {
  std::lock_guard<std::mutex> lock(g_fsr3_last_refusal_mutex);
  g_fsr3_last_refusal = reason;
}

std::string GetFsr3LastRefusal() {
  std::lock_guard<std::mutex> lock(g_fsr3_last_refusal_mutex);
  return g_fsr3_last_refusal;
}

bool IsFsr3GuestOutputEnabled() {
  return g_fsr3_guest_output_enabled.load(std::memory_order_relaxed);
}

void SetFsr3GuestOutputEnabled(bool enabled) {
  g_fsr3_guest_output_enabled.store(enabled, std::memory_order_relaxed);
}

Fsr3GlobalState GetFsr3GlobalState() {
  return g_fsr3_global_state.load(std::memory_order_relaxed);
}

void SetFsr3GlobalState(Fsr3GlobalState state) {
  g_fsr3_global_state.store(state, std::memory_order_relaxed);
}

std::string GetFsr3GlobalStateText() {
  std::string refusal = GetFsr3LastRefusal();
  switch (GetFsr3GlobalState()) {
    case Fsr3GlobalState::kUnknown:
      return "FSR3: not probed yet";
    case Fsr3GlobalState::kUnavailable:
      return "FSR3: unavailable (runtime DLLs not found next to the "
             "executable)";
    case Fsr3GlobalState::kRuntimeOnly:
      // Explain what is actually blocking instead of leaving it at "waiting".
      if (!refusal.empty()) {
        return "FSR3: runtime loaded, but not used - " + refusal;
      }
      return "FSR3: runtime loaded, waiting for the first frame";
    case Fsr3GlobalState::kActive:
      return "FSR3: active (temporal upscaling, no motion vectors)";
    default:
      return "FSR3: unknown";
  }
}

D3D12Fsr3::D3D12Fsr3() = default;D3D12Fsr3::~D3D12Fsr3() {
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
