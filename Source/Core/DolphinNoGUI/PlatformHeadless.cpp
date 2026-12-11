// Copyright 2018 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <thread>

#include "Common/WebStats.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/JitWasm/JitWasm.h"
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
  bool selftest_reported = false;
#endif
  while (m_running.IsSet())
  {
    UpdateRunningFlag();
    Core::HostDispatchJobs(Core::System::GetInstance());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
#ifdef __EMSCRIPTEN__
    // Tools/web/make-test-dol.py --selftest: once the program has finished, print a checksum of
    // its register dump and buffer so CPU cores can be compared.
    if (!selftest_reported)
    {
      auto& memory = Core::System::GetInstance().GetMemory();
      const u8* ram = memory.GetRAM();
      if (ram && Common::swap32(ram + 0x2FF0) == 0xD0D0CAFE)
      {
        u32 hash = 2166136261u;
        auto mix = [&](u32 physical, u32 size) {
          for (u32 i = 0; i < size; i++)
            hash = (hash ^ ram[physical + i]) * 16777619u;
        };
        mix(0x3000, 0x88);
        mix(0x100000, 0x100);
        std::fprintf(stdout, "[selftest] checksum %08x\n", hash);
        std::fflush(stdout);
        selftest_reported = true;
      }
    }
    if (std::chrono::steady_clock::now() >= next_status)
    {
      next_status += std::chrono::seconds(2);
      auto& system = Core::System::GetInstance();
      const PerformanceMetrics& perf = system.GetPerfMetrics();
      // Emulated seconds since boot; its rate of change against real time is the actual speed.
      const double emulated = static_cast<double>(system.GetCoreTiming().GetTicks()) /
                              system.GetSystemTimers().GetTicksPerSecond();
      std::fprintf(stdout,
                   "[status] VPS %.1f  FPS %.1f  speed %.0f%%  emulated %.3fs  instructions %.1fM  "
                   "blocks %.1fM  PC %08x\n",
                   perf.GetVPS(), perf.GetFPS(), perf.GetSpeed() * 100.0, emulated,
                   static_cast<double>(JitWasm::GetExecutedInstructions()) / 1e6,
                   static_cast<double>(JitWasm::GetExecutedBlocks()) / 1e6,
                   system.GetPPCState().pc);
      if (JitWasm::GetExecutedBlocks() != 0)
      {
        const auto exits = JitWasm::GetExitCounts();
        std::fprintf(stdout,
                     "[exits] linked %.1fM  map %.1fM  cached %.1fM  returned %.1fM (downcount %.1fM)  "
                     "exceptions %.1fM  dispatcher entries %.1fM\n",
                     exits[0] / 1e6, exits[1] / 1e6, exits[5] / 1e6, exits[2] / 1e6, exits[4] / 1e6,
                     exits[3] / 1e6, exits[6] / 1e6);
      }
      const auto compiles = JitWasm::GetCompileCounts();
      std::fprintf(stdout,
                   "[jit] compiled %llu  cache clears %llu  installed %llu (%.1f MiB)  "
                   "yields %llu  skips %llu  time %.0f ms (%u blocks), compiling %.0f ms, "
                   "installing %.0f ms\n",
                   static_cast<unsigned long long>(compiles[0]),
                   static_cast<unsigned long long>(compiles[1]),
                   static_cast<unsigned long long>(compiles[3]), compiles[2] / 1048576.0,
                   static_cast<unsigned long long>(JitWasm::GetYieldCounts()[0]),
                   static_cast<unsigned long long>(JitWasm::GetYieldCounts()[1]),
                   Common::WebStats::jit_all_us / 1000.0, Common::WebStats::jit_all_blocks.load(),
                   Common::WebStats::jit_compile_us / 1000.0,
                   Common::WebStats::jit_install_us / 1000.0);
      JitWasm::WriteBlockProfile();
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
