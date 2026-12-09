// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/GL/GLInterface/WebGL.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <emscripten/emscripten.h>
#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/GL/GLExtensions/GLExtensions.h"
#include "Common/Logging/Log.h"

// Implemented in Source/Web/library_dolphin.js.
extern "C" {
void dolphin_webgl_create_canvas(const char* id, int width, int height);
void dolphin_webgl_destroy_canvas(const char* id);
void dolphin_webgl_resize_canvas(const char* id, int width, int height);
void dolphin_webgl_present(const char* id);
void dolphin_webgl_capture(const u8* pixels, int width, int height);
void dolphin_webgl_instrument(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context);
}

namespace
{
// Size of the visible canvas in device pixels, set by the page.
std::atomic<u32> s_display_width{640};
std::atomic<u32> s_display_height{480};

// Frames sent to the page that it hasn't drawn yet. Frames are dropped rather than queued when the
// page falls behind, so the rendering thread never builds up a backlog of ImageBitmaps.
std::atomic<int> s_frames_in_flight{0};
constexpr int MAX_FRAMES_IN_FLIGHT = 2;

std::atomic<u32> s_next_canvas_id{0};

// Set by the page to get a copy of the next presented frame (dolphin_web_request_capture).
std::atomic<bool> s_capture_requested{false};
}  // namespace

extern "C" {
// Called by the page (on the browser main thread) when the visible canvas is resized.
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_display_size(u32 width, u32 height)
{
  s_display_width.store(std::max<u32>(width, 1));
  s_display_height.store(std::max<u32>(height, 1));
}

// Called by the page after it has drawn a frame received from dolphin_webgl_present.
EMSCRIPTEN_KEEPALIVE void dolphin_web_frame_presented()
{
  s_frames_in_flight.fetch_sub(1);
}

// Asks for the pixels of the next presented frame, delivered to the page's Module.dolphinCapture
// (RGBA, bottom row first). Unlike reading the visible canvas, this works while the page isn't
// being painted (e.g. a background tab), which makes it usable for automated screenshots.
EMSCRIPTEN_KEEPALIVE void dolphin_web_request_capture()
{
  s_capture_requested.store(true);
}
}

GLContextWebGL::~GLContextWebGL()
{
  if (m_context > 0)
    emscripten_webgl_destroy_context(m_context);
  if (!m_canvas_id.empty())
    dolphin_webgl_destroy_canvas(m_canvas_id.c_str());
}

bool GLContextWebGL::IsHeadless() const
{
  return false;
}

bool GLContextWebGL::Initialize(const WindowSystemInfo& wsi, bool stereo, bool core)
{
  m_opengl_mode = Mode::OpenGLES;
  m_backbuffer_width = s_display_width.load();
  m_backbuffer_height = s_display_height.load();

  m_canvas_id = fmt::format("dolphin-gl-{}", s_next_canvas_id.fetch_add(1));
  dolphin_webgl_create_canvas(m_canvas_id.c_str(), static_cast<int>(m_backbuffer_width),
                              static_cast<int>(m_backbuffer_height));

  EmscriptenWebGLContextAttributes attributes;
  emscripten_webgl_init_context_attributes(&attributes);
  attributes.majorVersion = 2;
  attributes.minorVersion = 0;
  attributes.alpha = false;
  attributes.depth = false;
  attributes.stencil = false;
  attributes.antialias = false;
  attributes.premultipliedAlpha = false;
  attributes.preserveDrawingBuffer = false;
  attributes.powerPreference = EM_WEBGL_POWER_PREFERENCE_HIGH_PERFORMANCE;
  attributes.enableExtensionsByDefault = true;

  const std::string target = "#" + m_canvas_id;
  m_context = emscripten_webgl_create_context(target.c_str(), &attributes);
  if (m_context <= 0)
  {
    ERROR_LOG_FMT(VIDEO, "emscripten_webgl_create_context failed: {}", m_context);
    std::fprintf(stderr, "WebGL: emscripten_webgl_create_context failed: %d\n",
                 static_cast<int>(m_context));
    return false;
  }

  const EMSCRIPTEN_RESULT result = emscripten_webgl_make_context_current(m_context);
  if (result != EMSCRIPTEN_RESULT_SUCCESS)
  {
    ERROR_LOG_FMT(VIDEO, "emscripten_webgl_make_context_current failed: {}", result);
    std::fprintf(stderr, "WebGL: make_context_current failed: %d\n", static_cast<int>(result));
    return false;
  }

  // Debug aid: ?env=DOLPHIN_WEB_GL_PROFILE=1 on the page logs where WebGL time goes.
  if (std::getenv("DOLPHIN_WEB_GL_PROFILE"))
    dolphin_webgl_instrument(m_context);

  std::fprintf(stderr, "WebGL: created context on %s\n", m_canvas_id.c_str());
  INFO_LOG_FMT(VIDEO, "Created WebGL 2 context on OffscreenCanvas {} ({}x{})", m_canvas_id,
               m_backbuffer_width, m_backbuffer_height);
  return true;
}

bool GLContextWebGL::MakeCurrent()
{
  return emscripten_webgl_make_context_current(m_context) == EMSCRIPTEN_RESULT_SUCCESS;
}

bool GLContextWebGL::ClearCurrent()
{
  return emscripten_webgl_make_context_current(0) == EMSCRIPTEN_RESULT_SUCCESS;
}

void GLContextWebGL::Update()
{
  const u32 width = s_display_width.load();
  const u32 height = s_display_height.load();
  if (width == m_backbuffer_width && height == m_backbuffer_height)
    return;

  m_backbuffer_width = width;
  m_backbuffer_height = height;
  dolphin_webgl_resize_canvas(m_canvas_id.c_str(), static_cast<int>(width),
                              static_cast<int>(height));
}

void GLContextWebGL::Swap()
{
  if (s_capture_requested.exchange(false))
  {
    // The finished frame is in the default framebuffer until the present below takes it.
    GLint read_framebuffer = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    std::vector<u8> pixels(size_t{m_backbuffer_width} * m_backbuffer_height * 4);
    glReadPixels(0, 0, m_backbuffer_width, m_backbuffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                 pixels.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer);
    dolphin_webgl_capture(pixels.data(), static_cast<int>(m_backbuffer_width),
                          static_cast<int>(m_backbuffer_height));
  }

  if (s_frames_in_flight.load() >= MAX_FRAMES_IN_FLIGHT)
    return;

  s_frames_in_flight.fetch_add(1);
  dolphin_webgl_present(m_canvas_id.c_str());
}

void GLContextWebGL::SwapInterval(int interval)
{
  // Presentation is paced by the page, not by the context.
}

void* GLContextWebGL::GetFuncAddress(const std::string& name)
{
  return emscripten_webgl_get_proc_address(name.c_str());
}
