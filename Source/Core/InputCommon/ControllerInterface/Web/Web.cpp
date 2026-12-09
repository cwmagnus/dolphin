// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/ControllerInterface/Web/Web.h"

#include <array>
#include <atomic>
#include <cstring>
#include <string>

#include <emscripten/emscripten.h>

#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"

namespace
{
constexpr std::array KEY_NAMES = {
    "A",      "B",     "C",     "D",     "E",     "F",      "G",         "H",
    "I",      "J",     "K",     "L",     "M",     "N",      "O",         "P",
    "Q",      "R",     "S",     "T",     "U",     "V",      "W",         "X",
    "Y",      "Z",     "0",     "1",     "2",     "3",      "4",         "5",
    "6",      "7",     "8",     "9",     "Up",    "Down",   "Left",      "Right",
    "Return", "Shift", "Ctrl",  "Alt",   "space", "Escape", "BackSpace", "Tab",
};

// Written from the browser's main thread (or Node's), read from the emulation threads.
std::array<std::atomic<bool>, KEY_NAMES.size()> s_keys{};

class Key final : public ciface::Core::Device::Input
{
public:
  explicit Key(u32 index) : m_index(index) {}
  std::string GetName() const override { return KEY_NAMES[m_index]; }
  ControlState GetState() const override
  {
    return s_keys[m_index].load(std::memory_order_relaxed) ? 1.0 : 0.0;
  }

private:
  u32 m_index;
};

class KeyboardDevice final : public ciface::Core::Device
{
public:
  KeyboardDevice()
  {
    for (u32 i = 0; i < KEY_NAMES.size(); i++)
      AddInput(new Key(i));
  }

  std::string GetName() const override { return "Keyboard"; }
  std::string GetSource() const override { return "Web"; }
  // Make it the default device for the default controller mappings.
  int GetSortPriority() const override { return 5; }
};

class WebInputBackend final : public ciface::InputBackend
{
public:
  using ciface::InputBackend::InputBackend;
  void PopulateDevices() override
  {
    GetControllerInterface().AddDevice(std::make_shared<KeyboardDevice>());
  }
};
}  // namespace

namespace ciface::Web
{
std::unique_ptr<ciface::InputBackend> CreateInputBackend(ControllerInterface* controller_interface)
{
  return std::make_unique<WebInputBackend>(controller_interface);
}
}  // namespace ciface::Web

extern "C" {
// Presses (pressed != 0) or releases a key of the Web keyboard device. Returns 0 for unknown keys.
EMSCRIPTEN_KEEPALIVE int dolphin_web_set_key(const char* name, int pressed)
{
  for (u32 i = 0; i < KEY_NAMES.size(); i++)
  {
    if (std::strcmp(KEY_NAMES[i], name) == 0)
    {
      s_keys[i].store(pressed != 0, std::memory_order_relaxed);
      return 1;
    }
  }
  return 0;
}
}
