/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/d3d12/d3d12_fsr3.h"

#include "xenia/base/logging.h"

// The AMD FidelityFX API declarations.
#include "ffx_api.h"
#include "ffx_framegeneration.h"
#include "ffx_upscale.h"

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
