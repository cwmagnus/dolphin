// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CommonTypes.h"

// Verification of JitWasm against the Interpreter ($DOLPHIN_JITWASM_VERIFY, see JitWasm.cpp):
// every compiled function the dispatcher runs is undone and run again by the Interpreter, and the
// two results are compared. The MMU reports what it does meanwhile through these.
namespace JitWasmVerify
{
// Whether a verified function or its replay is running.
extern bool g_journaling;
// Set at the first difference (unless $DOLPHIN_JITWASM_VERIFY_CONTINUE): emulation is being
// stopped, and the program should exit with code 3.
extern bool g_failed;
// Records the contents of `size` bytes of guest memory at `host` before they are written.
void OnWrite(const void* host, u32 size);
// An access to hardware (MMIO, the EFB, the gather pipe), which can't be undone and run again.
void OnHardware();

// The same for a round of a loop that JitWasmWaitRounds tries. It is always undone, so accesses to
// hardware do nothing but end it.
extern bool g_recording;
// `size` bytes of guest memory at `host` are about to be read, or written.
void OnTouch(const void* host, u32 size, bool write);
void OnRecordedHardware();
}  // namespace JitWasmVerify
