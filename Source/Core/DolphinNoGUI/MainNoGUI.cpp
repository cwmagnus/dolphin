// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinNoGUI/Platform.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <malloc.h>
#endif
#include <OptionParser.h>
#include <csignal>
#include <cstdio>
#include <string>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#else
#include <windows.h>
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#endif

#include "Common/Event.h"
#include "Common/FileUtil.h"
#include "Common/Functional.h"
#include "Common/NandPaths.h"
#include "Common/ScopeGuard.h"
#include "Core/Boot/Boot.h"
#include "Core/BootManager.h"
#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/DolphinAnalytics.h"
#include "Core/FifoPlayer/FifoDataFile.h"
#include "Core/FifoPlayer/FifoRecorder.h"
#include "Core/HW/CPU.h"
#include "Core/HW/EXI/EXI.h"
#include "Core/Host.h"
#include "Core/State.h"
#include "Core/System.h"
#ifdef __EMSCRIPTEN__
#include "Core/PowerPC/JitWasm/JitWasmVerify.h"
#endif

#include "UICommon/CommandLineParse.h"
#ifdef USE_DISCORD_PRESENCE
#include "UICommon/DiscordPresence.h"
#endif
#include "UICommon/UICommon.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/Present.h"

static std::unique_ptr<Platform> s_platform;

static void signal_handler(int)
{
  constexpr char message[] = "A signal was received. A second signal will force Dolphin to stop.\n";
#ifdef _WIN32
  puts(message);
#else
  if (write(STDERR_FILENO, message, sizeof(message)) < 0)
  {
  }
#endif

  s_platform->RequestShutdown();
}

std::vector<std::string> Host_GetPreferredLocales()
{
  return {};
}

void Host_PPCSymbolsChanged()
{
}

void Host_PPCBreakpointsChanged()
{
}

bool Host_UIBlocksControllerState()
{
  return false;
}

void Host_Message(const HostMessageID id)
{
  if (id == HostMessageID::WMUserStop)
    s_platform->Stop();
}

void Host_UpdateTitle(const std::string& title)
{
  s_platform->SetTitle(title);
}

void Host_UpdateDisasmDialog()
{
}

void Host_JitCacheInvalidation()
{
}

void Host_JitProfileDataWiped()
{
}

void Host_RequestRenderWindowSize(int width, int height)
{
}

bool Host_RendererHasFocus()
{
  return s_platform->IsWindowFocused();
}

bool Host_RendererHasFullFocus()
{
  // Mouse capturing isn't implemented
  return Host_RendererHasFocus();
}

bool Host_RendererIsFullscreen()
{
  return s_platform->IsWindowFullscreen();
}

bool Host_TASInputHasFocus()
{
  return false;
}

void Host_YieldToUI()
{
}

void Host_TitleChanged()
{
#ifdef USE_DISCORD_PRESENCE
  Discord::UpdateDiscordPresence();
#endif
}

void Host_UpdateDiscordClientID(const std::string& client_id)
{
#ifdef USE_DISCORD_PRESENCE
  Discord::UpdateClientID(client_id);
#endif
}

bool Host_UpdateDiscordPresenceRaw(const std::string& details, const std::string& state,
                                   const std::string& large_image_key,
                                   const std::string& large_image_text,
                                   const std::string& small_image_key,
                                   const std::string& small_image_text,
                                   const int64_t start_timestamp, const int64_t end_timestamp,
                                   const int party_size, const int party_max)
{
#ifdef USE_DISCORD_PRESENCE
  return Discord::UpdateDiscordPresenceRaw(details, state, large_image_key, large_image_text,
                                           small_image_key, small_image_text, start_timestamp,
                                           end_timestamp, party_size, party_max);
#else
  return false;
#endif
}

std::unique_ptr<GBAHostInterface> Host_CreateGBAHost(std::weak_ptr<HW::GBA::Core> core)
{
  return nullptr;
}

