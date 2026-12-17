// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#include "Common/CommonTypes.h"

#ifdef __EMSCRIPTEN__
#define DOLPHIN_WEB_BOOT_STEPS
#endif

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
// For the page's slowdown log (dolphin_web_perf). What the CPU thread spends not running the game:
// sleeping because the game is ahead of the speed limit, and waiting for the video thread.
inline std::atomic<u64> throttle_us{0};
inline std::atomic<u64> video_wait_us{0};
// The CPU thread waiting for the disc image to be read, and the disc thread's time reading it.
inline std::atomic<u64> disc_wait_us{0};
inline std::atomic<u64> disc_read_us{0};
inline std::atomic<u64> disc_bytes{0};
// The CPU thread in IOS calls (the Wii's storage, mostly).
inline std::atomic<u64> ios_us{0};
// Dual core: the time the video thread has work, and its part in GLContextWebGL::Swap, which can
// wait for the browser to show the frame before.
// The first is an estimate: whether it is busy is looked at every few milliseconds
// (PlatformWeb::MainLoop). Timing every piece of its work cost 1% of a game's speed.
inline std::atomic<u64> video_busy_us{0};
alignas(64) inline std::atomic<bool> video_busy{false};
inline std::atomic<u64> swap_us{0};
// Frames presented, the longest time between two since the page last asked, and what was drawn.
inline std::atomic<u32> frames{0};
inline std::atomic<u32> longest_frame_us{0};
// Frames that came more than 25 ms after the one before: at 60 frames a second, one and a half late.
inline std::atomic<u32> late_frames{0};
inline std::atomic<u64> draw_calls{0};
// What the player hears of stalls (Mixer::MixerFifo): times the game's sound ran out and how long
// old sound was repeated or faded for it, times some was skipped and how much, the longest wait
// for new sound since the page last asked, and how much is buffered now and should be.
inline std::atomic<u32> sound_gaps{0};
inline std::atomic<u64> sound_gap_us{0};
inline std::atomic<u32> sound_skips{0};
inline std::atomic<u64> sound_skip_us{0};
inline std::atomic<u32> sound_longest_wait_us{0};
inline std::atomic<u32> sound_buffered_us{0};
inline std::atomic<u32> sound_target_us{0};
inline std::atomic<u64> primitives{0};

// Says that a step of starting a game is done, for the start-up times in the page's slowdown report
// (Source/Web/slowlog.js).
inline void BootStep(const char* name)
{
#ifdef DOLPHIN_WEB_BOOT_STEPS
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  std::fprintf(stdout, "[boot] %lld %s\n",
               static_cast<long long>(
                   std::chrono::duration_cast<std::chrono::milliseconds>(now).count()),
               name);
  std::fflush(stdout);
#endif
}

// Adds the time from construction to destruction to a counter.
class ScopedTimer
{
public:
  explicit ScopedTimer(std::atomic<u64>& counter) : m_counter(counter), m_start(Now()) {}
  ~ScopedTimer()
  {
    // Rounded at both ends, so that many short times still add up to the right sum.
    m_counter.fetch_add(Now() - m_start, std::memory_order_relaxed);
  }
  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
  // Microseconds. Not steady_clock in a browser: that goes through a system call made for the
  // purpose in JavaScript, with a 64-bit integer written to memory, and takes ten times as long.
  static u64 Now()
  {
#ifdef __EMSCRIPTEN__
    return static_cast<u64>(emscripten_get_now() * 1000.0);
#else
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
#endif
  }

  std::atomic<u64>& m_counter;
  u64 m_start;
};
// $DOLPHIN_WEB_FEATURE_LOG: prints "[feature] NAME" the first time each emulation feature that
// a change might affect is used (see WEB_FEATURE), so Tools/web/web-fifo.sh --record-features can
// map which FIFO logs exercise what (Tools/web/fifo_features.txt).
inline bool FeatureLogging()
{
  static const bool enabled = std::getenv("DOLPHIN_WEB_FEATURE_LOG") != nullptr;
  return enabled;
}
}  // namespace Common::WebStats

// Notes that feature `name` (a string literal) was used, once (see FeatureLogging).
#define WEB_FEATURE(name)                                                                          \
  do                                                                                               \
  {                                                                                                \
    static std::atomic<bool> web_feature_seen{false};                                              \
    if (Common::WebStats::FeatureLogging() && !web_feature_seen.exchange(true))                    \
    {                                                                                              \
      std::fprintf(stdout, "[feature] %s\n", name);                                               \
      std::fflush(stdout);                                                                         \
    }                                                                                              \
  } while (0)
