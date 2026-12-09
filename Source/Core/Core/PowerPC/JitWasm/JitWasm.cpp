// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitWasm/JitWasm.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/BitSet.h"
#include "Common/Logging/Log.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitWasm/WasmModuleBuilder.h"
#include "Core/PowerPC/MMU.h"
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

// Slow paths for loads and stores (MMIO, page table translation, exceptions...).
u32 HelperRead8(PowerPC::MMU* mmu, u32 address)
{
  return mmu->Read<u8>(address);
}

u32 HelperRead16(PowerPC::MMU* mmu, u32 address)
{
  return mmu->Read<u16>(address);
}

u32 HelperRead32(PowerPC::MMU* mmu, u32 address)
{
  return mmu->Read<u32>(address);
}

void HelperWrite8(PowerPC::MMU* mmu, u32 value, u32 address)
{
  mmu->Write<u8>(value, address);
}

void HelperWrite16(PowerPC::MMU* mmu, u32 value, u32 address)
{
  mmu->Write<u16>(value, address);
}

void HelperWrite32(PowerPC::MMU* mmu, u32 value, u32 address)
{
  mmu->Write<u32>(value, address);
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

// With $DOLPHIN_JITWASM_DUMP set to a file path, every compiled block is listed there: its address,
// instruction count and instructions (* marks Interpreter calls). Profiles name each block's
// function blk_<address>, so the two can be matched up.
// Debug aid: with $DOLPHIN_JITWASM_COUNT set, blocks add their instruction count here on entry
// (JitWasm::GetExecutedInstructions).
u64 s_executed_instructions = 0;
bool CountInstructions()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_COUNT") != nullptr;
  return enabled;
}

std::FILE* GetDumpFile()
{
  static std::FILE* const file = [] {
    const char* path = std::getenv("DOLPHIN_JITWASM_DUMP");
    return path ? std::fopen(path, "w") : nullptr;
  }();
  return file;
}

// Generates the WebAssembly function for one block.
class BlockCompiler
{
public:
  // How generated code leaves a block (see EmitExitCode).
  enum class ExitKind : u32
  {
    Next = 0,
    CheckExceptions = 1,
  };

  struct Context
  {
    PowerPC::PowerPCState& ppc_state;
    Interpreter& interpreter;
    PowerPC::PowerPCManager& power_pc;
    PowerPC::MMU& mmu;
    CoreTiming::CoreTimingManager& core_timing;
    // BAT page mapping table for inline loads and stores (nullptr: always use the slow path).
    u8* page_mappings;
    bool memcheck;
    // For block linking (see LinkToNextBlock): the block cache's fast lookup table and
    // the Cached Interpreter callback that marks a block as compiled to WebAssembly.
    JitBlock** fast_block_map;
    u32 run_wasm_block_callback;
  };

  explicit BlockCompiler(const Context& context) : c(context), ppc(context.ppc_state)
  {
    type_v = module.AddFunctionType({}, {});
    type_i = module.AddFunctionType({ValType::I32}, {});
    type_ii = module.AddFunctionType({ValType::I32, ValType::I32}, {});
    type_ii_i = module.AddFunctionType({ValType::I32, ValType::I32}, {ValType::I32});
    type_iii = module.AddFunctionType({ValType::I32, ValType::I32, ValType::I32}, {});
    type_iiii =
        module.AddFunctionType({ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {});

    ea = f.AddLocal(ValType::I32);
    value = f.AddLocal(ValType::I32);
    exit_kind = f.AddLocal(ValType::I32);
    exit_cycles = f.AddLocal(ValType::I32);
    exit_link_slot = f.AddLocal(ValType::I32);
    entry = f.AddLocal(ValType::I32);
    a = f.AddLocal(ValType::I32);
    b = f.AddLocal(ValType::I32);
    cr = f.AddLocal(ValType::I64);
  }

  u32 Import(u32 function_ptr, u32 type)
  {
    const auto it = std::find(imports.begin(), imports.end(), function_ptr);
    if (it != imports.end())
      return static_cast<u32>(it - imports.begin());
    imports.push_back(function_ptr);
    return module.ImportFunction(type);
  }

  void StoreConst(void* address, u32 constant)
  {
    f.StoreAbs32Begin();
    f.I32Const(constant);
    f.StoreAbs32End(address);
  }

  // GPRs are cached in locals for the whole block (see Compile): loaded on entry, written back in
  // the shared exit code, and around Interpreter calls. Registers outside the cached set (none,
  // unless the analyzer missed one) are accessed in memory.
  void LoadGpr(u32 r)
  {
    if (cached_gprs[r])
      f.LocalGet(gpr_locals[r]);
    else
      f.LoadAbs32(&ppc.gpr[r]);
  }
  // rA, or 0 for r0 (as in effective address calculations and addi/addis).
  void LoadGprOrZero(u32 r)
  {
    if (r == 0)
      f.I32Const(0);
    else
      LoadGpr(r);
  }
  void StoreGprFromLocal(u32 r, u32 local)
  {
    if (cached_gprs[r])
    {
      f.LocalGet(local);
      f.LocalSet(gpr_locals[r]);
      written_gprs[r] = true;
      return;
    }
    f.StoreAbs32Begin();
    f.LocalGet(local);
    f.StoreAbs32End(&ppc.gpr[r]);
  }

  // Writes cached registers in `gprs` back to PowerPCState.
  void FlushGprs(BitSet32 gprs)
  {
    for (const int r : gprs & cached_gprs)
    {
      f.StoreAbs32Begin();
      f.LocalGet(gpr_locals[r]);
      f.StoreAbs32End(&ppc.gpr[r]);
    }
  }

  // Reloads cached registers in `gprs` from PowerPCState.
  void ReloadGprs(BitSet32 gprs)
  {
    for (const int r : gprs & cached_gprs)
    {
      f.LoadAbs32(&ppc.gpr[r]);
      f.LocalSet(gpr_locals[r]);
    }
  }

  // Leaves the block through the shared exit code in Compile, with `cycles` taken off downcount.
  void ExitBlock(ExitKind kind, u32 link_slot = 0)
  {
    f.I32Const(static_cast<u32>(kind));
    f.LocalSet(exit_kind);
    f.I32Const(link_slot);
    f.LocalSet(exit_link_slot);
    f.I32Const(downcount);
    f.LocalSet(exit_cycles);
    f.Br(f.Depth() - exit_depth);
  }

  // Like CachedInterpreter::EndBlock: continue at npc, account for the cycles, then go to the next
  // block (see EmitExitCode).
  // `target`: the address npc is known to hold, if it's fixed. Such exits get a link slot that the
  // block cache points at the target block's function (direct block linking, see WriteLinkBlock).
  void EndBlock(std::optional<u32> target = std::nullopt)
  {
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.npc);
    f.StoreAbs32End(&ppc.pc);
    ExitBlock(ExitKind::Next, target ? AddLinkSlot(*target) : 0);
  }

  // Returns the address of a new link slot for an exit to `target`.
  u32 AddLinkSlot(u32 target)
  {
    u32* const slot = &link_slots[links.size()];
    *slot = 0;
    links.push_back({.exitPtrs = reinterpret_cast<u8*>(slot),
                     .exitAddress = target,
                     .linkStatus = false,
                     .call = false});
    return Ptr(slot);
  }

