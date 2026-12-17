// Copyright 2018 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "Common/WebStats.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/SystemTimers.h"
#include "Core/PowerPC/JitWasm/JitWasm.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/State.h"
#include "Core/System.h"
#include "DolphinNoGUI/Platform.h"
#include "VideoCommon/PerformanceMetrics.h"

#ifdef __EMSCRIPTEN__
extern "C" int dolphin_web_set_key(const char* name, int pressed);
#endif

namespace
{
#ifdef __EMSCRIPTEN__
// Runs that do the same thing every time, for comparing them (Tools/web/web-bisect.sh), driven
// from CoreTiming::g_web_advance_hook on the CPU thread at every timeslice:
// - $DOLPHIN_INPUT_EMULATED: $DOLPHIN_INPUT_SCRIPT's times (see Tools/web/node-pre.js, which
//   leaves the script alone then) count emulated milliseconds from this run's first timeslice
//   instead of wall-clock time, so input reaches the game at the same emulated moment every run.
// - $DOLPHIN_TRACE=path: one line per timeslice, "ticks pc hash", the hash covering the GPRs,
//   FPRs, CR, XER, LR, CTR and MSR. Two runs' traces show the first timeslice where they differ.
// - $DOLPHIN_TRACE_DUMP=ticks: prints all those registers at the first timeslice at or after
//   that emulated time.
// With $DOLPHIN_JITWASM_DETERMINISTIC and single core, runs are then repeatable.
namespace WebDeterminism
{
struct Event
{
  u64 at_ms;
  enum class Kind { Down, Up, Save, Exit } kind;
  std::string arg;
};
std::vector<Event> s_events;
size_t s_next = 0;
bool s_started = false;
u64 s_base = 0;
u64 s_last_ticks = 0;
u64 s_ticks_per_second = 1;
std::FILE* s_trace = nullptr;
u64 s_dump_at = 0;

u32 StateHash(const PowerPC::PowerPCState& ppc)
{
  u32 hash = 2166136261u;
  const auto mix = [&](const void* data, size_t size) {
    const u8* bytes = static_cast<const u8*>(data);
    for (size_t i = 0; i < size; i++)
      hash = (hash ^ bytes[i]) * 16777619u;
  };
  mix(ppc.gpr, sizeof(ppc.gpr));
  mix(ppc.ps, sizeof(ppc.ps));
  const u32 extra[] = {ppc.cr.Get(), ppc.GetXER().Hex, ppc.spr[SPR_LR], ppc.spr[SPR_CTR],
                       ppc.msr.Hex};
  mix(extra, sizeof(extra));
  return hash;
}

void Dump(const PowerPC::PowerPCState& ppc, u64 ticks)
{
  std::fprintf(stdout, "[trace] registers at ticks %llu, pc %08x:\n",
               static_cast<unsigned long long>(ticks), ppc.pc);
  for (u32 r = 0; r < 32; r += 4)
  {
    std::fprintf(stdout, "  r%-2u %08x %08x %08x %08x\n", r, ppc.gpr[r], ppc.gpr[r + 1],
                 ppc.gpr[r + 2], ppc.gpr[r + 3]);
  }
  for (u32 r = 0; r < 32; r++)
  {
    std::fprintf(stdout, "  f%-2u %016llx %016llx\n", r,
                 static_cast<unsigned long long>(ppc.ps[r].PS0AsU64()),
                 static_cast<unsigned long long>(ppc.ps[r].PS1AsU64()));
  }
  std::fprintf(stdout, "  cr %08x xer %08x lr %08x ctr %08x msr %08x\n", ppc.cr.Get(),
               ppc.GetXER().Hex, ppc.spr[SPR_LR], ppc.spr[SPR_CTR], ppc.msr.Hex);
  std::fflush(stdout);
}

void OnAdvance(u64 ticks)
{
  Core::System& system = Core::System::GetInstance();
  // The timeline starts at the first timeslice, and again after a state load (-s loads it once
  // the boot has begun), which moves emulated time: by more than a second, or back.
  if (!s_started || ticks < s_last_ticks || ticks - s_last_ticks > s_ticks_per_second)
  {
    s_started = true;
    s_base = ticks;
    s_next = 0;
    s_ticks_per_second = std::max<u64>(system.GetSystemTimers().GetTicksPerSecond(), 1);
  }
  s_last_ticks = ticks;
  const u64 ms = (ticks - s_base) * 1000 / s_ticks_per_second;
  for (; s_next < s_events.size() && s_events[s_next].at_ms <= ms; s_next++)
  {
    const Event& e = s_events[s_next];
    switch (e.kind)
    {
    case Event::Kind::Down:
    case Event::Kind::Up:
      dolphin_web_set_key(e.arg.c_str(), e.kind == Event::Kind::Down ? 1 : 0);
      break;
    case Event::Kind::Save:
      std::fprintf(stdout, "[input] emulated %llu ms: save state %s\n",
                   static_cast<unsigned long long>(ms), e.arg.c_str());
      State::SaveAs(system, e.arg);
      break;
    case Event::Kind::Exit:
      std::fprintf(stdout, "[input] emulated %llu ms: exit\n", static_cast<unsigned long long>(ms));
      Core::QueueHostJob([](Core::System& s) { Core::Stop(s); });
      break;
    }
  }
  const PowerPC::PowerPCState& ppc = system.GetPPCState();
  if (s_trace)
  {
    std::fprintf(s_trace, "%llu %08x %08x\n", static_cast<unsigned long long>(ticks), ppc.pc,
                 StateHash(ppc));
  }
  if (s_dump_at != 0 && ticks >= s_dump_at)
  {
    Dump(ppc, ticks);
    s_dump_at = 0;
  }
}

void Install()
{
  const bool emulated_input = std::getenv("DOLPHIN_INPUT_EMULATED") != nullptr;
  if (const char* script = emulated_input ? std::getenv("DOLPHIN_INPUT_SCRIPT") : nullptr)
  {
    std::string text = script;
    size_t start = 0;
    while (start <= text.size())
    {
      size_t end = text.find(',', start);
      if (end == std::string::npos)
        end = text.size();
      const std::string entry = text.substr(start, end - start);
      start = end + 1;
      const size_t c1 = entry.find(':');
      if (c1 == std::string::npos)
        continue;
      const size_t c2 = entry.find(':', c1 + 1);
      const u64 at = std::strtoull(entry.c_str(), nullptr, 10);
      const std::string key = entry.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
      const std::string rest = c2 == std::string::npos ? "" : entry.substr(c2 + 1);
      if (key == "@save")
        s_events.push_back({at, Event::Kind::Save, rest});
      else if (key == "@exit")
        s_events.push_back({at, Event::Kind::Exit, ""});
      else
      {
        const u64 hold = rest.empty() ? 150 : std::strtoull(rest.c_str(), nullptr, 10);
        s_events.push_back({at, Event::Kind::Down, key});
        s_events.push_back({at + hold, Event::Kind::Up, key});
      }
    }
    std::stable_sort(s_events.begin(), s_events.end(),
                     [](const Event& a, const Event& b) { return a.at_ms < b.at_ms; });
  }
  if (const char* path = std::getenv("DOLPHIN_TRACE"))
  {
    s_trace = std::fopen(path, "w");
    if (s_trace)
      std::setvbuf(s_trace, nullptr, _IOFBF, 1 << 20);
  }
  if (const char* at = std::getenv("DOLPHIN_TRACE_DUMP"))
    s_dump_at = std::strtoull(at, nullptr, 10);
  if (!s_events.empty() || s_trace || s_dump_at != 0)
    CoreTiming::g_web_advance_hook = &OnAdvance;
}
}  // namespace WebDeterminism
#endif

class PlatformHeadless final : public Platform
{
public:
#ifdef __EMSCRIPTEN__
  PlatformHeadless() { WebDeterminism::Install(); }
  ~PlatformHeadless() override
  {
    if (WebDeterminism::s_trace)
      std::fclose(WebDeterminism::s_trace);
  }
#endif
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
                   "time %.0f ms (%u blocks), compiling %.0f ms, "
                   "installing %.0f ms\n",
                   static_cast<unsigned long long>(compiles[0]),
                   static_cast<unsigned long long>(compiles[1]),
                   static_cast<unsigned long long>(compiles[3]), compiles[2] / 1048576.0,
                   Common::WebStats::jit_all_us / 1000.0, Common::WebStats::jit_all_blocks.load(),
                   Common::WebStats::jit_compile_us / 1000.0,
                   Common::WebStats::jit_install_us / 1000.0);
      const JitWasmWaitRounds::Stats& waits = JitWasmWaitRounds::GetStats();
      std::fprintf(stdout,
                   "[wait] tried %llu  proved %llu  skipped %llu times, %llu rounds, %.1fM cycles\n",
                   static_cast<unsigned long long>(waits.tries),
                   static_cast<unsigned long long>(waits.proofs),
                   static_cast<unsigned long long>(waits.skips),
                   static_cast<unsigned long long>(waits.rounds), waits.cycles / 1e6);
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
