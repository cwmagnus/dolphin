// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Platform for the browser build (Emscripten).
//
// main() runs on a pthread (-sPROXY_TO_PTHREAD), so this "host thread" can block like on any other
// platform. The page (Source/Web/main.js) starts it with callMain() once a game has been chosen,
// and talks to it through the exported dolphin_web_* functions below. Rendering is done by
// GLContextWebGL on the emulation thread.

#include <algorithm>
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
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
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
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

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
// Asks the running game to shut down (like closing the window on desktop).
EMSCRIPTEN_KEEPALIVE void dolphin_web_request_shutdown()
{
  if (Platform* platform = s_web_platform.load())
    platform->RequestShutdown();
}

}
