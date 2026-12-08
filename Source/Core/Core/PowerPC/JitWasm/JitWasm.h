// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <iosfwd>
#include <memory>
#include <unordered_map>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/CachedInterpreter/CachedInterpreter.h"
#include "Core/PowerPC/Gekko.h"

// PowerPC -> WebAssembly JIT for the browser build.
//
// Built on the Cached Interpreter, which provides the block cache, code analysis and dispatch
// loop. Instead of a list of callbacks, each block is compiled to a WebAssembly function (one
// small module per block, compiled and instantiated through Source/Web/library_dolphin.js), and
// the block's Cached Interpreter code becomes a single callback that calls it. Blocks that can't
// be compiled (debugging, HLE hooks, failures) fall back to normal Cached Interpreter code.
//
// Generated code works directly on the PowerPCState in linear memory (its address is fixed), and
// calls Interpreter functions for instructions it doesn't implement itself.
class JitWasm final : public CachedInterpreter
{
public:
  explicit JitWasm(Core::System& system);
  ~JitWasm() override;

  bool DoJit(u32 address, JitBlock* b, u32 nextPC) override;
  void OnBlockDestroyed(const JitBlock& block) override;

  const char* GetName() const override { return "WebAssembly JIT"; }

private:
  struct RunWasmBlockOperands
  {
    void (*function)();
    u32 : 32;
  };
  static s32 RunWasmBlock(PowerPC::PowerPCState& ppc_state, const RunWasmBlockOperands& operands);

  // Compiles the analyzed block (code_block / m_code_buffer) and returns a function pointer to
  // it, or nullptr. The instruction words the generated code refers to are stored in
  // instructions, which must live as long as the function.
  void (*CompileBlock(u32 next_pc, std::unique_ptr<UGeckoInstruction[]>& instructions))();

  bool BlockHasFunctionHooks() const;

  // Installed functions (by function pointer) and the instruction words they reference.
  std::unordered_map<void (*)(), std::unique_ptr<UGeckoInstruction[]>> m_functions;
};
