// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "AudioCommon/WebAudioStream.h"

#ifdef __EMSCRIPTEN__

#include <algorithm>
#include <array>
#include <cstring>

#include <emscripten.h>
#include <emscripten/threading.h>

#include "Common/CommonTypes.h"
#include "Common/Thread.h"

namespace
{
// Frames the ring holds; a power of two, so positions can run on and wrap with a mask.
constexpr u32 RING_FRAMES = 8192;
// Frames kept ready for the worklet: 24 ms at 48 kHz, and 8 ms more each time that was too little,
// up to 64. The worklet wakes the thread below whenever it has played some, but a busy machine can
// hold it up, and some sound devices ask for a lot at once. Pauses of the game are the mixer's
// to cover (Mixer::MixerFifo::SteadyRate).
constexpr u32 MIN_TARGET_FRAMES = 1152;
constexpr u32 MORE_FRAMES = 384;
constexpr u32 MAX_TARGET_FRAMES = 3072;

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
  std::array<s16, MAX_TARGET_FRAMES * 2> mixed;
  u32 target = MIN_TARGET_FRAMES;
  u32 seen = s_ring.read.load(std::memory_order_acquire);
  u32 missed = s_ring.missed.load(std::memory_order_relaxed);
  while (!m_stop.load())
  {
    // Until the worklet has played some more. Not a sleep: browsers on Windows round those up to
    // 15.6 ms. The time limit is for noticing m_stop.
    emscripten_futex_wait(&s_ring.read, seen, 50.0);
    seen = s_ring.read.load(std::memory_order_acquire);
    if (!m_running.load())
    {
      // Silence while the game is paused.
      missed = s_ring.missed.load(std::memory_order_relaxed);
      continue;
    }

    const u32 write = s_ring.write.load(std::memory_order_relaxed);
    const u32 filled = write - seen;
    // Nothing was ready yet the first times, which says nothing about the target.
    const u32 now_missed = s_ring.missed.load(std::memory_order_relaxed);
    if (now_missed != missed && write != 0)
      target = std::min(target + MORE_FRAMES, MAX_TARGET_FRAMES);
    missed = now_missed;
    // Nothing is mixed while nothing is played (no page, or sound not yet allowed there).
    if (filled >= target)
      continue;

    const u32 count = target - filled;
    m_mixer->Mix(mixed.data(), count);
    const u32 start = write & (RING_FRAMES - 1);
    const u32 first = std::min(count, RING_FRAMES - start);
    std::memcpy(&s_ring.samples[start * 2], mixed.data(), first * 2 * sizeof(s16));
    std::memcpy(&s_ring.samples[0], &mixed[first * 2], (count - first) * 2 * sizeof(s16));
    s_ring.write.store(write + count, std::memory_order_release);
  }
}

#endif  // __EMSCRIPTEN__
