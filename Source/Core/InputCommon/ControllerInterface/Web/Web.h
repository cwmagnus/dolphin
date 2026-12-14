// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>

#include "InputCommon/ControllerInterface/InputBackend.h"

class ControllerInterface;

// Input for the browser build: a keyboard device ("Web/0/Keyboard") whose keys are set from
// JavaScript with dolphin_web_set_key(name, pressed). Key names match the ones the default
// GameCube controller mapping uses on Linux (X, Z, Return, Up, Shift...), so the defaults work.
// The device also has the mouse, set with dolphin_web_set_cursor(x, y) and
// dolphin_web_set_mouse_button(button, pressed), under the names the default Wii Remote mapping
// uses ("Cursor X+", "Click 0"...): pointing, A, B and shake.
// The page forwards keyboard events (Source/Web/main.js); the Node.js test build can replay a
// timed input script (Tools/web/node-pre.js).
namespace ciface::Web
{
std::unique_ptr<ciface::InputBackend> CreateInputBackend(ControllerInterface* controller_interface);
// The extension the page chose for the emulated Wii Remotes (see
// dolphin_web_set_wiimote_extension), or -1.
int GetWiimoteExtensionOverride();
}
