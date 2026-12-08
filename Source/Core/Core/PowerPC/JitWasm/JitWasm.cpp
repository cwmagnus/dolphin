// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitWasm/JitWasm.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitWasm/WasmModuleBuilder.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

// Implemented in Source/Web/library_dolphin.js.
extern "C" {
u32 dolphin_jit_wasm_install(const u8* code, u32 size, const u32* functions, u32 num_functions);
void dolphin_jit_wasm_release(u32 function);
}

using namespace WasmGen;

namespace
{
// Helpers called from generated code. Function pointers are indices into the function table,
// which is what the generated modules import.
void HelperCheckExceptions(PowerPC::PowerPCManager* power_pc)
{
  power_pc->CheckExceptions();
}

void HelperIdle(CoreTiming::CoreTimingManager* core_timing)
{
  core_timing->Idle();
}

template <typename T>
u32 Ptr(T* pointer)
{
  return static_cast<u32>(reinterpret_cast<uintptr_t>(pointer));
}

template <typename F>
u32 FunctionPtr(F function)
{
  return static_cast<u32>(reinterpret_cast<uintptr_t>(function));
}
}  // namespace

JitWasm::JitWasm(Core::System& system) : CachedInterpreter(system)
{
}

JitWasm::~JitWasm()
{
  for (const auto& [function, instructions] : m_functions)
    dolphin_jit_wasm_release(FunctionPtr(function));
}

s32 JitWasm::RunWasmBlock(PowerPC::PowerPCState& ppc_state, const RunWasmBlockOperands& operands)
{
  operands.function();
  // Generated code always ends the block itself.
  return 0;
}

bool JitWasm::BlockHasFunctionHooks() const
{
  for (u32 i = 0; i < code_block.m_num_instructions; i++)
  {
    if (HLE::TryReplaceFunction(m_ppc_symbol_db, m_code_buffer[i].address, PowerPC::CoreMode::JIT))
      return true;
  }
  return false;
}

bool JitWasm::DoJit(u32 em_address, JitBlock* b, u32 next_pc)
{
  // The debugger and profiler rely on Cached Interpreter code, and HLE hooks are rare.
  if (IsDebuggingEnabled() || IsProfilingEnabled() || BlockHasFunctionHooks())
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  js.blockStart = em_address;
  js.curBlock = b;

  std::unique_ptr<UGeckoInstruction[]> instructions;
  void (*const function)() = CompileBlock(next_pc, instructions);
  if (!function)
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  Write(RunWasmBlock, {function});
  if (HasWriteFailed())
  {
    dolphin_jit_wasm_release(FunctionPtr(function));
    return false;
  }

  m_functions.emplace(function, std::move(instructions));
  return true;
}

void JitWasm::OnBlockDestroyed(const JitBlock& block)
{
  if (block.normalEntry == nullptr || block.near_begin == block.near_end)
    return;

  AnyCallback callback;
  std::memcpy(&callback, block.normalEntry, sizeof(callback));
  if (callback != AnyCallbackCast(RunWasmBlock))
    return;

  RunWasmBlockOperands operands;
  std::memcpy(&operands, block.normalEntry + sizeof(callback), sizeof(operands));
  if (m_functions.erase(operands.function) != 0)
    dolphin_jit_wasm_release(FunctionPtr(operands.function));
}

