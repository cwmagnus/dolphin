// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <string>

#include <emscripten/html5_webgl.h>

#include "Common/GL/GLContext.h"

// WebGL 2 context for the browser build.
//
// Dolphin's rendering thread never returns to the browser's event loop, so a canvas it renders to
// would never be presented. Instead, the context renders into an OffscreenCanvas created on the
// rendering thread itself, and Swap() reads each finished frame back into linear memory for the
// page to draw into the visible canvas (see dolphin_webgl_present in Source/Web/library_dolphin.js
// for why it isn't handed over as an image).
class GLContextWebGL final : public GLContext
{
public:
  ~GLContextWebGL() override;

  bool IsHeadless() const override;

  bool MakeCurrent() override;
  bool ClearCurrent() override;

  void Update() override;

  void Swap() override;
  void SwapInterval(int interval) override;

  void* GetFuncAddress(const std::string& name) override;

  // The backbuffer is the canvas's size in device pixels, but no taller than this (the EFB's
  // height): every frame is read back and copied to the page, and the page scales it up just as
  // well. 0 = no limit.
  static void SetMaxBackbufferHeight(u32 height);

protected:
  bool Initialize(const WindowSystemInfo& wsi, bool stereo, bool core) override;

private:
  std::string m_canvas_id;
  EMSCRIPTEN_WEBGL_CONTEXT_HANDLE m_context = 0;

  // Pixel pack buffers that frames are read into, taken in order a few swaps later (see Swap).
  struct Readback
  {
    unsigned int buffer = 0;
    size_t size = 0;
    u32 width = 0;
    u32 height = 0;
  };
  static constexpr size_t MAX_READBACKS = 4;
  std::array<Readback, MAX_READBACKS> m_readbacks{};
  size_t m_readback_first = 0;
  size_t m_readbacks_pending = 0;
};
