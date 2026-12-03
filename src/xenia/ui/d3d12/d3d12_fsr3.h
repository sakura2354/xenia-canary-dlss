/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_D3D12_D3D12_FSR3_H_
#define XENIA_UI_D3D12_D3D12_FSR3_H_

#include <cstdint>
#include <string>

#include <d3d12.h>

#include "xenia/ui/d3d12/d3d12_api.h"

// AMD FidelityFX Super Resolution 3 integration.
//
// FSR3 is exposed by AMD as a runtime DLL (amd_fidelityfx_loader_dx12.dll,
// which pulls in amd_fidelityfx_upscaler_dx12.dll and
// amd_fidelityfx_framegeneration_dx12.dll). Those binaries are redistributable
// but are NOT vendored in this repository - see third_party/FidelityFX-SDK/
// LICENSE.md. They must be placed next to xenia_canary.exe.
//
// The headers in third_party/FidelityFX-SDK are only used for the ABI
// declarations; every entry point is resolved with GetProcAddress so that the
// emulator still runs normally when the DLLs are absent.

namespace xe {
namespace ui {
namespace d3d12 {

class D3D12Fsr3 {
 public:
  // How much of the pipeline is actually usable on this machine.
  enum class Availability {
    // DLLs missing, or the device/adapter doesn't satisfy the requirements.
    kUnavailable,
    // The SDK loaded and a frame generation swapchain could be created, but
    // FSR3 upscaling inputs (depth / motion vectors) aren't wired up yet.
    kScaffoldOnly,
    // Upscaling fully usable.
    kUpscalingAvailable,
  };

  D3D12Fsr3();
  ~D3D12Fsr3();

  D3D12Fsr3(const D3D12Fsr3& fsr3) = delete;
  D3D12Fsr3& operator=(const D3D12Fsr3& fsr3) = delete;

  // Attempts to locate and load the AMD FidelityFX runtime next to the
  // executable. Safe to call multiple times; the first successful result is
  // cached.
  bool LoadRuntime();

  bool is_runtime_loaded() const { return module_ != nullptr; }
  Availability availability() const { return availability_; }

  // Human-readable description of the current state, for the log and for the
  // emulator window title.
  std::string GetStatusText() const;

  // Version strings reported by the SDK itself, empty when not loaded.
  const std::string& loader_version() const { return loader_version_; }

  // Whether the SDK reports the effects this build cares about.
  bool IsUpscalingSupported();
  bool IsFrameGenerationSupported();

  // Creates the upscaling context for the given device. Must be called before
  // DispatchUpscale. max_render_* is the largest resolution rendering will
  // happen at, max_upscale_* the largest presentation resolution.
  bool InitializeUpscaling(ID3D12Device* device, uint32_t max_render_width,
                           uint32_t max_render_height,
                           uint32_t max_upscale_width,
                           uint32_t max_upscale_height);
  void ShutdownUpscaling();
  bool is_upscaling_ready() const { return upscale_context_ != nullptr; }

  // Records one FSR3 upscale dispatch. color/depth/motion_vectors are read at
  // render resolution, output is written at presentation resolution (UAV).
  // motion_vectors may be null, in which case a zero-motion field is used -
  // the image is still temporally accumulated, just without per-object motion.
  bool DispatchUpscale(ID3D12GraphicsCommandList* command_list,
                       ID3D12Resource* color, ID3D12Resource* depth,
                       ID3D12Resource* motion_vectors, ID3D12Resource* output,
                       uint32_t render_width, uint32_t render_height,
                       uint32_t upscale_width, uint32_t upscale_height,
                       float jitter_x, float jitter_y, float frame_time_ms,
                       float camera_near, float camera_far, float camera_fov_y,
                       bool reset);

  // Set once by the caller when the scene is discontinuous (resolution change,
  // load, cut) so the runtime drops its history.
  void SetResetPending() { upscale_reset_pending_ = true; }

  // Queries the version ids/names the loader exposes, purely for logging.
  void LogAvailableVersions();

 private:
  // Resolves the five ffx* entry points through ffxLoadFunctions.
  bool ResolveEntryPoints();

  HMODULE module_ = nullptr;

  // Handle of the FSR3 upscaling context (ffxContext). Held as void* so this
  // header stays free of the SDK headers.
  void* upscale_context_ = nullptr;
  uint32_t upscale_max_render_width_ = 0;
  uint32_t upscale_max_render_height_ = 0;
  uint32_t upscale_max_upscale_width_ = 0;
  uint32_t upscale_max_upscale_height_ = 0;
  bool upscale_reset_pending_ = true;
  bool upscale_dispatch_failed_ = false;

  // ffxFunctions as declared by ffx_api_loader.h, kept as a raw struct here so
  // that this header stays free of the SDK headers.
  struct Functions {
    void* create_context = nullptr;
    void* destroy_context = nullptr;
    void* configure = nullptr;
    void* query = nullptr;
    void* dispatch = nullptr;
  } functions_;

  Availability availability_ = Availability::kUnavailable;
  std::string loader_version_;
  bool version_queried_ = false;
  bool upscaling_supported_ = false;
  bool frame_generation_supported_ = false;
};

}  // namespace d3d12
}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_D3D12_D3D12_FSR3_H_
