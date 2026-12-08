// Copyright 2018 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <thread>

#include "Core/Core.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"
#include "DolphinNoGUI/Platform.h"
#include "VideoCommon/PerformanceMetrics.h"

namespace
{
class PlatformHeadless final : public Platform
{
public:
  void SetTitle(const std::string& title) override;
  void MainLoop() override;

  WindowSystemInfo GetWindowSystemInfo() const override;
};

void PlatformHeadless::SetTitle(const std::string& title)
{
  std::fprintf(stdout, "%s\n", title.c_str());
}

void PlatformHeadless::MainLoop()
{
#ifdef __EMSCRIPTEN__
  // There's no window to show progress in, so periodically report emulation speed. This is how
  // the Node.js test build shows that emulation is running.
  auto next_status = std::chrono::steady_clock::now() + std::chrono::seconds(2);
#endif
  while (m_running.IsSet())
  {
    UpdateRunningFlag();
    Core::HostDispatchJobs(Core::System::GetInstance());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
#ifdef __EMSCRIPTEN__
    if (std::chrono::steady_clock::now() >= next_status)
    {
      next_status += std::chrono::seconds(2);
      auto& system = Core::System::GetInstance();
      const PerformanceMetrics& perf = system.GetPerfMetrics();
      std::fprintf(stdout, "[status] VPS %.1f  FPS %.1f  speed %.0f%%  PC %08x\n", perf.GetVPS(),
                   perf.GetFPS(), perf.GetSpeed() * 100.0, system.GetPPCState().pc);
      std::fflush(stdout);
    }
#endif
  }
}

WindowSystemInfo PlatformHeadless::GetWindowSystemInfo() const
{
  WindowSystemInfo wsi;
  wsi.type = WindowSystemType::Headless;
  wsi.display_connection = nullptr;
  wsi.render_window = nullptr;
  wsi.render_surface = nullptr;
  return wsi;
}

}  // namespace

std::unique_ptr<Platform> Platform::CreateHeadlessPlatform()
{
  return std::make_unique<PlatformHeadless>();
}
