// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Platform for the browser build (Emscripten).
//
// main() runs on a pthread (-sPROXY_TO_PTHREAD), so this "host thread" can block like on any other
// platform. The page (Source/Web/main.js) starts it with callMain() once a game has been chosen,
// and talks to it through the exported dolphin_web_* functions below. Rendering is done by
// GLContextWebGL on the emulation thread.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <cstring>
#include <string>
#include <thread>

#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/wasmfs.h>

#include "Common/Logging/Log.h"
#include "Common/WebStats.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/JitWasm/JitWasm.h"
#include "Core/System.h"
#include "DolphinNoGUI/Platform.h"
#include "VideoCommon/PerformanceMetrics.h"

// Emscripten's clock_gettime goes through the WASI clock_time_get import, which takes and
// returns its 64-bit values as BigInts: two allocations per call, and every steady_clock::now() is
// one (timers, waits with a timeout, the throttle). The monotonic and real time clocks come from
// the same sources here, emscripten_get_now() (performance.now()) and emscripten_date_now()
// (Date.now()), as plain doubles. This overrides libc's weak clock_gettime.
extern "C" int __clock_gettime(clockid_t clk, struct timespec* ts);
extern "C" int clock_gettime(clockid_t clk, struct timespec* ts)
{
  if (clk != CLOCK_MONOTONIC && clk != CLOCK_REALTIME)
    return __clock_gettime(clk, ts);
  const double ms = clk == CLOCK_MONOTONIC ? emscripten_get_now() : emscripten_date_now();
  const double seconds = std::floor(ms / 1000.0);
  ts->tv_sec = static_cast<time_t>(seconds);
  ts->tv_nsec = std::min(static_cast<long>((ms - seconds * 1000.0) * 1e6), 999'999'999L);
  return 0;
}

namespace
{
std::atomic<Platform*> s_web_platform{nullptr};

class PlatformWeb final : public Platform
{
public:
  PlatformWeb();
  ~PlatformWeb() override;

  void SetTitle(const std::string& title) override;
  void MainLoop() override;

  WindowSystemInfo GetWindowSystemInfo() const override;
};

PlatformWeb::PlatformWeb()
{
  s_web_platform.store(this);
}

PlatformWeb::~PlatformWeb()
{
  s_web_platform.store(nullptr);
}

void PlatformWeb::SetTitle(const std::string& title)
{
  std::fprintf(stdout, "%s\n", title.c_str());
  // The async call runs after this returns, so hand over a heap copy that the main thread frees.
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        if (Module['dolphinSetTitle'])
          Module['dolphinSetTitle'](UTF8ToString($0));
        _free($0);
      },
      strdup(title.c_str()));
}

void PlatformWeb::MainLoop()
{
  auto next_status = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (m_running.IsSet())
  {
    UpdateRunningFlag();
    Core::HostDispatchJobs(Core::System::GetInstance());
    const auto before = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (Common::WebStats::video_busy.load(std::memory_order_relaxed))
    {
      Common::WebStats::video_busy_us += std::chrono::duration_cast<std::chrono::microseconds>(
                                             std::chrono::steady_clock::now() - before)
                                             .count();
    }

    if (std::chrono::steady_clock::now() >= next_status)
    {
      next_status += std::chrono::seconds(5);
      Core::System& system = Core::System::GetInstance();
      const PerformanceMetrics& perf = system.GetPerfMetrics();
      // Emulated time, for measuring speed over longer spans than GetSpeed's sample window.
      const double emulated_seconds = static_cast<double>(system.GetCoreTiming().GetTicks()) /
                                      system.GetSystemTimers().GetTicksPerSecond();
      MAIN_THREAD_ASYNC_EM_ASM(
          {
            if (Module['dolphinSetStats'])
              Module['dolphinSetStats']($0, $1, $2, $3);
          },
          perf.GetVPS(), perf.GetFPS(), perf.GetSpeed(), emulated_seconds);
    }
  }
}

WindowSystemInfo PlatformWeb::GetWindowSystemInfo() const
{
  // There's no native window handle; any non-null surface tells backends not to run headless.
  static int s_surface_token;
  WindowSystemInfo wsi;
  wsi.type = WindowSystemType::Web;
  wsi.render_window = &s_surface_token;
  wsi.render_surface = &s_surface_token;
  return wsi;
}

}  // namespace

std::unique_ptr<Platform> Platform::CreateWebPlatform()
{
  return std::make_unique<PlatformWeb>();
}

void Platform::InitWebStorage()
{
  // Persistent storage: the browser's Origin Private File System, mounted at /opfs. The page
  // imports games into /opfs/Games, and the user directory lives in /opfs/User.
  // This runs on the main pthread, which is allowed to block on OPFS.
  backend_t opfs = wasmfs_create_opfs_backend();
  if (wasmfs_create_directory("/opfs", 0777, opfs) != 0)
    std::fprintf(stderr, "Could not mount OPFS at /opfs (already mounted?)\n");
}

extern "C" {
// For the page's slowdown log (Source/Web/slowlog.js, which has the same order): counters since
// the start, times in microseconds. Callable from any thread, writes `count` values at most.
EMSCRIPTEN_KEEPALIVE int dolphin_web_perf(double* values, int count)
{
  namespace Stats = Common::WebStats;
  const std::array<u64, 4> compiles = JitWasm::GetCompileCounts();
  const std::array<double, 34> counters{
      static_cast<double>(Stats::emulated_us),      static_cast<double>(Stats::frames),
      static_cast<double>(Stats::longest_frame_us.exchange(0)),
      static_cast<double>(Stats::throttle_us),      static_cast<double>(Stats::video_wait_us),
      static_cast<double>(Stats::video_busy_us),    static_cast<double>(Stats::swap_us),
      static_cast<double>(Stats::jit_all_us),       static_cast<double>(Stats::jit_all_blocks),
      static_cast<double>(Stats::jit_install_us),   static_cast<double>(Stats::jit_modules),
      static_cast<double>(Stats::shader_compile_us), static_cast<double>(Stats::shader_compiles),
      static_cast<double>(Stats::readback_us),      static_cast<double>(Stats::readbacks),
      static_cast<double>(Stats::texture_us),       static_cast<double>(Stats::draw_calls),
      static_cast<double>(Stats::primitives),       static_cast<double>(compiles[1]),
      static_cast<double>(compiles[2]),             static_cast<double>(compiles[3]),
      Core::System::GetInstance().IsDualCoreMode() ? 1.0 : 0.0,
      static_cast<double>(Stats::late_frames),      static_cast<double>(Stats::disc_wait_us),
      static_cast<double>(Stats::disc_read_us),     static_cast<double>(Stats::disc_bytes),
      static_cast<double>(Stats::ios_us),           static_cast<double>(Stats::sound_gaps),
      static_cast<double>(Stats::sound_gap_us),     static_cast<double>(Stats::sound_skips),
      static_cast<double>(Stats::sound_skip_us),
      static_cast<double>(Stats::sound_longest_wait_us.exchange(0)),
      static_cast<double>(Stats::sound_buffered_us),
      static_cast<double>(Stats::sound_target_us)};
  const int written = std::min<int>(count, static_cast<int>(counters.size()));
  std::copy_n(counters.begin(), written, values);
  return written;
}

// Asks the running game to shut down (like closing the window on desktop).
EMSCRIPTEN_KEEPALIVE void dolphin_web_request_shutdown()
{
  if (Platform* platform = s_web_platform.load())
    platform->RequestShutdown();
}

}