  // The code all exits branch to: writes back the registers, takes the cycles off downcount, then
  // either handles exceptions and returns, or goes on to the next block.
  void EmitExitCode()
  {
    FlushGprs(written_gprs);

    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.downcount);
    f.LocalGet(exit_cycles);
    f.Emit(Op::I32Sub);
    f.StoreAbs32End(&ppc.downcount);

    f.LocalGet(exit_kind);
    f.If();
    f.I32Const(Ptr(&c.power_pc));
    f.Call(Import(FunctionPtr(&HelperCheckExceptions), type_i));
    f.Return();
    f.End();

    // UpdatePerformanceMonitor only does anything if a performance counter is enabled. It gets the
    // whole block's counts, also when the block is left early.
    f.LoadAbs32(&ppc.spr[SPR_MMCR0]);
    f.LoadAbs32(&ppc.spr[SPR_MMCR1]);
    f.Emit(Op::I32Or);
    f.If();
    f.LocalGet(exit_cycles);
    f.I32Const(num_load_stores);
    f.I32Const(num_fp);
    f.I32Const(Ptr(&ppc));
    f.Call(Import(FunctionPtr(&PowerPC::UpdatePerformanceMonitor), type_iiii));
    f.End();

    LinkToNextBlock();
  }

  // Block linking: instead of returning to CachedInterpreter::Run, which would look the next
  // block up with JitBaseBlockCache::Dispatch, do the same lookup here and tail-call the next
  // block's function. Only while the timeslice lasts, and only for blocks already compiled to
  // WebAssembly; anything else falls through to the return and goes through the dispatcher as
  // usual. Like the native JITs, linked blocks don't check the CPU state: a pause or stop takes
  // effect when the timeslice ends.
  void LinkToNextBlock()
  {
    if (!c.fast_block_map)
      return;

    // downcount > 0
    f.LoadAbs32(&ppc.downcount);
    f.I32Const(0);
    f.Emit(Op::I32GtS);
    f.If();
    {
      // A linked exit: tail call the function in its slot.
      f.LocalGet(exit_link_slot);
      f.If();
      f.LocalGet(exit_link_slot);
      f.Load(Op::I32Load, 0, 2);
      f.LocalTee(entry);
      f.If();
      f.LocalGet(entry);
      f.ReturnCallIndirect(type_v);
      f.End();
      f.End();

      // block = fast_block_map[(pc >> 2) & MASK]
      f.LoadAbs32(&ppc.pc);
      f.I32Const(2);
      f.Emit(Op::I32ShrU);
      f.I32Const(JitBaseBlockCache::FAST_BLOCK_MAP_FALLBACK_MASK);
      f.Emit(Op::I32And);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.fast_block_map), 2);
      f.LocalTee(entry);
      f.If();
      {
        // block->effectiveAddress == pc && block->feature_flags == ppc.feature_flags
        f.LocalGet(entry);
        f.Load(Op::I32Load, offsetof(JitBlockData, effectiveAddress), 2);
        f.LoadAbs32(&ppc.pc);
        f.Emit(Op::I32Eq);
        f.LocalGet(entry);
        f.Load(Op::I32Load, offsetof(JitBlockData, feature_flags), 2);
        f.LoadAbs32(&ppc.feature_flags);
        f.Emit(Op::I32Eq);
        f.Emit(Op::I32And);
        f.If();
        {
          // entry = block->normalEntry; is its first callback RunWasmBlock?
          f.LocalGet(entry);
          f.Load(Op::I32Load, offsetof(JitBlockData, normalEntry), 2);
          f.LocalTee(entry);
          f.Load(Op::I32Load, 0, 2);
          f.I32Const(c.run_wasm_block_callback);
          f.Emit(Op::I32Eq);
          f.If();
          {
            // Tail call the function stored in RunWasmBlockOperands, right after the callback.
            f.LocalGet(entry);
            f.Load(Op::I32Load, 4, 2);
            f.ReturnCallIndirect(type_v);
          }
          f.End();
        }
        f.End();
      }
      f.End();
    }
    f.End();
  }

  void CheckExceptionsAndReturn(u32 address)
  {
    StoreConst(&ppc.pc, address);
    ExitBlock(ExitKind::CheckExceptions);
  }

  // Pushes 1 if the DSI exception flag is set.
  void TestDSI()
  {
    f.LoadAbs32(&ppc.Exceptions);
    f.I32Const(EXCEPTION_DSI);
    f.Emit(Op::I32And);
  }

  // Byte-swaps the i32 in `local` and leaves it on the stack.
  void ByteSwap32(u32 local)
  {
    f.LocalGet(local);
    f.I32Const(8);
    f.Emit(Op::I32Rotl);
    f.I32Const(0x00FF00FF);
    f.Emit(Op::I32And);
    f.LocalGet(local);
    f.I32Const(8);
    f.Emit(Op::I32Rotr);
    f.I32Const(static_cast<s32>(0xFF00FF00));
    f.Emit(Op::I32And);
    f.Emit(Op::I32Or);
  }

  // Byte-swaps the low 16 bits of `local` (upper bits zero) and leaves it on the stack.
  void ByteSwap16(u32 local)
  {
    f.LocalGet(local);
    f.I32Const(8);
    f.Emit(Op::I32Shl);
    f.I32Const(0xFF00);
    f.Emit(Op::I32And);
    f.LocalGet(local);
    f.I32Const(8);
    f.Emit(Op::I32ShrU);
    f.Emit(Op::I32Or);
  }

  // Sets CR0 from the i32 in `local`, like Interpreter::Helper_UpdateCR0.
  void UpdateCR0(u32 local)
  {
    // cr = s64(s32(value)) | (value == 0 ? 1 << 63 : 0)
    f.LocalGet(local);
    f.Emit(Op::I64ExtendI32S);
    f.LocalGet(local);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I64ExtendI32U);
    f.I64Const(63);
    f.Emit(Op::I64Shl);
    f.Emit(Op::I64Or);
    // Replace the SO bit with XER[SO].
    f.I64Const(~(s64{1} << PowerPC::CR_EMU_SO_BIT));
    f.Emit(Op::I64And);
    LoadXerSO();
    f.Emit(Op::I64ExtendI32U);
    f.I64Const(PowerPC::CR_EMU_SO_BIT);
    f.Emit(Op::I64Shl);
    f.Emit(Op::I64Or);
    f.LocalSet(cr);
    f.I32Const(0);
    f.LocalGet(cr);
    f.Store(Op::I64Store, Ptr(&ppc.cr.fields[0]), 3);
  }

  // Pushes XER[SO] (0 or 1).
  void LoadXerSO()
  {
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.xer_so_ov), 0);
    f.I32Const(1);
    f.Emit(Op::I32ShrU);
  }

  // Pushes CR bit `bit` (0 or 1); see ConditionRegister::GetBit.
  void LoadCRBit(u32 bit)
  {
    f.I32Const(0);
    f.Load(Op::I64Load, Ptr(&ppc.cr.fields[bit >> 2]), 3);
    switch (bit & 3)
    {
    case 0:  // LT
      f.I64Const(PowerPC::CR_EMU_LT_BIT);
      f.Emit(Op::I64ShrU);
      f.Emit(Op::I32WrapI64);
      f.I32Const(1);
      f.Emit(Op::I32And);
      break;
    case 1:  // GT
      f.I64Const(0);
      f.Emit(Op::I64GtS);
      break;
    case 2:  // EQ
      f.Emit(Op::I32WrapI64);
      f.Emit(Op::I32Eqz);
      break;
    case 3:  // SO
      f.I64Const(PowerPC::CR_EMU_SO_BIT);
      f.Emit(Op::I64ShrU);
      f.Emit(Op::I32WrapI64);
      f.I32Const(1);
      f.Emit(Op::I32And);
      break;
    }
  }

  // Compares locals a and b into CR field `field`, like Interpreter::Helper_IntCompare.
  void Compare(u32 field, bool is_signed)
  {
    // index = (a < b ? LT : a > b ? GT : EQ) | SO, looked up in ConditionRegister::s_crTable.
    f.I32Const(PowerPC::CR_LT);
    f.I32Const(PowerPC::CR_GT);
    f.I32Const(PowerPC::CR_EQ);
    f.LocalGet(a);
    f.LocalGet(b);
    f.Emit(is_signed ? Op::I32GtS : Op::I32GtU);
    f.Emit(Op::Select);
    f.LocalGet(a);
    f.LocalGet(b);
    f.Emit(is_signed ? Op::I32LtS : Op::I32LtU);
    f.Emit(Op::Select);
    LoadXerSO();
    f.Emit(Op::I32Or);
    f.I32Const(3);
    f.Emit(Op::I32Shl);
    f.LocalSet(value);
    f.I32Const(0);
    f.LocalGet(value);
    f.Load(Op::I64Load, Ptr(PowerPC::ConditionRegister::s_crTable.data()), 3);
    f.Store(Op::I64Store, Ptr(&ppc.cr.fields[field]), 3);
  }

  // Stores local `value` to rD (and CR0 if rc).
  void WriteResult(u32 r, bool rc)
  {
    StoreGprFromLocal(r, value);
    if (rc)
      UpdateCR0(value);
  }

  // Calls the Interpreter function for the instruction being compiled.
  void EmitInterpreterCall(const PPCAnalyst::CodeOp& op)
  {
    // The Interpreter works on PowerPCState: write back the cached registers it reads or writes
    // (also the ones it writes, in case it raises an exception before writing them), and reload
    // the ones it writes. Load/store multiple and string instructions use more registers than the
    // analyzer lists.
    const bool all_registers = UsesRegisterRange(op.inst);
    FlushGprs(all_registers ? written_gprs : written_gprs & (op.regsIn | op.regsOut));

    // The Interpreter function takes the instruction by reference (wasm32 passes the union
    // indirectly), so point it at a copy that lives as long as the generated function.
    instructions[current_index] = op.inst;
    f.I32Const(Ptr(&c.interpreter));
    f.I32Const(Ptr(&instructions[current_index]));
    f.Call(Import(FunctionPtr(Interpreter::GetInterpreterOp(op.inst)), type_ii));

    ReloadGprs(all_registers ? cached_gprs : op.regsOut);
  }

  // lmw, stmw, lswi, lswx, stswi, stswx.
  static bool UsesRegisterRange(UGeckoInstruction inst)
  {
    if (inst.OPCD == 46 || inst.OPCD == 47)
      return true;
    if (inst.OPCD != 31)
      return false;
    switch (inst.SUBOP10)
    {
    case 533:
    case 597:
    case 661:
    case 725:
      return true;
    default:
      return false;
    }
  }

  // Emits `body` for supervisor mode and the Interpreter (which raises the privileged instruction
  // exception) for user mode.
  template <typename Body>
  void SupervisorOnly(const PPCAnalyst::CodeOp& op, Body body)
  {
    UReg_MSR pr{};
    pr.PR = 1;
    f.LoadAbs32(&ppc.msr.Hex);
    f.I32Const(pr.Hex);
    f.Emit(Op::I32And);
    f.If();
    EmitInterpreterCall(op);
    f.Else();
    body();
    f.End();
  }

  // Pushes XER[CA].
  void LoadCarry()
  {
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.xer_ca), 0);
  }

  enum class CarryIn
  {
    Zero,
    One,
    CA,
  };

  // rD = a + b + carry_in, CA = carry out, like Interpreter::Helper_Add<true, ...>. push_a and
  // push_b push the i32 operands.
  template <typename PushA, typename PushB>
  void AddCarrying(u32 rd, PushA push_a, PushB push_b, CarryIn carry_in, bool rc)
  {
    push_a();
    f.Emit(Op::I64ExtendI32U);
    push_b();
    f.Emit(Op::I64ExtendI32U);
    f.Emit(Op::I64Add);
    if (carry_in == CarryIn::One)
    {
      f.I64Const(1);
      f.Emit(Op::I64Add);
    }
    else if (carry_in == CarryIn::CA)
    {
      LoadCarry();
      f.Emit(Op::I64ExtendI32U);
      f.Emit(Op::I64Add);
    }
    f.LocalTee(cr);
    f.Emit(Op::I32WrapI64);
    f.LocalSet(value);
    f.I32Const(0);
    f.LocalGet(cr);
    f.I64Const(32);
    f.Emit(Op::I64ShrU);
    f.Emit(Op::I32WrapI64);
    f.Store(Op::I32Store8, Ptr(&ppc.xer_ca), 0);
    WriteResult(rd, rc);
  }

  // SPRs whose mfspr is a plain read (see Interpreter::mfspr).
  static bool IsPlainMfspr(u32 index)
  {
    switch (index)
    {
    case SPR_DEC:
    case SPR_TL:
    case SPR_TU:
    case SPR_WPAR:
    case SPR_XER:
    case SPR_UPMC1:
    case SPR_UPMC2:
    case SPR_UPMC3:
    case SPR_UPMC4:
    case SPR_IABR:
      return false;
    default:
      return index < 1024;
    }
  }

  // SPRs whose mtspr is a plain write (see Interpreter::mtspr).
  static bool IsPlainMtspr(u32 index)
  {
    if (index >= SPR_GQR0 && index < SPR_GQR0 + 8)
      return true;
    switch (index)
    {
    case SPR_TL:
    case SPR_TU:
    case SPR_TL_W:
    case SPR_TU_W:
    case SPR_PVR:
    case SPR_HID0:
    case SPR_HID1:
    case SPR_HID2:
    case SPR_HID4:
    case SPR_WPAR:
    case SPR_DMAL:
    case SPR_L2CR:
    case SPR_DEC:
    case SPR_SDR:
    case SPR_XER:
    case SPR_MMCR0:
    case SPR_MMCR1:
    case SPR_THRM1:
    case SPR_THRM2:
    case SPR_THRM3:
      return false;
    default:
      // BATs have side effects too.
      if ((index >= SPR_IBAT0U && index <= SPR_DBAT3L) ||
          (index >= SPR_IBAT4U && index <= SPR_DBAT7L))
      {
        return false;
      }
      return index < 1024;
    }
  }

  // lmw / stmw: a fast path for aligned accesses within one BAT page, otherwise the Interpreter.
  void EmitLoadStoreMultiple(const PPCAnalyst::CodeOp& op, bool store)
  {
    const UGeckoInstruction inst = op.inst;
    const u32 first = inst.RD;
    const u32 count = 32 - first;
    UReg_MSR le{};
    le.LE = 1;

    ComputeEA(inst.RA, static_cast<s32>(inst.SIMM_16));
    f.Block();
    if (c.page_mappings)
    {
      // (ea & 3) == 0 && !MSR[LE] && (ea & page mask) <= page size - 4 * count
      f.LocalGet(ea);
      f.I32Const(3);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Eqz);
      f.LoadAbs32(&ppc.msr.Hex);
      f.I32Const(le.Hex);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Eqz);
      f.Emit(Op::I32And);
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 4 * count);
      f.Emit(Op::I32LeU);
      f.Emit(Op::I32And);
      f.If();
      {
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
        f.LocalTee(entry);
        f.If();
        {
          // a = host address of the first word
          f.LocalGet(entry);
          f.LocalGet(ea);
          f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
          f.Emit(Op::I32And);
          f.Emit(Op::I32Add);
          f.LocalSet(a);
          for (u32 k = 0; k < count; k++)
          {
            if (store)
            {
              LoadGpr(first + k);
              f.LocalSet(value);
              f.LocalGet(a);
              ByteSwap32(value);
              f.Store(Op::I32Store, 4 * k, 0);
            }
            else
            {
              f.LocalGet(a);
              f.Load(Op::I32Load, 4 * k, 0);
              f.LocalSet(value);
              ByteSwap32(value);
              f.LocalSet(value);
              StoreGprFromLocal(first + k, value);
            }
          }
          f.Br(2);
        }
        f.End();
      }
      f.End();
    }
    EmitInterpreterCall(op);
    f.End();
  }

  // Integer load. The effective address must be in local ea.
  void EmitLoad(u32 rd, u32 size, bool sign_extend, bool update, u32 ra)
  {
    const u8 load_op = size == 1 ? Op::I32Load8U : size == 2 ? Op::I32Load16U : Op::I32Load;
    auto finish = [&] {
      if (sign_extend)
      {
        f.LocalGet(value);
        f.I32Const(16);
        f.Emit(Op::I32Shl);
        f.I32Const(16);
        f.Emit(Op::I32ShrS);
        f.LocalSet(value);
      }
      StoreGprFromLocal(rd, value);
      if (update)
        StoreGprFromLocal(ra, ea);
    };

    f.Block();
    if (c.page_mappings)
    {
      // entry = page_mappings[ea >> BAT_INDEX_SHIFT]
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.LocalTee(entry);
      f.If();
      f.LocalGet(entry);
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Add);
      f.Load(load_op, 0, 0);
      f.LocalSet(value);
      if (size == 4)
        ByteSwap32(value);
      else if (size == 2)
        ByteSwap16(value);
      else
        f.LocalGet(value);
      f.LocalSet(value);
      finish();
      f.Br(1);
      f.End();
    }
    // Slow path.
    f.I32Const(Ptr(&c.mmu));
    f.LocalGet(ea);
    const auto read = size == 1 ? &HelperRead8 : size == 2 ? &HelperRead16 : &HelperRead32;
    f.Call(Import(FunctionPtr(read), type_ii_i));
    f.LocalSet(value);
    // Only the slow path can raise a DSI; leave the block for it right here.
    TestDSI();
    if (c.memcheck)
    {
      f.If();
      CheckExceptionsAndReturn(current_address);
      f.Else();
      finish();
      f.End();
      exceptions_checked = true;
    }
    else
    {
      f.Emit(Op::I32Eqz);
      f.If();
      finish();
      f.End();
    }
    f.End();
  }

  // Integer store of rs. The effective address must be in local ea.
  void EmitStore(u32 rs, u32 size, bool update, u32 ra)
  {
    const u8 store_op = size == 1 ? Op::I32Store8 : size == 2 ? Op::I32Store16 : Op::I32Store;
    LoadGpr(rs);
    f.LocalSet(value);

    f.Block();
    if (c.page_mappings)
    {
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.LocalTee(entry);
      f.If();
      f.LocalGet(entry);
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Add);
      if (size == 4)
      {
        ByteSwap32(value);
      }
      else if (size == 2)
      {
        f.LocalGet(value);
        f.I32Const(0xFFFF);
        f.Emit(Op::I32And);
        f.LocalSet(b);
        ByteSwap16(b);
      }
      else
      {
        f.LocalGet(value);
      }
      f.Store(store_op, 0, 0);
      if (update)
        StoreGprFromLocal(ra, ea);
      f.Br(1);
      f.End();
    }
    // Slow path.
    f.I32Const(Ptr(&c.mmu));
    f.LocalGet(value);
    f.LocalGet(ea);
    const auto write = size == 1 ? &HelperWrite8 : size == 2 ? &HelperWrite16 : &HelperWrite32;
    f.Call(Import(FunctionPtr(write), type_iii));
    if (c.memcheck)
    {
      // Only the slow path can raise a DSI; leave the block for it right here.
      TestDSI();
      f.If();
      CheckExceptionsAndReturn(current_address);
      if (update)
      {
        f.Else();
        StoreGprFromLocal(ra, ea);
      }
      f.End();
      exceptions_checked = true;
    }
    else if (update)
    {
      TestDSI();
      f.Emit(Op::I32Eqz);
      f.If();
      StoreGprFromLocal(ra, ea);
      f.End();
    }
    f.End();
  }

  // ea = (ra ? gpr[ra] : 0) + offset
  void ComputeEA(u32 ra, s32 offset)
  {
    LoadGprOrZero(ra);
    if (offset != 0)
    {
      f.I32Const(offset);
      f.Emit(Op::I32Add);
    }
    f.LocalSet(ea);
  }

  // ea = (ra ? gpr[ra] : 0) + gpr[rb]
  void ComputeEAIndexed(u32 ra, u32 rb)
  {
    LoadGprOrZero(ra);
    LoadGpr(rb);
    f.Emit(Op::I32Add);
    f.LocalSet(ea);
  }

  // Taken-branch tail: set LR if linking, set npc and leave the block.
  void BranchTaken(const PPCAnalyst::CodeOp& op, bool link)
  {
    if (link)
      StoreConst(&ppc.spr[SPR_LR], op.address + 4);
    // npc must be in local `value`.
    f.StoreAbs32Begin();
    f.LocalGet(value);
    f.StoreAbs32End(&ppc.npc);
  }

  // Pushes the condition of a conditional branch (1 = taken). Decrements CTR if needed.
  void BranchCondition(u32 bo, u32 bi, bool allow_ctr)
  {
    bool have_term = false;
    if (allow_ctr && (bo & BO_DONT_DECREMENT_FLAG) == 0)
    {
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.spr[SPR_CTR]);
      f.I32Const(1);
      f.Emit(Op::I32Sub);
      f.StoreAbs32End(&ppc.spr[SPR_CTR]);
      // Branch if CTR != 0, or if CTR == 0 when BO[1] (value 2) is set.
      f.LoadAbs32(&ppc.spr[SPR_CTR]);
      f.Emit(Op::I32Eqz);
      if ((bo & 2) == 0)
        f.Emit(Op::I32Eqz);
      have_term = true;
    }
    if ((bo & 16) == 0)
    {
      LoadCRBit(bi);
      if ((bo & 8) == 0)
        f.Emit(Op::I32Eqz);
      if (have_term)
        f.Emit(Op::I32And);
      have_term = true;
    }
    if (!have_term)
      f.I32Const(1);
  }

  // Emits the instruction inline if supported. Returns false to fall back to the Interpreter.
  bool EmitInline(const PPCAnalyst::CodeOp& op)
  {
    const UGeckoInstruction inst = op.inst;
    switch (inst.OPCD)
    {
    case 7:  // mulli
      LoadGpr(inst.RA);
      f.I32Const(static_cast<s32>(inst.SIMM_16));
      f.Emit(Op::I32Mul);
      f.LocalSet(value);
      WriteResult(inst.RD, false);
      return true;
    case 8:  // subfic: rD = ~rA + SIMM + 1
      AddCarrying(
          inst.RD,
          [&] {
            LoadGpr(inst.RA);
            f.I32Const(-1);
            f.Emit(Op::I32Xor);
          },
          [&] { f.I32Const(static_cast<s32>(inst.SIMM_16)); }, CarryIn::One, false);
      return true;
    case 12:  // addic
    case 13:  // addic.
      AddCarrying(
          inst.RD, [&] { LoadGpr(inst.RA); },
          [&] { f.I32Const(static_cast<s32>(inst.SIMM_16)); }, CarryIn::Zero, inst.OPCD == 13);
      return true;
    case 46:  // lmw
    case 47:  // stmw
      EmitLoadStoreMultiple(op, inst.OPCD == 47);
      return true;
    case 10:  // cmpli
      LoadGpr(inst.RA);
      f.LocalSet(a);
      f.I32Const(static_cast<u32>(inst.UIMM));
      f.LocalSet(b);
      Compare(inst.CRFD, false);
      return true;
    case 11:  // cmpi
      LoadGpr(inst.RA);
      f.LocalSet(a);
      f.I32Const(static_cast<s32>(inst.SIMM_16));
      f.LocalSet(b);
      Compare(inst.CRFD, true);
      return true;
    case 14:  // addi
    case 15:  // addis
      LoadGprOrZero(inst.RA);
      f.I32Const(inst.OPCD == 14 ? static_cast<s32>(inst.SIMM_16) :
                                   static_cast<s32>(static_cast<u32>(inst.SIMM_16) << 16));
      f.Emit(Op::I32Add);
      f.LocalSet(value);
      WriteResult(inst.RD, false);
      return true;
    case 16:  // bcx
    {
      const u32 target =
          u32(SignExt16(s16(inst.BD << 2))) + (inst.AA ? 0 : op.address);
      BranchCondition(inst.BO, inst.BI, true);
      f.If();
      f.I32Const(target);
      f.LocalSet(value);
      BranchTaken(op, inst.LK);
      f.End();
      return true;
    }
    case 18:  // bx
    {
      const u32 target = u32(SignExt26(inst.LI << 2)) + (inst.AA ? 0 : op.address);
      f.I32Const(target);
      f.LocalSet(value);
      BranchTaken(op, inst.LK);
      return true;
    }
    case 19:
      switch (inst.SUBOP10)
      {
      case 16:   // bclrx
      case 528:  // bcctrx
      {
        const bool is_lr = inst.SUBOP10 == 16;
        // The target is read before LR is updated.
        f.LoadAbs32(&ppc.spr[is_lr ? SPR_LR : SPR_CTR]);
        f.I32Const(~3);
        f.Emit(Op::I32And);
        f.LocalSet(value);
        BranchCondition(inst.BO_2, inst.BI_2, is_lr);
        f.If();
        BranchTaken(op, inst.LK_3);
        f.End();
        return true;
      }
      default:
        return false;
      }
    case 21:  // rlwinmx
      LoadGpr(inst.RS);
      f.I32Const(static_cast<s32>(inst.SH));
      f.Emit(Op::I32Rotl);
      f.I32Const(MakeRotationMask(inst.MB, inst.ME));
      f.Emit(Op::I32And);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    case 24:  // ori
    case 25:  // oris
    case 26:  // xori
    case 27:  // xoris
    case 28:  // andi.
    case 29:  // andis.
    {
      const bool shifted = (inst.OPCD & 1) != 0;
      LoadGpr(inst.RS);
      f.I32Const(shifted ? (u32{inst.UIMM} << 16) : u32{inst.UIMM});
      f.Emit(inst.OPCD <= 25 ? Op::I32Or : inst.OPCD <= 27 ? Op::I32Xor : Op::I32And);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.OPCD >= 28);
      return true;
    }
    case 31:
      return EmitInlineOp31(op);
    case 32:  // lwz
    case 33:  // lwzu
    case 34:  // lbz
    case 35:  // lbzu
    case 40:  // lhz
    case 41:  // lhzu
    case 42:  // lha
    case 43:  // lhau
    {
      const bool update = (inst.OPCD & 1) != 0;
      if (update && (inst.RA == 0 || inst.RA == inst.RD))
        return false;  // invalid forms; let the Interpreter decide
      const u32 size = inst.OPCD <= 33 ? 4 : inst.OPCD <= 35 ? 1 : 2;
      ComputeEA(inst.RA, static_cast<s32>(inst.SIMM_16));
      EmitLoad(inst.RD, size, inst.OPCD >= 42, update, inst.RA);
      return true;
    }
    case 36:  // stw
    case 37:  // stwu
    case 38:  // stb
    case 39:  // stbu
    case 44:  // sth
    case 45:  // sthu
    {
      const bool update = (inst.OPCD & 1) != 0;
      if (update && inst.RA == 0)
        return false;
      const u32 size = inst.OPCD <= 37 ? 4 : inst.OPCD <= 39 ? 1 : 2;
      ComputeEA(inst.RA, static_cast<s32>(inst.SIMM_16));
      EmitStore(inst.RS, size, update, inst.RA);
      return true;
    }
    default:
      return false;
    }
  }

  bool EmitInlineOp31(const PPCAnalyst::CodeOp& op)
  {
    const UGeckoInstruction inst = op.inst;
    auto binary = [&](u8 opcode, u32 rd, u32 lhs, u32 rhs, bool rc) {
      LoadGpr(lhs);
      LoadGpr(rhs);
      f.Emit(opcode);
      f.LocalSet(value);
      WriteResult(rd, rc);
    };

    switch (inst.SUBOP10)
    {
    case 0:   // cmp
    case 32:  // cmpl
      LoadGpr(inst.RA);
      f.LocalSet(a);
      LoadGpr(inst.RB);
      f.LocalSet(b);
      Compare(inst.CRFD, inst.SUBOP10 == 0);
      return true;
    case 24:  // slwx
    case 536:  // srwx
      // Shift amounts 32-63 give 0.
      LoadGpr(inst.RS);
      LoadGpr(inst.RB);
      f.Emit(inst.SUBOP10 == 24 ? Op::I32Shl : Op::I32ShrU);
      f.I32Const(0);
      LoadGpr(inst.RB);
      f.I32Const(0x20);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Eqz);
      f.Emit(Op::Select);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    case 26:  // cntlzwx
      LoadGpr(inst.RS);
      f.Emit(Op::I32Clz);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    case 28:  // andx
      binary(Op::I32And, inst.RA, inst.RS, inst.RB, inst.Rc);
      return true;
    case 60:  // andcx
      LoadGpr(inst.RS);
      LoadGpr(inst.RB);
      f.I32Const(-1);
      f.Emit(Op::I32Xor);
      f.Emit(Op::I32And);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    case 124:  // norx
      LoadGpr(inst.RS);
      LoadGpr(inst.RB);
      f.Emit(Op::I32Or);
      f.I32Const(-1);
      f.Emit(Op::I32Xor);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    case 316:  // xorx
      binary(Op::I32Xor, inst.RA, inst.RS, inst.RB, inst.Rc);
      return true;
    case 444:  // orx
      binary(Op::I32Or, inst.RA, inst.RS, inst.RB, inst.Rc);
      return true;
    case 824:  // srawix
    {
      const u32 amount = inst.SH;
      LoadGpr(inst.RS);
      f.LocalSet(a);
      f.LocalGet(a);
      f.I32Const(static_cast<s32>(amount));
      f.Emit(Op::I32ShrS);
      f.LocalSet(value);
      // CA = rS < 0 && amount > 0 && (rS << (32 - amount)) != 0
      f.I32Const(0);
      if (amount == 0)
      {
        f.I32Const(0);
      }
      else
      {
        f.LocalGet(a);
        f.I32Const(0);
        f.Emit(Op::I32LtS);
        f.LocalGet(a);
        f.I32Const(static_cast<s32>(32 - amount));
        f.Emit(Op::I32Shl);
        f.I32Const(0);
        f.Emit(Op::I32Ne);
        f.Emit(Op::I32And);
      }
      f.Store(Op::I32Store8, Ptr(&ppc.xer_ca), 0);
      WriteResult(inst.RA, inst.Rc);
      return true;
    }
    case 922:  // extshx
    case 954:  // extsbx
    {
      const s32 shift = inst.SUBOP10 == 922 ? 16 : 24;
      LoadGpr(inst.RS);
      f.I32Const(shift);
      f.Emit(Op::I32Shl);
      f.I32Const(shift);
      f.Emit(Op::I32ShrS);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    }
    case 23:   // lwzx
    case 55:   // lwzux
    case 87:   // lbzx
    case 119:  // lbzux
    case 279:  // lhzx
    case 311:  // lhzux
    case 343:  // lhax
    case 375:  // lhaux
    {
      const bool update = (inst.SUBOP10 & 32) != 0;
      if (update && (inst.RA == 0 || inst.RA == inst.RD))
        return false;
      const u32 kind = inst.SUBOP10 & ~32;
      const u32 size = kind == 23 ? 4 : kind == 87 ? 1 : 2;
      ComputeEAIndexed(inst.RA, inst.RB);
      EmitLoad(inst.RD, size, kind == 343, update, inst.RA);
      return true;
    }
    case 151:  // stwx
    case 183:  // stwux
    case 215:  // stbx
    case 247:  // stbux
    case 407:  // sthx
    case 439:  // sthux
    {
      const bool update = (inst.SUBOP10 & 32) != 0;
      if (update && inst.RA == 0)
        return false;
      const u32 kind = inst.SUBOP10 & ~32;
      const u32 size = kind == 151 ? 4 : kind == 215 ? 1 : 2;
      ComputeEAIndexed(inst.RA, inst.RB);
      EmitStore(inst.RS, size, update, inst.RA);
      return true;
    }
    case 83:  // mfmsr
      SupervisorOnly(op, [&] {
        f.LoadAbs32(&ppc.msr.Hex);
        f.LocalSet(value);
        StoreGprFromLocal(inst.RD, value);
      });
      return true;
    case 339:  // mfspr
    case 467:  // mtspr
    {
      const u32 index = ((inst.SPR & 0x1F) << 5) + ((inst.SPR >> 5) & 0x1F);
      const bool is_read = inst.SUBOP10 == 339;
      if (is_read ? !IsPlainMfspr(index) : !IsPlainMtspr(index))
        return false;
      auto body = [&] {
        if (is_read)
        {
          f.LoadAbs32(&ppc.spr[index]);
          f.LocalSet(value);
          StoreGprFromLocal(inst.RD, value);
        }
        else
        {
          f.StoreAbs32Begin();
          LoadGpr(inst.RD);
          f.StoreAbs32End(&ppc.spr[index]);
        }
      };
      // LR and CTR are also accessible in user mode.
      if (index == SPR_LR || index == SPR_CTR)
        body();
      else
        SupervisorOnly(op, body);
      return true;
    }
    default:
      break;
    }

    // XO-form arithmetic without overflow checking (OE = 0).
    if (inst.OE)
      return false;
    switch (inst.SUBOP10 & 0x1FF)
    {
    case 40:  // subfx: rD = rB - rA
      binary(Op::I32Sub, inst.RD, inst.RB, inst.RA, inst.Rc);
      return true;
    case 104:  // negx
      f.I32Const(0);
      LoadGpr(inst.RA);
      f.Emit(Op::I32Sub);
      f.LocalSet(value);
      WriteResult(inst.RD, inst.Rc);
      return true;
    case 235:  // mullwx
      binary(Op::I32Mul, inst.RD, inst.RA, inst.RB, inst.Rc);
      return true;
    case 266:  // addx
      binary(Op::I32Add, inst.RD, inst.RA, inst.RB, inst.Rc);
      return true;
    default:
      break;
    }

    // Carrying add/subtract (OE = 0): rD = a + b + carry_in, CA = carry out.
    auto ra = [&] { LoadGpr(inst.RA); };
    auto not_ra = [&] {
      LoadGpr(inst.RA);
      f.I32Const(-1);
      f.Emit(Op::I32Xor);
    };
    auto rb = [&] { LoadGpr(inst.RB); };
    auto zero = [&] { f.I32Const(0); };
    auto minus_one = [&] { f.I32Const(-1); };
    switch (inst.SUBOP10)
    {
    case 10:  // addcx
      AddCarrying(inst.RD, ra, rb, CarryIn::Zero, inst.Rc);
      return true;
    case 138:  // addex
      AddCarrying(inst.RD, ra, rb, CarryIn::CA, inst.Rc);
      return true;
    case 202:  // addzex
      AddCarrying(inst.RD, ra, zero, CarryIn::CA, inst.Rc);
      return true;
    case 234:  // addmex
      AddCarrying(inst.RD, ra, minus_one, CarryIn::CA, inst.Rc);
      return true;
    case 8:  // subfcx
      AddCarrying(inst.RD, not_ra, rb, CarryIn::One, inst.Rc);
      return true;
    case 136:  // subfex
      AddCarrying(inst.RD, not_ra, rb, CarryIn::CA, inst.Rc);
      return true;
    case 200:  // subfzex
      AddCarrying(inst.RD, not_ra, zero, CarryIn::CA, inst.Rc);
      return true;
    case 232:  // subfmex
      AddCarrying(inst.RD, not_ra, minus_one, CarryIn::CA, inst.Rc);
      return true;
    default:
      return false;
    }
  }

  // The taken target of b and bc, which is fixed (bclr and bcctr branch to a register).
  static std::optional<u32> FixedBranchTarget(const PPCAnalyst::CodeOp& op)
  {
    const UGeckoInstruction inst = op.inst;
    if (inst.OPCD == 18)
      return (inst.AA ? 0 : op.address) + SignExt26(inst.LI << 2);
    if (inst.OPCD == 16)
      return (inst.AA ? 0 : op.address) + SignExt16(s16(inst.BD << 2));
    return std::nullopt;
  }

  static const PPCAnalyst::CodeOp* LastCompiledOp(const PPCAnalyst::CodeBuffer& code_buffer,
                                                  u32 num_instructions)
  {
    for (u32 i = num_instructions; i-- > 0;)
    {
      if (!code_buffer[i].skip)
        return &code_buffer[i];
    }
    return nullptr;
  }

  // The block's exits with fixed targets, for JitBlock::linkData.
  std::vector<JitBlock::LinkData> TakeLinks() { return std::move(links); }

  // Compiles the block. Returns the function pointer, or 0 on failure.
  u32 Compile(const PPCAnalyst::CodeBuffer& code_buffer, u32 num_instructions, bool broken,
              u32 block_start, u32 next_pc, UGeckoInstruction* instruction_storage,
              u32* link_slot_storage,
              const std::function<bool(const PPCAnalyst::CodeOp&)>& should_check_fp_exceptions)
  {
    instructions = instruction_storage;
    link_slots = link_slot_storage;
    UReg_MSR fp_mask{};
    fp_mask.FP = 1;

    // Cache every GPR the block uses in a local, loaded here.
    for (u32 i = 0; i < num_instructions; i++)
    {
      const PPCAnalyst::CodeOp& op = code_buffer[i];
      if (op.skip)
        continue;
      cached_gprs |= op.regsIn | op.regsOut;
      if (op.inst.OPCD == 46 || op.inst.OPCD == 47)  // lmw, stmw
      {
        for (u32 r = op.inst.RD; r < 32; r++)
          cached_gprs[r] = true;
      }
    }
    for (const int r : cached_gprs)
    {
      gpr_locals[r] = f.AddLocal(ValType::I32);
      f.LoadAbs32(&ppc.gpr[r]);
      f.LocalSet(gpr_locals[r]);
    }

    if (CountInstructions())
    {
      f.I32Const(0);
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&s_executed_instructions), 3);
      f.I64Const(num_instructions);
      f.Emit(Op::I64Add);
      f.Store(Op::I64Store, Ptr(&s_executed_instructions), 3);
    }

    // Every exit branches out of this block to the exit code (ExitBlock).
    f.Block();
    exit_depth = f.Depth();

    bool first_fp_instruction_found = false;
    bool ended = false;
    const PPCAnalyst::CodeOp* last_branch = nullptr;
    for (u32 i = 0; i < num_instructions && !ended; i++)
    {
      const PPCAnalyst::CodeOp& op = code_buffer[i];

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
        f.LoadAbs32(&ppc.msr.Hex);
        f.I32Const(fp_mask.Hex);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Eqz);
        f.If();
        f.StoreAbs32Begin();
        f.LoadAbs32(&ppc.Exceptions);
        f.I32Const(EXCEPTION_FPU_UNAVAILABLE);
        f.Emit(Op::I32Or);
        f.StoreAbs32End(&ppc.Exceptions);
        CheckExceptionsAndReturn(op.address);
        f.End();
        first_fp_instruction_found = true;
      }

      if (op.canEndBlock)
      {
        StoreConst(&ppc.pc, op.address);
        StoreConst(&ppc.npc, op.address + 4);
      }

      current_index = i;
      current_address = op.address;
      exceptions_checked = false;
      const bool inlined = EmitInline(op);
      if (!inlined)
        EmitInterpreterCall(op);
      if (GetDumpFile())
      {
        listing += inlined ? " " : " *";
        listing += PPCTables::GetInstructionName(op.inst, op.address);
      }

      // Instruction may cause a DSI or program exception (unless the inline code checked already).
      if ((c.memcheck && (op.opinfo->flags & FL_LOADSTORE) != 0 && !exceptions_checked) ||
          (!op.canEndBlock && should_check_fp_exceptions(op)))
      {
        f.LoadAbs32(&ppc.Exceptions);
        f.I32Const(EXCEPTION_DSI | EXCEPTION_PROGRAM);
        f.Emit(Op::I32And);
        f.If();
        CheckExceptionsAndReturn(op.address);
        f.End();
      }

      if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
      {
        f.LoadAbs32(&ppc.npc);
        f.I32Const(block_start);
        f.Emit(Op::I32Eq);
        f.If();
        f.I32Const(Ptr(&c.core_timing));
        f.Call(Import(FunctionPtr(&HelperIdle), type_i));
        f.End();
      }

      if (op.canEndBlock)
      {
        if (op.opinfo->type == OpType::Branch)
        {
          // Leave the block if the branch was taken; otherwise keep going.
          f.LoadAbs32(&ppc.npc);
          f.I32Const(op.address + 4);
          f.Emit(Op::I32Ne);
          f.If();
          EndBlock(FixedBranchTarget(op));
          f.End();
          last_branch = &op;
        }
        else
        {
          // Other block-ending instructions (rfi, sc, mtmsr...) can change anything.
          EndBlock();
          ended = true;
        }
      }
    }

    if (!ended)
    {
      // The block runs on into the next instruction: after the last one, or after a branch that
      // wasn't taken.
      std::optional<u32> target;
      if (broken)
      {
        StoreConst(&ppc.npc, next_pc);
        target = next_pc;
      }
      else if (last_branch && last_branch == LastCompiledOp(code_buffer, num_instructions))
      {
        target = last_branch->address + 4;
      }
      EndBlock(target);
    }
    f.End();
    EmitExitCode();

    if (std::FILE* dump = GetDumpFile())
    {
      fmt::print(dump, "{:08x} n={}:{}\n", block_start, num_instructions, listing);
      std::fflush(dump);
    }
    const std::vector<u8> bytes = module.Build(f, type_v, fmt::format("blk_{:08x}", block_start));
    // Debug aid: $DOLPHIN_JITWASM_DUMP_DIR gets each block's module as blk_<address>.wasm.
    if (const char* dir = std::getenv("DOLPHIN_JITWASM_DUMP_DIR"))
    {
      if (std::FILE* file = std::fopen(fmt::format("{}/blk_{:08x}.wasm", dir, block_start).c_str(), "wb"))
      {
        std::fwrite(bytes.data(), 1, bytes.size(), file);
        std::fclose(file);
      }
    }
    return dolphin_jit_wasm_install(bytes.data(), static_cast<u32>(bytes.size()), imports.data(),
                                    static_cast<u32>(imports.size()));
  }