void (*JitWasm::CompileBlock(u32 next_pc, std::unique_ptr<UGeckoInstruction[]>& instructions))()
{
  const u32 num_instructions = code_block.m_num_instructions;
  instructions = std::make_unique<UGeckoInstruction[]>(std::max<u32>(num_instructions, 1));

  auto& ppc_state = m_ppc_state;
  auto& interpreter = m_system.GetInterpreter();
  auto& power_pc = m_system.GetPowerPC();
  auto& core_timing = m_system.GetCoreTiming();

  ModuleBuilder module;
  const u32 type_v = module.AddFunctionType({}, {});
  const u32 type_i = module.AddFunctionType({ValType::I32}, {});
  const u32 type_ii = module.AddFunctionType({ValType::I32, ValType::I32}, {});
  const u32 type_iiii =
      module.AddFunctionType({ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {});

  // Imported functions, by function pointer. Imports have to be declared before the body is
  // finalized, but their indices are known as soon as they're added.
  std::vector<u32> imports;
  auto import = [&](u32 function_ptr, u32 type) {
    const auto it = std::find(imports.begin(), imports.end(), function_ptr);
    if (it != imports.end())
      return static_cast<u32>(it - imports.begin());
    imports.push_back(function_ptr);
    return module.ImportFunction(type);
  };

  FunctionBody f(0);

  u32 downcount = 0;
  u32 num_load_stores = 0;
  u32 num_fp = 0;

  auto store_const = [&](void* address, u32 value) {
    f.StoreAbs32Begin();
    f.I32Const(value);
    f.StoreAbs32End(address);
  };
  auto subtract_downcount = [&] {
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc_state.downcount);
    f.I32Const(downcount);
    f.Emit(Op::I32Sub);
    f.StoreAbs32End(&ppc_state.downcount);
  };
  // Like CachedInterpreter::EndBlock: continue at npc, account for the cycles, return.
  auto end_block = [&] {
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc_state.npc);
    f.StoreAbs32End(&ppc_state.pc);
    subtract_downcount();
    f.I32Const(downcount);
    f.I32Const(num_load_stores);
    f.I32Const(num_fp);
    f.I32Const(Ptr(&ppc_state));
    f.Call(import(FunctionPtr(&PowerPC::UpdatePerformanceMonitor), type_iiii));
    f.Return();
  };
  auto check_exceptions_and_return = [&](u32 address) {
    store_const(&ppc_state.pc, address);
    subtract_downcount();
    f.I32Const(Ptr(&power_pc));
    f.Call(import(FunctionPtr(&HelperCheckExceptions), type_i));
    f.Return();
  };

  UReg_MSR fp_mask{};
  fp_mask.FP = 1;

  bool first_fp_instruction_found = false;
  bool ended = false;
  for (u32 i = 0; i < num_instructions && !ended; i++)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    js.op = &m_code_buffer[i];
    js.compilerPC = op.address;

    downcount += op.opinfo->num_cycles;
    if (op.opinfo->flags & FL_LOADSTORE)
      ++num_load_stores;
    if (op.opinfo->flags & FL_USE_FPU)
      ++num_fp;

    if (op.skip)
      continue;

    if (!first_fp_instruction_found && (op.opinfo->flags & FL_USE_FPU) != 0)
    {
      // FPU unavailable exception (see CachedInterpreter::CheckFPU).
      f.LoadAbs32(&ppc_state.msr.Hex);
      f.I32Const(fp_mask.Hex);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Eqz);
      f.If();
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc_state.Exceptions);
      f.I32Const(EXCEPTION_FPU_UNAVAILABLE);
      f.Emit(Op::I32Or);
      f.StoreAbs32End(&ppc_state.Exceptions);
      check_exceptions_and_return(op.address);
      f.End();
      first_fp_instruction_found = true;
    }

    if (op.canEndBlock)
    {
      store_const(&ppc_state.pc, op.address);
      store_const(&ppc_state.npc, op.address + 4);
    }

    // The Interpreter function takes the instruction by reference (wasm32 passes the union
    // indirectly), so point it at a copy that lives as long as the generated function.
    instructions[i] = op.inst;
    f.I32Const(Ptr(&interpreter));
    f.I32Const(Ptr(&instructions[i]));
    f.Call(import(FunctionPtr(Interpreter::GetInterpreterOp(op.inst)), type_ii));

    // Instruction may cause a DSI or program exception.
    if ((jo.memcheck && (op.opinfo->flags & FL_LOADSTORE) != 0) ||
        (!op.canEndBlock && ShouldHandleFPExceptionForInstruction(&op)))
    {
      f.LoadAbs32(&ppc_state.Exceptions);
      f.I32Const(EXCEPTION_DSI | EXCEPTION_PROGRAM);
      f.Emit(Op::I32And);
      f.If();
      check_exceptions_and_return(op.address);
      f.End();
    }

    if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
    {
      f.LoadAbs32(&ppc_state.npc);
      f.I32Const(js.blockStart);
      f.Emit(Op::I32Eq);
      f.If();
      f.I32Const(Ptr(&core_timing));
      f.Call(import(FunctionPtr(&HelperIdle), type_i));
      f.End();
    }

    if (op.canEndBlock)
    {
      if (op.opinfo->type == OpType::Branch)
      {
        // Leave the block if the branch was taken; otherwise keep going.
        f.LoadAbs32(&ppc_state.npc);
        f.I32Const(op.address + 4);
        f.Emit(Op::I32Ne);
        f.If();
        end_block();
        f.End();
      }
      else
      {
        // Other block-ending instructions (rfi, sc, mtmsr...) can change anything.
        end_block();
        ended = true;
      }
    }
  }

  if (!ended)
  {
    if (code_block.m_broken)
      store_const(&ppc_state.npc, next_pc);
    end_block();
  }

  const std::vector<u8> bytes = module.Build(f, type_v);
  const u32 function = dolphin_jit_wasm_install(bytes.data(), static_cast<u32>(bytes.size()),
                                                imports.data(), static_cast<u32>(imports.size()));
  if (function == 0)
  {
    WARN_LOG_FMT(DYNA_REC, "JitWasm: failed to compile block at {:08x}", js.blockStart);
    return nullptr;
  }
  return reinterpret_cast<void (*)()>(static_cast<uintptr_t>(function));
}