static std::unique_ptr<Platform> GetPlatform(const optparse::Values& options)
{
  std::string platform_name = static_cast<const char*>(options.get("platform"));

#if HAVE_X11
  if (platform_name == "x11" || platform_name.empty())
    return Platform::CreateX11Platform();
#endif

#ifdef __linux__
  if (platform_name == "fbdev" || platform_name.empty())
    return Platform::CreateFBDevPlatform();
#endif

#ifdef _WIN32
  if (platform_name == "win32" || platform_name.empty())
    return Platform::CreateWin32Platform();
#endif
#ifdef __APPLE__
  if (platform_name == "macos" || platform_name.empty())
    return Platform::CreateMacOSPlatform();
#endif
#ifdef DOLPHIN_WEB
  if (platform_name == "web" || platform_name.empty())
    return Platform::CreateWebPlatform();
#endif

  if (platform_name == "headless" || platform_name.empty())
    return Platform::CreateHeadlessPlatform();

  return nullptr;
}

#if defined(_WIN32) || defined(DOLPHIN_WEB)
#define main app_main
#endif

int main(const int argc, char* argv[])
{
#ifdef DOLPHIN_WEB
  // Game paths on the command line point into persistent storage, so mount it first.
  Platform::InitWebStorage();
#endif

  const auto parser =
      CommandLineParse::CreateParser(CommandLineParse::ParserOptions::OmitGUIOptions);
  parser->add_option("-p", "--platform")
      .action("store")
      .help("Window platform to use [%choices]")
      .choices({"headless"
#ifdef __linux__
                ,
                "fbdev"
#endif
#if HAVE_X11
                ,
                "x11"
#endif
#ifdef _WIN32
                ,
                "win32"
#endif
#ifdef __APPLE__
                ,
                "macos"
#endif
#ifdef DOLPHIN_WEB
                ,
                "web"
#endif
      });

  optparse::Values& options = CommandLineParse::ParseArguments(parser.get(), argc, argv);
  std::vector<std::string> args = parser->args();

  std::optional<std::string> save_state_path;
  if (options.is_set("save_state"))
  {
    save_state_path = static_cast<const char*>(options.get("save_state"));
  }

  std::unique_ptr<BootParameters> boot;
  bool game_specified = false;
  if (options.is_set("exec"))
  {
    const std::list<std::string> paths_list = options.all("exec");
    const std::vector<std::string> paths{std::make_move_iterator(std::begin(paths_list)),
                                         std::make_move_iterator(std::end(paths_list))};
    boot = BootParameters::GenerateFromFile(
        paths, BootSessionData(save_state_path, DeleteSavestateAfterBoot::No));
    game_specified = true;
  }
  else if (options.is_set("nand_title"))
  {
    const std::string hex_string = static_cast<const char*>(options.get("nand_title"));
    if (hex_string.length() != 16)
    {
      fprintf(stderr, "Invalid title ID\n");
      parser->print_help();
      return 1;
    }
    const u64 title_id = std::stoull(hex_string, nullptr, 16);
    boot = std::make_unique<BootParameters>(BootParameters::NANDTitle{title_id});
  }
  else if (args.size())
  {
    boot = BootParameters::GenerateFromFile(
        args.front(), BootSessionData(save_state_path, DeleteSavestateAfterBoot::No));
    args.erase(args.begin());
    game_specified = true;
  }
  else
  {
    parser->print_help();
    return 0;
  }

  std::string user_directory;
  if (options.is_set("user"))
    user_directory = static_cast<const char*>(options.get("user"));

  s_platform = GetPlatform(options);
  if (!s_platform || !s_platform->Init())
  {
    fprintf(stderr, "No platform found, or failed to initialize.\n");
    return 1;
  }

  const WindowSystemInfo wsi = s_platform->GetWindowSystemInfo();

  UICommon::SetUserDirectory(user_directory);
#ifdef __EMSCRIPTEN__
  // The browser's user directory starts empty, and some of Dolphin's files are only written into
  // folders that exist (the shader cache's pipeline list in Cache, for one).
  UICommon::CreateDirectories();
#endif
  UICommon::Init();
  UICommon::InitControllers(wsi);

  Common::ScopeGuard ui_common_guard([] {
    UICommon::ShutdownControllers();
    UICommon::Shutdown();
  });

  if (save_state_path && !game_specified)
  {
    fprintf(stderr, "A save state cannot be loaded without specifying a game to launch.\n");
    return 1;
  }

  auto core_state_changed_hook = Core::AddOnStateChangedCallback([](const Core::State state) {
    if (state == Core::State::Uninitialized)
      s_platform->Stop();
  });

#ifdef _WIN32
  std::signal(SIGINT, signal_handler);
  std::signal(SIGTERM, signal_handler);
#else
  // Shut down cleanly on SIGINT and SIGTERM
  struct sigaction sa;
  sa.sa_handler = signal_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART | SA_RESETHAND;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
#endif

#ifdef DOLPHIN_WEB
  // Tells the page whether a state it asked for was loaded (dolphin_web_load_state, or the one the
  // game starts from).
  State::SetOnAfterLoadCallback([] {
    MAIN_THREAD_ASYNC_EM_ASM(
        {
          if (Module['dolphinStateLoaded'])
            Module['dolphinStateLoaded'](!!$0);
        },
        State::WasLastLoadSuccessful() ? 1 : 0);
  });
#endif

  DolphinAnalytics::Instance().ReportDolphinStart("nogui");

  if (!BootManager::BootCore(Core::System::GetInstance(), std::move(boot), wsi))
  {
    fprintf(stderr, "Could not boot the specified file\n");
    return 1;
  }

#ifdef USE_DISCORD_PRESENCE
  Discord::UpdateDiscordPresence();
#endif

  s_platform->MainLoop();
  Core::Stop(Core::System::GetInstance());

  Core::Shutdown(Core::System::GetInstance());
  s_platform.reset();

#ifdef __EMSCRIPTEN__
  // $DOLPHIN_JITWASM_VERIFY found a difference: exit with code 3 for scripts.
  if (JitWasmVerify::g_failed)
  {
    std::fflush(nullptr);
    emscripten_force_exit(3);
  }
#endif
  return 0;
}

