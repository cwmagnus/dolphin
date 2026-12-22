// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "InputCommon/ControllerInterface/Web/Web.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <string>

#include <emscripten/emscripten.h>

#include "Common/Config/Config.h"
#include "Core/Config/SYSCONFSettings.h"
#include "InputCommon/ControllerInterface/ControllerInterface.h"
#include "InputCommon/ControllerInterface/CoreDevice.h"

namespace
{
constexpr std::array KEY_NAMES = {
    "A",      "B",     "C",    "D",   "E",     "F",      "G",         "H",    "I",    "J",
    "K",      "L",     "M",    "N",   "O",     "P",      "Q",         "R",    "S",    "T",
    "U",      "V",     "W",    "X",   "Y",     "Z",      "0",         "1",    "2",    "3",
    "4",      "5",     "6",    "7",   "8",     "9",      "Up",        "Down", "Left", "Right",
    "Return", "Shift", "Ctrl", "Alt", "space", "Escape", "BackSpace", "Tab",
};

// Written from the browser's main thread (or Node's), read from the emulation threads.
std::array<std::atomic<bool>, KEY_NAMES.size()> s_keys{};
// What a game controller adds to each key, 0 to 1 (dolphin_web_set_pad_input): the page maps a
// controller's buttons and sticks onto the keys the default mappings use, so a stick pushed part
// way presses its arrow keys part way. A key's state is the larger of the two, so the keyboard and
// a controller never release each other's presses.
std::array<std::atomic<float>, KEY_NAMES.size()> s_pad_keys{};

class Key final : public ciface::Core::Device::Input
{
public:
  explicit Key(u32 index, const char* alias = nullptr)
      : m_index(index), m_name(alias ? alias : KEY_NAMES[index])
  {
  }
  std::string GetName() const override { return m_name; }
  ControlState GetState() const override
  {
    const ControlState pressed = s_keys[m_index].load(std::memory_order_relaxed) ? 1.0 : 0.0;
    return std::max<ControlState>(pressed, s_pad_keys[m_index].load(std::memory_order_relaxed));
  }

private:
  u32 m_index;
  const char* m_name;
};

// The mouse: its position over the canvas, -1 to 1 on each axis (y down), and three buttons
// (left, right, middle), named as the default Wii Remote mapping names them ("Cursor X+",
// "Click 0"...): pointing, A, B and shake.
std::array<std::atomic<float>, 2> s_cursor{};
std::array<std::atomic<bool>, 3> s_mouse_buttons{};
std::array<std::atomic<float>, 3> s_pad_mouse_buttons{};

// The page's choice of what is plugged into the Wii Remotes; -1: as configured.
std::atomic<int> s_wiimote_extension{-1};

class MouseButton final : public ciface::Core::Device::Input
{
public:
  explicit MouseButton(u32 index) : m_index(index) {}
  std::string GetName() const override { return "Click " + std::to_string(m_index); }
  ControlState GetState() const override
  {
    const ControlState pressed =
        s_mouse_buttons[m_index].load(std::memory_order_relaxed) ? 1.0 : 0.0;
    return std::max<ControlState>(pressed,
                                  s_pad_mouse_buttons[m_index].load(std::memory_order_relaxed));
  }

private:
  u32 m_index;
};

class Cursor final : public ciface::Core::Device::Input
{
public:
  Cursor(u32 axis, bool positive) : m_axis(axis), m_positive(positive) {}
  std::string GetName() const override
  {
    return std::string("Cursor ") + static_cast<char>('X' + m_axis) + (m_positive ? '+' : '-');
  }
  bool IsDetectable() const override { return false; }
  ControlState GetState() const override
  {
    // The picture may not fill the canvas (letterboxing): scale to the picture.
    const Common::Vec2 scale = g_controller_interface.GetWindowInputScale();
    float value =
        s_cursor[m_axis].load(std::memory_order_relaxed) * (m_axis == 0 ? scale.x : scale.y);
    // The emulated Wii Remote's default turning range reaches the sides of a 4:3 picture. Games
    // stretch the pointer's range with the picture in widescreen, where the pointer would be
    // further out sideways than the mouse. By how much differs between games: Mario Kart Wii's
    // menu pointer is exact with 0.75 and Wii Sports' with 0.82. The larger one, so that the
    // pointer reaches the sides in both; the page hides the browser's arrow over the picture, so
    // the game's pointer is the only one.
    if (m_axis == 0 && Config::Get(Config::SYSCONF_WIDESCREEN))
      value *= 0.82f;
    return std::max(0.0f, m_positive ? value : -value);
  }

private:
  u32 m_axis;
  bool m_positive;
};

class KeyboardDevice final : public ciface::Core::Device
{
public:
  KeyboardDevice()
  {
    for (u32 i = 0; i < KEY_NAMES.size(); i++)
      AddInput(new Key(i));
    // The names the default Nunchuk mapping uses for C and Z.
    for (u32 i = 0; i < KEY_NAMES.size(); i++)
    {
      if (std::strcmp(KEY_NAMES[i], "Ctrl") == 0)
        AddInput(new Key(i, "Control_L"));
      if (std::strcmp(KEY_NAMES[i], "Shift") == 0)
        AddInput(new Key(i, "Shift_L"));
    }
    for (u32 i = 0; i < s_mouse_buttons.size(); i++)
      AddInput(new MouseButton(i));
    for (u32 axis = 0; axis < 2; axis++)
    {
      AddInput(new Cursor(axis, false));
      AddInput(new Cursor(axis, true));
    }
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
int GetWiimoteExtensionOverride()
{
  return s_wiimote_extension.load(std::memory_order_relaxed);
}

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

// The mouse's position over the canvas: -1 (left, top) to 1 (right, bottom).
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_cursor(float x, float y)
{
  s_cursor[0].store(x, std::memory_order_relaxed);
  s_cursor[1].store(y, std::memory_order_relaxed);
}

// What is plugged into the emulated Wii Remotes from the next boot: 0 nothing, 1 the Nunchuk
// (WiimoteEmu's ExtensionNumber), -1 as configured.
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_wiimote_extension(int extension)
{
  s_wiimote_extension.store(extension, std::memory_order_relaxed);
}

// A game controller's part of a key or mouse button (named as for dolphin_web_set_key, or
// "Click 0" to "Click 2"), 0 to 1. Returns 0 for unknown names.
EMSCRIPTEN_KEEPALIVE int dolphin_web_set_pad_input(const char* name, float value)
{
  value = std::clamp(value, 0.0f, 1.0f);
  for (u32 i = 0; i < KEY_NAMES.size(); i++)
  {
    if (std::strcmp(KEY_NAMES[i], name) == 0)
    {
      s_pad_keys[i].store(value, std::memory_order_relaxed);
      return 1;
    }
  }
  for (u32 i = 0; i < s_pad_mouse_buttons.size(); i++)
  {
    if (std::string("Click ") + std::to_string(i) == name)
    {
      s_pad_mouse_buttons[i].store(value, std::memory_order_relaxed);
      return 1;
    }
  }
  return 0;
}

// Presses or releases a mouse button: 0 left, 1 right, 2 middle.
EMSCRIPTEN_KEEPALIVE void dolphin_web_set_mouse_button(int button, int pressed)
{
  if (button >= 0 && button < static_cast<int>(s_mouse_buttons.size()))
    s_mouse_buttons[button].store(pressed != 0, std::memory_order_relaxed);
}
}
