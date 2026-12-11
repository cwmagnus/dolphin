// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "Common/CommonTypes.h"

// Counters for finding the causes of stutter in web builds: time spent in work that blocks the
// emulation thread. GLContextWebGL::Swap logs them when a frame takes long.
namespace Common::WebStats
{
inline std::atomic<u64> jit_compile_us{0};
inline std::atomic<u32> jit_compiles{0};
// All the time in the JIT, and all the blocks made: with those left to the Cached Interpreter.
inline std::atomic<u64> jit_all_us{0};
inline std::atomic<u32> jit_all_blocks{0};
// The browser's part of jit_compile_us: installing modules.
inline std::atomic<u64> jit_install_us{0};
inline std::atomic<u32> jit_modules{0};
inline std::atomic<u64> shader_compile_us{0};
inline std::atomic<u32> shader_compiles{0};
// Synchronous GPU readbacks (EFB copies to RAM, EFB peeks), and texture cache lookups and loads.
inline std::atomic<u64> readback_us{0};
inline std::atomic<u32> readbacks{0};
inline std::atomic<u64> texture_us{0};
// Emulated time in microseconds, updated every CoreTiming slice.
inline std::atomic<u64> emulated_us{0};

// Adds the time from construction to destruction to a counter.
class ScopedTimer
{
public:
  explicit ScopedTimer(std::atomic<u64>& counter)
      : m_counter(counter), m_start(std::chrono::steady_clock::now())
  {
  }
  ~ScopedTimer()
  {
    m_counter += std::chrono::duration_cast<std::chrono::microseconds>(
                     std::chrono::steady_clock::now() - m_start)
                     .count();
  }
  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
  std::atomic<u64>& m_counter;
  std::chrono::steady_clock::time_point m_start;
};
}  // namespace Common::WebStats