#ifdef _WIN32
int wmain(int, wchar_t*[], wchar_t*[])
{
  std::vector<std::string> args = Common::CommandLineToUtf8Argv(GetCommandLineW());
  const int argc = static_cast<int>(args.size());
  std::vector<char*> argv(args.size());
  for (size_t i = 0; i < args.size(); ++i)
    argv[i] = args[i].data();

  return main(argc, argv.data());
}

#undef main
#endif

#ifdef DOLPHIN_WEB
#undef main
int main(const int argc, char* argv[])
{
  const int result = app_main(argc, argv);
  // The runtime stays alive after main() returns, so tell the page explicitly.
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        if (Module['dolphinStopped'])
          Module['dolphinStopped']($0);
      },
      result);
  return result;
}
#endif

#ifdef __EMSCRIPTEN__
extern "C" {
// The bytes allocated with malloc, for $DOLPHIN_MEM_REPORT (Tools/web/node-pre.js).
EMSCRIPTEN_KEEPALIVE unsigned dolphin_web_malloc_in_use()
{
  return static_cast<unsigned>(mallinfo().uordblks);
}

// Saves a state to `path` (e.g. /opfs/User/StateSaves/name.sav). The file is written in the
// background. Called by the page (dolphinSaveState in Source/Web/main.js) and by Node input
// scripts (Tools/web/node-pre.js).
// Whether a game is running or paused: states can be saved and loaded then.
static bool IsRunningOrPaused(Core::System& system)
{
  const Core::State state = Core::GetState(system);
  return state == Core::State::Running || state == Core::State::Paused;
}

// Runs `function` on the CPU thread, also while the game is paused: Core::RunOnCPUThread then runs
// it on the calling thread, but in single core the CPU thread is the one with the WebGL context.
// Called on the host thread. While paused it returns once `function` has run, so that a resume
// that comes next doesn't start the game in the middle of it.
static void RunOnCPUThreadEvenPaused(Core::System& system,
                                     Common::MoveOnlyFunction<void()> function)
{
  if (Core::GetState(system) != Core::State::Paused)
  {
    Core::RunOnCPUThread(system, std::move(function));
    return;
  }
  Common::Event done;
  {
    // The guard's end wakes the CPU thread, which runs its jobs while it waits to go on.
    const Core::CPUThreadGuard guard(system);
    system.GetCPU().AddCPUThreadJob([&done, function = std::move(function)]() mutable {
      function();
      done.Set();
    });
  }
  done.Wait();
}

EMSCRIPTEN_KEEPALIVE void dolphin_web_save_state(const char* path)
{
  Core::QueueHostJob([path = std::string(path)](Core::System& system) {
    if (!IsRunningOrPaused(system))
      return;
    File::CreateFullPath(path);
    RunOnCPUThreadEvenPaused(system, [&system, path] { State::SaveAs(system, path); });
  });
}

// Records the drawing commands of the next `frames` frames to `path`, a FIFO log that Dolphin's
// FIFO player and Tools/web/web-fifo.sh play. For development (recordFifo in main.js).
EMSCRIPTEN_KEEPALIVE void dolphin_web_record_fifo(const char* path, int frames)
{
  Core::QueueHostJob([path = std::string(path), frames](Core::System& system) {
    if (!IsRunningOrPaused(system))
      return;
    File::CreateFullPath(path);
    system.GetFifoRecorder().StartRecording(frames, [path] {
      Core::QueueHostJob([path](Core::System& system_) {
        FifoDataFile* const file = system_.GetFifoRecorder().GetRecordedFile();
        const bool saved = file && file->Save(path);
        fmt::print(stderr, "FIFO log {}: {}\n", saved ? "saved" : "not saved", path);
      });
    });
  });
}

// Whether emulation is held to the game's own speed (50 or 60 frames per second) or runs as fast
// as it can. Called by the page (the "Limit to normal speed" setting in Source/Web/main.js), also
// while a game runs.
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_speed_limit(int limited)
{
  // While starting or stopping, the config layer this writes to may not exist; the setting is
  // passed on the command line at the next start anyway.
  if (!Core::IsRunning(Core::System::GetInstance()))
    return;
  Config::SetCurrent(Config::MAIN_EMULATION_SPEED, limited ? 1.0f : 0.0f);
}

// Pauses or resumes the game (the embedding protocol's pause and resume, Source/Web/EMBEDDING.md).
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_paused(int paused)
{
  Core::QueueHostJob([paused](Core::System& system) {
    if (IsRunningOrPaused(system))
      Core::SetState(system, paused ? Core::State::Paused : Core::State::Running);
  });
}

// Loads a state from `path` into the running game, in the background like saving one.
EMSCRIPTEN_KEEPALIVE void dolphin_web_load_state(const char* path)
{
  Core::QueueHostJob([path = std::string(path)](Core::System& system) {
    if (IsRunningOrPaused(system))
      RunOnCPUThreadEvenPaused(system, [&system, path] { State::LoadAs(system, path); });
  });
}

// Presents the last picture again if the game is paused, when no new one comes: for a capture
// (dolphin_web_request_capture) asked for before this.
EMSCRIPTEN_KEEPALIVE void dolphin_web_refresh_picture()
{
  Core::QueueHostJob([](Core::System& system) {
    if (Core::GetState(system) != Core::State::Paused)
      return;
    RunOnCPUThreadEvenPaused(system, [] {
      AsyncRequests::GetInstance()->PushEvent([] {
        if (g_presenter)
          g_presenter->Present();
      });
    });
  });
}

// The running game's ID, and the folder its own save is in (not its save states): its title's
// data on the Wii's NAND, or the GameCube memory card folder of slot A, whose files of this game
// have its four-letter code in their names. Two lines, for the page (gameSaveFiles in main.js).
EMSCRIPTEN_KEEPALIVE const char* dolphin_web_game_save_info()
{
  static std::string info;
  Core::System& system = Core::System::GetInstance();
  const SConfig& config = SConfig::GetInstance();
  info = config.GetGameID() + '\n';
  if (system.IsWii())
    info += Common::GetTitleDataPath(config.GetTitleID(), Common::FromWhichRoot::Configured);
  else
    info += Config::GetGCIFolderPath(ExpansionInterface::Slot::A, config.m_region);
  return info.c_str();
}
}
#endif