private:
  const Context& c;
  PowerPC::PowerPCState& ppc;

  ModuleBuilder module;
  FunctionBody f{0};
  std::vector<u32> imports;
  u32 type_v, type_i, type_ii, type_ii_i, type_iii, type_iiii;
  // Scratch locals.
  u32 ea, value, entry, a, b, cr;

  // Cached GPRs (see LoadGpr), their locals, and the ones the block may write.
  BitSet32 cached_gprs;
  BitSet32 written_gprs;
  std::array<u32, 32> gpr_locals{};

  // How the block is left (ExitBlock): the exit code's depth, and locals for the ExitKind and the
  // cycles to take off downcount.
  u32 exit_depth = 0;
  u32 exit_kind = 0;
  u32 exit_cycles = 0;
  // Local: the link slot of the exit taken, or 0.
  u32 exit_link_slot = 0;

  // Link slots (one per exit with a fixed target at most, so num_instructions + 1) and the
  // block's exits for the block cache.
  u32* link_slots = nullptr;
  std::vector<JitBlock::LinkData> links;

  // Copies of the block's instructions (for Interpreter calls) and the one being compiled.
  UGeckoInstruction* instructions = nullptr;
  u32 current_index = 0;
  u32 current_address = 0;
  // Set by inline code that already leaves the block on a DSI (the generic check is skipped).
  bool exceptions_checked = false;

  // The block's instructions, * marking Interpreter calls (for GetDumpFile).
  std::string listing;

  u32 downcount = 0;
  u32 num_load_stores = 0;
  u32 num_fp = 0;
};
}  // namespace

