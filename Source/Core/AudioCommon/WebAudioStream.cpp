// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "AudioCommon/WebAudioStream.h"

#ifdef __EMSCRIPTEN__

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>

#include <emscripten.h>

#include "Common/CommonTypes.h"
#include "Common/Thread.h"

namespace
{
// Frames the ring holds; a power of two, so positions can run on and wrap with a mask.
constexpr u32 RING_FRAMES = 8192;
// Frames kept ready for the worklet: 40 ms at 48 kHz. The thread below wakes every few
// milliseconds, but a busy machine can hold it up for longer.
constexpr u32 TARGET_FRAMES = 1920;

// Read by audio-worklet.js: keep the layout in step with it.
struct Ring
{
  // Frames written and read so far, both wrapping at 2^32. Only the mixing thread writes the
  // first and only the worklet the second.
  std::atomic<u32> write;
  std::atomic<u32> read;
  u32 frames;
  u32 sample_rate;
  // Frames the worklet played as silence because none were ready. Written by the worklet.
  std::atomic<u32> missed;
  // Interleaved left and right.
  s16 samples[RING_FRAMES * 2];
};

// Static, so its address stays inside every view of the memory the page ever took.
Ring s_ring{};
}  // namespace

extern "C" EMSCRIPTEN_KEEPALIVE void* dolphin_web_audio_ring()
{
  return &s_ring;
}

WebAudioStream::~WebAudioStream()
{
  m_stop.store(true);
  if (m_thread.joinable())
    m_thread.join();
}

bool WebAudioStream::Init()
{
  s_ring.frames = RING_FRAMES;
  s_ring.sample_rate = m_mixer->GetSampleRate();
  m_thread = std::thread(&WebAudioStream::Run, this);
  return true;
}

bool WebAudioStream::SetRunning(bool running)
{
  m_running.store(running);
  return true;
}

void WebAudioStream::Run()
{
  Common::SetCurrentThreadName("Web audio");
  std::array<s16, TARGET_FRAMES * 2> mixed;
  while (!m_stop.load())
  {
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
    if (!m_running.load())
      continue;

    const u32 write = s_ring.write.load(std::memory_order_relaxed);
    const u32 filled = write - s_ring.read.load(std::memory_order_acquire);
    // Nothing is mixed while nothing is played (no page, or sound not yet allowed there).
    if (filled >= TARGET_FRAMES)
      continue;

    const u32 count = TARGET_FRAMES - filled;
    m_mixer->Mix(mixed.data(), count);
    const u32 start = write & (RING_FRAMES - 1);
    const u32 first = std::min(count, RING_FRAMES - start);
    std::memcpy(&s_ring.samples[start * 2], mixed.data(), first * 2 * sizeof(s16));
    std::memcpy(&s_ring.samples[0], &mixed[first * 2], (count - first) * 2 * sizeof(s16));
    s_ring.write.store(write + count, std::memory_order_release);
  }
}

#endif  // __EMSCRIPTEN__
