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

// Process-wide snapshot of the FSR3 state, so the emulator UI can show it
// without having a presenter at hand. Updated by D3D12Fsr3 as it probes the
// runtime and creates its context.
enum class Fsr3GlobalState {
  // Not probed yet.
  kUnknown,
  // Runtime DLLs absent, or context creation failed.
  kUnavailable,
  // Runtime present but no upscaling context yet (needs the first frame).
  kRuntimeOnly,
  // Upscaling context created and dispatching.
  kActive,
};

Fsr3GlobalState GetFsr3GlobalState();
// One-line human-readable status, safe to call from any thread.
std::string GetFsr3GlobalStateText();
void SetFsr3GlobalState(Fsr3GlobalState state);

// Enables or disables the FSR3 guest output path. Off by default; the menu and
// the --d3d12_fsr3 cvar both drive this single flag.
bool IsFsr3GuestOutputEnabled();
void SetFsr3GuestOutputEnabled(bool enabled);

// Why the FSR3 path last declined to run (window too small, letterboxed, ...).
// Empty when it never refused. Lets the UI explain itself instead of showing a
// permanently pending state.
void SetFsr3LastRefusal(const std::string& reason);
std::string GetFsr3LastRefusal();

// User-tunable settings, driven by the configuration dialog. All are plain
// atomics so the presentation thread can read them without locking.
struct Fsr3Settings {
  // Strength of the sharpening pass applied after the upscale, 0...1.
  float sharpness = 0.2f;
  // Whether the temporal history is reset every frame. Turning this off is the
  // default because, without motion vectors, accumulation can smear; enabling
  // the reset makes the output purely spatial (comparable to FSR1).
  bool reset_every_frame = true;
};

Fsr3Settings GetFsr3Settings();
void SetFsr3Settings(const Fsr3Settings& settings);

// Frame generation (FRAME INTERPOLATION). Off by default, and separate from the
// upscaler because it replaces the swap chain.
//
// Availability is checked at runtime: the feature needs a working FG context,
// which in turn needs the runtime DLLs plus a swap chain it can wrap.
bool IsFsr3FrameGenerationEnabled();
void SetFsr3FrameGenerationEnabled(bool enabled);
bool IsFsr3FrameGenerationActive();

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

  // Records one FSR3 upscale dispatch. color is read at render resolution,
  // output is written at presentation resolution (must have UAV support).
  //
  // depth and motion_vectors are optional. When they are null (the only mode
  // currently wired up - the guest output stage has no access to the EDRAM
  // depth buffer or to motion vectors), a cleared depth of 1.0 and a zero
  // motion vector field are substituted. The result is a temporally
  // accumulated upscale without per-object motion, i.e. spatially comparable
  // to FSR1 but with jitter-based accumulation.
  bool DispatchUpscale(ID3D12GraphicsCommandList* command_list,
                       ID3D12Resource* color, ID3D12Resource* depth,
                       ID3D12Resource* motion_vectors, ID3D12Resource* output,
                       uint32_t render_width, uint32_t render_height,
                       uint32_t upscale_width, uint32_t upscale_height,
                       float jitter_x, float jitter_y, float frame_time_ms,
                       bool reset);

  // Returns a cleared depth texture (R32_FLOAT, value 1.0) at the requested
  // size, creating or resizing it as needed. Used when the caller has no real
  // depth data.
  ID3D12Resource* GetDummyDepth(ID3D12GraphicsCommandList* command_list,
                                uint32_t width, uint32_t height);
  // Returns a zeroed motion vector texture (R16G16_FLOAT) at the requested
  // size.
  ID3D12Resource* GetDummyMotionVectors(ID3D12GraphicsCommandList* command_list,
                                       uint32_t width, uint32_t height);

  // Releases the helper textures (device loss, resolution change, shutdown).
  void ResetAuxiliaryTextures();

  // Set once by the caller when the scene is discontinuous (resolution change,
  // load, cut) so the runtime drops its history.
  void SetResetPending() { upscale_reset_pending_ = true; }

  // Queries the version ids/names the loader exposes, purely for logging.
  void LogAvailableVersions();

 private:
  // Resolves the five ffx* entry points through ffxLoadFunctions.
  bool ResolveEntryPoints();

  HMODULE module_ = nullptr;

  // Device the upscaling context and helper textures belong to. Not owned.
  ID3D12Device* device_ = nullptr;

  // Handle of the FSR3 upscaling context (ffxContext). Held as void* so this
  // header stays free of the SDK headers.
  void* upscale_context_ = nullptr;
  uint32_t upscale_max_render_width_ = 0;
  uint32_t upscale_max_render_height_ = 0;
  uint32_t upscale_max_upscale_width_ = 0;
  uint32_t upscale_max_upscale_height_ = 0;
  bool upscale_reset_pending_ = true;
  bool upscale_dispatch_failed_ = false;

  // Substitutes used when no real depth / motion vector data is available.
  Microsoft::WRL::ComPtr<ID3D12Resource> dummy_depth_;
  uint32_t dummy_depth_width_ = 0;
  uint32_t dummy_depth_height_ = 0;
  Microsoft::WRL::ComPtr<ID3D12Resource> dummy_motion_vectors_;
  uint32_t dummy_motion_vectors_width_ = 0;
  uint32_t dummy_motion_vectors_height_ = 0;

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
