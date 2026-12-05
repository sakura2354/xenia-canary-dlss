/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_UI_FSR3_SETTINGS_H_
#define XENIA_UI_FSR3_SETTINGS_H_

#include <string>

// Backend-independent FSR3 state and settings.
//
// The runtime loading and the upscale dispatch live in the backend-specific
// modules (ui/d3d12/d3d12_fsr3.h and ui/vulkan/vulkan_fsr3.h), but the user
// facing toggle, the tunables and the status text are shared so the emulator UI
// doesn't have to care which graphics API is in use.

namespace xe {
namespace ui {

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

struct Fsr3Settings {
  // Strength of the sharpening pass applied after the upscale, 0...1.
  float sharpness = 0.2f;
  // Whether the temporal history is reset every frame. On by default because,
  // without motion vectors, accumulation smears objects that move
  // independently of the camera.
  //
  // While this is on, the dispatch must not apply jitter: a sub-pixel offset
  // only pays off when the previous frame is kept and re-projected. Jittering
  // with no history just blurs the image permanently.
  bool reset_every_frame = true;
};

Fsr3GlobalState GetFsr3GlobalState();
void SetFsr3GlobalState(Fsr3GlobalState state);
// One-line human-readable status, safe to call from any thread.
std::string GetFsr3GlobalStateText();

// Whether the guest output should be presented through FSR3.
bool IsFsr3GuestOutputEnabled();
void SetFsr3GuestOutputEnabled(bool enabled);

// Why the FSR3 path last declined to run (window too small, missing runtime...).
void SetFsr3LastRefusal(const std::string& reason);
std::string GetFsr3LastRefusal();

Fsr3Settings GetFsr3Settings();
void SetFsr3Settings(const Fsr3Settings& settings);

// Frame generation (frame interpolation). Separate from the upscaler because it
// replaces the swap chain rather than just adding a pass.
bool IsFsr3FrameGenerationEnabled();
void SetFsr3FrameGenerationEnabled(bool enabled);
// Whether the runtime actually accepted the request and is interpolating.
bool IsFsr3FrameGenerationActive();
void SetFsr3FrameGenerationActive(bool active);

}  // namespace ui
}  // namespace xe

#endif  // XENIA_UI_FSR3_SETTINGS_H_
