// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/GL/GLInterface/WebGL.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <emscripten/emscripten.h>
#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Common/GL/GLExtensions/GLExtensions.h"
#include "Common/Logging/Log.h"
#include "Common/WebStats.h"

// Implemented in Source/Web/library_dolphin.js.
extern "C" {
void dolphin_webgl_create_canvas(const char* id, int width, int height);
void dolphin_webgl_destroy_canvas(const char* id);
void dolphin_webgl_resize_canvas(const char* id, int width, int height);
void dolphin_webgl_present(const u8* pixels, int width, int height);
void dolphin_webgl_capture(const u8* pixels, int width, int height);
void dolphin_webgl_instrument(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context, int mode);
// WebGL 2's getBufferSubData, from Emscripten's <webgl/webgl2.h> (whose GL declarations would
// clash with Dolphin's).
void emscripten_glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void* data);
}

namespace
{
// Size of the visible canvas in device pixels, set by the page.
std::atomic<u32> s_display_width{640};
std::atomic<u32> s_display_height{480};

// Frames sent to the page that it hasn't drawn yet. Frames are dropped rather than queued when the
// page falls behind. The page draws once per animation frame, so this also limits the readbacks
// (see dolphin_webgl_present) to the display's refresh rate, and to none in a background tab.
std::atomic<int> s_frames_in_flight{0};
constexpr int MAX_FRAMES_IN_FLIGHT = 2;

// Logs long gaps between presented frames (stutter), with the compile work done meanwhile.
void ReportHitch()
{
  namespace WebStats = Common::WebStats;
  static auto s_last = std::chrono::steady_clock::now();
  static u64 s_jit_us = 0, s_shader_us = 0, s_readback_us = 0, s_texture_us = 0, s_emulated_us = 0;
  static u32 s_jit_count = 0, s_shader_count = 0, s_readback_count = 0;
  static u64 s_jit_all_us = 0, s_jit_install_us = 0;
  static u32 s_jit_modules = 0;
  const u64 jit_install_us = WebStats::jit_install_us;
  const u32 jit_modules = WebStats::jit_modules;
  static u32 s_jit_all_count = 0;
  const u64 jit_all_us = WebStats::jit_all_us;
  const u32 jit_all_count = WebStats::jit_all_blocks;
  const auto now = std::chrono::steady_clock::now();
  const double gap_ms = std::chrono::duration<double, std::milli>(now - s_last).count();
  const u64 jit_us = WebStats::jit_compile_us, shader_us = WebStats::shader_compile_us;
  const u32 jit_count = WebStats::jit_compiles, shader_count = WebStats::shader_compiles;
  const u64 readback_us = WebStats::readback_us, texture_us = WebStats::texture_us;
  const u32 readback_count = WebStats::readbacks;
  const u64 emulated_us = WebStats::emulated_us;
  if (gap_ms >= 100)
  {
    // Emulated time that passed meanwhile: about as much means the game itself took that long.
    std::fprintf(stdout,
                 "[hitch] %.0f ms between frames (emulated %.0f ms): JIT %u blocks %.1f ms "
                 "(%u modules %.1f ms; %u new blocks, %.1f ms), shaders %u %.1f ms, readbacks %u %.1f ms, textures %.1f ms\n",
                 gap_ms, (emulated_us - s_emulated_us) / 1000.0, jit_count - s_jit_count,
                 (jit_us - s_jit_us) / 1000.0, jit_modules - s_jit_modules,
                 (jit_install_us - s_jit_install_us) / 1000.0, jit_all_count - s_jit_all_count,
                 (jit_all_us - s_jit_all_us) / 1000.0,
                 shader_count - s_shader_count, (shader_us - s_shader_us) / 1000.0,
                 readback_count - s_readback_count, (readback_us - s_readback_us) / 1000.0,
                 (texture_us - s_texture_us) / 1000.0);
  }
  s_last = now;
  s_jit_us = jit_us;
  s_shader_us = shader_us;
  s_jit_count = jit_count;
  s_jit_all_us = jit_all_us;
  s_jit_install_us = jit_install_us;
  s_jit_modules = jit_modules;
  s_jit_all_count = jit_all_count;
  s_shader_count = shader_count;
  s_readback_us = readback_us;
  s_texture_us = texture_us;
  s_readback_count = readback_count;
  s_emulated_us = emulated_us;
}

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
  // =2 also checks every draw for errors and describes the first that fail.
  if (const char* const profile = std::getenv("DOLPHIN_WEB_GL_PROFILE"))
    dolphin_webgl_instrument(m_context, std::atoi(profile));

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
  ReportHitch();
  // The finished frame is in the default framebuffer.
  GLint read_framebuffer = 0, pack_buffer = 0;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
  glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_buffer);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

  if (s_capture_requested.exchange(false))
  {
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    std::vector<u8> pixels(size_t{m_backbuffer_width} * m_backbuffer_height * 4);
    glReadPixels(0, 0, m_backbuffer_width, m_backbuffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                 pixels.data());
    dolphin_webgl_capture(pixels.data(), static_cast<int>(m_backbuffer_width),
                          static_cast<int>(m_backbuffer_height));
  }

  // Two buffers in turn: with fewer than MAX_FRAMES_IN_FLIGHT frames out, the page can only
  // still be reading the one written last.
  static std::array<std::vector<u8>, MAX_FRAMES_IN_FLIGHT> s_frames;
  static size_t s_next_frame = 0;
  const auto present = [&](u32 width, u32 height, const auto& fill) {
    s_frames_in_flight.fetch_add(1);
    std::vector<u8>& frame = s_frames[s_next_frame];
    s_next_frame = (s_next_frame + 1) % s_frames.size();
    frame.resize(size_t{width} * height * 4);
    fill(frame.data(), frame.size());
    dolphin_webgl_present(frame.data(), static_cast<int>(width), static_cast<int>(height));
  };

  // A glReadPixels into memory waits until the GPU has finished the frame, and this thread is
  // the video thread: the CPU thread then waits for it whenever the game idles (CoreTiming::Idle
  // syncs the GPU). So the frame is read into a pixel pack buffer, which doesn't wait, and taken
  // from there at the next swap, when the GPU has long finished it. The page shows each frame one
  // swap later. (Fence sync objects would say when it is ready, but WebGL only updates their
  // status between tasks, and this thread never returns to its event loop.)
  // $DOLPHIN_WEB_SYNC_READBACK reads each frame back at once, as before.
  static const bool sync_readback = std::getenv("DOLPHIN_WEB_SYNC_READBACK") != nullptr;
  if (sync_readback)
  {
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (s_frames_in_flight.load() < MAX_FRAMES_IN_FLIGHT)
    {
      present(m_backbuffer_width, m_backbuffer_height, [&](u8* data, size_t) {
        glReadPixels(0, 0, m_backbuffer_width, m_backbuffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                     data);
      });
    }
  }
  else
  {
    if (m_readback_buffer == 0)
      glGenBuffers(1, &m_readback_buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, m_readback_buffer);
    // The frame read at the last swap. The page could take it then (frames in flight only go
    // down meanwhile), so it is sent now.
    if (m_readback_pending)
    {
      m_readback_pending = false;
      present(m_readback_width, m_readback_height, [](u8* data, size_t size) {
        emscripten_glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(size),
                                      data);
      });
    }
    if (s_frames_in_flight.load() < MAX_FRAMES_IN_FLIGHT)
    {
      const size_t size = size_t{m_backbuffer_width} * m_backbuffer_height * 4;
      if (size != m_readback_size)
      {
        glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(size), nullptr,
                     GL_STREAM_READ);
        m_readback_size = size;
      }
      glReadPixels(0, 0, m_backbuffer_width, m_backbuffer_height, GL_RGBA, GL_UNSIGNED_BYTE,
                   nullptr);
      m_readback_width = m_backbuffer_width;
      m_readback_height = m_backbuffer_height;
      m_readback_pending = true;
    }
  }
  glBindBuffer(GL_PIXEL_PACK_BUFFER, pack_buffer);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, read_framebuffer);
}

void GLContextWebGL::SwapInterval(int interval)
{
  // Presentation is paced by the page, not by the context.
}

void* GLContextWebGL::GetFuncAddress(const std::string& name)
{
  return emscripten_webgl_get_proc_address(name.c_str());
}