JitWasm::JitWasm(Core::System& system) : CachedInterpreter(system)
{
}

JitWasm::~JitWasm()
{
  for (const auto& [function, data] : m_functions)
    dolphin_jit_wasm_release(FunctionPtr(function));
}

u64 JitWasm::GetExecutedInstructions()
{
  return s_executed_instructions;
}

bool JitWasm::Init()
{
  if (!CachedInterpreter::Init())
    return false;
  // Generated code links exits with fixed targets straight to the next block (WriteLinkBlock).
  // $DOLPHIN_JITWASM_NO_LINK turns that off, for comparisons.
  jo.enableBlocklink = std::getenv("DOLPHIN_JITWASM_NO_LINK") == nullptr;
  return true;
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
  // Link slots of destroyed blocks are freed here, once the block cache is done unlinking them.
  m_link_slots_to_free.clear();

  // The debugger and profiler rely on Cached Interpreter code, and HLE hooks are rare.
  if (IsDebuggingEnabled() || IsProfilingEnabled() || BlockHasFunctionHooks())
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  js.blockStart = em_address;
  js.curBlock = b;

  BlockData data;
  std::vector<JitBlock::LinkData> links;
  void (*const function)() = CompileBlock(next_pc, data, links);
  if (!function)
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  Write(RunWasmBlock, {function});
  if (HasWriteFailed())
  {
    dolphin_jit_wasm_release(FunctionPtr(function));
    return false;
  }

  b->linkData = std::move(links);
  m_functions.emplace(function, std::move(data));
  return true;
}

