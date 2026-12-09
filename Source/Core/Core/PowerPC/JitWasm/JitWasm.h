// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <iosfwd>
#include <memory>
#include <unordered_map>
#include <vector>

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

  [[nodiscard]] bool Init() override;

  bool DoJit(u32 address, JitBlock* b, u32 nextPC) override;
  void OnBlockDestroyed(const JitBlock& block) override;
  void WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest) override;

  const char* GetName() const override { return "WebAssembly JIT"; }

  // Guest instructions run by generated code so far, if $DOLPHIN_JITWASM_COUNT is set (counted
  // per block entry, so blocks left early count fully).
  static u64 GetExecutedInstructions();
  static u64 GetExecutedBlocks();
  // Block exits so far: through a link slot, the fast block map, back to the dispatcher, and to
  // the exception check.
  static std::array<u64, 4> GetExitCounts();

private:
  struct RunWasmBlockOperands
  {
    void (*function)();
    u32 : 32;
  };
  static s32 RunWasmBlock(PowerPC::PowerPCState& ppc_state, const RunWasmBlockOperands& operands);

  // Memory a block's generated code refers to, which must live as long as the function.
  struct BlockData
  {
    // Instruction words passed to Interpreter functions.
    std::unique_ptr<UGeckoInstruction[]> instructions;
    // Link slots: function pointers of the blocks that exits with fixed targets go to, or 0
    // (JitBlock::LinkData::exitPtrs points here).
    std::unique_ptr<u32[]> link_slots;
  };

  // Compiles the analyzed block (code_block / m_code_buffer) and returns a function pointer to
  // it, or nullptr. Fills `data` and the block's exits to link.
  void (*CompileBlock(u32 next_pc, BlockData& data, std::vector<JitBlock::LinkData>& links))();

  // The WebAssembly function of a block compiled by this JIT, or nullptr.
  static void (*GetWasmFunction(const JitBlock& block))();

  bool BlockHasFunctionHooks() const;

  // Installed functions (by function pointer) and their data.
  std::unordered_map<void (*)(), BlockData> m_functions;
  // Link slots of destroyed blocks, kept until the block cache has unlinked them.
  std::vector<std::unique_ptr<u32[]>> m_link_slots_to_free;
};
