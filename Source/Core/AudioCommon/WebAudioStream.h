// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef __EMSCRIPTEN__
#include <atomic>
#include <thread>
#endif

#include "AudioCommon/SoundStream.h"

// Sound for the browser. A thread mixes into a ring buffer in the WebAssembly memory, and the
// page's AudioWorklet (Source/Web/audio-worklet.js) plays from it: the Web Audio API can only be
// used from the page's own threads, and the worklet can't call into this program.
class WebAudioStream final : public SoundStream
{
#ifdef __EMSCRIPTEN__
public:
  ~WebAudioStream() override;
  bool Init() override;
  bool SetRunning(bool running) override;
  static bool IsValid() { return true; }

private:
  void Run();

  std::thread m_thread;
  std::atomic<bool> m_stop{false};
  std::atomic<bool> m_running{false};
#endif
};
