/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/ui/fsr3_settings.h"

#include <atomic>
#include <mutex>

namespace xe {
namespace ui {

namespace {

std::atomic<Fsr3GlobalState> g_state{Fsr3GlobalState::kUnknown};
std::atomic<bool> g_guest_output_enabled{false};
std::atomic<float> g_sharpness{0.2f};
std::atomic<bool> g_reset_every_frame{true};
std::atomic<bool> g_frame_generation_requested{false};
std::atomic<bool> g_frame_generation_active{false};

std::mutex g_last_refusal_mutex;
std::string g_last_refusal;

}  // namespace

Fsr3GlobalState GetFsr3GlobalState() {
  return g_state.load(std::memory_order_relaxed);
}

void SetFsr3GlobalState(Fsr3GlobalState state) {
  g_state.store(state, std::memory_order_relaxed);
}

std::string GetFsr3GlobalStateText() {
  std::string refusal;
  {
    std::lock_guard<std::mutex> lock(g_last_refusal_mutex);
    refusal = g_last_refusal;
  }
  switch (GetFsr3GlobalState()) {
    case Fsr3GlobalState::kUnknown:
      return "FSR3: not probed yet";
    case Fsr3GlobalState::kUnavailable:
      return "FSR3: unavailable (runtime DLLs not found next to the "
             "executable)";
    case Fsr3GlobalState::kRuntimeOnly:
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

bool IsFsr3GuestOutputEnabled() {
  return g_guest_output_enabled.load(std::memory_order_relaxed);
}

void SetFsr3GuestOutputEnabled(bool enabled) {
  g_guest_output_enabled.store(enabled, std::memory_order_relaxed);
}

void SetFsr3LastRefusal(const std::string& reason) {
  std::lock_guard<std::mutex> lock(g_last_refusal_mutex);
  g_last_refusal = reason;
}

std::string GetFsr3LastRefusal() {
  std::lock_guard<std::mutex> lock(g_last_refusal_mutex);
  return g_last_refusal;
}

Fsr3Settings GetFsr3Settings() {
  Fsr3Settings settings;
  settings.sharpness = g_sharpness.load(std::memory_order_relaxed);
  settings.reset_every_frame =
      g_reset_every_frame.load(std::memory_order_relaxed);
  return settings;
}

void SetFsr3Settings(const Fsr3Settings& settings) {
  // Parenthesised comparisons so the Windows min/max macros can't interfere.
  float sharpness = settings.sharpness;
  if (sharpness < 0.0f) {
    sharpness = 0.0f;
  } else if (sharpness > 1.0f) {
    sharpness = 1.0f;
  }
  g_sharpness.store(sharpness, std::memory_order_relaxed);
  g_reset_every_frame.store(settings.reset_every_frame,
                            std::memory_order_relaxed);
}

bool IsFsr3FrameGenerationEnabled() {
  return g_frame_generation_requested.load(std::memory_order_relaxed);
}

void SetFsr3FrameGenerationEnabled(bool enabled) {
  g_frame_generation_requested.store(enabled, std::memory_order_relaxed);
}

bool IsFsr3FrameGenerationActive() {
  return g_frame_generation_active.load(std::memory_order_relaxed);
}

void SetFsr3FrameGenerationActive(bool active) {
  g_frame_generation_active.store(active, std::memory_order_relaxed);
}

}  // namespace ui
}  // namespace xe