void (*JitWasm::GetWasmFunction(const JitBlock& block))()
{
  if (block.normalEntry == nullptr || block.near_begin == block.near_end)
    return nullptr;

  AnyCallback callback;
  std::memcpy(&callback, block.normalEntry, sizeof(callback));
  if (callback != AnyCallbackCast(RunWasmBlock))
    return nullptr;

  RunWasmBlockOperands operands;
  std::memcpy(&operands, block.normalEntry + sizeof(callback), sizeof(operands));
  return operands.function;
}

void JitWasm::OnBlockDestroyed(const JitBlock& block)
{
  void (*const function)() = GetWasmFunction(block);
  const auto it = function ? m_functions.find(function) : m_functions.end();
  if (it == m_functions.end())
    return;

  // The block cache unlinks the block's exits after this, which writes to its link slots.
  m_link_slots_to_free.push_back(std::move(it->second.link_slots));
  m_functions.erase(it);
  dolphin_jit_wasm_release(FunctionPtr(function));
}

void JitWasm::WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest)
{
  // Only Cached Interpreter blocks run by the WebAssembly code have no slots. A destination that
  // isn't compiled to WebAssembly stays unlinked (0): the exit goes through the dispatcher.
  if (source.exitPtrs == nullptr)
    return;
  void (*const function)() = dest ? GetWasmFunction(*dest) : nullptr;
  const u32 slot = function ? FunctionPtr(function) : 0;
  std::memcpy(source.exitPtrs, &slot, sizeof(slot));
}

void (*JitWasm::CompileBlock(u32 next_pc, BlockData& data,
                             std::vector<JitBlock::LinkData>& links))()
{
  const u32 num_instructions = code_block.m_num_instructions;
  data.instructions = std::make_unique<UGeckoInstruction[]>(std::max<u32>(num_instructions, 1));
  // At most one exit with a fixed target per instruction, plus the end of the block.
  data.link_slots = std::make_unique<u32[]>(num_instructions + 1);

  auto& power_pc = m_system.GetPowerPC();
  auto& memory = m_system.GetMemory();

  // Inline loads and stores go straight to RAM through the BAT page tables, like the ARM64 JIT
  // without fastmem. Blocks are compiled per MSR[DR] value, so pick the matching table here.
  // Data cache emulation and memory breakpoints need every access to go through the MMU.
  const bool inline_memory = !m_ppc_state.m_enable_dcache && !power_pc.GetMemChecks().HasAny();
  u8* const page_mappings =
      !inline_memory      ? nullptr :
      m_ppc_state.msr.DR ? memory.GetLogicalPageMappingsBase() :
                           memory.GetPhysicalPageMappingsBase();

  // Block linking reads JitBlockData and the RunWasmBlock callback + operands from generated code.
  static_assert(sizeof(void*) == 4 && sizeof(AnyCallback) == 4 &&
                offsetof(RunWasmBlockOperands, function) == 0);
  static_assert(sizeof(CPUEmuFeatureFlags) == 4);

  const BlockCompiler::Context context{m_ppc_state,
                                       m_system.GetInterpreter(),
                                       power_pc,
                                       m_system.GetMMU(),
                                       m_system.GetCoreTiming(),
                                       page_mappings,
                                       jo.memcheck,
                                       GetBlockCache()->GetFastBlockMapFallback(),
                                       FunctionPtr(AnyCallbackCast(RunWasmBlock))};
  BlockCompiler compiler(context);
  const u32 function = compiler.Compile(
      m_code_buffer, num_instructions, code_block.m_broken, js.blockStart, next_pc,
      data.instructions.get(), data.link_slots.get(),
      [this](const PPCAnalyst::CodeOp& op) { return ShouldHandleFPExceptionForInstruction(&op); });
  links = compiler.TakeLinks();
  if (function == 0)
  {
    WARN_LOG_FMT(DYNA_REC, "JitWasm: failed to compile block at {:08x}", js.blockStart);
    return nullptr;
  }
  return reinterpret_cast<void (*)()>(static_cast<uintptr_t>(function));
}
