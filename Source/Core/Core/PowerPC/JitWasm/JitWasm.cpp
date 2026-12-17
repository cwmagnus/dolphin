// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitWasm/JitWasm.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <emscripten/emscripten.h>
#include <fmt/format.h>

#include "Common/BitSet.h"
#include "Common/Logging/Log.h"
#include "Common/Swap.h"
#include "Common/WebStats.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/CPU.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/Interpreter/Interpreter_FPUtils.h"
#include "Core/PowerPC/JitWasm/JitWasmVerify.h"
#include "Core/PowerPC/JitWasm/WasmModuleBuilder.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

// Implemented in Source/Web/library_dolphin.js.
extern "C" {
// A function pointer (an index in the function table) for a function installed later.
u32 dolphin_jit_wasm_reserve();
// Installs a module that imports `imports` (function pointers) as e.f0, e.f1... and exports
// functions b0, b1..., which become the reserved function pointers `functions`. `warm_up_calls`
// has a number for each (see WarmUpCalls). Returns whether that worked.
// With a `module_number`, a helper thread calls the functions once and then stores the number
// at `called`.
u32 dolphin_jit_wasm_install(const u8* code, u32 size, const u32* imports, u32 num_imports,
                             const u32* functions, const u32* warm_up_calls, u32 num_functions,
                             u32 module_number, std::atomic<u32>* called);
void dolphin_jit_wasm_release(u32 function);
// Has V8 optimize a function installed with warm_up_calls (see WarmUpCalls).
void dolphin_jit_wasm_warm_up(u32 function);
}

using namespace WasmGen;

struct JitWasm::ModuleBatch
{
  ModuleBuilder module;
  // The imported functions, by function pointer.
  std::vector<u32> imports;
  struct Function
  {
    FunctionBody body;
    u32 type;
    // The function pointer reserved for it.
    u32 function;
    u32 address;
  };
  std::vector<Function> functions;
  // Their blocks wait for a helper thread to call them first (see JitWasm::RunNewWasmBlock).
  bool first_calls_elsewhere = false;
};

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
  // A forward branch inside a region can reach an idle loop after the timeslice ran out. Idle()
  // sets downcount to 0, which from a negative downcount would move emulated time (and the time
  // base the game reads) backwards. The loop's back edge starts the next timeslice instead.
  if (Core::System::GetInstance().GetPPCState().downcount <= 0)
    return;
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

// The rare cases of the FP load/store conversions (subnormals).

u32 HelperConvertToSingle(u64 value)
{
  return ConvertToSingle(value);
}

// lfs and psq_l of a NaN.
u64 HelperConvertToDouble(u32 value)
{
  return ConvertToDouble(value);
}

// psq_st of two floats where one doesn't convert exactly: big-endian to `host`.
void HelperStorePairFTZ(u64 ps0, u64 ps1, u8* host)
{
  const u32 values[2] = {Common::swap32(ConvertToSingleFTZ(ps0)),
                         Common::swap32(ConvertToSingleFTZ(ps1))};
  std::memcpy(host, values, sizeof(values));
}

void HelperWrite32(PowerPC::MMU* mmu, u32 value, u32 address)
{
  mmu->Write<u32>(value, address);
}

// Quantized paired single loads and stores (psq_l, psq_st with integer types), like Helper_Quantize
// and Helper_Dequantize in Interpreter_LoadStorePaired.cpp, but directly on host memory. `gqr` is
// the GQR's half for the access: the type in bits 0-2, the scale in bits 8-13.
constexpr std::array<float, 64> MakeQuantizeTable(bool dequantize)
{
  std::array<float, 64> table{};
  for (int i = 0; i < 64; i++)
  {
    const int scale = i < 32 ? i : i - 64;
    const bool divide = (scale < 0) != dequantize;
    const float power = static_cast<float>(1ULL << (scale < 0 ? -scale : scale));
    table[i] = divide ? 1.0f / power : power;
  }
  return table;
}
constexpr std::array<float, 64> s_quantize_table = MakeQuantizeTable(false);
constexpr std::array<float, 64> s_dequantize_table = MakeQuantizeTable(true);

template <typename T>
u32 QuantizeStore(u8* host, const double* ps, u32 scale, u32 single)
{
  constexpr float min = static_cast<float>(std::numeric_limits<T>::min());
  constexpr float max = static_cast<float>(std::numeric_limits<T>::max());
  const u32 count = single ? 1 : 2;
  for (u32 i = 0; i < count; i++)
  {
    const float value = static_cast<float>(ps[i]) * s_quantize_table[scale];
    const auto result = static_cast<std::make_unsigned_t<T>>(T(std::clamp(value, min, max)));
    if constexpr (sizeof(T) == 1)
    {
      host[i] = result;
    }
    else
    {
      const u16 swapped = Common::swap16(result);
      std::memcpy(host + 2 * i, &swapped, sizeof(swapped));
    }
  }
  return count * sizeof(T);
}

template <typename T>
void DequantizeLoad(const u8* host, double* ps, u32 scale, u32 single)
{
  const auto load = [&](u32 i) {
    std::make_unsigned_t<T> value;
    if constexpr (sizeof(T) == 1)
      value = host[i];
    else
      value = Common::swap16(host + 2 * i);
    return static_cast<double>(static_cast<float>(static_cast<T>(value)) *
                               s_dequantize_table[scale]);
  };
  const double ps0 = load(0);
  const double ps1 = single ? 1.0 : load(1);
  ps[0] = ps0;
  ps[1] = ps1;
}

// Returns the number of bytes written.
u32 HelperQuantizeStore(u8* host, const double* ps, u32 gqr, u32 single)
{
  const u32 scale = (gqr >> 8) & 0x3F;
  switch (gqr & 7)
  {
  case QUANTIZE_U8:
    return QuantizeStore<u8>(host, ps, scale, single);
  case QUANTIZE_U16:
    return QuantizeStore<u16>(host, ps, scale, single);
  case QUANTIZE_S8:
    return QuantizeStore<s8>(host, ps, scale, single);
  default:  // QUANTIZE_S16
    return QuantizeStore<s16>(host, ps, scale, single);
  }
}

void HelperDequantizeLoad(const u8* host, double* ps, u32 gqr, u32 single)
{
  const u32 scale = (gqr >> 8) & 0x3F;
  switch (gqr & 7)
  {
  case QUANTIZE_U8:
    return DequantizeLoad<u8>(host, ps, scale, single);
  case QUANTIZE_U16:
    return DequantizeLoad<u16>(host, ps, scale, single);
  case QUANTIZE_S8:
    return DequantizeLoad<s8>(host, ps, scale, single);
  default:  // QUANTIZE_S16
    return DequantizeLoad<s16>(host, ps, scale, single);
  }
}

// Idle skipping for threads that poll with OSYieldThread ("while (!done) OSYieldThread();"), which
// the analyzer's idle loop detection can't see. With no other thread ready, each round saves and
// restores the thread's context just to run it again, which can take a large part of a frame.
// Called when OSYieldThread returns: if the same thread yielded from the same place moments ago,
// with the same stack and nonvolatile registers, and nothing but that round ran in between, then it
// is waiting for something only an event can change. Skip to the next one, like an idle loop.
u64 s_yield_skips = 0;
u64 s_yield_returns = 0;
void HelperYieldReturn(CoreTiming::CoreTimingManager* core_timing, PowerPC::PowerPCState* ppc_state,
                       u32 return_address)
{
  // A round takes a few hundred cycles. Another thread (or an interrupt handler) doing real work
  // in between takes it over this.
  constexpr u64 MAX_ROUND_CYCLES = 1500;
  // Rounds that must look the same before skipping.
  constexpr u32 MIN_ROUNDS = 2;
  struct Round
  {
    u32 return_address;
    u32 stack_pointer;
    std::array<u32, 18> nonvolatile;  // r14-r31
    bool operator==(const Round&) const = default;
  };
  static Round s_last{};
  static u64 s_last_ticks = 0;
  static u32 s_rounds = 0;

  s_yield_returns++;
  Round round{return_address, ppc_state->gpr[1], {}};
  std::copy_n(&ppc_state->gpr[14], round.nonvolatile.size(), round.nonvolatile.begin());
  const u64 ticks = core_timing->GetTicks();
  const bool same = round == s_last && ticks - s_last_ticks <= MAX_ROUND_CYCLES;
  s_rounds = same ? s_rounds + 1 : 0;
  s_last = round;
  s_last_ticks = ticks;
  if (s_rounds < MIN_ROUNDS || ppc_state->downcount <= 0)
    return;

  s_yield_skips++;
  // The next round is measured from the event that the skip goes to.
  s_last_ticks += static_cast<u64>(ppc_state->downcount);
  core_timing->Idle();
}

// Out of cycles at an exit to `target`: starts the next timeslice, see JitWasm::ContinueTimeslice.
u32 HelperTimeslice(JitWasm* jit, u32 target)
{
  return jit->ContinueTimeslice(target) ? 1 : 0;
}

void HelperPromoteStub(JitWasm* jit, u32 address)
{
  jit->PromoteStub(address);
}
void HelperRespeculate(JitWasm* jit, u32 address)
{
  jit->Respeculate(address);
}

// Sends the gather pipe's full 32-byte blocks to the FIFO (after inline gather pipe writes).
void HelperUpdateGatherPipe(GPFifo::GPFifoManager* gpfifo)
{
  gpfifo->UpdateGatherPipe();
}

// Modules are numbered as they are installed, and a helper thread stores a module's number in its
// slot here once it has called the module's functions (see JitWasm::RunNewWasmBlock). Not only the
// last module's number: when the page replaces its helper (see main.js), the new one gets ahead of
// what the old one still has to do, and the emulation thread would compile that itself.
u32 s_installed_modules = 0;
std::array<std::atomic<u32>, 0x10000> s_called_modules{};

std::atomic<u32>& CalledSlot(u32 module)
{
  return s_called_modules[module % s_called_modules.size()];
}

// Module 0 needs no helper. A newer module in the slot: this one is long done.
bool IsCalled(u32 module)
{
  return static_cast<s32>(CalledSlot(module).load(std::memory_order_relaxed) - module) >= 0;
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
u64 s_executed_blocks = 0;
// How blocks were left: linked slot, fast block map, back to the dispatcher, exception check.
// Exits: 0 linked, 1 through the fast map, 2 back to the dispatcher, 3 exception checks, 4 back to
// the dispatcher because downcount ran out, 5 through an exit's inline cache.
std::array<u64, 6> s_exit_counts{};
// Entries from the dispatcher (RunWasmBlock).
u64 s_dispatcher_entries = 0;
// Blocks compiled, and full cache clears.
u64 s_compiled_blocks = 0;
u64 s_code_bytes = 0;
u64 s_functions = 0;
// Bumped whenever a block with a function is destroyed (and on cache clears): inline caches of
// exits (see LinkToNextBlock) and return address stack entries filled in an older generation may
// name a released function, and are not used.
u32 s_link_generation = 1;
// s_link_generation when the dispatcher last entered generated code (RunWasmBlock).
u32 s_entry_generation = 1;
// With multi-entry regions (see JitWasm::RegionEntry) generated functions take a parameter, the
// value they were called by: the function pointer, and in the bits from here the block of the
// region to start at, plus one. A plain function pointer starts at the block it was compiled for.
constexpr u32 REGION_ENTRY_SHIFT = 24;
constexpr u32 PackRegionEntry(u32 function, u32 index)
{
  return function | ((index + 1) << REGION_ENTRY_SHIFT);
}
// Warm-up: V8 runs new functions with its baseline compiler (Liftoff), and compiles them with its
// optimizing compiler (TurboFan, about 3x faster code here) once they have used up a tiering
// budget of about 13M bytes of machine code, charged by the size passed at each return. Blocks
// leave through tail calls, so one that runs once per frame can take minutes to get there. Pages
// can't set V8's flags, but the optimized code belongs to the module, which all of its instances
// share: hot functions (see JitWasm::RunWasmBlock) go to a helper worker (dolphinJitWarmUp), which
// makes another instance with the imported global "w" set to 1. Then the function goes straight to
// a return after all of its code, and enough calls use up the budget. Warming up every function
// instead overloads V8's compile threads, which also compile new blocks. Returns how many calls
// that takes (0 = off).
// $DOLPHIN_JITWASM_STATS: bytes of WebAssembly by guest instruction (and "(block end)").
bool StatsMode()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_STATS") != nullptr;
  return enabled;
}
std::unordered_map<std::string, std::pair<u64, u64>> s_op_bytes;
u64 s_entry_stubs = 0, s_promoted_stubs = 0, s_entry_check_functions = 0;
void CountOpBytes(const char* name, size_t bytes)
{
  auto& entry = s_op_bytes[name];
  entry.first += bytes;
  entry.second++;
}
void ReportOpBytes()
{
  std::vector<std::pair<u64, std::string>> sorted;
  u64 total = 0;
  for (const auto& [name, use] : s_op_bytes)
  {
    sorted.emplace_back(use.first, name);
    total += use.first;
  }
  std::ranges::sort(sorted, std::greater{});
  std::string line;
  for (size_t i = 0; i < std::min<size_t>(sorted.size(), 40); i++)
  {
    const auto& use = s_op_bytes[sorted[i].second];
    line += fmt::format(" {} {:.1f}% ({} x {})", sorted[i].second, 100.0 * use.first / total,
                        use.second, use.first / use.second);
  }
  std::fprintf(stdout, "[jit] entry stubs made: %llu, promoted %llu; functions with an entry check %llu\n",
               s_entry_stubs, s_promoted_stubs, s_entry_check_functions);
  std::fprintf(stdout, "[jit] bytes by instruction, of %llu:%s\n", total, line.c_str());
}

u32 WarmUpCalls(size_t module_size)
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_WARMUP") == nullptr;
  if (!enabled)
    return 0;
  return std::clamp<u32>(static_cast<u32>(6'000'000 / std::max<size_t>(module_size, 1)), 200, 20000);
}
u64 s_cache_clears = 0;

// $DOLPHIN_JITWASM_VERIFY (see JitWasm::VerifyCall): every compiled function the dispatcher runs
// is undone and run again by the Interpreter, and the two results are compared. Generated code
// then counts the guest instructions it runs (s_verify_count) and journals its guest memory stores
// (HelperVerifyJournal); functions always return to the dispatcher (no links, exit caches, return
// address stack, exit tails, timeslice helper, bulk loops or inline gather pipe).
bool VerifyMode()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_VERIFY") != nullptr;
  return enabled;
}
u32 s_verify_count = 0;
struct VerifyWrite
{
  u8* host;
  u32 size;
  std::array<u8, 32> old;
};
std::vector<VerifyWrite> s_verify_journal;
bool s_verify_hardware = false;
void HelperVerifyJournal(u32 host, u32 size)
{
  JitWasmVerify::OnWrite(reinterpret_cast<const void*>(host), size);
}

bool UseRegions()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_REGIONS") == nullptr;
  return enabled;
}

// Return address stack: calls (branches with LK) push their return address and a link slot for
// it, and returns (blr) whose target is the top entry tail call the function in that slot. A
// function called from several places misses its blr's inline cache most of the time; the stack
// predicts every return of a call made by compiled code. A slot belongs to its block's data,
// which is released when the block is: every new link generation empties the stack
// (NewLinkGeneration). Blocks only run with the feature flags they were compiled for, so those are
// a constant in the address's two low bits (with the performance monitor, the third flag, the
// stack isn't used). An empty entry and a wrong prediction have a link slot that is never linked.
constexpr u32 RAS_SIZE = 32;
struct RasEntry
{
  u32 return_address;
  u32 link_slot;
};
constexpr u32 RAS_BYTES = RAS_SIZE * sizeof(RasEntry);
alignas(16) std::array<RasEntry, RAS_SIZE> s_ras{};
// A byte offset into s_ras.
u32 s_ras_top = 0;
u32 s_empty_link_slot = 0;
void NewLinkGeneration()
{
  s_link_generation++;
  s_ras.fill({0, static_cast<u32>(reinterpret_cast<uintptr_t>(&s_empty_link_slot))});
}
// Nonzero v128 constants splatted from a u64, for BlockCompiler::SimdConst. Entries are never
// removed or moved (generated code has their addresses).
alignas(16) std::array<std::array<u64, 2>, 64> s_simd_pool{};
u32 s_simd_pool_size = 0;
bool UseRegionLoops()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_REGION_LOOPS") == nullptr;
  return enabled;
}
bool UseBulkLoops()
{
  static const bool enabled =
      std::getenv("DOLPHIN_JITWASM_NO_BULK_LOOPS") == nullptr && !VerifyMode();
  return enabled;
}
// A hot block inside a region compiled earlier is entered there instead of getting a region of its
// own (see JitWasm::RegionEntry): 15% less code in the race of Mario Kart Wii, at the same speed
// within 0.3%. $DOLPHIN_JITWASM_NO_MULTI_ENTRY turns it off. The verifier checks functions against
// blocks, from their start.
bool UseMultiEntry()
{
  static const bool enabled =
      std::getenv("DOLPHIN_JITWASM_NO_MULTI_ENTRY") == nullptr && !VerifyMode();
  return enabled;
}
// $DOLPHIN_JITWASM_STUB_RUNS: the runs of an entry stub before its block gets a region of its
// own after all (0: never; 1: no stubs are made, for measuring what the regions' entry check
// costs). Only the dispatcher and inline caches run stubs, and promoting those gains nothing.
u32 StubRuns()
{
  static const u32 runs = [] {
    const char* const text = std::getenv("DOLPHIN_JITWASM_STUB_RUNS");
    return text ? static_cast<u32>(std::strtoul(text, nullptr, 0)) : 0;
  }();
  return runs;
}
// $DOLPHIN_JITWASM_NO_DIRECT_ENTRY: with multi-entry regions, links go through the stubs, for
// comparisons.
bool UseDirectEntry()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_DIRECT_ENTRY") == nullptr;
  return enabled;
}
// Calls a generated function from C++, which has the type its table entry was made with.
void CallGenerated(void (*function)())
{
  if (UseMultiEntry())
    reinterpret_cast<void (*)(u32)>(function)(0);
  else
    function();
}
bool UseExitTails()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_EXIT_TAILS") == nullptr;
  return enabled;
}
bool UseTimesliceHelper()
{
  static const bool enabled =
      std::getenv("DOLPHIN_JITWASM_NO_TIMESLICE_HELPER") == nullptr && !VerifyMode();
  return enabled;
}
bool UseReturnStack()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_RAS") == nullptr;
  return enabled;
}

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

// $DOLPHIN_JITWASM_PROFILE: count how often each compiled block runs; the headless status writes
// the top blocks (weighted by their instruction count) to that file.
struct BlockCounter
{
  u64 count = 0;
  u32 address = 0;
  u32 region = 0;
  u32 num_instructions = 0;
  std::string listing;
};
std::vector<std::unique_ptr<BlockCounter>> s_block_counters;
bool ProfileBlocks()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_PROFILE") != nullptr;
  return enabled;
}
bool WantListing()
{
  return GetDumpFile() != nullptr || ProfileBlocks();
}

// $DOLPHIN_JITWASM_FP_BATCH: run blocks through the interpreter for correctness when a fast path
// can't handle an instruction, instead of leaving the block (see BatchSafeOp and EmitReplay).
// Off for now: the replay machinery is being built up step by step.
bool FPBatchingEnabled()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_FP_BATCH") != nullptr;
  return enabled;
}

// $DOLPHIN_JITWASM_BATCH_REGIONS: also batch inside region functions. Off by default: the replay
// path faulted there on long runs; this override exists to reproduce and debug that.
// $DOLPHIN_JITWASM_NO_INLINE_QUANT: always use the helpers for quantized psq_l/psq_st (see
// EmitQuantizedLoadStore), to measure the inline conversions.
bool InlineQuantization()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_INLINE_QUANT") == nullptr;
  return enabled;
}

// The rare cases of floating-point loads and stores (NaNs, values that don't convert exactly)
// call helpers instead of having their code in every load and store: a tenth less WebAssembly,
// of which the engine keeps several times its size. $DOLPHIN_JITWASM_INLINE_FP_RARE: the code
// inline, as before.
bool UseFPRareHelpers()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_INLINE_FP_RARE") == nullptr;
  return enabled;
}

// $DOLPHIN_JITWASM_NO_SIMD: do paired single arithmetic a lane at a time instead of on v128
// values (see BlockCompiler::EmitPairedArithmeticSimd), to measure the difference.
bool UseSimd()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_NO_SIMD") == nullptr;
  return enabled;
}

// $DOLPHIN_JITWASM_NO_SIMD_SWAP: lfs, lfd and stfd swap bytes in integer registers, for comparisons.
bool UseSimdSwap()
{
  static const bool enabled = UseSimd() && std::getenv("DOLPHIN_JITWASM_NO_SIMD_SWAP") == nullptr;
  return enabled;
}

bool BatchRegionsAllowed()
{
  static const bool allowed = std::getenv("DOLPHIN_JITWASM_BATCH_REGIONS") != nullptr;
  return allowed;
}

// Whether the instruction is one of the floating point instructions EmitInlineFP accepts, with the
// same conditions (a block may only be batched when every instruction is, see BatchSafeOp).
// Mirrors EmitInlineFP's switch: `memory` is whether the BAT page mappings are available (the
// emitter needs them for the load/store forms).
bool FPFamilyOp(UGeckoInstruction inst, bool memory)
{
  switch (inst.OPCD)
  {
  case 48:  // lfs .. stfdu
  case 49:
  case 50:
  case 51:
  case 52:
  case 53:
  case 54:
  case 55:
  case 56:  // psq_l
  case 57:  // psq_lu
  case 60:  // psq_st
  case 61:  // psq_stu
  {
    const bool update = (inst.OPCD & 1) != 0;
    return memory && !(update && inst.RA == 0);
  }
  case 31:
  {
    bool update = false;
    switch (inst.SUBOP10)
    {
    case 535:  // lfsx
      break;
    case 567:  // lfsux
      update = true;
      break;
    case 599:  // lfdx
      break;
    case 631:  // lfdux
      update = true;
      break;
    case 663:  // stfsx
      break;
    case 695:  // stfsux
      update = true;
      break;
    case 727:  // stfdx
      break;
    case 759:  // stfdux
      update = true;
      break;
    case 983:  // stfiwx
      break;
    default:
      return false;
    }
    return memory && !(update && inst.RA == 0);
  }
  case 59:  // single precision
  case 63:  // double precision
  {
    if (inst.Rc)
      return false;
    const bool single = inst.OPCD == 59;
    if (inst.SUBOP5 >= 16)
    {
      switch (inst.SUBOP5)
      {
      case 18:  // fdiv[s]
      case 20:  // fsub[s]
      case 21:  // fadd[s]
      case 25:  // fmul[s]
      case 28:  // fmsub[s]
      case 29:  // fmadd[s]
      case 30:  // fnmsub[s]
      case 31:  // fnmadd[s]
        return true;
      case 23:  // fsel: double only
        return !single;
      default:
        return false;
      }
    }
    if (single)
      return false;
    switch (inst.SUBOP10)
    {
    case 0:    // fcmpu
    case 32:   // fcmpo
    case 12:   // frsp
    case 15:   // fctiwz
    case 72:   // fmr
    case 40:   // fneg
    case 264:  // fabs
    case 136:  // fnabs
      return true;
    default:
      return false;
    }
  }
  case 4:  // paired singles
  {
    if (inst.Rc)
      return false;
    switch (inst.SUBOP10)
    {
    case 0:    // ps_cmpu0
    case 32:   // ps_cmpo0
    case 64:   // ps_cmpu1
    case 96:   // ps_cmpo1
    case 72:   // ps_mr
    case 40:   // ps_neg
    case 264:  // ps_abs
    case 136:  // ps_nabs
    case 528:  // ps_merge00
    case 560:  // ps_merge01
    case 592:  // ps_merge10
    case 624:  // ps_merge11
      return true;
    default:
      break;
    }
    switch (inst.SUBOP5)
    {
    case 10:  // ps_sum0
    case 11:  // ps_sum1
    case 12:  // ps_muls0
    case 13:  // ps_muls1
    case 14:  // ps_madds0
    case 15:  // ps_madds1
    case 18:  // ps_div
    case 20:  // ps_sub
    case 21:  // ps_add
    case 23:  // ps_sel
    case 25:  // ps_mul
    case 28:  // ps_msub
    case 29:  // ps_madd
    case 30:  // ps_nmsub
    case 31:  // ps_nmadd
      return true;
    default:
      return false;
    }
  }
  default:
    return false;
  }
}

// Whether running the instruction in the Interpreter is free of side effects on guest memory, and
// re-running it later would therefore be harmless (the batching replay, see EmitReplay). Loads and
// stores to MMIO or the gather pipe, cache and TLB operations, atomics and the spr moves can all
// have effects the Interpreter performs once; everything else only writes registers, XER, CA and
// CR, so a block of these can be replayed through the Interpreter when a fast path fails, instead
// of leaving the block and re-entering through the dispatcher.
bool BatchSafeOp(const PPCAnalyst::CodeOp& op, bool memory)
{
  if (op.skip || op.opinfo->type == OpType::Branch)
    return true;
  const UGeckoInstruction inst = op.inst;
  if (FPFamilyOp(inst, memory))
    return true;
  switch (inst.OPCD)
  {
  // Integer immediates and shifts (addi..andi., mullw, subfic, cmpli, rlwimi/rlwinm/rlwnm).
  case 7:   // mullw, mulli
  case 8:   // subfic
  case 10:  // cmpli
  case 11:  // cmpi
  case 12:  // addic
  case 13:  // addic.
  case 14:  // addi
  case 15:  // addis
  case 20:  // rlwimi
  case 21:  // rlwinm
  case 23:  // rlwnm
  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
  case 28:  // andi.
  case 29:  // andi.
    return true;
  case 19:
    return inst.SUBOP10 == 0 || inst.SUBOP10 == 150;  // mcrf, isync
  case 31:
    switch (inst.SUBOP10)
    {
    case 0:    // cmp
    case 32:   // cmpl
    case 8:    // subfc
    case 10:   // addc
    case 19:   // mfcr
    case 24:   // slw
    case 26:   // cntlzw
    case 28:   // and
    case 40:   // subf
    case 60:   // andc
    case 75:   // mulhwu
    case 104:  // neg
    case 124:  // nor
    case 136:  // subfe
    case 138:  // adde
    case 144:  // mtcrf
    case 200:  // subfze
    case 202:  // addze
    case 232:  // subfm
    case 234:  // addme
    case 235:  // mullw
    case 246:  // dcbtst
    case 266:  // add
    case 278:  // dcbt
    case 316:  // xor
    case 444:  // or
    case 459:  // divwu
    case 491:  // divw
    case 536:  // srw
    case 598:  // sync
    case 792:  // sraw
    case 824:  // srawi
    case 854:  // eieio
    case 922:  // extsh
    case 954:  // extsb
      // The OE forms (SUBOP10 + 512) are not included; they're rare and not worth the analysis.
      return true;
    default:
      return false;
    }
  default:
    return false;
  }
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
    // FEATURE_FLAG_PERFMON: call UpdatePerformanceMonitor at the end of the block.
    bool perfmon;
    u32 feature_flags;
    // Stores to this 4 KiB page (0xCC008000, when the BATs map it to the gather pipe) go straight
    // to the gather pipe, like Jit64's fast FIFO writes; 0 = none.
    GPFifo::GPFifoManager& gpfifo;
    u32 gather_pipe_page;
    // For JitWasm::Respeculate: the JIT, and the function's counter of specialized code that
    // didn't apply.
    JitWasm* jit;
    u32* speculation_misses;
  };

  BlockCompiler(const Context& context, JitWasm::ModuleBatch& batch)
      : c(context), ppc(context.ppc_state), m_batch(batch), module(batch.module),
        imports(batch.imports)
  {
    type_v = module.AddFunctionType({}, {});
    type_i = module.AddFunctionType({ValType::I32}, {});
    type_ii = module.AddFunctionType({ValType::I32, ValType::I32}, {});
    type_ii_i = module.AddFunctionType({ValType::I32, ValType::I32}, {ValType::I32});
    type_iii = module.AddFunctionType({ValType::I32, ValType::I32, ValType::I32}, {});
    type_function = UseMultiEntry() ? type_i : type_v;
    type_iiii_i = module.AddFunctionType(
        {ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {ValType::I32});
    type_iiii =
        module.AddFunctionType({ValType::I32, ValType::I32, ValType::I32, ValType::I32}, {});

    ea = f.AddLocal(ValType::I32);
    value = f.AddLocal(ValType::I32);
    exit_kind = f.AddLocal(ValType::I32);
    exit_cycles = f.AddLocal(ValType::I32);
    exit_downcount = f.AddLocal(ValType::I32);
    exit_link_slot = f.AddLocal(ValType::I32);
    exit_cache = f.AddLocal(ValType::I32);
    exit_target = f.AddLocal(ValType::I32);
    exit_fn = f.AddLocal(ValType::I32);
    entry = f.AddLocal(ValType::I32);
    page_entry = f.AddLocal(ValType::I32);
    page_index = f.AddLocal(ValType::I32);
    a = f.AddLocal(ValType::I32);
    b = f.AddLocal(ValType::I32);
    cr = f.AddLocal(ValType::I64);
    bits0 = f.AddLocal(ValType::I64);
    bits1 = f.AddLocal(ValType::I64);
    va = f.AddLocal(ValType::V128);
    vb = f.AddLocal(ValType::V128);
    vc = f.AddLocal(ValType::V128);
    vr = f.AddLocal(ValType::V128);
    fa = f.AddLocal(ValType::F64);
    fb = f.AddLocal(ValType::F64);
    fr0 = f.AddLocal(ValType::F64);
    fr1 = f.AddLocal(ValType::F64);
    fc = f.AddLocal(ValType::F64);
    slow = f.AddLocal(ValType::I32);
    block_slow = f.AddLocal(ValType::I32);
    type_i_l = module.AddFunctionType({ValType::I32}, {ValType::I64});
    type_l_i = module.AddFunctionType({ValType::I64}, {ValType::I32});
    type_lli = module.AddFunctionType({ValType::I64, ValType::I64, ValType::I32}, {});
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
      if (!written_gprs[r])
        unexpected_write = region;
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
  void ExitBlock(ExitKind kind, u32 link_slot = 0) { ExitBlock(kind, link_slot, downcount); }
  void ExitBlock(ExitKind kind, u32 link_slot, u32 cycles, u32 cache = 0)
  {
    f.I32Const(link_slot);
    f.LocalSet(exit_link_slot);
    ExitBlockWithSlot(kind, cycles, cache);
  }
  // Like ExitBlock, with the link slot already in local exit_link_slot.
  void ExitBlockWithSlot(ExitKind kind, u32 cycles, u32 cache)
  {
    f.I32Const(cache);
    f.LocalSet(exit_cache);
    f.I32Const(static_cast<u32>(kind));
    f.LocalSet(exit_kind);
    f.I32Const(cycles);
    f.LocalSet(exit_cycles);
    f.Br(f.Depth() - exit_depth);
  }

  // Like CachedInterpreter::EndBlock: continue at npc, account for the cycles, then go to the next
  // block (see EmitExitCode).
  // Leaving the block for the next one: the address to continue at goes in local exit_target.
  // pc and npc are only written when going back to the dispatcher (see LinkToNextBlock); linked
  // blocks don't need them. Exits to a fixed address get a link slot that the block cache points
  // at the target block's function (direct block linking, see WriteLinkBlock).
  void EndBlockTo(u32 target)
  {
    const auto it = std::find(region_starts.begin(), region_starts.end(), target);
    const u32 target_index = static_cast<u32>(it - region_starts.begin());
    if (region && it != region_starts.end() && target_index > current_block)
    {
      // A block later in the function (the blocks are in address order): branch to it directly.
      // Downcount is only checked on backward jumps and exits, which every loop goes through.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.StoreAbs32End(&ppc.downcount);
      f.Br(f.Depth() - label_depths[target_index]);
      return;
    }
    if (region && it != region_starts.end() && current_loop_depth != 0 &&
        target_index == current_loop_header && current_block >= current_loop_header &&
        current_block <= current_loop_end && !(target_index == current_block && self_loop))
    {
      // Back to the first block of the loop this block is in (see FindLoops): while downcount
      // is positive, branch to the loop instead of through the br_table.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.downcount);
      f.LocalGet(entry);
      f.I32Const(0);
      f.Emit(Op::I32GtS);
      f.Likely();
      f.BrIf(f.Depth() - current_loop_depth);
      ContinueTimesliceAt(target, current_loop_depth, std::nullopt);
      f.I32Const(target);
      f.LocalSet(exit_target);
      ExitBlock(ExitKind::Next, 0, 0);
      return;
    }
    if (region && it != region_starts.end() && target_index == current_block && self_loop)
    {
      // Back to the start of this block, which is a loop of its own (see Compile): while
      // downcount is positive, branch straight there instead of through the br_table.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.downcount);
      f.LocalGet(entry);
      f.I32Const(0);
      f.Emit(Op::I32GtS);
      f.Likely();
      f.BrIf(f.Depth() - self_loop_depth);
      ContinueTimesliceAt(target, self_loop_depth, std::nullopt);
      f.I32Const(target);
      f.LocalSet(exit_target);
      ExitBlock(ExitKind::Next, 0, 0);
      return;
    }
    if (region && it != region_starts.end())
    {
      // A block of this region (see Compile): take the cycles off downcount now, and while it's
      // positive go on in this function, with the registers still in locals.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.downcount);
      f.LocalGet(entry);
      f.I32Const(0);
      f.Emit(Op::I32GtS);
      f.IfLikely();
      f.I32Const(RegionIndexOf(target_index));
      f.LocalSet(region_index);
      f.Br(f.Depth() - dispatch_depth);
      f.End();
      // Out of cycles: the next timeslice, then on here, or back to the dispatcher.
      ContinueTimesliceAt(target, dispatch_depth, target_index);
      f.I32Const(target);
      f.LocalSet(exit_target);
      ExitBlock(ExitKind::Next, 0, 0);
      return;
    }
    const u32 slot = AddLinkSlot(target);
    if (exit_tails)
    {
      // downcount -= cycles; while it's positive, a linked target is called right away.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.downcount);
      f.LocalGet(entry);
      f.I32Const(0);
      f.Emit(Op::I32GtS);
      f.IfLikely();
      f.I32Const(0);
      f.Load(Op::I32Load, slot, 2);
      f.LocalTee(exit_fn);
      f.Likely();
      f.BrIf(f.Depth() - call_depth);
      f.End();
      // Not linked, or out of cycles: the exit code, with the cycles already taken.
      f.I32Const(target);
      f.LocalSet(exit_target);
      ExitBlock(ExitKind::Next, slot, 0);
      return;
    }
    f.I32Const(target);
    f.LocalSet(exit_target);
    ExitBlock(ExitKind::Next, slot);
  }
  // A block that is exactly `dcbf/dcbi/dcbst rA,rB; addi rP,rP,32; bdnz <itself>` (games flush
  // and invalidate whole buffers a line per instruction): at its start, run all its iterations
  // but the last at once, when none of them would do anything (the page is mapped and, for
  // dcbf, no line holds compiled code; dcbi in supervisor mode). The block's own code then runs
  // the last one, with the usual exits. Iterations, CTR and downcount end the same as one at a
  // time: n = min(CTR (0 = 2^32), ceil(downcount / cycles)) iterations, of which n - 1 here,
  // all in the BAT page of the first.
  template <typename Block>
  void EmitBulkCacheLoop(const Block& block)
  {
    if (!c.page_mappings || block.num_instructions != 3)
      return;
    const PPCAnalyst::CodeBuffer& code = *block.code_buffer;
    const UGeckoInstruction dcb = code[0].inst, addi = code[1].inst, bc = code[2].inst;
    if (code[0].skip || code[1].skip || code[2].skip || dcb.OPCD != 31 ||
        (dcb.SUBOP10 != 86 && dcb.SUBOP10 != 470 && dcb.SUBOP10 != 54))
      return;
    const u32 rp = addi.RD;
    if (addi.OPCD != 14 || addi.RA != rp || addi.SIMM_16 != 32 || rp == 0 ||
        (rp != dcb.RB && rp != dcb.RA) || dcb.RA == dcb.RB)
      return;
    if (bc.OPCD != 16 || bc.BO != 16 || bc.LK || bc.AA ||
        FixedBranchTarget(code[2]) != block.start)
      return;
    u32 cycles = 0;
    for (u32 i = 0; i < 3; i++)
      cycles += code[i].opinfo->num_cycles;
    if (cycles == 0)
      return;
    const bool dcbf = dcb.SUBOP10 == 86;
    if (CountInstructions())
      std::fprintf(stdout, "[jit] bulk cache loop at %08x\n", block.start);

    f.Block();
    // a = (rA|0) + rB, the first iteration's address.
    LoadGprOrZero(dcb.RA);
    LoadGpr(dcb.RB);
    f.Emit(Op::I32Add);
    f.LocalSet(a);
    // b = min(CTR - 1 (as u32), (downcount - 1) / cycles, lines left in the page - 1)
    f.LoadAbs32(&ppc.spr[SPR_CTR]);
    f.I32Const(1);
    f.Emit(Op::I32Sub);
    f.LocalSet(b);
    const auto min_with = [&] {  // b = min_u(b, top of stack)
      f.LocalTee(value);
      f.LocalGet(b);
      f.LocalGet(value);
      f.LocalGet(b);
      f.Emit(Op::I32LtU);
      f.Emit(Op::Select);
      f.LocalSet(b);
    };
    // A block of the region can be entered with downcount <= 0 (forward branches don't check
    // it): then it runs once, as without this.
    f.LoadAbs32(&ppc.downcount);
    f.LocalTee(value);
    f.I32Const(0);
    f.Emit(Op::I32LeS);
    f.BrIf(0);
    f.LocalGet(value);
    f.I32Const(1);
    f.Emit(Op::I32Sub);
    f.I32Const(cycles);
    f.Emit(Op::I32DivU);
    min_with();
    // Lines left in the page from the first one; with none past it, leave.
    f.I32Const(PowerPC::BAT_PAGE_SIZE);
    f.LocalGet(a);
    f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Sub);
    f.I32Const(5);
    f.Emit(Op::I32ShrU);
    f.LocalTee(entry);
    f.Emit(Op::I32Eqz);
    f.BrIf(0);
    f.LocalGet(entry);
    f.I32Const(1);
    f.Emit(Op::I32Sub);
    min_with();
    // Nothing to skip: leave.
    f.LocalGet(b);
    f.Emit(Op::I32Eqz);
    f.BrIf(0);
    if (dcb.SUBOP10 == 470)
    {
      UReg_MSR pr{};
      pr.PR = 1;
      f.LoadAbs32(&ppc.msr.Hex);
      f.I32Const(pr.Hex);
      f.Emit(Op::I32And);
      f.BrIf(0);
    }
    if (!dcbf)
    {
      // dcbi, dcbst: the page is mapped.
      f.LocalGet(a);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.Emit(Op::I32Eqz);
      f.BrIf(0);
    }
    else
    {
      // dcbf: the physical address (as EmitInline's dcbf finds it) of the first line ...
      f.LocalGet(a);
      f.LocalSet(ea);
      if (ppc.feature_flags & FEATURE_FLAG_MSR_IR)
      {
        f.LocalGet(a);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.mmu.GetIBATTable().data()), 2);
        f.LocalTee(entry);
        f.I32Const(PowerPC::BAT_MAPPED_BIT);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Eqz);
        f.BrIf(0);
        f.LocalGet(entry);
        f.I32Const(~(PowerPC::BAT_PAGE_SIZE - 1));
        f.Emit(Op::I32And);
        f.LocalGet(a);
        f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Or);
        f.LocalSet(ea);
      }
      // ... and no compiled code in the lines skipped: valid_block words (32 lines each) from
      // ea >> 10 to (ea + 32 * (b - 1)) >> 10 are all zero.
      f.LocalGet(ea);
      f.LocalGet(b);
      f.I32Const(1);
      f.Emit(Op::I32Sub);
      f.I32Const(5);
      f.Emit(Op::I32Shl);
      f.Emit(Op::I32Add);
      f.I32Const(10);
      f.Emit(Op::I32ShrU);
      f.LocalSet(value);  // last word
      f.LocalGet(ea);
      f.I32Const(10);
      f.Emit(Op::I32ShrU);
      f.LocalSet(entry);  // word
      f.Loop();
      f.LocalGet(entry);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.jit->GetBlockCache()->GetBlockBitSet()), 2);
      f.BrIf(1);
      f.LocalGet(entry);
      f.I32Const(1);
      f.Emit(Op::I32Add);
      f.LocalTee(entry);
      f.LocalGet(value);
      f.Emit(Op::I32LeU);
      f.BrIf(0);
      f.End();
    }
    // rP += 32 * b; CTR -= b; downcount -= cycles * b.
    LoadGpr(rp);
    f.LocalGet(b);
    f.I32Const(5);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Add);
    f.LocalSet(value);
    StoreGprFromLocal(rp, value);
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.spr[SPR_CTR]);
    f.LocalGet(b);
    f.Emit(Op::I32Sub);
    f.StoreAbs32End(&ppc.spr[SPR_CTR]);
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.downcount);
    f.LocalGet(b);
    f.I32Const(cycles);
    f.Emit(Op::I32Mul);
    f.Emit(Op::I32Sub);
    f.StoreAbs32End(&ppc.downcount);
    f.End();
  }

  // Out of cycles at a branch to `target` in this function: starts the next timeslice
  // (JitWasm::ContinueTimeslice) like the dispatcher would, and if this function can go on,
  // branches to the loop at `depth` (with the region index set to `region_block`, if given).
  // Otherwise returns to the dispatcher right away: pc is the target or where an exception went,
  // which the exit code must not overwrite. Without the helper, emits nothing (the code after
  // it leaves the function).
  void ContinueTimesliceAt(u32 target, u32 depth, std::optional<u32> region_block)
  {
    if (!UseTimesliceHelper())
      return;
    FlushGprs(written_gprs);
    FlushCRs(written_crs);
    f.I32Const(Ptr(c.jit));
    f.I32Const(target);
    f.Call(Import(FunctionPtr(&HelperTimeslice), type_ii_i));
    f.Emit(Op::I32Eqz);
    f.IfUnlikely();
    CountExit(4);
    f.Return();
    f.End();
    if (region_block)
    {
      f.I32Const(RegionIndexOf(*region_block));
      f.LocalSet(region_index);
    }
    f.Br(f.Depth() - depth);
  }
  void EndBlockToLocal(u32 local)
  {
    f.LocalGet(local);
    f.LocalSet(exit_target);
    ExitBlock(ExitKind::Next, 0, downcount, AddExitCache());
  }
  // A return (bclr without LK) to the address in `local`: through the return address stack's top
  // entry if it is for this address, else like EndBlockToLocal.
  void EndBlockReturn(u32 local)
  {
    if (!UseReturnStack() || !c.fast_block_map || c.perfmon)
    {
      EndBlockToLocal(local);
      return;
    }
    // entry = s_ras_top = (s_ras_top - 8) % RAS_BYTES
    f.StoreAbs32Begin();
    f.LoadAbs32(&s_ras_top);
    f.I32Const(static_cast<u32>(sizeof(RasEntry)));
    f.Emit(Op::I32Sub);
    f.I32Const(RAS_BYTES - 1);
    f.Emit(Op::I32And);
    f.LocalTee(entry);
    f.StoreAbs32End(&s_ras_top);
    // exit_link_slot = the entry matches ? its slot : one that is never linked
    const u32 base = Ptr(s_ras.data());
    f.LocalGet(entry);
    f.Load(Op::I32Load, base + offsetof(RasEntry, link_slot), 2);
    f.I32Const(Ptr(&s_empty_link_slot));
    f.LocalGet(entry);
    f.Load(Op::I32Load, base + offsetof(RasEntry, return_address), 2);
    f.LocalGet(local);
    if (c.feature_flags != 0)
    {
      f.I32Const(c.feature_flags);
      f.Emit(Op::I32Or);
    }
    f.Emit(Op::I32Eq);
    f.Emit(Op::Select);
    f.LocalSet(exit_link_slot);
    u32 cycles = downcount;
    if (exit_tails)
    {
      // As in EndBlockTo: a predicted return to a linked block is called right away.
      f.StoreAbs32Begin();
      f.LoadAbs32(&ppc.downcount);
      f.I32Const(downcount);
      f.Emit(Op::I32Sub);
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.downcount);
      f.LocalGet(exit_link_slot);
      f.Load(Op::I32Load, 0, 2);
      f.LocalTee(exit_fn);
      f.I32Const(0);
      f.Emit(Op::I32Ne);
      f.LocalGet(entry);
      f.I32Const(0);
      f.Emit(Op::I32GtS);
      f.Emit(Op::I32And);
      f.Likely();
      f.BrIf(f.Depth() - call_depth);
      cycles = 0;
    }
    f.LocalGet(local);
    f.LocalSet(exit_target);
    ExitBlockWithSlot(ExitKind::Next, cycles, AddExitCache());
  }
  // A call returning to `return_address`: pushes it with a link slot for it.
  void PushReturn(u32 return_address)
  {
    if (!UseReturnStack() || !c.fast_block_map || c.perfmon)
      return;
    const u32 slot = AddLinkSlot(return_address);
    static_assert(offsetof(RasEntry, return_address) == 0 && offsetof(RasEntry, link_slot) == 4);
    f.LoadAbs32(&s_ras_top);
    f.LocalTee(entry);
    f.I64Const((static_cast<u64>(slot) << 32) | return_address | c.feature_flags);
    f.Store(Op::I64Store, Ptr(s_ras.data()), 3);
    f.StoreAbs32Begin();
    f.LocalGet(entry);
    f.I32Const(static_cast<u32>(sizeof(RasEntry)));
    f.Emit(Op::I32Add);
    f.I32Const(RAS_BYTES - 1);
    f.Emit(Op::I32And);
    f.StoreAbs32End(&s_ras_top);
  }

  // After an Interpreter instruction that set npc.
  void EndBlockFromNpc()
  {
    f.LoadAbs32(&ppc.npc);
    f.LocalSet(exit_target);
    ExitBlock(ExitKind::Next, 0, downcount, AddExitCache());
  }

  // Leaves for the function in `local`, a link slot's value or a function pointer.
  void TailCall(u32 local)
  {
    f.LocalGet(local);
    if (UseMultiEntry())
    {
      f.LocalGet(local);
      f.I32Const((1u << REGION_ENTRY_SHIFT) - 1);
      f.Emit(Op::I32And);
    }
    f.ReturnCallIndirect(type_function);
  }
  // The value of region_index for block `index`.
  u32 RegionIndexOf(u32 index) const
  {
    if (!UseMultiEntry())
      return index;
    // As in the parameter: the entry block is 0.
    return index == region_entry_index ? 0 : index + 1;
  }

  // Returns the address of a new inline cache for a dynamic exit, or 0 if none are left.
  u32 AddExitCache()
  {
    if (num_exit_caches >= max_exit_caches)
      return 0;
    u32* const cache = &exit_caches[4 * num_exit_caches++];
    std::fill_n(cache, 4, 0);
    return Ptr(cache);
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
    FlushCRs(written_crs);

    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.downcount);
    f.LocalGet(exit_cycles);
    f.Emit(Op::I32Sub);
    f.LocalTee(exit_downcount);
    f.StoreAbs32End(&ppc.downcount);

    f.LocalGet(exit_kind);
    f.IfUnlikely();
    CountExit(3);
    f.I32Const(Ptr(&c.power_pc));
    f.Call(Import(FunctionPtr(&HelperCheckExceptions), type_i));
    f.Return();
    f.End();

    // Performance counters: blocks are compiled per FEATURE_FLAG_PERFMON, like Jit64. The monitor
    // gets the whole block's counts, also when the block is left early.
    if (c.perfmon)
    {
      f.LocalGet(exit_cycles);
      f.I32Const(num_load_stores);
      f.I32Const(num_fp);
      f.I32Const(Ptr(&ppc));
      f.Call(Import(FunctionPtr(&PowerPC::UpdatePerformanceMonitor), type_iiii));
    }

    LinkToNextBlock();

    // Back to the dispatcher, which continues at pc (and interrupts return to npc).
    CountExit(2);
    f.StoreAbs32Begin();
    f.LocalGet(exit_target);
    f.StoreAbs32End(&ppc.pc);
    f.StoreAbs32Begin();
    f.LocalGet(exit_target);
    f.StoreAbs32End(&ppc.npc);
  }

  // Block linking: instead of returning to CachedInterpreter::Run, which would look the next
  // block up with JitBaseBlockCache::Dispatch, do the same lookup here and tail-call the next
  // block's function. Only while the timeslice lasts, and only for blocks already compiled to
  // WebAssembly; anything else falls through to the return and goes through the dispatcher as
  // usual. Like the native JITs, linked blocks don't check the CPU state: a pause or stop takes
  // effect when the timeslice ends.
  // Counts an exit of kind `kind` in s_exit_counts (with $DOLPHIN_JITWASM_COUNT).
  // The host address of `ea` in the page whose page table entry is in `entry`.
  const bool biased_pages = Memory::MemoryManager::PageMappingsAreBiased();
  void PushHostAddress()
  {
    f.LocalGet(entry);
    f.LocalGet(ea);
    if (!biased_pages)
    {
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
    }
    f.Emit(Op::I32Add);
  }

  // Page reuse: a load or store through the same base register as the one before it in the
  // block (the register not written in between) uses that one's page table entry instead of
  // looking its own page up. The entry comes from the page reuse table (see Memmap.h), which is
  // null for a page at the edge of a run of pages mapped alike: so the second address, less
  // than a page from the first, is in that run, where entry + address is right. The first
  // access pays a second load for it, only when an access that reuses it follows.
  // $DOLPHIN_JITWASM_NO_PAGE_REUSE turns it off.
  static bool UsePageReuse()
  {
    static const bool use = std::getenv("DOLPHIN_JITWASM_NO_PAGE_REUSE") == nullptr &&
                            Memory::MemoryManager::PageMappingsAreBiased() &&
                            Memory::MemoryManager::PAGE_MAPPING_TABLES > 1;
    return use;
  }
  static bool IsIntegerDFormAccess(UGeckoInstruction inst)
  {
    return (inst.OPCD >= 32 && inst.OPCD <= 45);
  }
  // Integer instructions with an immediate: no other paths, no calls.
  static bool IsPlainImmediateOp(UGeckoInstruction inst)
  {
    const u32 opcd = inst.OPCD;
    return (opcd >= 7 && opcd <= 15 && opcd != 9) || (opcd >= 20 && opcd <= 29 && opcd != 22);
  }
  // The instructions being compiled, for looking ahead.
  const PPCAnalyst::CodeOp* cur_code = nullptr;
  u32 cur_index = 0;
  u32 cur_count = 0;
  // Whether the next access through `ra` reuses this one's page entry (as the loop in
  // CompileBlock will decide it).
  bool NextAccessReuses(u32 ra) const
  {
    if (!UsePageReuse() || ra == 0 || !cur_code)
      return false;
    for (u32 j = cur_index + 1; j < cur_count; j++)
    {
      const PPCAnalyst::CodeOp& next = cur_code[j];
      if (IsIntegerDFormAccess(next.inst))
        return next.inst.RA == ra;
      if (!IsPlainImmediateOp(next.inst) || next.regsOut[ra])
        return false;
    }
    return false;
  }
  // The base register whose last access's reuse entry is in local page_entry, or -1.
  int cached_page_ra = -1;
  // Set by the instructions that leave cached_page_ra as they want it.
  bool keep_cached_page = false;
  bool reuse_page = false;
  bool page_entry_set = false;
  // entry = page_mappings[ea >> BAT_INDEX_SHIFT] (or the reuse entry of the access before); left
  // on the stack too. `keep_for` is the base register if a later access may reuse it.
  void PushPageEntry(std::optional<u32> keep_for = {})
  {
    page_entry_set = false;
    if (reuse_page)
    {
      // Without a reuse entry (a page at an edge, or not mapped), look the page up after all.
      page_entry_set = true;
      f.LocalGet(page_entry);
      f.LocalTee(entry);
      f.Emit(Op::I32Eqz);
      f.IfUnlikely();
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.LocalSet(entry);
      f.End();
      f.LocalGet(entry);
      return;
    }
    f.LocalGet(ea);
    f.I32Const(PowerPC::BAT_INDEX_SHIFT);
    f.Emit(Op::I32ShrU);
    f.I32Const(2);
    f.Emit(Op::I32Shl);
    if (keep_for && NextAccessReuses(*keep_for))
    {
      page_entry_set = true;
      f.LocalTee(page_index);
      f.Load(Op::I32Load,
             Ptr(c.page_mappings) + static_cast<u32>(Memory::MemoryManager::PAGE_REUSE_TABLE_OFFSET),
             2);
      f.LocalSet(page_entry);
      f.LocalGet(page_index);
    }
    f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
    f.LocalTee(entry);
  }

  void CountExit(u32 kind)
  {
    if (!CountInstructions())
      return;
    f.I32Const(0);
    f.I32Const(0);
    f.Load(Op::I64Load, Ptr(&s_exit_counts[kind]), 3);
    f.I64Const(1);
    f.Emit(Op::I64Add);
    f.Store(Op::I64Store, Ptr(&s_exit_counts[kind]), 3);
  }

  void LinkToNextBlock()
  {
    if (!c.fast_block_map)
      return;

    // Out of cycles: start the next timeslice here instead of in the dispatcher, and go on to the
    // next block if nothing (an interrupt, a pause, invalidated code) needs the dispatcher.
    if (UseTimesliceHelper())
    {
      f.LocalGet(exit_downcount);
      f.I32Const(0);
      f.Emit(Op::I32LeS);
      f.IfUnlikely();
      f.I32Const(Ptr(c.jit));
      f.LocalGet(exit_target);
      f.Call(Import(FunctionPtr(&HelperTimeslice), type_ii_i));
      f.Emit(Op::I32Eqz);
      f.IfUnlikely();
      // pc is the target, or where an exception went.
      CountExit(4);
      f.Return();
      f.End();
      f.I32Const(1);
      f.LocalSet(exit_downcount);
      f.End();
    }

    // downcount > 0 (as EmitExitCode stored it)
    f.LocalGet(exit_downcount);
    f.I32Const(0);
    f.Emit(Op::I32GtS);
    f.IfLikely();
    {
      // A linked exit: tail call the function in its slot.
      f.LocalGet(exit_link_slot);
      f.If();
      f.LocalGet(exit_link_slot);
      f.Load(Op::I32Load, 0, 2);
      f.LocalTee(entry);
      f.IfLikely();
      CountExit(0);
      TailCall(entry);
      f.End();
      f.End();

      // A dynamic exit's inline cache: the last target it went to and that block's function,
      // valid in the same link generation and with the same feature flags.
      f.LocalGet(exit_cache);
      f.If();
      {
        f.LocalGet(exit_cache);
        f.Load(Op::I32Load, 0, 2);
        f.LocalGet(exit_target);
        f.Emit(Op::I32Eq);
        f.LocalGet(exit_cache);
        f.Load(Op::I32Load, 8, 2);
        f.LoadAbs32(&s_link_generation);
        f.Emit(Op::I32Eq);
        f.Emit(Op::I32And);
        f.LocalGet(exit_cache);
        f.Load(Op::I32Load, 12, 2);
        f.LoadAbs32(&ppc.feature_flags);
        f.Emit(Op::I32Eq);
        f.Emit(Op::I32And);
        f.IfLikely();
        CountExit(5);
        f.LocalGet(exit_cache);
        f.Load(Op::I32Load, 4, 2);
        f.LocalSet(entry);
        TailCall(entry);
        f.End();
      }
      f.End();

      // block = fast_block_map[(target >> 2) & MASK]
      f.LocalGet(exit_target);
      f.I32Const(2);
      f.Emit(Op::I32ShrU);
      f.I32Const(JitBaseBlockCache::FAST_BLOCK_MAP_FALLBACK_MASK);
      f.Emit(Op::I32And);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.fast_block_map), 2);
      f.LocalTee(entry);
      f.IfLikely();
      {
        // block->effectiveAddress == target && block->feature_flags == ppc.feature_flags
        f.LocalGet(entry);
        f.Load(Op::I32Load, offsetof(JitBlockData, effectiveAddress), 2);
        f.LocalGet(exit_target);
        f.Emit(Op::I32Eq);
        f.LocalGet(entry);
        f.Load(Op::I32Load, offsetof(JitBlockData, feature_flags), 2);
        f.LoadAbs32(&ppc.feature_flags);
        f.Emit(Op::I32Eq);
        f.Emit(Op::I32And);
        f.IfLikely();
        {
          // entry = block->normalEntry; is its first callback RunWasmBlock?
          f.LocalGet(entry);
          f.Load(Op::I32Load, offsetof(JitBlockData, normalEntry), 2);
          f.LocalTee(entry);
          f.Load(Op::I32Load, 0, 2);
          f.I32Const(c.run_wasm_block_callback);
          f.Emit(Op::I32Eq);
          f.IfLikely();
          {
            // Tail call the function stored in RunWasmBlockOperands, right after the callback,
            // and remember it in the exit's inline cache.
            CountExit(1);
            f.LocalGet(entry);
            f.Load(Op::I32Load, 4, 2);
            f.LocalSet(a);
            f.LocalGet(exit_cache);
            f.If();
            f.LocalGet(exit_cache);
            f.LocalGet(exit_target);
            f.Store(Op::I32Store, 0, 2);
            f.LocalGet(exit_cache);
            f.LocalGet(a);
            f.Store(Op::I32Store, 4, 2);
            f.LocalGet(exit_cache);
            f.LoadAbs32(&s_link_generation);
            f.Store(Op::I32Store, 8, 2);
            f.LocalGet(exit_cache);
            f.LoadAbs32(&ppc.feature_flags);
            f.Store(Op::I32Store, 12, 2);
            f.End();
            TailCall(a);
          }
          f.End();
        }
        f.End();
      }
      f.End();
    }
    if (CountInstructions())
    {
      f.Else();
      CountExit(4);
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

  // Byte-swaps the low 16 bits of `local` (upper bits zero) and leaves it on the stack:
  // v * 0x01000100 = b0 << 8 | b1 << 16 | b0 << 24 for v = b0 | b1 << 8 (no carries), and its top
  // half is the swapped value. With `sign_extend`, sign extended from 16 bits.
  void ByteSwap16(u32 local, bool sign_extend = false)
  {
    f.LocalGet(local);
    f.I32Const(0x0100'0100);
    f.Emit(Op::I32Mul);
    f.I32Const(16);
    f.Emit(sign_extend ? Op::I32ShrS : Op::I32ShrU);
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
    // Replace the SO bit with XER[SO]. SO is sticky and only set by overflow-enabled
    // instructions and mtxer, which games hardly use, so setting it is the unlikely path.
    f.I64Const(~(s64{1} << PowerPC::CR_EMU_SO_BIT));
    f.Emit(Op::I64And);
    f.LocalSet(cr);
    PushXerSOTest();
    f.IfUnlikely();
    f.LocalGet(cr);
    f.I64Const(s64{1} << PowerPC::CR_EMU_SO_BIT);
    f.Emit(Op::I64Or);
    f.LocalSet(cr);
    f.End();
    StoreCRField(0, cr);
  }

  // CR fields are cached in i64 locals like GPRs (see LoadGpr), using the analyzer's crIn/crOut.
  void PushCRField(u32 field)
  {
    if (cached_crs[field])
    {
      f.LocalGet(cr_locals[field]);
      return;
    }
    f.I32Const(0);
    f.Load(Op::I64Load, Ptr(&ppc.cr.fields[field]), 3);
  }

  // Stores the i64 local `local` to a CR field.
  void StoreCRField(u32 field, u32 local)
  {
    if (cached_crs[field])
    {
      f.LocalGet(local);
      f.LocalSet(cr_locals[field]);
      if (!written_crs[field])
        unexpected_write = region;
      written_crs[field] = true;
      return;
    }
    f.I32Const(0);
    f.LocalGet(local);
    f.Store(Op::I64Store, Ptr(&ppc.cr.fields[field]), 3);
  }

  void FlushCRs(BitSet8 fields)
  {
    for (const int field : fields & cached_crs)
    {
      f.I32Const(0);
      f.LocalGet(cr_locals[field]);
      f.Store(Op::I64Store, Ptr(&ppc.cr.fields[field]), 3);
    }
  }

  void ReloadCRs(BitSet8 fields)
  {
    for (const int field : fields & cached_crs)
    {
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&ppc.cr.fields[field]), 3);
      f.LocalSet(cr_locals[field]);
    }
  }

  // Pushes the 4-bit PowerPC value of a CR field, like ConditionRegister::GetField.
  void PushCRField4(u32 field)
  {
    PushCRField(field);
    f.LocalSet(cr);
    // LT and SO
    static_assert(PowerPC::CR_EMU_LT_BIT - PowerPC::CR_EMU_SO_BIT ==
                  PowerPC::CR_LT_BIT - PowerPC::CR_SO_BIT);
    f.LocalGet(cr);
    f.I64Const(PowerPC::CR_EMU_SO_BIT);
    f.Emit(Op::I64ShrU);
    f.Emit(Op::I32WrapI64);
    f.I32Const(PowerPC::CR_LT | PowerPC::CR_SO);
    f.Emit(Op::I32And);
    // EQ
    f.LocalGet(cr);
    f.Emit(Op::I32WrapI64);
    f.Emit(Op::I32Eqz);
    f.I32Const(PowerPC::CR_EQ_BIT);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Or);
    // GT
    f.LocalGet(cr);
    f.I64Const(0);
    f.Emit(Op::I64GtS);
    f.I32Const(PowerPC::CR_GT_BIT);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Or);
  }

  // Sets a CR field from the 4-bit PowerPC value on the stack, like ConditionRegister::SetField.
  void SetCRField4(u32 field)
  {
    f.I32Const(3);
    f.Emit(Op::I32Shl);
    f.Load(Op::I64Load, Ptr(PowerPC::ConditionRegister::s_crTable.data()), 3);
    f.LocalSet(cr);
    StoreCRField(field, cr);
  }

  // crand, crandc, creqv, crnand, crnor, cror, crorc, crxor (by subop10), like the Interpreter:
  // GetBit of both inputs, then SetBit.
  bool EmitCRLogical(UGeckoInstruction inst)
  {
    bool invert_b = false, invert_result = false;
    u8 combine = Op::I32And;
    switch (inst.SUBOP10)
    {
    case 257:  // crand
      break;
    case 129:  // crandc
      invert_b = true;
      break;
    case 289:  // creqv
      combine = Op::I32Xor;
      invert_result = true;
      break;
    case 225:  // crnand
      invert_result = true;
      break;
    case 33:  // crnor
      combine = Op::I32Or;
      invert_result = true;
      break;
    case 449:  // cror
      combine = Op::I32Or;
      break;
    case 417:  // crorc
      combine = Op::I32Or;
      invert_b = true;
      break;
    case 193:  // crxor
      combine = Op::I32Xor;
      break;
    default:
      return false;
    }
    LoadCRBit(inst.CRBA);
    LoadCRBit(inst.CRBB);
    if (invert_b)
    {
      f.I32Const(1);
      f.Emit(Op::I32Xor);
    }
    f.Emit(combine);
    if (invert_result)
    {
      f.I32Const(1);
      f.Emit(Op::I32Xor);
    }
    f.LocalSet(value);
    SetCRBit(inst.CRBD, value);
    return true;
  }

  // Sets CR bit `bit` to the i32 local `in` (0 or 1) directly in the 64-bit form, like
  // Jit64::SetCRFieldBit (no conversion to the 4-bit value and back through s_crTable).
  void SetCRBit(u32 bit, u32 in)
  {
    const u32 field = bit >> 2;
    PushCRField(field);
    f.LocalSet(cr);
    if ((bit & 3) != 1)
    {
      // GT is clear when the value is <= 0: a zero value gets bit 63, so that setting another
      // bit doesn't make it positive.
      f.LocalGet(cr);
      f.LocalGet(cr);
      f.Emit(Op::I64Eqz);
      f.Emit(Op::I64ExtendI32U);
      f.I64Const(63);
      f.Emit(Op::I64Shl);
      f.Emit(Op::I64Or);
      f.LocalSet(cr);
    }
    const auto replace_bit = [&](u32 emu_bit, bool inverted) {
      f.LocalGet(cr);
      f.I64Const(static_cast<s64>(~(u64{1} << emu_bit)));
      f.Emit(Op::I64And);
      f.LocalGet(in);
      if (inverted)
      {
        f.I32Const(1);
        f.Emit(Op::I32Xor);
      }
      f.Emit(Op::I64ExtendI32U);
      f.I64Const(emu_bit);
      f.Emit(Op::I64Shl);
      f.Emit(Op::I64Or);
    };
    switch (bit & 3)
    {
    case 0:  // LT: bit 62
      replace_bit(PowerPC::CR_EMU_LT_BIT, false);
      break;
    case 1:  // GT: bit 63 = !in
      replace_bit(63, true);
      break;
    case 2:  // EQ: low 32 bits = !in
      f.LocalGet(cr);
      f.I64Const(static_cast<s64>(0xFFFF'FFFF'0000'0000));
      f.Emit(Op::I64And);
      f.LocalGet(in);
      f.I32Const(1);
      f.Emit(Op::I32Xor);
      f.Emit(Op::I64ExtendI32U);
      f.Emit(Op::I64Or);
      break;
    case 3:  // SO: bit 59
      replace_bit(PowerPC::CR_EMU_SO_BIT, false);
      break;
    }
    // Nonzero, so that GT only depends on bit 63.
    f.I64Const(s64{1} << 32);
    f.Emit(Op::I64Or);
    f.LocalSet(cr);
    StoreCRField(field, cr);
  }

  // Pushes XER[SO] (0 or 1).
  // Pushes nonzero if XER[SO] is set: (SO << 1 | OV) & 2, which V8 tests in memory directly.
  void PushXerSOTest()
  {
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.xer_so_ov), 0);
    f.I32Const(2);
    f.Emit(Op::I32And);
  }

  // Pushes CR bit `bit` (0 or 1); see ConditionRegister::GetBit.
  void LoadCRBit(u32 bit)
  {
    PushCRField(bit >> 2);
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
    // Like Jit64, the field is the 64-bit difference of the extended operands: EQ is its low word
    // being 0, GT it being positive and LT bit 62 (see ConditionRegister). Unlike Jit64, SO
    // (bit 59) comes from XER: cleared in the difference, set when XER[SO] is, and an equal result
    // with SO set gets bit 63 so that it doesn't read as GT.
    const u8 extend = is_signed ? Op::I64ExtendI32S : Op::I64ExtendI32U;
    f.LocalGet(a);
    f.Emit(extend);
    f.LocalGet(b);
    f.Emit(extend);
    f.Emit(Op::I64Sub);
    f.LocalTee(bits0);
    f.I64Const(~(s64{1} << PowerPC::CR_EMU_SO_BIT));
    f.Emit(Op::I64And);
    f.LocalSet(cr);
    // XER[SO] is hardly ever set (see UpdateCR0): its bits are added on the unlikely path.
    PushXerSOTest();
    f.IfUnlikely();
    f.LocalGet(cr);
    f.I64Const(s64{1} << PowerPC::CR_EMU_SO_BIT);
    f.Emit(Op::I64Or);
    f.LocalGet(bits0);
    f.Emit(Op::I64Eqz);
    f.Emit(Op::I64ExtendI32U);
    f.I64Const(63);
    f.Emit(Op::I64Shl);
    f.Emit(Op::I64Or);
    f.LocalSet(cr);
    f.End();
    StoreCRField(field, cr);
  }

  // Stores local `value` to rD (and CR0 if rc).
  void WriteResult(u32 r, bool rc)
  {
    StoreGprFromLocal(r, value);
    if (rc)
      UpdateCR0(value);
  }

  // ---- Instruction batching (see WASM_BATCHING_DESIGN.md) -------------------------------
  //
  // A batched block marks `block_slow` instead of running the Interpreter when a fast path can't
  // handle an instruction, and leaves the block through a replay of that instruction
  // (EmitDirtyCheck). The check runs right after the marking op, so a mark never escapes the
  // op that set it: at every op boundary block_slow is zero, the fast paths after a mark never
  // run, and the replay sees exactly the state the clean fast paths produced.

  // Set when the op being emitted can mark the block slow (a fast path bailed); the main loop
  // follows marking ops with EmitDirtyCheck.
  bool op_may_go_slow = false;
  // Marks the block slow: the current op's fast path bailed.
  void MarkBlockSlow()
  {
    op_may_go_slow = true;
    f.LocalGet(block_slow);
    f.I32Const(1);
    f.Emit(Op::I32Or);
    f.LocalSet(block_slow);
  }

  // Runs the marking op through the Interpreter, from the state the fast paths left in memory and
  // the cached locals. Only that op: the ones before it already ran on their fast paths, and
  // running them again would apply them twice (addi r3,r3,1; update forms; fadd f1,f1,f2...).
  // pc is the op's address for an exception exit; npc is where the block is left to.
  void EmitReplay(const PPCAnalyst::CodeOp& op)
  {
    FlushGprs(written_gprs);
    FlushCRs(written_crs);
    StoreConst(&ppc.pc, op.address);
    StoreConst(&ppc.npc, op.address + 4);
    instructions[current_index] = op.inst;
    f.I32Const(Ptr(&c.interpreter));
    f.I32Const(Ptr(&instructions[current_index]));
    f.Call(Import(FunctionPtr(Interpreter::GetInterpreterOp(op.inst)), type_ii));
  }

  // After an op that can mark: if it did, run it through the Interpreter (EmitReplay) and leave
  // through its result (npc or exception), reloading the cached registers first. The
  // FPU-unavailable check the clean fast paths make before the first FPU op can't fire here:
  // block_slow is zero at every op boundary, so the check already ran and passed.
  void EmitDirtyCheck(const PPCAnalyst::CodeOp& op)
  {
    f.LocalGet(block_slow);
    f.IfUnlikely();
    EmitReplay(op);
    f.LoadAbs32(&ppc.Exceptions);
    f.I32Const(EXCEPTION_DSI | EXCEPTION_PROGRAM | EXCEPTION_FPU_UNAVAILABLE);
    f.Emit(Op::I32And);
    f.IfUnlikely();
    ExitBlock(ExitKind::CheckExceptions);
    f.End();
    // Also the registers the op writes that nothing before it wrote: the exit code writes back
    // every register the block writes, and a later op may be what puts them in that set.
    ReloadGprs(written_gprs | op.regsOut);
    ReloadCRs(written_crs | op.crOut);
    EndBlockFromNpc();
    f.End();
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
    FlushCRs(written_crs & (op.crIn | op.crOut));

    // The Interpreter function takes the instruction by reference (wasm32 passes the union
    // indirectly), so point it at a copy that lives as long as the generated function.
    instructions[current_index] = op.inst;
    f.I32Const(Ptr(&c.interpreter));
    f.I32Const(Ptr(&instructions[current_index]));
    f.Call(Import(FunctionPtr(Interpreter::GetInterpreterOp(op.inst)), type_ii));

    ReloadGprs(all_registers ? cached_gprs : op.regsOut);
    ReloadCRs(op.crOut);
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
    f.IfUnlikely();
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
      f.IfLikely();
      {
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
        f.LocalTee(entry);
        f.IfLikely();
        {
          // a = host address of the first word
          PushHostAddress();
          f.LocalSet(a);
          if (store)
            VerifyJournal(a, 0, 4 * count);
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

  // Whether a store with base register `ra` gets the inline gather pipe path (a copy of the
  // store's code). The stack pointer and the small data bases never point there, and if one
  // did, the slow path would do the write. A third of the stores in a game use them, and code
  // size is memory: the engine keeps over ten times a function's size.
  bool InlineGatherPipe(u32 ra) const
  {
    return c.gather_pipe_page != 0 && ra != 1 && ra != 2 && ra != 13;
  }

  // Pushes 1 if the address in local ea is in the gather pipe page (see Context::gather_pipe_page).
  void PushIsGatherPipe()
  {
    f.LocalGet(ea);
    f.I32Const(~0xFFF);
    f.Emit(Op::I32And);
    f.I32Const(c.gather_pipe_page);
    f.Emit(Op::I32Eq);
  }

  // After writing `size` bytes at the gather pipe pointer (in local a): advance it, and send full
  // 32-byte blocks to the FIFO, like GPFifoManager::FastWrite32 + CheckGatherPipe.
  void FinishGatherPipeWrite(u32 size)
  {
    f.I32Const(size);
    f.LocalSet(b);
    FinishGatherPipeWriteLocal(b);
  }
  void FinishGatherPipeWriteLocal(u32 size_local)
  {
    f.StoreAbs32Begin();
    f.LocalGet(a);
    f.LocalGet(size_local);
    f.Emit(Op::I32Add);
    f.LocalTee(a);
    f.StoreAbs32End(&ppc.gather_pipe_ptr);
    f.LocalGet(a);
    f.LoadAbs32(&ppc.gather_pipe_base_ptr);
    f.Emit(Op::I32Sub);
    f.I32Const(GPFifo::GATHER_PIPE_SIZE);
    f.Emit(Op::I32GeU);
    f.If();
    f.I32Const(Ptr(&c.gpfifo));
    f.Call(Import(FunctionPtr(&HelperUpdateGatherPipe), type_i));
    f.End();
  }

  // Integer load. The effective address must be in local ea.
  void EmitLoad(u32 rd, u32 size, bool sign_extend, bool update, u32 ra)
  {
    const u8 load_op = size == 1 ? Op::I32Load8U : size == 2 ? Op::I32Load16U : Op::I32Load;
    auto finish = [&](bool extend = true) {
      if (sign_extend && extend)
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
      PushPageEntry(update || ra == rd ? std::nullopt : std::optional<u32>(ra));
      f.IfLikely();
      PushHostAddress();
      f.Load(load_op, 0, 0);
      f.LocalSet(value);
      if (size == 4)
        ByteSwap32(value);
      else if (size == 2)
        ByteSwap16(value, sign_extend);
      else
        f.LocalGet(value);
      f.LocalSet(value);
      finish(size != 2);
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
      f.IfUnlikely();
      CheckExceptionsAndReturn(current_address);
      f.Else();
      finish();
      f.End();
      exceptions_checked = true;
    }
    else
    {
      f.Emit(Op::I32Eqz);
      f.IfLikely();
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
    // Pushes the value to store, in guest byte order.
    const auto push_swapped = [&] {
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
    };

    f.Block();
    if (c.page_mappings)
    {
      PushPageEntry(update ? std::nullopt : std::optional<u32>(ra));
      f.IfLikely();
      PushHostAddress();
      if (VerifyMode())
      {
        f.LocalTee(a);
        VerifyJournal(a, 0, size);
      }
      push_swapped();
      f.Store(store_op, 0, 0);
      if (update)
        StoreGprFromLocal(ra, ea);
      f.Br(1);
      f.End();
    }
    if (InlineGatherPipe(ra))
    {
      PushIsGatherPipe();
      f.If();
      f.LoadAbs32(&ppc.gather_pipe_ptr);
      f.LocalTee(a);
      push_swapped();
      f.Store(store_op, 0, 0);
      FinishGatherPipeWrite(size);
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
      f.IfUnlikely();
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
      f.IfLikely();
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

  // Calls HelperIdle for an idle loop (a branch back to the start of the block), if the branch
  // target in local `value` (or `fixed_target`) is the block's start.
  void EmitIdle(const PPCAnalyst::CodeOp& op, u32 block_start, std::optional<u32> fixed_target)
  {
    if (op.branchAction != PPCAnalyst::BranchAction::IdleLoop)
      return;
    if (fixed_target)
    {
      if (*fixed_target != block_start)
        return;
      f.I32Const(Ptr(&c.core_timing));
      f.Call(Import(FunctionPtr(&HelperIdle), type_i));
      return;
    }
    f.LocalGet(value);
    f.I32Const(block_start);
    f.Emit(Op::I32Eq);
    f.If();
    f.I32Const(Ptr(&c.core_timing));
    f.Call(Import(FunctionPtr(&HelperIdle), type_i));
    f.End();
  }

  // Pushes an f64 constant.
  void F64Const(double value)
  {
    f.I64Const(std::bit_cast<s64>(value));
    f.Emit(Op::F64ReinterpretI64);
  }

  // mfcr: rD = CR, from the eight fields.
  void EmitMfcr(u32 rd)
  {
    for (u32 field = 0; field < 8; field++)
    {
      PushCRField4(field);
      if (field != 7)
      {
        f.I32Const(4 * (7 - field));
        f.Emit(Op::I32Shl);
      }
      if (field != 0)
        f.Emit(Op::I32Or);
    }
    f.LocalSet(value);
    StoreGprFromLocal(rd, value);
  }

  // mtcrf: the fields selected by CRM from rS.
  void EmitMtcrf(u32 crm, u32 rs)
  {
    for (u32 field = 0; field < 8; field++)
    {
      if ((crm & (0x80 >> field)) == 0)
        continue;
      LoadGpr(rs);
      if (field != 7)
      {
        f.I32Const(4 * (7 - field));
        f.Emit(Op::I32ShrU);
      }
      f.I32Const(0xF);
      f.Emit(Op::I32And);
      SetCRField4(field);
    }
  }

  // mfspr XER / mtspr XER (also available in user mode): XER is kept as xer_stringctrl, xer_ca
  // and xer_so_ov (PowerPCState::GetXER / SetXER).
  void EmitMfXer(u32 rd)
  {
    f.I32Const(0);
    f.Load(Op::I32Load16U, Ptr(&ppc.xer_stringctrl), 1);
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.xer_ca), 0);
    f.I32Const(XER_CA_SHIFT);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Or);
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.xer_so_ov), 0);
    f.I32Const(XER_OV_SHIFT);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Or);
    f.LocalSet(value);
    f.StoreAbs32Begin();
    f.LocalGet(value);
    f.StoreAbs32End(&ppc.spr[SPR_XER]);
    StoreGprFromLocal(rd, value);
  }
  void EmitMtXer(u32 rs)
  {
    LoadGpr(rs);
    f.LocalSet(value);
    f.StoreAbs32Begin();
    f.LocalGet(value);
    f.StoreAbs32End(&ppc.spr[SPR_XER]);
    // xer_stringctrl = BYTE_COUNT (bits 0-6) + BYTE_CMP (bits 8-15) << 8
    f.I32Const(0);
    f.LocalGet(value);
    f.I32Const(0xFF7F);
    f.Emit(Op::I32And);
    f.Store(Op::I32Store16, Ptr(&ppc.xer_stringctrl), 1);
    f.I32Const(0);
    f.LocalGet(value);
    f.I32Const(XER_CA_SHIFT);
    f.Emit(Op::I32ShrU);
    f.I32Const(1);
    f.Emit(Op::I32And);
    f.Store(Op::I32Store8, Ptr(&ppc.xer_ca), 0);
    // xer_so_ov = (SO << 1) | OV
    f.I32Const(0);
    f.LocalGet(value);
    f.I32Const(XER_OV_SHIFT);
    f.Emit(Op::I32ShrU);
    f.Store(Op::I32Store8, Ptr(&ppc.xer_so_ov), 0);
  }

  // rfi ends the block. Inline when in supervisor mode, address translation (MSR[DR, IR], the
  // feature flags) stays the same, no page table update is pending and no exception is pending:
  // then it only writes MSR and goes to SRR0. Otherwise the Interpreter runs it.
  void EmitRfi(const PPCAnalyst::CodeOp& op)
  {
    UReg_MSR pr{};
    pr.PR = 1;
    UReg_MSR translation{};
    translation.DR = 1;
    translation.IR = 1;
    constexpr u32 mask = 0x87C0FFFF;

    // b = new MSR = ((MSR & ~mask) | (SRR1 & mask)) & ~MSR[13]
    f.LoadAbs32(&ppc.msr.Hex);
    f.LocalTee(a);
    f.I32Const(~mask);
    f.Emit(Op::I32And);
    f.LoadAbs32(&ppc.spr[SPR_SRR1]);
    f.I32Const(mask);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Or);
    f.I32Const(0xFFFBFFFF);
    f.Emit(Op::I32And);
    f.LocalSet(b);

    f.LocalGet(a);
    f.I32Const(pr.Hex);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    f.LocalGet(a);
    f.LocalGet(b);
    f.Emit(Op::I32Xor);
    f.I32Const(translation.Hex);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
    f.LoadAbs32(&ppc.Exceptions);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
    f.I32Const(0);
    f.Load(Op::I32Load8U, Ptr(&ppc.pagetable_update_pending), 0);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
    f.IfLikely();
    {
      f.StoreAbs32Begin();
      f.LocalGet(b);
      f.StoreAbs32End(&ppc.msr.Hex);
      f.LoadAbs32(&ppc.spr[SPR_SRR0]);
      f.LocalSet(value);
      EndBlockToLocal(value);
    }
    f.Else();
    {
      StoreConst(&ppc.pc, op.address);
      StoreConst(&ppc.npc, op.address + 4);
      EmitInterpreterCall(op);
      EndBlockFromNpc();
    }
    f.End();
  }

  // mtmsr ends the block. Inline when it's in supervisor mode, leaves the address translation
  // (feature flags), FE0 and FE1 alone, and no exception is pending (the Interpreter's mtmsr
  // would take it right away): then it only writes MSR, and the block links to the next
  // instruction. Otherwise the Interpreter runs it.
  void EmitMtmsr(const PPCAnalyst::CodeOp& op)
  {
    UReg_MSR pr{};
    pr.PR = 1;
    UReg_MSR side_effects{};
    side_effects.DR = 1;
    side_effects.IR = 1;
    side_effects.FE0 = 1;
    side_effects.FE1 = 1;

    LoadGpr(op.inst.RS);
    f.LocalSet(value);
    f.LoadAbs32(&ppc.msr.Hex);
    f.LocalTee(a);
    f.I32Const(pr.Hex);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    f.LocalGet(a);
    f.LocalGet(value);
    f.Emit(Op::I32Xor);
    f.I32Const(side_effects.Hex);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
    f.LoadAbs32(&ppc.Exceptions);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
    f.IfLikely();
    {
      f.StoreAbs32Begin();
      f.LocalGet(value);
      f.StoreAbs32End(&ppc.msr.Hex);
      EndBlockTo(op.address + 4);
    }
    f.Else();
    {
      StoreConst(&ppc.pc, op.address);
      StoreConst(&ppc.npc, op.address + 4);
      EmitInterpreterCall(op);
      EndBlockFromNpc();
    }
    f.End();
  }

  // Whether `address` is the final blr of the SDK's OSYieldThread (see HelperYieldReturn):
  //   enabled = OSDisableInterrupts(); SelectThread(TRUE); OSRestoreInterrupts(enabled);
  bool IsYieldThreadReturn(u32 address) const
  {
    // Off by default: it skips emulated time on a guess (the same registers twice in a short
    // while), which can be wrong when another thread or a handler does short rounds of real work
    // in between. $DOLPHIN_JITWASM_YIELD_SKIP turns it on.
    static const bool enabled = std::getenv("DOLPHIN_JITWASM_YIELD_SKIP") != nullptr;
    if (!enabled)
      return false;
    // Word by word; 0 stands for any bl.
    static constexpr std::array<u32, 15> CODE{
        0x7C0802A6,  // mflr r0
        0x90010004,  // stw r0, 4(r1)
        0x9421FFF0,  // stwu r1, -16(r1)
        0x93E1000C,  // stw r31, 12(r1)
        0,           // bl OSDisableInterrupts
        0x3BE30000,  // addi r31, r3, 0
        0x38600001,  // li r3, 1
        0,           // bl SelectThread
        0x7FE3FB78,  // mr r3, r31
        0,           // bl OSRestoreInterrupts
        0x80010014,  // lwz r0, 20(r1)
        0x83E1000C,  // lwz r31, 12(r1)
        0x38210010,  // addi r1, r1, 16
        0x7C0803A6,  // mtlr r0
        0x4E800020,  // blr
    };
    const u32 start = address - 4 * (static_cast<u32>(CODE.size()) - 1);
    for (u32 i = static_cast<u32>(CODE.size()); i-- > 0;)
    {
      const auto word = c.mmu.TryReadInstruction(start + 4 * i);
      if (!word.valid || (CODE[i] ? word.hex != CODE[i] : (word.hex & 0xFC000003) != 0x48000001))
        return false;
    }
    return true;
  }

  // b, bc, bclr and bcctr: leave the block directly if the branch is taken (with the target in a
  // local, without going through pc and npc). Returns false for other instructions.
  // `unconditional` is set for b, after which nothing in the block runs. `next_address` is the
  // address of the next instruction compiled in the block, if any: when the analyzer follows a
  // branch (OPTION_BRANCH_FOLLOW), the block goes on with the branch target, and the branch only
  // sets LR.
  bool EmitBranch(const PPCAnalyst::CodeOp& op, u32 block_start, std::optional<u32> next_address,
                  bool& unconditional)
  {
    const UGeckoInstruction inst = op.inst;
    unconditional = false;
    if (inst.OPCD == 18 || inst.OPCD == 16)
    {
      const u32 target = *FixedBranchTarget(op);
      const bool link = inst.LK;
      const bool always = inst.OPCD == 18 || ((inst.BO & BO_DONT_DECREMENT_FLAG) != 0 &&
                                              (inst.BO & BO_DONT_CHECK_CONDITION) != 0);
      if (always && next_address == target && op.branchAction != PPCAnalyst::BranchAction::IdleLoop)
      {
        if (link)
        {
          StoreConst(&ppc.spr[SPR_LR], op.address + 4);
          if (!op.skipLRStack)  // not when the analyzer followed the blr too
            PushReturn(op.address + 4);
        }
        return true;
      }
      if (inst.OPCD == 18)
      {
        unconditional = true;
      }
      else
      {
        BranchCondition(inst.BO, inst.BI, true);
        f.If();
      }
      if (link)
      {
        StoreConst(&ppc.spr[SPR_LR], op.address + 4);
        if (!op.skipLRStack)  // not when the analyzer followed the blr too
          PushReturn(op.address + 4);
      }
      EmitIdle(op, block_start, target);
      EndBlockTo(target);
      if (inst.OPCD == 16)
        f.End();
      return true;
    }
    if (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528))
    {
      const bool is_lr = inst.SUBOP10 == 16;
      // The target is read before LR is updated.
      f.LoadAbs32(&ppc.spr[is_lr ? SPR_LR : SPR_CTR]);
      f.I32Const(~3);
      f.Emit(Op::I32And);
      f.LocalSet(value);
      if (is_lr && inst.hex == 0x4E800020 && IsYieldThreadReturn(op.address))
      {
        FlushGprs(written_gprs);
        f.I32Const(Ptr(&c.core_timing));
        f.I32Const(Ptr(&ppc));
        f.LocalGet(value);
        f.Call(Import(FunctionPtr(&HelperYieldReturn), type_iii));
      }
      BranchCondition(inst.BO_2, inst.BI_2, is_lr);
      f.If();
      if (inst.LK_3)
      {
        StoreConst(&ppc.spr[SPR_LR], op.address + 4);
        if (!op.skipLRStack)  // not when the analyzer followed the blr too
          PushReturn(op.address + 4);
      }
      EmitIdle(op, block_start, std::nullopt);
      if (is_lr && !inst.LK_3)
        EndBlockReturn(value);
      else
        EndBlockToLocal(value);
      f.End();
      return true;
    }
    return false;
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
      f.LocalTee(entry);
      f.StoreAbs32End(&ppc.spr[SPR_CTR]);
      // Branch if CTR != 0, or if CTR == 0 when BO[1] (value 2) is set.
      f.LocalGet(entry);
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

  // ---- Floating point ---------------------------------------------------------------------
  //
  // Fast paths for the common cases. Anything unusual runs the Interpreter's implementation of
  // the instruction instead, which is exact: NaN results (NaN propagation), results the FPSCR[NI]
  // flush would touch, division by zero (FPSCR[ZX]), quantized types, and unaligned or unmapped
  // memory. Like Dolphin's native JITs, the fast paths don't maintain FPRF or the inexact and
  // FI/FR bits of FPSCR. Rounding is always to nearest (WebAssembly has no rounding modes, which
  // is also all the Interpreter can do here).

  static constexpr u64 DOUBLE_SIGN = 0x8000'0000'0000'0000;
  // The smallest normal single and double as doubles (bits).
  static constexpr u64 SINGLE_MIN_NORMAL = 0x3810'0000'0000'0000;
  static constexpr u64 DOUBLE_MIN_NORMAL = 0x0010'0000'0000'0000;

  u32 PSAddress(u32 r, u32 lane) const { return Ptr(&ppc.ps[r]) + 8 * lane; }
  void LoadPS(u32 r, u32 lane)
  {
    f.I32Const(0);
    f.Load(Op::F64Load, PSAddress(r, lane), 3);
  }
  void LoadPSBits(u32 r, u32 lane)
  {
    f.I32Const(0);
    f.Load(Op::I64Load, PSAddress(r, lane), 3);
  }
  // Stores the i64 local `bits` to a register half.
  void StorePSBits(u32 r, u32 lane, u32 bits)
  {
    f.I32Const(0);
    f.LocalGet(bits);
    f.Store(Op::I64Store, PSAddress(r, lane), 3);
  }
  // Stores the f64 local `value` to a register half.
  void StorePS(u32 r, u32 lane, u32 value)
  {
    f.I32Const(0);
    f.LocalGet(value);
    f.Store(Op::F64Store, PSAddress(r, lane), 3);
  }

  // Writes both halves of a register with one v128 store: a v128 load of the register (paired
  // instructions, psq_st) right after two 8-byte stores can't be forwarded from them, and waits
  // for both to reach the cache. `value` is an f64 local for both halves, or an i64 local (bits).
  void StorePSBoth(u32 r, u32 value, bool bits = false)
  {
    if (!UseSimd())
    {
      if (bits)
      {
        StorePSBits(r, 0, value);
        StorePSBits(r, 1, value);
      }
      else
      {
        StorePS(r, 0, value);
        StorePS(r, 1, value);
      }
      return;
    }
    f.I32Const(0);
    f.LocalGet(value);
    EmitSimd(bits ? I64x2Splat : F64x2Splat);
    StorePSVector(r);
  }
  // Like StorePSBoth with different i64 locals (bits) for the two halves.
  void StorePSPair(u32 r, u32 bits_ps0, u32 bits_ps1)
  {
    if (!UseSimd())
    {
      StorePSBits(r, 0, bits_ps0);
      StorePSBits(r, 1, bits_ps1);
      return;
    }
    f.I32Const(0);
    f.LocalGet(bits_ps0);
    EmitSimd(I64x2Splat);
    f.LocalGet(bits_ps1);
    EmitSimd(I64x2ReplaceLane);
    f.Emit(1);
    StorePSVector(r);
  }

  // Like StorePSPair with f64 locals.
  void StorePSPairF64(u32 r, u32 ps0, u32 ps1)
  {
    if (!UseSimd())
    {
      StorePS(r, 0, ps0);
      StorePS(r, 1, ps1);
      return;
    }
    f.I32Const(0);
    f.LocalGet(ps0);
    EmitSimd(F64x2Splat);
    f.LocalGet(ps1);
    EmitSimd(F64x2ReplaceLane);
    f.Emit(1);
    StorePSVector(r);
  }

  // Pushes 1 if the f64 local is a NaN.
  void PushIsNaN(u32 local)
  {
    f.LocalGet(local);
    f.LocalGet(local);
    f.Emit(Op::F64Ne);
  }
  // Pushes 1 if 0 < |x| < bound, with bound given as the bits of a positive double.
  void PushIsTiny(u32 local, u64 bound)
  {
    f.LocalGet(local);
    f.Emit(Op::I64ReinterpretF64);
    f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
    f.Emit(Op::I64And);
    f.I64Const(1);
    f.Emit(Op::I64Sub);
    f.I64Const(static_cast<s64>(bound - 1));
    f.Emit(Op::I64LtU);
  }
  // Pushes 1 if the f64 local is +-0.
  void PushIsZero(u32 local)
  {
    f.LocalGet(local);
    f.Emit(Op::I64ReinterpretF64);
    f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
    f.Emit(Op::I64And);
    f.Emit(Op::I64Eqz);
  }
  void RoundToSingle(u32 local)
  {
    f.LocalGet(local);
    f.Emit(Op::F32DemoteF64);
    f.Emit(Op::F64PromoteF32);
    f.LocalSet(local);
  }
  // Registers whose two lanes are both known to hold single-precision values, at the instruction
  // being compiled; within one block, like the analyzer's fprIsSingle. That one only says so for
  // lane 0 when a scalar bit-exact instruction (fmr, fneg, fsel...) wrote the register: those
  // leave lane 1 as it was. Like Jit64, multiplies skip rounding frC to 25 bits (Force25Bit, an
  // identity for singles) and the madd family the checks a single can't fail.
  BitSet32 ps_single_lanes;

  // Updates ps_single_lanes for the effect of `op`.
  void UpdateSingleLanes(const PPCAnalyst::CodeOp& op)
  {
    if (op.fregOut < 0)
      return;
    const UGeckoInstruction inst = op.inst;
    const bool frsp = inst.OPCD == 63 && inst.SUBOP10 == 12;
    const bool lfs = inst.OPCD == 48 || inst.OPCD == 49 ||
                     (inst.OPCD == 31 && (inst.SUBOP10 == 535 || inst.SUBOP10 == 567));
    const u64 flags = op.opinfo->flags;
    const bool paired = op.opinfo->type == OpType::PS || op.opinfo->type == OpType::LoadPS;
    bool single = false;
    if (op.skip)
    {
      single = false;
    }
    else if (op.opinfo->type == OpType::SingleFP || frsp || lfs)
    {
      // These write both lanes.
      single = true;
    }
    else if (paired &&
             (flags & (FL_IN_FLOAT_A_BITEXACT | FL_IN_FLOAT_B_BITEXACT | FL_IN_FLOAT_C_BITEXACT)))
    {
      // ps_mr, ps_neg, ps_merge, ps_sel...: lanes copied from the inputs.
      single = (!(flags & FL_IN_FLOAT_A_BITEXACT) || ps_single_lanes[inst.FA]) &&
               (!(flags & FL_IN_FLOAT_B_BITEXACT) || ps_single_lanes[inst.FB]) &&
               (!(flags & FL_IN_FLOAT_C_BITEXACT) || ps_single_lanes[inst.FC]);
    }
    else if (paired)
    {
      single = true;
    }
    ps_single_lanes[op.fregOut] = single;
  }

  // Force25Bit (frC of single multiplies) on the f64 local, in place. Pushes 1 if the value was a
  // double subnormal, which Force25Bit rounds differently (left to the Interpreter).
  void Force25Bit(u32 local)
  {
    f.LocalGet(local);
    f.Emit(Op::I64ReinterpretF64);
    f.LocalTee(bits0);
    // (x & ~0x7FFFFFF) + (x & 0x8000000), which is the same as:
    f.I64Const(0x800'0000);
    f.Emit(Op::I64Add);
    f.I64Const(static_cast<s64>(0xFFFF'FFFF'F000'0000));
    f.Emit(Op::I64And);
    f.Emit(Op::F64ReinterpretI64);
    f.LocalSet(local);
    // Subnormal: exponent 0, fraction != 0.
    f.LocalGet(bits0);
    f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
    f.Emit(Op::I64And);
    f.I64Const(1);
    f.Emit(Op::I64Sub);
    f.I64Const(static_cast<s64>(DOUBLE_MIN_NORMAL - 1));
    f.Emit(Op::I64LtU);
  }

  // The slow-path condition is on the stack: runs the Interpreter if it's set, `fast` otherwise.
  // The fast path comes first: V8 lays the code out in this order, and the first arm is the one
  // that's reached without a taken jump.
  template <typename Fast>
  void FastOrInterpreter(const PPCAnalyst::CodeOp& op, Fast fast)
  {
    f.Emit(Op::I32Eqz);
    f.IfLikely();
    fast();
    f.Else();
    if (batching)
      MarkBlockSlow();
    else
      EmitInterpreterCall(op);
    f.End();
  }

  enum class FPArith
  {
    Add,
    Sub,
    Mul,
    Div,
  };

  // result = a (op) b for f64 locals; pushes the slow-path condition. Single results are rounded.
  void FPArithmetic(FPArith arith, u32 a_local, u32 b_local, u32 result, bool single)
  {
    f.LocalGet(a_local);
    f.LocalGet(b_local);
    switch (arith)
    {
    case FPArith::Add:
      f.Emit(Op::F64Add);
      break;
    case FPArith::Sub:
      f.Emit(Op::F64Sub);
      break;
    case FPArith::Mul:
      f.Emit(Op::F64Mul);
      break;
    case FPArith::Div:
      f.Emit(Op::F64Div);
      break;
    }
    f.LocalSet(result);
    PushIsNaN(result);
    PushIsTiny(result, single ? SINGLE_MIN_NORMAL : DOUBLE_MIN_NORMAL);
    f.Emit(Op::I32Or);
    if (arith == FPArith::Div)
    {
      PushIsZero(b_local);
      f.Emit(Op::I32Or);
    }
    if (single)
      RoundToSingle(result);
  }

  // Sets CR field `crf` and FPSCR[FPCC] from comparing f64 locals a and b (neither a NaN), like
  // Helper_FloatCompareOrdered/Unordered.
  void FPCompare(u32 crf, u32 a_local, u32 b_local)
  {
    // value = a < b ? FL : a > b ? FG : FE
    f.I32Const(static_cast<u32>(FPCC::FL));
    f.I32Const(static_cast<u32>(FPCC::FG));
    f.I32Const(static_cast<u32>(FPCC::FE));
    f.LocalGet(a_local);
    f.LocalGet(b_local);
    f.Emit(Op::F64Gt);
    f.Emit(Op::Select);
    f.LocalGet(a_local);
    f.LocalGet(b_local);
    f.Emit(Op::F64Lt);
    f.Emit(Op::Select);
    f.LocalSet(value);

    f.LocalGet(value);
    f.I32Const(3);
    f.Emit(Op::I32Shl);
    f.Load(Op::I64Load, Ptr(PowerPC::ConditionRegister::s_crTable.data()), 3);
    f.LocalSet(bits1);
    StoreCRField(crf, bits1);

    // FPCC is FPSCR bits 12-15 (the low bits of FPRF).
    f.StoreAbs32Begin();
    f.LoadAbs32(&ppc.fpscr.Hex);
    f.I32Const(~(0xFu << 12));
    f.Emit(Op::I32And);
    f.LocalGet(value);
    f.I32Const(12);
    f.Emit(Op::I32Shl);
    f.Emit(Op::I32Or);
    f.StoreAbs32End(&ppc.fpscr.Hex);
  }

  // ConvertToDouble: the u32 in local `value` to the i64 local `result` (lfs, psq_l floats),
  // or with `as_f64` to the f64 local `result` (its bits: NaNs keep their payload).
  void ConvertToDouble(u32 result, bool as_f64 = false)
  {
    // Anything but a NaN converts exactly (subnormals too), which is what the instruction does.
    f.LocalGet(value);
    f.I32Const(0x7FFF'FFFF);
    f.Emit(Op::I32And);
    f.I32Const(0x7F80'0000);
    f.Emit(Op::I32LeU);
    f.IfLikely();
    f.LocalGet(value);
    f.Emit(Op::F32ReinterpretI32);
    f.Emit(Op::F64PromoteF32);
    if (!as_f64)
      f.Emit(Op::I64ReinterpretF64);
    f.LocalSet(result);
    f.Else();
    if (UseFPRareHelpers())
    {
      f.LocalGet(value);
      f.Call(Import(FunctionPtr(&HelperConvertToDouble), type_i_l));
      if (as_f64)
        f.Emit(Op::F64ReinterpretI64);
      f.LocalSet(result);
      f.End();
      return;
    }
    // NaNs keep their bits, which a conversion would change (it quiets signaling ones):
    // ((x & 0xC0000000) << 32) | (y ? 7 << 59 : 0) | ((x & 0x3FFFFFFF) << 29), where y is the
    // inverted top exponent bit for normal numbers and the top exponent bit for 0, inf and NaN.
    f.LocalGet(value);
    f.I32Const(static_cast<s32>(0xC000'0000));
    f.Emit(Op::I32And);
    f.Emit(Op::I64ExtendI32U);
    f.I64Const(32);
    f.Emit(Op::I64Shl);
    f.I64Const(static_cast<s64>(0x3800'0000'0000'0000));
    f.I64Const(0);
    // y = (exponent >> 7) ^ (exponent is neither 0 nor 255)
    f.LocalGet(value);
    f.I32Const(30);
    f.Emit(Op::I32ShrU);
    f.I32Const(1);
    f.Emit(Op::I32And);
    f.LocalGet(value);
    f.I32Const(23);
    f.Emit(Op::I32ShrU);
    f.I32Const(0xFF);
    f.Emit(Op::I32And);
    f.I32Const(1);
    f.Emit(Op::I32Sub);
    f.I32Const(254);
    f.Emit(Op::I32LtU);
    f.Emit(Op::I32Xor);
    f.Emit(Op::Select);
    f.Emit(Op::I64Or);
    f.LocalGet(value);
    f.I32Const(0x3FFF'FFFF);
    f.Emit(Op::I32And);
    f.Emit(Op::I64ExtendI32U);
    f.I64Const(29);
    f.Emit(Op::I64Shl);
    f.Emit(Op::I64Or);
    if (as_f64)
      f.Emit(Op::F64ReinterpretI64);
    f.LocalSet(result);
    f.End();
  }

  // ConvertToSingle (stfs) or ConvertToSingleFTZ (psq_st floats): the i64 local `bits` to the
  // u32 local `value`.
  // With `double_local`, the value is in that f64 local, and `bits` is only set (to its bits)
  // where the exact conversion doesn't apply: a double that went through a general register
  // costs two moves.
  void ConvertToSingle(u32 bits, bool flush_to_zero, std::optional<u32> double_local = std::nullopt)
  {
    const auto push_double = [&] {
      if (double_local)
      {
        f.LocalGet(*double_local);
      }
      else
      {
        f.LocalGet(bits);
        f.Emit(Op::F64ReinterpretI64);
      }
    };
    const auto set_bits = [&] {
      if (double_local)
      {
        f.LocalGet(*double_local);
        f.Emit(Op::I64ReinterpretF64);
        f.LocalSet(bits);
      }
    };
    // A double that is exactly a single (zeros, infinities and exact subnormals included): the
    // single's bits, which is also what the truncation below gives. NaNs and inexact values fail
    // the compare and take the code below. Not with flush to zero, where an exact subnormal must
    // become a zero.
    if (!flush_to_zero)
    {
      push_double();
      f.Emit(Op::F32DemoteF64);
      f.Emit(Op::I32ReinterpretF32);
      f.LocalTee(value);
      f.Emit(Op::F32ReinterpretI32);
      f.Emit(Op::F64PromoteF32);
      push_double();
      f.Emit(Op::F64Eq);
      f.Emit(Op::I32Eqz);
      f.IfUnlikely();
      if (UseFPRareHelpers())
      {
        // Inexact values and NaNs: the helper does all of what follows.
        if (double_local)
        {
          f.LocalGet(*double_local);
          f.Emit(Op::I64ReinterpretF64);
        }
        else
        {
          f.LocalGet(bits);
        }
        f.Call(Import(FunctionPtr(&HelperConvertToSingle), type_l_i));
        f.LocalSet(value);
        f.End();
        return;
      }
    }
    set_bits();
    // exponent > 896 || (x & ~sign) == 0: plain truncation.
    f.LocalGet(bits);
    f.I64Const(52);
    f.Emit(Op::I64ShrU);
    f.I64Const(0x7FF);
    f.Emit(Op::I64And);
    f.I64Const(896);
    f.Emit(Op::I64GtU);
    f.LocalGet(bits);
    f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
    f.Emit(Op::I64And);
    f.Emit(Op::I64Eqz);
    f.Emit(Op::I32Or);
    f.IfLikely();
    {
      f.LocalGet(bits);
      f.I64Const(32);
      f.Emit(Op::I64ShrU);
      f.I64Const(0xC000'0000);
      f.Emit(Op::I64And);
      f.LocalGet(bits);
      f.I64Const(29);
      f.Emit(Op::I64ShrU);
      f.I64Const(0x3FFF'FFFF);
      f.Emit(Op::I64And);
      f.Emit(Op::I64Or);
      f.Emit(Op::I32WrapI64);
      f.LocalSet(value);
    }
    f.Else();
    if (flush_to_zero)
    {
      // The sign only.
      f.LocalGet(bits);
      f.I64Const(32);
      f.Emit(Op::I64ShrU);
      f.Emit(Op::I32WrapI64);
      f.I32Const(static_cast<s32>(0x8000'0000));
      f.Emit(Op::I32And);
      f.LocalSet(value);
    }
    else
    {
      f.LocalGet(bits);
      f.Call(Import(FunctionPtr(&HelperConvertToSingle), type_l_i));
      f.LocalSet(value);
    }
    f.End();
    if (!flush_to_zero)
      f.End();
  }

  // Loads the big-endian u32 at local `a` + offset into local `value`.
  void LoadHost32(u32 offset)
  {
    f.LocalGet(a);
    f.Load(Op::I32Load, offset, 0);
    f.LocalSet(value);
    ByteSwap32(value);
    f.LocalSet(value);
  }
  // $DOLPHIN_JITWASM_VERIFY: journals `bytes` of guest memory at host address local `local` +
  // `offset`, before a store writes them (see HelperVerifyJournal). Leaves the stack as it was.
  void VerifyJournal(u32 local, u32 offset, u32 bytes)
  {
    if (!VerifyMode())
      return;
    f.LocalGet(local);
    if (offset != 0)
    {
      f.I32Const(offset);
      f.Emit(Op::I32Add);
    }
    f.I32Const(bytes);
    f.Call(Import(FunctionPtr(&HelperVerifyJournal), type_ii));
  }

  // Stores local `value` big-endian at local `a` + offset.
  void StoreHost32(u32 offset)
  {
    VerifyJournal(a, offset, 4);
    f.LocalGet(a);
    ByteSwap32(value);
    f.Store(Op::I32Store, offset, 0);
  }

  // An FP / paired single memory access at local ea: runs `fast` (with the host address in local
  // a) if `extra_check` (pushing an i32 condition, or nullptr) passes and the access is aligned
  // and within one BAT page, and the Interpreter otherwise.
  template <typename Fast>
  void FPMemoryAccess(const PPCAnalyst::CodeOp& op, u32 size,
                      const std::function<void()>& extra_check, Fast fast, bool store = false,
                      const std::function<void()>& fallback = nullptr)
  {
    f.Block();
    f.LocalGet(ea);
    f.I32Const(3);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    if (size > 4)
    {
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - size);
      f.Emit(Op::I32LeU);
      f.Emit(Op::I32And);
    }
    if (extra_check)
    {
      extra_check();
      f.Emit(Op::I32And);
    }
    f.IfLikely();
    {
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.LocalTee(entry);
      f.IfLikely();
      {
        PushHostAddress();
        f.LocalSet(a);
        fast();
        f.Br(2);
      }
      f.End();
      if (store && InlineGatherPipe(op.inst.RA))
      {
        PushIsGatherPipe();
        f.If();
        f.LoadAbs32(&ppc.gather_pipe_ptr);
        f.LocalSet(a);
        fast();
        FinishGatherPipeWrite(size);
        f.Br(2);
        f.End();
      }
    }
    f.End();
    if (batching)
      MarkBlockSlow();
    else if (fallback)
      fallback();
    else
      EmitInterpreterCall(op);
    f.End();
  }

  // psq_l and psq_st with an integer type: the conversion is in HelperQuantizeStore and
  // HelperDequantizeLoad, which get a host pointer to RAM (or the gather pipe). Invalid types,
  // other addresses and paired singles being off go to the Interpreter.
  enum class QuantizedMode
  {
    // Inline for the GQR's current type and scale, the helpers for others, else the Interpreter.
    All,
    // Only the inline conversion: leaves the enclosing block if it applies, and goes on after
    // the emitted code if not.
    InlineOnly,
    // Like All without the inline conversion.
    Helpers,
  };
  // The type and scale the GQR has now for a psq_l / psq_st, if they're worth inlining.
  std::optional<u32> SpeculatedQuantization(UGeckoInstruction inst, bool store) const
  {
    const u32 gqr_now = (ppc.spr[SPR_GQR0 + inst.I] >> (store ? 0 : 16)) & 0x3F07;
    if ((gqr_now & 4) == 0 || !InlineQuantization())
      return std::nullopt;
    return gqr_now;
  }

  void EmitQuantizedLoadStore(const PPCAnalyst::CodeOp& op, bool store, bool update,
                              QuantizedMode mode = QuantizedMode::All)
  {
    const UGeckoInstruction inst = op.inst;
    const u32 type_shift = store ? 0 : 16;
    const auto push_arguments = [&] {
      f.LocalGet(a);
      f.I32Const(PSAddress(inst.RS, 0));
      f.LoadAbs32(&ppc.spr[SPR_GQR0 + inst.I]);
      f.I32Const(type_shift);
      f.Emit(Op::I32ShrU);
      f.I32Const(inst.W);
    };

    // The GQR rarely changes once a game has set it up, so the conversion is inlined for the type
    // and scale it has now, behind a check that it still has them. The helper covers the rest.
    const u32 gqr_now = (ppc.spr[SPR_GQR0 + inst.I] >> type_shift) & 0x3F07;
    const bool speculate =
        mode != QuantizedMode::Helpers && SpeculatedQuantization(inst, store).has_value();
    const bool inline_only = mode == QuantizedMode::InlineOnly;
    const u32 quantize_type = gqr_now & 7;
    const u32 scale = gqr_now >> 8;
    const bool wide = quantize_type == QUANTIZE_U16 || quantize_type == QUANTIZE_S16;
    const bool is_signed = quantize_type == QUANTIZE_S8 || quantize_type == QUANTIZE_S16;
    const u32 lanes = inst.W ? 1 : 2;
    const auto f32_const = [&](float value) {
      f.I32Const(std::bit_cast<s32>(value));
      f.Emit(Op::F32ReinterpretI32);
    };
    // Like QuantizeStore / DequantizeLoad, with the host address in local a.
    const auto emit_inline = [&] {
      if (UseSimd())
      {
        const auto scale_const = [&](float factor) {
          const u64 bits = std::bit_cast<u32>(factor);
          SimdConst(bits | (bits << 32));
        };
        // Swaps the bytes of the 16-bit lanes of the v128 on the stack.
        const auto swap16 = [&] {
          f.LocalTee(vr);
          f.LocalGet(vr);
          EmitSimd(I8x16Shuffle);
          for (u32 i = 0; i < 16; i++)
            f.Emit(static_cast<u8>(i ^ 1));
        };
        if (store)
        {
          // Truncating to integers saturates, and so does narrowing them, to the type's range:
          // the same as clamping to it first (NaN becomes 0 either way).
          f.LocalGet(a);
          LoadPSVector(inst.RS, -1);
          EmitSimd(F32x4DemoteF64x2Zero);
          scale_const(s_quantize_table[scale]);
          EmitSimd(F32x4Mul);
          EmitSimd(I32x4TruncSatF32x4S);
          f.LocalTee(vr);
          f.LocalGet(vr);
          EmitSimd(quantize_type == QUANTIZE_U16 ? I16x8NarrowI32x4U : I16x8NarrowI32x4S);
          if (wide)
          {
            swap16();
          }
          else
          {
            f.LocalTee(vr);
            f.LocalGet(vr);
            EmitSimd(is_signed ? I8x16NarrowI16x8S : I8x16NarrowI16x8U);
          }
          EmitSimd(I32x4ExtractLane);
          f.Emit(0);
          const u32 bytes = lanes * (wide ? 2 : 1);
          VerifyJournal(a, 0, bytes);
          f.Store(bytes == 4 ? Op::I32Store : bytes == 2 ? Op::I32Store16 : Op::I32Store8, 0, 0);
        }
        else
        {
          // Four bytes are read whatever the size: the access was checked to be that far from
          // the end of the page.
          f.I32Const(0);
          f.LocalGet(a);
          EmitSimd(V128Load32Zero);
          f.EmitU32(0);
          f.EmitU32(0);
          if (wide)
            swap16();
          else
            EmitSimd(is_signed ? I16x8ExtendLowI8x16S : I16x8ExtendLowI8x16U);
          EmitSimd(is_signed ? I32x4ExtendLowI16x8S : I32x4ExtendLowI16x8U);
          EmitSimd(F32x4ConvertI32x4S);
          scale_const(s_dequantize_table[scale]);
          EmitSimd(F32x4Mul);
          EmitSimd(F64x2PromoteLowF32x4);
          if (inst.W)
          {
            F64Const(1.0);
            EmitSimd(F64x2ReplaceLane);
            f.Emit(1);
          }
          StorePSVector(inst.RS);
        }
        return;
      }
      if (store)
      {
        const float min = is_signed ? (wide ? -32768.0f : -128.0f) : 0.0f;
        const float max = wide ? (is_signed ? 32767.0f : 65535.0f) : (is_signed ? 127.0f : 255.0f);
        for (u32 i = 0; i < lanes; i++)
        {
          if (!wide)
            f.LocalGet(a);
          LoadPS(inst.RS, i);
          f.Emit(Op::F32DemoteF64);
          f32_const(s_quantize_table[scale]);
          f.Emit(Op::F32Mul);
          f32_const(min);
          f.Emit(Op::F32Max);
          f32_const(max);
          f.Emit(Op::F32Min);
          // i32.trunc_sat_f32_s: NaN gives 0.
          f.Emit(0xFC);
          f.Emit(0x00);
          if (wide)
          {
            f.I32Const(0xFFFF);
            f.Emit(Op::I32And);
            f.LocalSet(value);
            f.LocalGet(a);
            ByteSwap16(value);
            VerifyJournal(a, 2 * i, 2);
            f.Store(Op::I32Store16, 2 * i, 0);
          }
          else
          {
            VerifyJournal(a, i, 1);
            f.Store(Op::I32Store8, i, 0);
          }
        }
      }
      else
      {
        for (u32 i = 0; i < 2; i++)
        {
          if (i == 1 && inst.W)
          {
            F64Const(1.0);
          }
          else
          {
            f.LocalGet(a);
            if (wide)
            {
              f.Load(Op::I32Load16U, 2 * i, 0);
              f.LocalSet(value);
              ByteSwap16(value, is_signed);
            }
            else
            {
              f.Load(is_signed ? Op::I32Load8S : Op::I32Load8U, i, 0);
            }
            f.Emit(Op::F32ConvertI32S);
            f32_const(s_dequantize_table[scale]);
            f.Emit(Op::F32Mul);
            f.Emit(Op::F64PromoteF32);
          }
          f.LocalSet(i == 0 ? fa : fb);
        }
        f.I32Const(0);
        f.LocalGet(fa);
        f.Store(Op::F64Store, PSAddress(inst.RS, 0), 3);
        f.I32Const(0);
        f.LocalGet(fb);
        f.Store(Op::F64Store, PSAddress(inst.RS, 1), 3);
      }
    };
    // The access at local a, inline if the GQR is as expected. A store leaves the number of bytes
    // written in local b.
    const auto emit_access = [&] {
      if (inline_only)
      {
        // The GQR was checked up front.
        emit_inline();
        if (store)
        {
          f.I32Const(lanes * (wide ? 2 : 1));
          f.LocalSet(b);
        }
        return;
      }
      if (speculate)
      {
        f.LoadAbs32(&ppc.spr[SPR_GQR0 + inst.I]);
        f.I32Const(static_cast<s32>(0x3F07u << type_shift));
        f.Emit(Op::I32And);
        f.I32Const(static_cast<s32>(gqr_now << type_shift));
        f.Emit(Op::I32Eq);
        f.IfLikely();
        emit_inline();
        if (store)
        {
          f.I32Const(lanes * (wide ? 2 : 1));
          f.LocalSet(b);
        }
        f.Else();
      }
      // The GQR isn't what it was when this was compiled, or had no integer type then: once
      // that has happened often enough, compile the block again for what it is now.
      if (InlineQuantization() && c.jit->MayRespeculate(op.address))
      {
        // $DOLPHIN_JITWASM_RESPECULATE_MISSES changes the number, for tests.
        static const u32 MISSES = [] {
          const char* const text = std::getenv("DOLPHIN_JITWASM_RESPECULATE_MISSES");
          return text ? static_cast<u32>(std::strtoul(text, nullptr, 0)) : 64;
        }();
        f.StoreAbs32Begin();
        f.LoadAbs32(c.speculation_misses);
        f.I32Const(1);
        f.Emit(Op::I32Add);
        f.LocalTee(entry);
        f.StoreAbs32End(c.speculation_misses);
        f.LocalGet(entry);
        f.I32Const(MISSES);
        f.Emit(Op::I32Eq);
        f.IfUnlikely();
        f.I32Const(Ptr(c.jit));
        f.I32Const(op.address);
        f.Call(Import(FunctionPtr(&HelperRespeculate), type_ii));
        f.End();
      }
      push_arguments();
      if (store)
      {
        f.Call(Import(FunctionPtr(&HelperQuantizeStore), type_iiii_i));
        f.LocalSet(b);
      }
      else
      {
        f.Call(Import(FunctionPtr(&HelperDequantizeLoad), type_iiii));
      }
      if (speculate)
        f.End();
    };

    if (!inline_only)
      f.Block();
    // HID2[LSQE], a type of 4 or more (the expected type and scale for InlineOnly), and no page
    // crossing.
    // LSQE is HID2's top bit: HID2 < 0. The GQR is compared in place, without a shift.
    f.LoadAbs32(&ppc.spr[SPR_HID2]);
    f.I32Const(0);
    f.Emit(Op::I32LtS);
    f.LoadAbs32(&ppc.spr[SPR_GQR0 + inst.I]);
    if (inline_only)
    {
      f.I32Const(static_cast<s32>(0x3F07u << type_shift));
      f.Emit(Op::I32And);
      f.I32Const(static_cast<s32>(gqr_now << type_shift));
      f.Emit(Op::I32Eq);
    }
    else
    {
      f.I32Const(type_shift + 2);
      f.Emit(Op::I32ShrU);
    }
    f.Emit(Op::I32And);
    f.IfLikely();
    {
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
      f.Emit(Op::I32And);
      f.LocalTee(b);
      f.I32Const(PowerPC::BAT_PAGE_SIZE - 4);
      f.Emit(Op::I32LeU);
      f.IfLikely();
      {
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
        f.LocalTee(entry);
        f.IfLikely();
        {
          f.LocalGet(entry);
          f.LocalGet(biased_pages ? ea : b);
          f.Emit(Op::I32Add);
          f.LocalSet(a);
          emit_access();
          if (update)
            StoreGprFromLocal(inst.RA, ea);
          f.Br(3);
        }
        f.End();
        if (store && InlineGatherPipe(inst.RA))
        {
          PushIsGatherPipe();
          f.If();
          f.LoadAbs32(&ppc.gather_pipe_ptr);
          f.LocalSet(a);
          emit_access();
          FinishGatherPipeWriteLocal(b);
          if (update)
            StoreGprFromLocal(inst.RA, ea);
          f.Br(3);
          f.End();
        }
      }
      f.End();
    }
    f.End();
    if (inline_only)
      return;
    if (batching)
      MarkBlockSlow();
    else
      EmitInterpreterCall(op);
    f.End();
  }

  // Byte-swaps the low 8 bytes, or each of the low two 4 bytes, of the v128 on the stack.
  void SwapLow64() { SwizzleConst(0x0001'0203'0405'0607); }
  void SwapLow32s() { SwizzleConst(0x0405'0607'0001'0203); }
  void SwizzleConst(u64 indices)
  {
    SimdConst(indices);
    EmitSimd(I8x16Swizzle);
  }
  void SimdMemory(u32 op, u32 address, u32 align)
  {
    f.Emit(0xFD);
    f.EmitU32(op);
    f.EmitU32(align);
    f.EmitU32(address);
  }

  // lfs, lfsu, lfd, lfdu and the indexed forms. The effective address is computed already.
  void EmitFPLoad(const PPCAnalyst::CodeOp& op, bool double_precision, bool update)
  {
    const u32 fd = op.inst.FD;
    FPMemoryAccess(op, double_precision ? 8 : 4, nullptr, [&] {
      if (double_precision && UseSimdSwap())
      {
        f.I32Const(0);
        f.LocalGet(a);
        SimdMemory(V128Load64Zero, 0, 0);
        SwapLow64();
        SimdMemory(V128Store64Lane, PSAddress(fd, 0), 3);
        f.Emit(0);
      }
      else if (double_precision)
      {
        LoadHost32(0);
        f.LocalGet(value);
        f.Emit(Op::I64ExtendI32U);
        f.I64Const(32);
        f.Emit(Op::I64Shl);
        LoadHost32(4);
        f.LocalGet(value);
        f.Emit(Op::I64ExtendI32U);
        f.Emit(Op::I64Or);
        f.LocalSet(bits0);
        StorePSBits(fd, 0, bits0);
      }
      else if (UseSimdSwap())
      {
        const auto single = [&] {
          f.LocalGet(vr);
          EmitSimd(F32x4ExtractLane);
          f.Emit(0);
        };
        f.LocalGet(a);
        SimdMemory(V128Load32Zero, 0, 0);
        SwapLow32s();
        f.LocalSet(vr);
        // Anything but a NaN (see ConvertToDouble).
        single();
        single();
        f.Emit(Op::F32Eq);
        f.IfLikely();
        single();
        f.Emit(Op::F64PromoteF32);
        f.LocalSet(fr0);
        f.Else();
        LoadHost32(0);
        ConvertToDouble(fr0, true);
        f.End();
        StorePSBoth(fd, fr0);
      }
      else
      {
        LoadHost32(0);
        ConvertToDouble(fr0, true);
        StorePSBoth(fd, fr0);
      }
      if (update)
        StoreGprFromLocal(op.inst.RA, ea);
    });
  }

  // stfs, stfsu, stfd, stfdu, the indexed forms, and stfiwx (`integer`).
  void EmitFPStore(const PPCAnalyst::CodeOp& op, bool double_precision, bool update, bool integer)
  {
    const u32 fs = op.inst.FS;
    FPMemoryAccess(op, double_precision ? 8 : 4, nullptr, [&] {
      if (double_precision && UseSimdSwap())
      {
        VerifyJournal(a, 0, 8);
        f.LocalGet(a);
        f.I32Const(0);
        SimdMemory(V128Load64Zero, PSAddress(fs, 0), 3);
        SwapLow64();
        SimdMemory(V128Store64Lane, 0, 0);
        f.Emit(0);
        if (update)
          StoreGprFromLocal(op.inst.RA, ea);
        return;
      }
      if (double_precision || integer)
      {
        LoadPSBits(fs, 0);
        f.LocalSet(bits0);
      }
      if (double_precision)
      {
        f.LocalGet(bits0);
        f.I64Const(32);
        f.Emit(Op::I64ShrU);
        f.Emit(Op::I32WrapI64);
        f.LocalSet(value);
        StoreHost32(0);
        f.LocalGet(bits0);
        f.Emit(Op::I32WrapI64);
        f.LocalSet(value);
        StoreHost32(4);
      }
      else
      {
        if (integer)
        {
          f.LocalGet(bits0);
          f.Emit(Op::I32WrapI64);
          f.LocalSet(value);
        }
        else
        {
          LoadPS(fs, 0);
          f.LocalSet(fa);
          ConvertToSingle(bits0, false, fa);
        }
        StoreHost32(0);
      }
      if (update)
        StoreGprFromLocal(op.inst.RA, ea);
    }, true);
  }

  // Pushes 1 if paired single loads and stores are enabled (HID2[LSQE]) and GQR `gqr` has the
  // float type for loads (type_shift 16) or stores (type_shift 0).
  void PushFloatQuantization(u32 gqr, u32 type_shift)
  {
    f.LoadAbs32(&ppc.spr[SPR_HID2]);
    f.I32Const(0);
    f.Emit(Op::I32LtS);
    f.LoadAbs32(&ppc.spr[SPR_GQR0 + gqr]);
    f.I32Const(7 << type_shift);
    f.Emit(Op::I32And);
    f.Emit(Op::I32Eqz);
    f.Emit(Op::I32And);
  }

  // psq_l, psq_lu, psq_st, psq_stu: inline with float quantization, else EmitQuantizedLoadStore.
  void EmitPairedLoadStore(const PPCAnalyst::CodeOp& op, bool store, bool update)
  {
    const UGeckoInstruction inst = op.inst;
    const bool single = inst.W != 0;
    const u32 fr = inst.RS;
    // With a GQR that has an integer type now, try that first: the float case below starts with
    // a check that would fail every time.
    const bool quantized_first = SpeculatedQuantization(inst, store).has_value();
    if (quantized_first)
    {
      f.Block();
      EmitQuantizedLoadStore(op, store, update, QuantizedMode::InlineOnly);
    }
    const auto scalar = [&] {
      if (store)
      {
        LoadPSBits(fr, 0);
        f.LocalSet(bits0);
        ConvertToSingle(bits0, true);
        StoreHost32(0);
        if (!single)
        {
          LoadPSBits(fr, 1);
          f.LocalSet(bits0);
          ConvertToSingle(bits0, true);
          StoreHost32(4);
        }
      }
      else
      {
        LoadHost32(0);
        ConvertToDouble(fr0, true);
        if (single)
        {
          F64Const(1.0);
          f.LocalSet(fr1);
        }
        else
        {
          LoadHost32(4);
          ConvertToDouble(fr1, true);
        }
        StorePSPairF64(fr, fr0, fr1);
      }
    };
    // Pushes the v128 local with the bytes of its 32-bit lanes swapped.
    const auto swap32 = [&](u32 local) {
      f.LocalGet(local);
      f.LocalGet(local);
      EmitSimd(I8x16Shuffle);
      for (u32 i = 0; i < 16; i++)
        f.Emit(static_cast<u8>(i ^ 3));
    };
    // Both halves at once, for the values where a plain conversion does what the instruction
    // does; the scalar code handles the others.
    const auto vector = [&] {
      if (store)
      {
        // Singles that convert back to the same double, and aren't flushed to zero (see
        // ConvertToSingle: subnormal singles are; NaNs differ from everything).
        LoadPSVector(fr, -1);
        f.LocalTee(va);
        EmitSimd(F32x4DemoteF64x2Zero);
        f.LocalTee(vr);
        EmitSimd(F64x2PromoteLowF32x4);
        f.LocalGet(va);
        EmitSimd(F64x2Ne);
        PushLanesTiny(va, SINGLE_MIN_NORMAL);
        EmitSimd(V128Or);
        EmitSimd(V128AnyTrue);
        f.Emit(Op::I32Eqz);
        f.IfLikely();
        VerifyJournal(a, 0, 8);
        f.LocalGet(a);
        swap32(vr);
        EmitSimd(V128Store64Lane);
        f.EmitU32(0);
        f.EmitU32(0);
        f.Emit(0);
        f.Else();
        if (UseFPRareHelpers())
        {
          VerifyJournal(a, 0, 8);
          LoadPSBits(fr, 0);
          LoadPSBits(fr, 1);
          f.LocalGet(a);
          f.Call(Import(FunctionPtr(&HelperStorePairFTZ), type_lli));
        }
        else
        {
          scalar();
        }
        f.End();
      }
      else
      {
        // Anything but NaNs (see ConvertToDouble).
        f.LocalGet(a);
        EmitSimd(V128Load64Zero);
        f.EmitU32(0);
        f.EmitU32(0);
        f.LocalSet(vr);
        swap32(vr);
        f.LocalTee(vr);
        f.LocalGet(vr);
        EmitSimd(F32x4Ne);
        EmitSimd(V128AnyTrue);
        f.Emit(Op::I32Eqz);
        f.IfLikely();
        f.I32Const(0);
        f.LocalGet(vr);
        EmitSimd(F64x2PromoteLowF32x4);
        StorePSVector(fr);
        f.Else();
        scalar();
        f.End();
      }
    };
    FPMemoryAccess(
        op, single ? 4 : 8, [&] { PushFloatQuantization(inst.I, store ? 0 : 16); },
        [&] {
          if (!single && UseSimd())
            vector();
          else
            scalar();
          if (update)
            StoreGprFromLocal(inst.RA, ea);
        },
        store, [&] {
          EmitQuantizedLoadStore(op, store, update,
                                 quantized_first ? QuantizedMode::Helpers : QuantizedMode::All);
        });
    if (quantized_first)
      f.End();
  }

  // Scalar arithmetic: fadd(s), fsub(s), fmul(s), fdiv(s).
  void EmitScalarArithmetic(const PPCAnalyst::CodeOp& op, FPArith arith, bool single)
  {
    const UGeckoInstruction inst = op.inst;
    LoadPS(inst.FA, 0);
    f.LocalSet(fa);
    LoadPS(arith == FPArith::Mul ? inst.FC : inst.FB, 0);
    f.LocalSet(fb);
    // A single frC doesn't need Force25Bit (see ps_single_lanes; lane 0 here).
    // Not the analyzer's fprIsSingle: it calls lane 0 single after ps_merge10/11 of a register
    // whose lane 1 a scalar fmr/fneg/fsel left as a double (see ps_single_lanes).
    const bool round_c = arith == FPArith::Mul && single && !ps_single_lanes[inst.FC];
    if (round_c)
    {
      Force25Bit(fb);
      f.LocalSet(value);
    }
    FPArithmetic(arith, fa, fb, fr0, single);
    if (round_c)
    {
      f.LocalGet(value);
      f.Emit(Op::I32Or);
    }
    FastOrInterpreter(op, [&] {
      if (single)
        StorePSBoth(inst.FD, fr0);
      else
        StorePS(inst.FD, 0, fr0);
    });
  }

  // Paired arithmetic: ps_add, ps_sub, ps_mul, ps_div, ps_muls0, ps_muls1. `c_lane` selects the
  // frC lane both lanes multiply by (ps_muls0/1), or -1 for lane by lane.
  void EmitPairedArithmetic(const PPCAnalyst::CodeOp& op, FPArith arith, int c_lane)
  {
    const UGeckoInstruction inst = op.inst;
    if (UseSimd())
    {
      EmitPairedArithmeticSimd(op, arith, c_lane);
      return;
    }
    const u32 b_reg = arith == FPArith::Mul ? inst.FC : inst.FB;
    for (u32 lane = 0; lane < 2; lane++)
    {
      LoadPS(inst.FA, lane);
      f.LocalSet(fa);
      LoadPS(b_reg, c_lane >= 0 ? static_cast<u32>(c_lane) : lane);
      f.LocalSet(fb);
      if (arith == FPArith::Mul)
        Force25Bit(fb);
      FPArithmetic(arith, fa, fb, lane == 0 ? fr0 : fr1, true);
      if (arith == FPArith::Mul)
        f.Emit(Op::I32Or);
      if (lane == 1)
        f.Emit(Op::I32Or);
    }
    FastOrInterpreter(op, [&] {
      StorePSPairF64(inst.FD, fr0, fr1);
    });
  }

  // The same on both halves at once, as v128 values (a register's halves are adjacent in
  // PowerPCState). The conditions for the Interpreter are per lane like the scalar ones, as masks
  // of the lanes that need it: any_true of them is the slow path.
  enum Simd : u32
  {
    V128Load = 0x00,
    V128Store = 0x0B,
    V128Const = 0x0C,
    I8x16Shuffle = 0x0D,
    I64x2Splat = 0x12,
    F64x2Splat = 0x14,
    I64x2ReplaceLane = 0x1E,
    I32x4ExtractLane = 0x1B,
    F64x2ReplaceLane = 0x22,
    F64x2Eq = 0x47,
    F64x2Ne = 0x48,
    F64x2Ge = 0x4C,
    V128And = 0x4E,
    V128AndNot = 0x4F,
    V128Or = 0x50,
    F32x4Ne = 0x42,
    V128AnyTrue = 0x53,
    V128Store64Lane = 0x5B,
    I8x16Swizzle = 0x0E,
    F32x4ExtractLane = 0x1F,
    V128Load32Zero = 0x5C,
    V128Load64Zero = 0x5D,
    F32x4DemoteF64x2Zero = 0x5E,
    F64x2PromoteLowF32x4 = 0x5F,
    I8x16NarrowI16x8S = 0x65,
    I8x16NarrowI16x8U = 0x66,
    I16x8NarrowI32x4S = 0x85,
    I16x8NarrowI32x4U = 0x86,
    I16x8ExtendLowI8x16S = 0x87,
    I16x8ExtendLowI8x16U = 0x89,
    I32x4ExtendLowI16x8S = 0xA7,
    I32x4ExtendLowI16x8U = 0xA9,
    I64x2Add = 0xCE,
    F32x4Mul = 0xE6,
    I64x2Eq = 0xD6,
    I64x2Ne = 0xD7,
    F64x2Abs = 0xEC,
    F64x2Neg = 0xED,
    F64x2Add = 0xF0,
    F64x2Sub = 0xF1,
    F64x2Mul = 0xF2,
    F64x2Div = 0xF3,
    I32x4TruncSatF32x4S = 0xF8,
    F32x4ConvertI32x4S = 0xFA,
  };
  void EmitSimd(Simd op)
  {
    f.Emit(0xFD);
    f.EmitU32(op);
  }
  // Pushes a v128 with both lanes set to `bits`.
  void SimdConst(u64 bits)
  {
    // V8 builds a nonzero v128.const at every use (a 64-bit immediate move, movq, punpcklqdq);
    // a load from a table of the constants is one instruction. Zero stays a v128.const (xorps).
    if (bits != 0)
    {
      u32 index = 0;
      while (index < s_simd_pool_size && s_simd_pool[index][0] != bits)
        index++;
      if (index == s_simd_pool_size && index < s_simd_pool.size())
      {
        s_simd_pool[index] = {bits, bits};
        s_simd_pool_size++;
      }
      if (index < s_simd_pool_size)
      {
        f.I32Const(0);
        EmitSimd(V128Load);
        f.EmitU32(4);
        f.EmitU32(Ptr(&s_simd_pool[index]));
        return;
      }
    }
    EmitSimd(V128Const);
    for (u32 i = 0; i < 16; i++)
      f.Emit(static_cast<u8>(bits >> (8 * (i % 8))));
  }
  // Pushes a register as a v128, or one of its halves in both lanes.
  void LoadPSVector(u32 r, int lane)
  {
    if (lane >= 0)
    {
      LoadPS(r, static_cast<u32>(lane));
      EmitSimd(F64x2Splat);
      return;
    }
    f.I32Const(0);
    EmitSimd(V128Load);
    f.EmitU32(3);
    f.EmitU32(PSAddress(r, 0));
  }
  // Stores the v128 on the stack (above an i32 0) to a register.
  void StorePSVector(u32 r)
  {
    EmitSimd(V128Store);
    f.EmitU32(3);
    f.EmitU32(PSAddress(r, 0));
  }
  // Pushes the lanes of the v128 local that are a NaN or tiny (see PushIsNaN, PushIsTiny): not
  // zero, and not at least `bound` (the bits of a positive double) in magnitude.
  void PushLanesTiny(u32 local, u64 bound)
  {
    f.LocalGet(local);
    SimdConst(0);
    EmitSimd(F64x2Ne);
    f.LocalGet(local);
    EmitSimd(F64x2Abs);
    SimdConst(bound);
    EmitSimd(F64x2Ge);
    EmitSimd(V128AndNot);
  }
  // Force25Bit on both lanes of the v128 local, in place. Pushes the lanes that were double
  // subnormals (or NaNs, which end in the Interpreter anyway).
  void Force25BitVector(u32 local)
  {
    PushLanesTiny(local, DOUBLE_MIN_NORMAL);
    // (x & ~0x7FFFFFF) + (x & 0x8000000) == (x + 0x8000000) & ~0xFFFFFFF
    f.LocalGet(local);
    SimdConst(0x800'0000);
    EmitSimd(I64x2Add);
    SimdConst(0xFFFF'FFFF'F000'0000);
    EmitSimd(V128And);
    f.LocalSet(local);
  }
  // Rounds both lanes of the v128 on the stack to single precision.
  void RoundVectorToSingle()
  {
    EmitSimd(F32x4DemoteF64x2Zero);
    EmitSimd(F64x2PromoteLowF32x4);
  }

  // Whether the frC lanes a paired multiply uses (both, or lane `c_lane`) hold singles.
  bool CIsSingle(const PPCAnalyst::CodeOp& op, int c_lane) const
  {
    return ps_single_lanes[op.inst.FC];
  }

  void EmitPairedArithmeticSimd(const PPCAnalyst::CodeOp& op, FPArith arith, int c_lane)
  {
    const UGeckoInstruction inst = op.inst;
    LoadPSVector(inst.FA, -1);
    f.LocalSet(va);
    LoadPSVector(arith == FPArith::Mul ? inst.FC : inst.FB, c_lane);
    f.LocalSet(vb);
    const bool round_c = arith == FPArith::Mul && !CIsSingle(op, c_lane);
    if (round_c)
      Force25BitVector(vb);
    f.LocalGet(va);
    f.LocalGet(vb);
    switch (arith)
    {
    case FPArith::Add:
      EmitSimd(F64x2Add);
      break;
    case FPArith::Sub:
      EmitSimd(F64x2Sub);
      break;
    case FPArith::Mul:
      EmitSimd(F64x2Mul);
      break;
    case FPArith::Div:
      EmitSimd(F64x2Div);
      break;
    }
    f.LocalSet(vr);
    PushLanesTiny(vr, SINGLE_MIN_NORMAL);
    if (round_c)
      EmitSimd(V128Or);
    if (arith == FPArith::Div)
    {
      f.LocalGet(vb);
      SimdConst(0);
      EmitSimd(F64x2Eq);
      EmitSimd(V128Or);
    }
    EmitSimd(V128AnyTrue);
    FastOrInterpreter(op, [&] {
      f.I32Const(0);
      f.LocalGet(vr);
      RoundVectorToSingle();
      StorePSVector(inst.FD);
    });
  }

  // See FPMultiplyAdd (single).
  void EmitPairedMultiplyAddSimd(const PPCAnalyst::CodeOp& op, bool sub, bool negate, int c_lane)
  {
    const UGeckoInstruction inst = op.inst;
    LoadPSVector(inst.FA, -1);
    f.LocalSet(va);
    LoadPSVector(inst.FC, c_lane);
    f.LocalSet(vc);
    LoadPSVector(inst.FB, -1);
    f.LocalSet(vb);
    // Singles skip what they can't fail (see ps_single_lanes): frC's rounding to 25 bits, frA's
    // check for more than 27 significant bits, and, with both, the underflow check (a product of
    // two singles is exact and at least 2^-298 in double precision).
    const bool c_single = CIsSingle(op, c_lane);
    const bool a_single = ps_single_lanes[inst.FA];
    bool have_mask = false;
    const auto or_mask = [&] {
      if (have_mask)
        EmitSimd(V128Or);
      have_mask = true;
    };
    if (!c_single)
    {
      Force25BitVector(vc);
      or_mask();
    }
    if (!a_single)
    {
      f.LocalGet(va);
      SimdConst(0x3FF'FFFF);
      EmitSimd(V128And);
      SimdConst(0);
      EmitSimd(I64x2Ne);
      or_mask();
    }

    // The product underflowed: neither factor is zero, and it isn't a normal number.
    f.LocalGet(va);
    f.LocalGet(vc);
    EmitSimd(F64x2Mul);
    f.LocalSet(vr);
    if (!(a_single && c_single))
    {
      f.LocalGet(va);
      SimdConst(0);
      EmitSimd(F64x2Ne);
      f.LocalGet(vc);
      SimdConst(0);
      EmitSimd(F64x2Ne);
      EmitSimd(V128And);
      f.LocalGet(vr);
      EmitSimd(F64x2Abs);
      SimdConst(DOUBLE_MIN_NORMAL);
      EmitSimd(F64x2Ge);
      EmitSimd(V128AndNot);
      or_mask();
    }

    f.LocalGet(vr);
    f.LocalGet(vb);
    EmitSimd(sub ? F64x2Sub : F64x2Add);
    f.LocalSet(vr);
    PushLanesTiny(vr, SINGLE_MIN_NORMAL);
    or_mask();
    // A tie when rounding to single precision.
    f.LocalGet(vr);
    SimdConst(0x1FFF'FFFF);
    EmitSimd(V128And);
    SimdConst(0x1000'0000);
    EmitSimd(I64x2Eq);
    EmitSimd(V128Or);

    EmitSimd(V128AnyTrue);
    FastOrInterpreter(op, [&] {
      f.I32Const(0);
      f.LocalGet(vr);
      RoundVectorToSingle();
      if (negate)
        EmitSimd(F64x2Neg);
      StorePSVector(inst.FD);
    });
  }

  // ps_sum0 / ps_sum1: one lane a.ps0 + b.ps1, the other frC's lane, both rounded to single.
  void EmitPairedSum(const PPCAnalyst::CodeOp& op, u32 sum_lane)
  {
    const UGeckoInstruction inst = op.inst;
    const u32 sum = sum_lane == 0 ? fr0 : fr1;
    const u32 other = sum_lane == 0 ? fr1 : fr0;
    LoadPS(inst.FA, 0);
    f.LocalSet(fa);
    LoadPS(inst.FB, 1);
    f.LocalSet(fb);
    FPArithmetic(FPArith::Add, fa, fb, sum, true);
    LoadPS(inst.FC, 1 - sum_lane);
    f.LocalSet(other);
    PushIsTiny(other, SINGLE_MIN_NORMAL);
    f.Emit(Op::I32Or);
    RoundToSingle(other);
    FastOrInterpreter(op, [&] {
      StorePSPairF64(inst.FD, fr0, fr1);
    });
  }

  // Fused multiply-add: result = (a * c) +- b, rounded once (negated if `negate`), like
  // NI_madd_msub. ORs the slow-path condition into local `slow`. The fast path needs the product
  // to be exact in double precision: frA has at most 27 significant bits (always true for
  // singles), and frC at most 26 (single precision rounds it to that with Force25Bit). Then one
  // addition rounds like the FMA. Products that underflow, NaN or subnormal results and, for
  // single precision, exact rounding ties (where NI_madd_msub corrects the rounding direction)
  // are left to the Interpreter.
  // `a_single` / `c_single`: frA / frC is known to hold a single (see ps_single_lanes), which
  // passes its bit-count check (and needs no Force25Bit); with both, the product can't underflow.
  void FPMultiplyAdd(u32 a_local, u32 c_local, u32 b_local, bool sub, bool negate, bool single,
                     u32 result, bool a_single = false, bool c_single = false)
  {
    if (c_single)
    {
      f.I32Const(0);
    }
    else if (single)
    {
      Force25Bit(c_local);
    }
    else
    {
      f.LocalGet(c_local);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(0x7FF'FFFF);
      f.Emit(Op::I64And);
      f.I64Const(0);
      f.Emit(Op::I64Ne);
    }
    if (!a_single)
    {
      f.LocalGet(a_local);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(0x3FF'FFFF);
      f.Emit(Op::I64And);
      f.I64Const(0);
      f.Emit(Op::I64Ne);
      f.Emit(Op::I32Or);
    }

    // The product, and whether it underflowed (tiny, or zero although neither factor is).
    // "tiny (0 < |p| < bound) or (p is zero with both factors nonzero)" collapses to one
    // unsigned range test, |p| <u bound, gated on both factors being nonzero: a zero factor
    // makes a zero product exact, and a nonzero product implies both factors are nonzero.
    f.LocalGet(a_local);
    f.LocalGet(c_local);
    f.Emit(Op::F64Mul);
    f.LocalSet(result);
    if (!(a_single && c_single))
    {
      f.LocalGet(result);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
      f.Emit(Op::I64And);
      f.I64Const(static_cast<s64>(DOUBLE_MIN_NORMAL));
      f.Emit(Op::I64LtU);
      f.LocalGet(a_local);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
      f.Emit(Op::I64And);
      f.Emit(Op::I64Eqz);
      f.Emit(Op::I32Eqz);
      f.Emit(Op::I32And);
      f.LocalGet(c_local);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
      f.Emit(Op::I64And);
      f.Emit(Op::I64Eqz);
      f.Emit(Op::I32Eqz);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Or);
    }

    f.LocalGet(result);
    f.LocalGet(b_local);
    f.Emit(sub ? Op::F64Sub : Op::F64Add);
    f.LocalSet(result);
    PushIsNaN(result);
    f.Emit(Op::I32Or);
    if (!single)
    {
      // An infinite result: the product may have overflowed where the fused result (std::fma)
      // is finite, e.g. 1.5 * 0x7FEFFFFFF8000000 - DBL_MAX. For singles the fused result is then
      // far out of range too.
      f.LocalGet(result);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
      f.Emit(Op::I64And);
      f.I64Const(0x7FF0'0000'0000'0000);
      f.Emit(Op::I64Eq);
      f.Emit(Op::I32Or);
    }
    if (single)
    {
      // (bits & 0x1FFFFFFF) == 0x10000000: a tie when rounding to single precision.
      f.LocalGet(result);
      f.Emit(Op::I64ReinterpretF64);
      f.I64Const(0x1FFF'FFFF);
      f.Emit(Op::I64And);
      f.I64Const(0x1000'0000);
      f.Emit(Op::I64Eq);
      f.Emit(Op::I32Or);
    }
    PushIsTiny(result, single ? SINGLE_MIN_NORMAL : DOUBLE_MIN_NORMAL);
    f.Emit(Op::I32Or);
    f.LocalGet(slow);
    f.Emit(Op::I32Or);
    f.LocalSet(slow);

    if (single)
      RoundToSingle(result);
    if (negate)
    {
      f.LocalGet(result);
      f.Emit(Op::F64Neg);
      f.LocalSet(result);
    }
  }

  // fmadd(s), fmsub(s), fnmadd(s), fnmsub(s) (subop5 28-31).
  void EmitScalarMultiplyAdd(const PPCAnalyst::CodeOp& op, bool single)
  {
    const UGeckoInstruction inst = op.inst;
    const bool sub = (inst.SUBOP5 & 1) == 0;
    const bool negate = (inst.SUBOP5 & 2) != 0;
    f.I32Const(0);
    f.LocalSet(slow);
    LoadPS(inst.FA, 0);
    f.LocalSet(fa);
    LoadPS(inst.FC, 0);
    f.LocalSet(fc);
    LoadPS(inst.FB, 0);
    f.LocalSet(fb);
    FPMultiplyAdd(fa, fc, fb, sub, negate, single, fr0, ps_single_lanes[inst.FA],
                  ps_single_lanes[inst.FC]);
    f.LocalGet(slow);
    FastOrInterpreter(op, [&] {
      if (single)
        StorePSBoth(inst.FD, fr0);
      else
        StorePS(inst.FD, 0, fr0);
    });
  }

  // ps_madd, ps_msub, ps_nmadd, ps_nmsub, and ps_madds0/1 (`c_lane` 0 or 1: both lanes multiply
  // by that lane of frC; -1: lane by lane).
  void EmitPairedMultiplyAdd(const PPCAnalyst::CodeOp& op, bool sub, bool negate, int c_lane)
  {
    const UGeckoInstruction inst = op.inst;
    if (UseSimd())
    {
      EmitPairedMultiplyAddSimd(op, sub, negate, c_lane);
      return;
    }
    f.I32Const(0);
    f.LocalSet(slow);
    for (u32 lane = 0; lane < 2; lane++)
    {
      LoadPS(inst.FA, lane);
      f.LocalSet(fa);
      LoadPS(inst.FC, c_lane >= 0 ? static_cast<u32>(c_lane) : lane);
      f.LocalSet(fc);
      LoadPS(inst.FB, lane);
      f.LocalSet(fb);
      FPMultiplyAdd(fa, fc, fb, sub, negate, true, lane == 0 ? fr0 : fr1);
    }
    f.LocalGet(slow);
    FastOrInterpreter(op, [&] {
      StorePSPairF64(inst.FD, fr0, fr1);
    });
  }

  // fcmpu, fcmpo, ps_cmpu0/1, ps_cmpo0/1.
  void EmitFPCompare(const PPCAnalyst::CodeOp& op, u32 lane)
  {
    const UGeckoInstruction inst = op.inst;
    LoadPS(inst.FA, lane);
    f.LocalSet(fa);
    LoadPS(inst.FB, lane);
    f.LocalSet(fb);
    PushIsNaN(fa);
    PushIsNaN(fb);
    f.Emit(Op::I32Or);
    FastOrInterpreter(op, [&] { FPCompare(inst.CRFD, fa, fb); });
  }

  // Bit operations on one or both halves: moves, negation, absolute values (`op_bits`: 0 copy,
  // 1 flip the sign, 2 clear it, 3 set it).
  void EmitFPSignOp(u32 fd, u32 fb_reg, u32 lanes, u32 op_bits)
  {
    for (u32 lane = 0; lane < lanes; lane++)
    {
      LoadPSBits(fb_reg, lane);
      switch (op_bits)
      {
      case 1:
        f.I64Const(static_cast<s64>(DOUBLE_SIGN));
        f.Emit(Op::I64Xor);
        break;
      case 2:
        f.I64Const(static_cast<s64>(~DOUBLE_SIGN));
        f.Emit(Op::I64And);
        break;
      case 3:
        f.I64Const(static_cast<s64>(DOUBLE_SIGN));
        f.Emit(Op::I64Or);
        break;
      default:
        break;
      }
      f.LocalSet(lane == 0 ? bits0 : bits1);
    }
    for (u32 lane = 0; lane < lanes; lane++)
      StorePSBits(fd, lane, lane == 0 ? bits0 : bits1);
  }

  // fsel / ps_sel lanes: frD = frA >= -0.0 ? frC : frB (NaN frA: frB).
  void EmitFPSelect(const UGeckoInstruction inst, u32 lanes)
  {
    for (u32 lane = 0; lane < lanes; lane++)
    {
      LoadPSBits(inst.FC, lane);
      LoadPSBits(inst.FB, lane);
      LoadPS(inst.FA, lane);
      f.I64Const(0);
      f.Emit(Op::F64ReinterpretI64);
      f.Emit(Op::F64Ge);
      f.Emit(Op::Select);
      f.LocalSet(lane == 0 ? bits0 : bits1);
    }
    for (u32 lane = 0; lane < lanes; lane++)
      StorePSBits(inst.FD, lane, lane == 0 ? bits0 : bits1);
  }

  // Floating point and paired single instructions. Returns false to use the Interpreter.
  bool EmitInlineFP(const PPCAnalyst::CodeOp& op)
  {
    const UGeckoInstruction inst = op.inst;
    const bool memory = c.page_mappings != nullptr;
    switch (inst.OPCD)
    {
    case 48:  // lfs
    case 49:  // lfsu
    case 50:  // lfd
    case 51:  // lfdu
    case 52:  // stfs
    case 53:  // stfsu
    case 54:  // stfd
    case 55:  // stfdu
    {
      const bool update = (inst.OPCD & 1) != 0;
      if (!memory || (update && inst.RA == 0))
        return false;
      ComputeEA(update ? inst.RA : inst.RA, static_cast<s32>(inst.SIMM_16));
      const bool double_precision = (inst.OPCD & 2) != 0;
      if (inst.OPCD < 52)
        EmitFPLoad(op, double_precision, update);
      else
        EmitFPStore(op, double_precision, update, false);
      return true;
    }
    case 56:  // psq_l
    case 57:  // psq_lu
    case 60:  // psq_st
    case 61:  // psq_stu
    {
      const bool update = (inst.OPCD & 1) != 0;
      if (!memory || (update && inst.RA == 0))
        return false;
      ComputeEA(inst.RA, static_cast<s32>(inst.SIMM_12));
      EmitPairedLoadStore(op, inst.OPCD >= 60, update);
      return true;
    }
    case 31:
    {
      bool double_precision = false, store = false, update = false, integer = false;
      switch (inst.SUBOP10)
      {
      case 535:  // lfsx
        break;
      case 567:  // lfsux
        update = true;
        break;
      case 599:  // lfdx
        double_precision = true;
        break;
      case 631:  // lfdux
        double_precision = update = true;
        break;
      case 663:  // stfsx
        store = true;
        break;
      case 695:  // stfsux
        store = update = true;
        break;
      case 727:  // stfdx
        store = double_precision = true;
        break;
      case 759:  // stfdux
        store = double_precision = update = true;
        break;
      case 983:  // stfiwx
        store = integer = true;
        break;
      default:
        return false;
      }
      if (!memory || (update && inst.RA == 0))
        return false;
      ComputeEAIndexed(inst.RA, inst.RB);
      if (store)
        EmitFPStore(op, double_precision, update, integer);
      else
        EmitFPLoad(op, double_precision, update);
      return true;
    }
    case 59:  // single precision
    case 63:  // double precision
    {
      if (inst.Rc)
        return false;
      const bool single = inst.OPCD == 59;
      if (inst.SUBOP5 >= 16)
      {
        switch (inst.SUBOP5)
        {
        case 18:
          EmitScalarArithmetic(op, FPArith::Div, single);
          return true;
        case 20:
          EmitScalarArithmetic(op, FPArith::Sub, single);
          return true;
        case 21:
          EmitScalarArithmetic(op, FPArith::Add, single);
          return true;
        case 25:
          EmitScalarArithmetic(op, FPArith::Mul, single);
          return true;
        case 28:  // fmsub
        case 29:  // fmadd
        case 30:  // fnmsub
        case 31:  // fnmadd
          EmitScalarMultiplyAdd(op, single);
          return true;
        case 23:  // fsel
          if (single)
            return false;
          EmitFPSelect(inst, 1);
          return true;
        default:
          return false;
        }
      }
      if (single)
        return false;
      switch (inst.SUBOP10)
      {
      case 0:   // fcmpu
      case 32:  // fcmpo
        EmitFPCompare(op, 0);
        return true;
      case 12:  // frsp
        LoadPS(inst.FB, 0);
        f.LocalSet(fr0);
        PushIsNaN(fr0);
        PushIsTiny(fr0, SINGLE_MIN_NORMAL);
        f.Emit(Op::I32Or);
        RoundToSingle(fr0);
        FastOrInterpreter(op, [&] { StorePSBoth(inst.FD, fr0); });
        return true;
      case 15:  // fctiwz: in range (not NaN), the result is the truncated integer.
        LoadPS(inst.FB, 0);
        f.LocalSet(fb);
        f.LocalGet(fb);
        F64Const(2147483648.0);
        f.Emit(Op::F64Lt);
        f.LocalGet(fb);
        F64Const(-2147483649.0);
        f.Emit(Op::F64Gt);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Eqz);
        FastOrInterpreter(op, [&] {
          // 0xFFF80000'00000000 | value, and bit 32 for -0 (as ConvertToInteger).
          f.LocalGet(fb);
          f.Emit(Op::I32TruncF64S);
          f.LocalTee(value);
          f.Emit(Op::I64ExtendI32U);
          f.I64Const(static_cast<s64>(0xFFF8000000000000ULL));
          f.Emit(Op::I64Or);
          f.LocalGet(value);
          f.Emit(Op::I32Eqz);
          f.LocalGet(fb);
          f.Emit(Op::I64ReinterpretF64);
          f.I64Const(63);
          f.Emit(Op::I64ShrU);
          f.Emit(Op::I32WrapI64);
          f.Emit(Op::I32And);
          f.Emit(Op::I64ExtendI32U);
          f.I64Const(32);
          f.Emit(Op::I64Shl);
          f.Emit(Op::I64Or);
          f.LocalSet(bits0);
          StorePSBits(inst.FD, 0, bits0);
        });
        return true;
      case 72:  // fmr
        EmitFPSignOp(inst.FD, inst.FB, 1, 0);
        return true;
      case 40:  // fneg
        EmitFPSignOp(inst.FD, inst.FB, 1, 1);
        return true;
      case 264:  // fabs
        EmitFPSignOp(inst.FD, inst.FB, 1, 2);
        return true;
      case 136:  // fnabs
        EmitFPSignOp(inst.FD, inst.FB, 1, 3);
        return true;
      default:
        return false;
      }
    }
    case 4:  // paired singles
    {
      if (inst.Rc)
        return false;
      switch (inst.SUBOP10)
      {
      case 0:   // ps_cmpu0
      case 32:  // ps_cmpo0
        EmitFPCompare(op, 0);
        return true;
      case 64:  // ps_cmpu1
      case 96:  // ps_cmpo1
        EmitFPCompare(op, 1);
        return true;
      case 72:  // ps_mr
        EmitFPSignOp(inst.FD, inst.FB, 2, 0);
        return true;
      case 40:  // ps_neg
        EmitFPSignOp(inst.FD, inst.FB, 2, 1);
        return true;
      case 264:  // ps_abs
        EmitFPSignOp(inst.FD, inst.FB, 2, 2);
        return true;
      case 136:  // ps_nabs
        EmitFPSignOp(inst.FD, inst.FB, 2, 3);
        return true;
      case 528:  // ps_merge00
      case 560:  // ps_merge01
      case 592:  // ps_merge10
      case 624:  // ps_merge11
      {
        const u32 which = (inst.SUBOP10 - 528) / 32;
        LoadPSBits(inst.FA, which >> 1);
        f.LocalSet(bits0);
        LoadPSBits(inst.FB, which & 1);
        f.LocalSet(bits1);
        StorePSPair(inst.FD, bits0, bits1);
        return true;
      }
      default:
        break;
      }
      switch (inst.SUBOP5)
      {
      case 10:  // ps_sum0
        EmitPairedSum(op, 0);
        return true;
      case 11:  // ps_sum1
        EmitPairedSum(op, 1);
        return true;
      case 12:  // ps_muls0
        EmitPairedArithmetic(op, FPArith::Mul, 0);
        return true;
      case 13:  // ps_muls1
        EmitPairedArithmetic(op, FPArith::Mul, 1);
        return true;
      case 18:  // ps_div
        EmitPairedArithmetic(op, FPArith::Div, -1);
        return true;
      case 20:  // ps_sub
        EmitPairedArithmetic(op, FPArith::Sub, -1);
        return true;
      case 21:  // ps_add
        EmitPairedArithmetic(op, FPArith::Add, -1);
        return true;
      case 23:  // ps_sel
        EmitFPSelect(inst, 2);
        return true;
      case 25:  // ps_mul
        EmitPairedArithmetic(op, FPArith::Mul, -1);
        return true;
      case 14:  // ps_madds0
        EmitPairedMultiplyAdd(op, false, false, 0);
        return true;
      case 15:  // ps_madds1
        EmitPairedMultiplyAdd(op, false, false, 1);
        return true;
      case 28:  // ps_msub
      case 29:  // ps_madd
      case 30:  // ps_nmsub
      case 31:  // ps_nmadd
        EmitPairedMultiplyAdd(op, (inst.SUBOP5 & 1) == 0, (inst.SUBOP5 & 2) != 0, -1);
        return true;
      default:
        return false;
      }
    }
    default:
      return false;
    }
  }

  // Emits the instruction inline if supported. Returns false to fall back to the Interpreter.
  bool EmitInline(const PPCAnalyst::CodeOp& op)
  {
    // $DOLPHIN_JITWASM_NO_FP leaves floating point to the Interpreter, for comparisons.
    static const bool inline_fp = std::getenv("DOLPHIN_JITWASM_NO_FP") == nullptr;
    if (inline_fp && EmitInlineFP(op))
      return true;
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
      {
        // $DOLPHIN_JITWASM_VERIFY_PLANT: a deliberate bug (addi adds one more), to check that
        // $DOLPHIN_JITWASM_VERIFY catches differences.
        static const bool plant = std::getenv("DOLPHIN_JITWASM_VERIFY_PLANT") != nullptr;
        if (plant && inst.OPCD == 14)
        {
          f.I32Const(1);
          f.Emit(Op::I32Add);
        }
      }
      f.LocalSet(value);
      WriteResult(inst.RD, false);
      return true;
    case 19:
      switch (inst.SUBOP10)
      {
      case 0:  // mcrf
        PushCRField4(inst.CRFS);
        SetCRField4(inst.CRFD);
        return true;
      case 150:  // isync (nothing to do, as in the Interpreter)
        return true;
      default:
        return EmitCRLogical(inst);
      }
    case 20:  // rlwimix: rA = (rA & ~mask) | (rotl(rS, SH) & mask)
    {
      const u32 mask = MakeRotationMask(inst.MB, inst.ME);
      LoadGpr(inst.RA);
      f.I32Const(~mask);
      f.Emit(Op::I32And);
      LoadGpr(inst.RS);
      f.I32Const(static_cast<s32>(inst.SH));
      f.Emit(Op::I32Rotl);
      f.I32Const(mask);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Or);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
    }
    case 23:  // rlwnmx
      LoadGpr(inst.RS);
      LoadGpr(inst.RB);
      f.Emit(Op::I32Rotl);
      f.I32Const(MakeRotationMask(inst.MB, inst.ME));
      f.Emit(Op::I32And);
      f.LocalSet(value);
      WriteResult(inst.RA, inst.Rc);
      return true;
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
      page_entry_set = false;
      reuse_page = UsePageReuse() && cached_page_ra == static_cast<int>(inst.RA);
      EmitLoad(inst.RD, size, inst.OPCD >= 42, update, inst.RA);
      reuse_page = false;
      cached_page_ra = update || inst.RA == inst.RD || !page_entry_set ? -1 : static_cast<int>(inst.RA);
      keep_cached_page = true;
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
      page_entry_set = false;
      reuse_page = UsePageReuse() && cached_page_ra == static_cast<int>(inst.RA);
      EmitStore(inst.RS, size, update, inst.RA);
      reuse_page = false;
      cached_page_ra = update || !page_entry_set ? -1 : static_cast<int>(inst.RA);
      keep_cached_page = true;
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
    case 19:  // mfcr
      EmitMfcr(inst.RD);
      return true;
    case 144:  // mtcrf
      EmitMtcrf(inst.CRM, inst.RS);
      return true;
    case 792:  // srawx
    {
      // a = rS, b = min(shift, 31), value = rS >> b
      LoadGpr(inst.RS);
      f.LocalSet(a);
      LoadGpr(inst.RB);
      f.I32Const(0x3F);
      f.Emit(Op::I32And);
      f.LocalTee(entry);
      f.I32Const(31);
      f.LocalGet(entry);
      f.I32Const(32);
      f.Emit(Op::I32LtU);
      f.Emit(Op::Select);
      f.LocalSet(b);
      f.LocalGet(a);
      f.LocalGet(b);
      f.Emit(Op::I32ShrS);
      f.LocalSet(value);
      // XER[CA] = negative, and any 1 bits shifted out (all of them for shifts of 32 and more).
      f.I32Const(0);
      f.LocalGet(a);
      f.I32Const(31);
      f.Emit(Op::I32ShrU);
      f.LocalGet(value);
      f.LocalGet(b);
      f.Emit(Op::I32Shl);
      f.LocalGet(a);
      f.Emit(Op::I32Ne);
      f.LocalGet(entry);
      f.I32Const(5);
      f.Emit(Op::I32ShrU);
      f.Emit(Op::I32Or);
      f.Emit(Op::I32And);
      f.Store(Op::I32Store8, Ptr(&ppc.xer_ca), 0);
      WriteResult(inst.RA, inst.Rc);
      return true;
    }
    case 1014:  // dcbz: clear the line if the data cache is on and it's in RAM
    {
      if (!c.page_mappings)
        return false;
      UReg_HID0 dce{};
      dce.DCE = 1;
      ComputeEAIndexed(inst.RA, inst.RB);
      f.Block();
      f.LoadAbs32(&ppc.spr[SPR_HID0]);
      f.I32Const(dce.Hex);
      f.Emit(Op::I32And);
      // Low MEM1 has a hack (see Interpreter::dcbz).
      f.I32Const(0);
      f.LocalGet(ea);
      f.I32Const(static_cast<s32>(0x80000000));
      f.Emit(Op::I32Sub);
      f.I32Const(0x8000);
      f.Emit(Op::I32GeU);
      f.Emit(Op::Select);
      f.IfLikely();
      {
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
        f.LocalTee(entry);
        f.IfLikely();
        f.LocalGet(entry);
        f.LocalGet(ea);
        f.I32Const(biased_pages ? ~31 : (PowerPC::BAT_PAGE_SIZE - 1) & ~31);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Add);
        f.LocalSet(a);
        VerifyJournal(a, 0, 32);
        for (u32 offset = 0; offset < 32; offset += 8)
        {
          f.LocalGet(a);
          f.I64Const(0);
          f.Store(Op::I64Store, offset, 3);
        }
        f.Br(2);
        f.End();
      }
      f.End();
      EmitInterpreterCall(op);
      f.End();
      return true;
    }
    case 598:  // sync
    case 854:  // eieio
    case 278:  // dcbt
    case 246:  // dcbtst
      return true;
    case 86:  // dcbf
    {
      // Without data cache emulation, all this does is invalidate the code in the cache line (see
      // Interpreter::dcbf). Like Jit64's dcbx, only leave for that when the block cache has code
      // there: games flush whole buffers, a line per instruction.
      if (!c.page_mappings)
        return false;
      ComputeEAIndexed(inst.RA, inst.RB);
      f.Block();
      f.Block();
      if (ppc.feature_flags & FEATURE_FLAG_MSR_IR)
      {
        // The block cache goes by physical address, translated like instruction addresses.
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.mmu.GetIBATTable().data()), 2);
        f.LocalTee(entry);
        f.I32Const(PowerPC::BAT_MAPPED_BIT);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Eqz);
        f.Unlikely();
        f.BrIf(0);
        f.LocalGet(entry);
        f.I32Const(~(PowerPC::BAT_PAGE_SIZE - 1));
        f.Emit(Op::I32And);
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_PAGE_SIZE - 1);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Or);
        f.LocalSet(a);
      }
      else
      {
        f.LocalGet(ea);
        f.LocalSet(a);
      }
      // valid_block: a bit per 32-byte line, in 32-bit words.
      f.LocalGet(a);
      f.I32Const(10);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.jit->GetBlockCache()->GetBlockBitSet()), 2);
      f.LocalGet(a);
      f.I32Const(5);
      f.Emit(Op::I32ShrU);
      f.Emit(Op::I32ShrU);
      f.I32Const(1);
      f.Emit(Op::I32And);
      f.Emit(Op::I32Eqz);
      f.Likely();
      f.BrIf(1);
      f.End();
      EmitInterpreterCall(op);
      f.End();
      return true;
    }
    case 470:  // dcbi: like dcbst, for the supervisor
    {
      if (!c.page_mappings)
        return false;
      SupervisorOnly(op, [&] {
        ComputeEAIndexed(inst.RA, inst.RB);
        f.LocalGet(ea);
        f.I32Const(PowerPC::BAT_INDEX_SHIFT);
        f.Emit(Op::I32ShrU);
        f.I32Const(2);
        f.Emit(Op::I32Shl);
        f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
        f.Emit(Op::I32Eqz);
        f.IfUnlikely();
        EmitInterpreterCall(op);
        f.End();
      });
      return true;
    }
    case 54:  // dcbst: nothing to do without data cache emulation when the address is mapped
    {
      if (!c.page_mappings)
        return false;
      ComputeEAIndexed(inst.RA, inst.RB);
      f.LocalGet(ea);
      f.I32Const(PowerPC::BAT_INDEX_SHIFT);
      f.Emit(Op::I32ShrU);
      f.I32Const(2);
      f.Emit(Op::I32Shl);
      f.Load(Op::I32Load, Ptr(c.page_mappings), 2);
      f.Emit(Op::I32Eqz);
      f.IfUnlikely();
      EmitInterpreterCall(op);
      f.End();
      return true;
    }
    case 339:  // mfspr
    case 467:  // mtspr
    {
      const u32 index = ((inst.SPR & 0x1F) << 5) + ((inst.SPR >> 5) & 0x1F);
      const bool is_read = inst.SUBOP10 == 339;
      if (index == SPR_XER)
      {
        if (is_read)
          EmitMfXer(inst.RD);
        else
          EmitMtXer(inst.RD);
        return true;
      }
      if (index == SPR_HID0 && !is_read)
      {
        // A plain write unless it sets ICFI (instruction cache flash invalidate).
        UReg_HID0 icfi{};
        icfi.ICFI = 1;
        SupervisorOnly(op, [&] {
          LoadGpr(inst.RD);
          f.I32Const(icfi.Hex);
          f.Emit(Op::I32And);
          f.IfUnlikely();
          EmitInterpreterCall(op);
          f.Else();
          f.StoreAbs32Begin();
          LoadGpr(inst.RD);
          f.StoreAbs32End(&ppc.spr[index]);
          f.End();
        });
        return true;
      }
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
    case 11:  // mulhwux
    case 75:  // mulhwx
    {
      const bool is_signed = (inst.SUBOP10 & 0x1FF) == 75;
      LoadGpr(inst.RA);
      f.Emit(is_signed ? Op::I64ExtendI32S : Op::I64ExtendI32U);
      LoadGpr(inst.RB);
      f.Emit(is_signed ? Op::I64ExtendI32S : Op::I64ExtendI32U);
      f.Emit(Op::I64Mul);
      f.I64Const(32);
      f.Emit(Op::I64ShrU);
      f.Emit(Op::I32WrapI64);
      f.LocalSet(value);
      WriteResult(inst.RD, inst.Rc);
      return true;
    }
    case 459:  // divwux: rB == 0 gives 0
    case 491:  // divwx: rB == 0 or 0x80000000 / -1 give rA < 0 ? -1 : 0
    {
      const bool is_signed = (inst.SUBOP10 & 0x1FF) == 491;
      LoadGpr(inst.RA);
      f.LocalSet(a);
      LoadGpr(inst.RB);
      f.LocalTee(b);
      f.Emit(Op::I32Eqz);
      if (is_signed)
      {
        f.LocalGet(a);
        f.I32Const(static_cast<s32>(0x8000'0000));
        f.Emit(Op::I32Eq);
        f.LocalGet(b);
        f.I32Const(-1);
        f.Emit(Op::I32Eq);
        f.Emit(Op::I32And);
        f.Emit(Op::I32Or);
      }
      f.IfUnlikely();
      if (is_signed)
      {
        f.LocalGet(a);
        f.I32Const(31);
        f.Emit(Op::I32ShrS);
      }
      else
      {
        f.I32Const(0);
      }
      f.LocalSet(value);
      f.Else();
      f.LocalGet(a);
      f.LocalGet(b);
      f.Emit(is_signed ? Op::I32DivS : Op::I32DivU);
      f.LocalSet(value);
      f.End();
      WriteResult(inst.RD, inst.Rc);
      return true;
    }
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

  // The next instruction after code_buffer[index] that gets compiled (not skipped), or nullptr.
  static const PPCAnalyst::CodeOp* NextCompiledOp(const PPCAnalyst::CodeBuffer& code_buffer,
                                                  u32 num_instructions, u32 index)
  {
    for (u32 i = index + 1; i < num_instructions; i++)
    {
      if (!code_buffer[i].skip)
        return &code_buffer[i];
    }
    return nullptr;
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
  // Size of the function Compile made.
  u32 CodeSize() const { return static_cast<u32>(f.GetCode().size()); }

  // Adds the function Compile made to the batch, and returns the function pointer it gets when
  // the batch's module is installed.
  // The blocks of the region that only a loop's first block reaches (see FindLoops): the
  // function can't start at those.
  const std::vector<bool>& LoopInterior() const { return loop_interior; }
  // Whether the function can start at other blocks (see Compile).
  bool HasEntryCheck() const { return entry_check; }

  // The function of a block inside a region compiled earlier: starts that region's function at
  // the block (see JitWasm::RegionEntry).
  void CompileEntryStub(u32 address, u32 region_function, u32 index, u32* runs)
  {
    region_entry = address;
    // Warm-up and first calls elsewhere must not run anything (see Compile).
    f.Block();
    f.GlobalGet(0);
    f.Unlikely();
    f.BrIf(0);
    if (StubRuns() != 0)
    {
      f.StoreAbs32Begin();
      f.LoadAbs32(runs);
      f.I32Const(1);
      f.Emit(Op::I32Add);
      f.LocalTee(entry);
      f.StoreAbs32End(runs);
      f.LocalGet(entry);
      f.I32Const(StubRuns());
      f.Emit(Op::I32Eq);
      f.IfUnlikely();
      f.I32Const(Ptr(c.jit));
      f.I32Const(address);
      f.Call(Import(FunctionPtr(&HelperPromoteStub), type_ii));
      f.End();
    }
    f.I32Const(PackRegionEntry(region_function, index));
    f.I32Const(region_function);
    f.ReturnCallIndirect(type_function);
    f.End();
    f.Return();
  }

  u32 Commit()
  {
    const u32 function = dolphin_jit_wasm_reserve();
    m_batch.functions.push_back({std::move(f), type_function, function, region_entry});
    return function;
  }

  // Emits one block of the region (see Compile).
  void CompileBlock(const PPCAnalyst::CodeBuffer& code_buffer, u32 num_instructions, bool broken,
                    u32 block_start, u32 next_pc, u32 index_base,
                    const std::function<bool(const PPCAnalyst::CodeOp&)>& should_check_fp_exceptions)
  {
    UReg_MSR fp_mask{};
    fp_mask.FP = 1;
    downcount = 0;
    num_load_stores = 0;
    num_fp = 0;
    batching = false;

    // Every instruction has to be safe to re-run in the Interpreter for the block to use the
    // replay path (see BatchSafeOp); the emitters check `batching` once it's on.
    // Region functions share the block_slow local and dispatch across sub-blocks; the replay
    // path is not proven there yet (it faults on long runs), so batch only plain blocks unless
    // DOLPHIN_JITWASM_BATCH_REGIONS overrides it for debugging.
    if (FPBatchingEnabled() && (!region || BatchRegionsAllowed()))
    {
      const bool memory = c.page_mappings != nullptr;
      for (u32 i = 0; i < num_instructions; i++)
      {
        if (!BatchSafeOp(code_buffer[i], memory))
        {
          batching = false;
          break;
        }
        batching = true;
      }
    }

    // Batching (see WASM_BATCHING_DESIGN.md): clear the block's slow flag (region blocks share
    // the locals; an earlier block may have marked).
    f.I32Const(0);
    f.LocalSet(block_slow);

    BlockCounter* counter = nullptr;
    if (ProfileBlocks())
    {
      counter = s_block_counters.emplace_back(std::make_unique<BlockCounter>()).get();
      counter->address = block_start;
      counter->region = region_entry;
      counter->num_instructions = num_instructions;
      f.I32Const(0);
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&counter->count), 3);
      f.I64Const(1);
      f.Emit(Op::I64Add);
      f.Store(Op::I64Store, Ptr(&counter->count), 3);
    }
    if (CountInstructions())
    {
      f.I32Const(0);
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&s_executed_instructions), 3);
      f.I64Const(num_instructions);
      f.Emit(Op::I64Add);
      f.Store(Op::I64Store, Ptr(&s_executed_instructions), 3);
      f.I32Const(0);
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&s_executed_blocks), 3);
      f.I64Const(1);
      f.Emit(Op::I64Add);
      f.Store(Op::I64Store, Ptr(&s_executed_blocks), 3);
    }

    bool first_fp_instruction_found = false;
    bool ended = false;
    const PPCAnalyst::CodeOp* last_branch = nullptr;
    ps_single_lanes = {};
    cached_page_ra = -1;
    size_t stats_mark = f.GetCode().size();
    const char* stats_name = "(block start)";
    for (u32 i = 0; i < num_instructions && !ended; i++)
    {
      const PPCAnalyst::CodeOp& op = code_buffer[i];
      if (StatsMode())
      {
        CountOpBytes(stats_name, f.GetCode().size() - stats_mark);
        stats_mark = f.GetCode().size();
        stats_name = op.skip ? "(skipped)" : op.opinfo->opname;
      }
      if (i > 0)
        UpdateSingleLanes(code_buffer[i - 1]);
      if (VerifyMode())
      {
        // Every instruction the Interpreter would run, skipped ones too (see VerifyMode).
        f.StoreAbs32Begin();
        f.LoadAbs32(&s_verify_count);
        f.I32Const(1);
        f.Emit(Op::I32Add);
        f.StoreAbs32End(&s_verify_count);
      }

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
        f.IfUnlikely();
        f.StoreAbs32Begin();
        f.LoadAbs32(&ppc.Exceptions);
        f.I32Const(EXCEPTION_FPU_UNAVAILABLE);
        f.Emit(Op::I32Or);
        f.StoreAbs32End(&ppc.Exceptions);
        CheckExceptionsAndReturn(op.address);
        f.End();
        first_fp_instruction_found = true;
      }

      current_index = index_base + i;

      // Inline branches leave the block themselves.
      if (op.canEndBlock && op.opinfo->type == OpType::Branch)
      {
        bool unconditional = false;
        const PPCAnalyst::CodeOp* next = NextCompiledOp(code_buffer, num_instructions, i);
        if (EmitBranch(op, block_start, next ? std::optional<u32>(next->address) : std::nullopt,
                       unconditional))
        {
          if (WantListing())
          {
            listing += ' ';
            listing += PPCTables::GetInstructionName(op.inst, op.address);
          }
          last_branch = &op;
          if (unconditional)
            ended = true;
          continue;
        }
      }

      // rfi: usually returns from an exception handler or switches threads.
      if (op.inst.OPCD == 19 && op.inst.SUBOP10 == 50)
      {
        EmitRfi(op);
        if (WantListing())
          listing += " rfi";
        ended = true;
        continue;
      }

      // mtmsr: usually just enables or disables interrupts.
      if (op.inst.OPCD == 31 && op.inst.SUBOP10 == 146)
      {
        EmitMtmsr(op);
        if (WantListing())
          listing += " mtmsr";
        ended = true;
        continue;
      }

      if (op.canEndBlock)
      {
        StoreConst(&ppc.pc, op.address);
        StoreConst(&ppc.npc, op.address + 4);
      }

      current_address = op.address;
      exceptions_checked = false;
      op_may_go_slow = false;
      keep_cached_page = false;
      cur_code = code_buffer.data();
      cur_index = i;
      cur_count = num_instructions;
      const bool inlined = EmitInline(op);
      // Only loads, stores and plain integer instructions with an immediate (which have no
      // other paths and call nothing) keep the page entry, unless they write the base register.
      if (!keep_cached_page)
      {
        const bool plain = inlined && IsPlainImmediateOp(op.inst);
        if (!plain || (cached_page_ra >= 0 && op.regsOut[cached_page_ra]))
          cached_page_ra = -1;
      }
      if (!inlined)
      {
        if (batching)
          MarkBlockSlow();
        else
          EmitInterpreterCall(op);
      }
      // Batching: the op's fast path bailed - run it in the Interpreter and leave through it.
      if (batching && op_may_go_slow)
      {
        EmitDirtyCheck(op);
      }
      if (WantListing())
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
        f.IfUnlikely();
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
          if (const std::optional<u32> target = FixedBranchTarget(op))
            EndBlockTo(*target);
          else
            EndBlockFromNpc();
          f.End();
          last_branch = &op;
        }
        else
        {
          // Other block-ending instructions (rfi, sc, mtmsr...) can change anything.
          EndBlockFromNpc();
          ended = true;
        }
      }
    }

    if (StatsMode())
    {
      CountOpBytes(stats_name, f.GetCode().size() - stats_mark);
      stats_mark = f.GetCode().size();
    }
    if (!ended)
    {
      // The block runs on into the next instruction: after the last one, or after a branch that
      // wasn't taken.
      if (broken)
        EndBlockTo(next_pc);
      else if (last_branch && last_branch == LastCompiledOp(code_buffer, num_instructions))
        EndBlockTo(last_branch->address + 4);
      else
        EndBlockFromNpc();
    }
    if (StatsMode())
      CountOpBytes("(block end)", f.GetCode().size() - stats_mark);
    if (counter)
      counter->listing = listing;
  }

  using SubBlock = JitWasm::RegionBlock;

  // Set when a region wrote a register that the analyzer didn't list as an output: compile it
  // again with `conservative_writes`.
  bool NeedsConservativeWrites() const { return unexpected_write; }

  // Compiles a region: the first block, where the function is entered, and other blocks it
  // branches to with fixed targets (see JitWasm::GatherRegion). They share one function and its
  // register locals: a loop around a br_table on local region_index picks the block, and exits
  // to a block of the region jump there while downcount is positive (EndBlockTo).
  // `blocks` are in address order, and the function is entered at blocks[entry_index].
  // `exit_cache_storage` has room for `max_caches` inline caches of dynamic exits.
  void Compile(const std::vector<SubBlock>& blocks, u32 entry_index,
              UGeckoInstruction* instruction_storage, u32* link_slot_storage,
              u32* exit_cache_storage, u32 max_caches,
              const std::function<bool(const PPCAnalyst::CodeOp&)>& should_check_fp_exceptions,
              bool conservative_writes, const std::vector<bool>& return_points)
  {
    instructions = instruction_storage;
    link_slots = link_slot_storage;
    exit_caches = exit_cache_storage;
    max_exit_caches = max_caches;
    region_entry = blocks[entry_index].start;
    region_entry_index = entry_index;
    region = blocks.size() > 1;

    // Cache every GPR and CR field the region uses in a local, loaded here. In a region, the
    // registers written are known up front: an Interpreter call in one block must see what
    // another block (run before it, but compiled after it) left in the locals.
    BitSet32 out_gprs;
    BitSet8 out_crs;
    for (const SubBlock& block : blocks)
    {
      region_starts.push_back(block.start);
      for (u32 i = 0; i < block.num_instructions; i++)
      {
        const PPCAnalyst::CodeOp& op = (*block.code_buffer)[i];
        if (op.skip)
          continue;
        cached_gprs |= op.regsIn | op.regsOut;
        cached_crs |= op.crIn | op.crOut;
        out_gprs |= op.regsOut;
        out_crs |= op.crOut;
        if (op.inst.OPCD == 46 || op.inst.OPCD == 47)  // lmw, stmw
        {
          for (u32 r = op.inst.RD; r < 32; r++)
          {
            cached_gprs[r] = true;
            if (op.inst.OPCD == 46)
              out_gprs[r] = true;
          }
        }
      }
    }
    if (region)
    {
      written_gprs = conservative_writes ? cached_gprs : out_gprs;
      written_crs = conservative_writes ? cached_crs : out_crs;
    }
    // Warm-up (see WarmUpCalls): with the imported global "w" set, go straight to the return
    // after all the function's code.
    f.Block();
    f.GlobalGet(0);
    f.Unlikely();
    f.BrIf(0);

    for (const int r : cached_gprs)
    {
      gpr_locals[r] = f.AddLocal(ValType::I32);
      f.LoadAbs32(&ppc.gpr[r]);
      f.LocalSet(gpr_locals[r]);
    }
    for (const int field : cached_crs)
    {
      cr_locals[field] = f.AddLocal(ValType::I64);
      f.I32Const(0);
      f.Load(Op::I64Load, Ptr(&ppc.cr.fields[field]), 3);
      f.LocalSet(cr_locals[field]);
    }

    // Every exit branches out of this block to the exit code (ExitBlock).
    f.Block();
    exit_depth = f.Depth();
    // Exits to a linked block test the link where they are and branch out of this one to a tail
    // that writes the registers back and calls the function in exit_fn: one value passed along
    // instead of the five locals the exit code tests (kind, cycles, slot, cache, target).
    exit_tails = UseExitTails() && c.fast_block_map && !c.perfmon;
    if (exit_tails)
    {
      f.Block();
      call_depth = f.Depth();
    }

    const u32 num_blocks = static_cast<u32>(blocks.size());
    if (region)
    {
      region_index = f.AddLocal(ValType::I32);
      // $DOLPHIN_JITWASM_ENTRY_CHECK_CALLS: only regions that a call returns into can start
      // elsewhere. Few blocks get stubs then (370 against 2070) and the code is no smaller.
      static const bool calls_only = std::getenv("DOLPHIN_JITWASM_ENTRY_CHECK_CALLS") != nullptr;
      for (u32 k = 0; k < num_blocks; k++)
      {
        entry_check = entry_check ||
                      (UseMultiEntry() && (!calls_only || (k != entry_index && return_points[k])));
      }
      if (entry_check)
      {
        // The parameter says where to start: 0 is the entry block (see REGION_ENTRY_SHIFT).
        f.LocalGet(0);
        f.I32Const(REGION_ENTRY_SHIFT);
        f.Emit(Op::I32ShrU);
        f.LocalSet(region_index);
      }
      else if (RegionIndexOf(entry_index) != 0)
      {
        f.I32Const(entry_index);
        f.LocalSet(region_index);
      }
      f.Loop();
      dispatch_depth = f.Depth();
      FindLoops(blocks, entry_index);
      std::vector<u32> depths(num_blocks);
      label_depths.resize(num_blocks);
      // Labels for the blocks outside loops (see FindLoops): the innermost (opened last) ends
      // right before block 0's code. A loop's other blocks get theirs inside the loop.
      std::vector<u32> outer;
      for (u32 k = 0; k < num_blocks; k++)
      {
        if (!loop_interior[k])
          outer.push_back(k);
      }
      for (u32 j = 0; j < outer.size(); j++)
      {
        f.Block();
        label_depths[outer[outer.size() - 1 - j]] = f.Depth();
        depths[outer[j]] = j;
      }
      for (u32 k = 0; k < num_blocks; k++)
      {
        // Never a br_table target (see FindLoops); the header's label as a placeholder.
        if (loop_interior[k])
          depths[k] = depths[loop_header[k]];
      }
      // Entering the function goes to the entry block: a compare and a branch instead of the
      // br_table's bounds check and indirect jump. Loops back to other blocks take the table.
      f.LocalGet(region_index);
      if (RegionIndexOf(entry_index) != 0)
      {
        f.I32Const(entry_index);
        f.Emit(Op::I32Eq);
      }
      else
      {
        f.Emit(Op::I32Eqz);
      }
      f.BrIf(f.Depth() - label_depths[entry_index]);
      if (UseMultiEntry())
        depths.insert(depths.begin(), depths[entry_index]);
      f.LocalGet(region_index);
      f.BrTable(depths, 0);
    }

    u32 index_base = 0;
    for (u32 k = 0; k < num_blocks; k++)
    {
      if (region)
        f.End();
      if (region && loop_end[k] != 0)
      {
        // A loop's first block: the loop, then labels for its other blocks.
        f.Loop();
        current_loop_depth = f.Depth();
        current_loop_header = k;
        current_loop_end = loop_end[k];
        for (u32 b = loop_end[k]; b > k; b--)
        {
          f.Block();
          label_depths[b] = f.Depth();
        }
        // The loop's other blocks aren't targets of the br_table (it sends them here). The ones
        // calls return to can still be where the function starts (see JitWasm::RegionEntry):
        // on from here to those. region_index names one of them only then.
        bool entered = false;
        for (u32 b = k + 1; b <= loop_end[k]; b++)
          entered = entered || return_points[b];
        if (entry_check && entered)
        {
          const u32 count = loop_end[k] - k;
          f.LocalGet(region_index);
          f.I32Const(k + 2);
          f.Emit(Op::I32Sub);
          f.I32Const(count);
          f.Emit(Op::I32LtU);
          f.IfUnlikely();
          f.LocalGet(region_index);
          f.I32Const(k + 2);
          f.Emit(Op::I32Sub);
          f.I32Const(RegionIndexOf(k));
          f.LocalSet(region_index);
          std::vector<u32> labels(count);
          for (u32 b = k + 1; b <= loop_end[k]; b++)
            labels[b - k - 1] = f.Depth() - label_depths[b];
          f.BrTable(labels, 0);
          f.End();
        }
      }
      const SubBlock& block = blocks[k];
      current_block = k;
      listing.clear();
      // A block that branches back to its own start (copy loops, cache flushes) is a loop of its
      // own: see EndBlockTo.
      self_loop = false;
      if (region)
      {
        for (u32 i = 0; i < block.num_instructions; i++)
        {
          const PPCAnalyst::CodeOp& op = (*block.code_buffer)[i];
          if (!op.skip && (op.inst.OPCD == 16 || op.inst.OPCD == 18) &&
              FixedBranchTarget(op) == block.start)
          {
            self_loop = true;
            break;
          }
        }
      }
      if (self_loop)
      {
        f.Loop();
        self_loop_depth = f.Depth();
        if (UseBulkLoops())
          EmitBulkCacheLoop(block);
      }
      CompileBlock(*block.code_buffer, block.num_instructions, block.broken, block.start,
                   block.next_pc, index_base, should_check_fp_exceptions);
      if (self_loop)
        f.End();
      self_loop = false;
      if (region && current_loop_end == k && current_loop_depth != 0)
      {
        f.End();
        current_loop_depth = 0;
        current_loop_end = 0;
      }
      index_base += block.num_instructions;
      if (std::FILE* dump = GetDumpFile())
      {
        fmt::print(dump, "{}{:08x} n={}:{}\n", k == entry_index ? "" : "  + ", block.start,
                   block.num_instructions, listing);
        std::fflush(dump);
      }
    }
    if (region)
      f.End();
    if (exit_tails)
    {
      // Every block ends with an exit.
      f.Emit(Op::Unreachable);
      f.End();
      FlushGprs(written_gprs);
      FlushCRs(written_crs);
      CountExit(0);
      TailCall(exit_fn);
    }
    f.End();
    EmitExitCode();
    // Warm-up calls land here, after all the function's code.
    f.End();
    f.Return();
  }

private:
  const Context& c;
  PowerPC::PowerPCState& ppc;

  // The module's types and imports are the batch's: every function of it uses the same indices.
  JitWasm::ModuleBatch& m_batch;
  ModuleBuilder& module;
  FunctionBody f{UseMultiEntry() ? 1u : 0u};
  std::vector<u32>& imports;
  // type_function: the type of generated functions (see REGION_ENTRY_SHIFT).
  u32 type_v, type_function, type_i, type_ii, type_ii_i, type_iii, type_iiii, type_iiii_i;
  // Scratch locals.
  u32 ea, value, entry, page_entry, page_index, a, b, cr;
  // Floating point scratch locals: i64 bit patterns and f64 operands / results.
  u32 bits0, bits1, fa, fb, fc, fr0, fr1;
  u32 va, vb, vc, vr;
  // Slow-path condition accumulated over several results.
  u32 slow;
  // Batching (see BatchSafeOp): set once a fast path in this block had to fall back, and then the
  // rest of the block runs through the Interpreter (EmitReplay) instead of leaving the block.
  u32 block_slow = 0;
  bool batching = false;
  u32 type_i_l, type_l_i, type_lli;

  // Cached GPRs (see LoadGpr), their locals, and the ones the block may write.
  BitSet32 cached_gprs;
  BitSet32 written_gprs;
  std::array<u32, 32> gpr_locals{};
  // The same for CR fields.
  BitSet8 cached_crs;
  BitSet8 written_crs;
  std::array<u32, 8> cr_locals{};

  // How the block is left (ExitBlock): the exit code's depth, and locals for the ExitKind and the
  // cycles to take off downcount.
  u32 exit_depth = 0;
  u32 exit_kind = 0;
  u32 exit_cycles = 0;
  u32 exit_downcount = 0;
  // Locals: the link slot of the exit taken (or 0), and the address to continue at.
  u32 exit_link_slot = 0;
  // Local: the inline cache of a dynamic exit (4 words: target, function, generation, feature
  // flags), or 0.
  u32 exit_cache = 0;
  // Inline cache storage (4 words per dynamic exit) and how many are used / available.
  u32* exit_caches = nullptr;
  u32 num_exit_caches = 0;
  u32 max_exit_caches = 0;
  u32 exit_target = 0;
  // Exit tails (see Compile): the block exits branch out of to call the function in exit_fn,
  // after writing the registers back. 0 without them.
  u32 call_depth = 0;
  u32 exit_fn = 0;
  bool exit_tails = false;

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

  // Regions (see Compile): the blocks' start addresses, the local with the block to run, and the
  // depth of the dispatch loop.
  bool region = false;
  bool entry_check = false;
  u32 region_entry_index = 0;
  std::vector<u32> region_starts;
  u32 region_entry = 0;
  u32 region_index = 0;
  u32 dispatch_depth = 0;
  // Loops of the region (FindLoops): for each block, the last block of the loop it starts (0 if
  // none), whether it is inside a loop but not its first block, and that first block. While a
  // loop's blocks are compiled, the depth of its wasm loop (0 otherwise), its first and last.
  std::vector<u32> loop_end, loop_header;
  std::vector<bool> loop_interior;
  u32 current_loop_depth = 0, current_loop_header = 0, current_loop_end = 0;

  // Region loops: the blocks of a region all share one wasm loop (the br_table dispatch), whose
  // header merges every cached register; a guest loop goes around it on every iteration. Blocks
  // i..j (consecutive in the region's order) that only enter from outside at i, and only branch
  // back to i, get a wasm loop of their own: their back edges go there, and V8 only merges what
  // the loop changes. Branch targets are taken from the code the way CompileBlock ends blocks
  // (EndBlockTo): fixed branch targets, mtmsr's next instruction, next_pc, the instruction after
  // the last one.
  template <typename Blocks>
  void FindLoops(const Blocks& blocks, u32 entry_index)
  {
    const u32 n = static_cast<u32>(blocks.size());
    loop_end.assign(n, 0);
    loop_header.assign(n, 0);
    loop_interior.assign(n, false);
    if (!UseRegionLoops())
      return;
    const auto index_of = [&](u32 address) -> std::optional<u32> {
      const auto it = std::find(region_starts.begin(), region_starts.end(), address);
      if (it == region_starts.end())
        return std::nullopt;
      return static_cast<u32>(it - region_starts.begin());
    };
    std::vector<std::vector<u32>> targets(n);
    for (u32 k = 0; k < n; k++)
    {
      const PPCAnalyst::CodeBuffer& code = *blocks[k].code_buffer;
      const auto add = [&](u32 address) {
        if (const auto t = index_of(address))
          targets[k].push_back(*t);
      };
      const PPCAnalyst::CodeOp* last = nullptr;
      for (u32 i = 0; i < blocks[k].num_instructions; i++)
      {
        const PPCAnalyst::CodeOp& op = code[i];
        if (op.skip)
          continue;
        last = &op;
        if (op.inst.OPCD == 16 || op.inst.OPCD == 18)
          add(*FixedBranchTarget(op));
        if (op.inst.OPCD == 31 && op.inst.SUBOP10 == 146)
          add(op.address + 4);
      }
      add(blocks[k].next_pc);
      if (last)
        add(last->address + 4);
    }
    // Candidates: back edges j -> i (i < j), smallest first.
    std::vector<std::pair<u32, u32>> candidates;
    for (u32 j = 0; j < n; j++)
    {
      for (const u32 i : targets[j])
      {
        if (i < j)
          candidates.emplace_back(i, j);
      }
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& x, const auto& y) {
      return x.second - x.first < y.second - y.first;
    });
    std::vector<bool> used(n, false);
    for (const auto& [i, j] : candidates)
    {
      bool ok = !(entry_index > i && entry_index <= j);
      for (u32 b = i; ok && b <= j; b++)
        ok = !used[b];
      for (u32 b = 0; ok && b < n; b++)
      {
        for (const u32 t : targets[b])
        {
          const bool inside_b = b >= i && b <= j;
          if (!inside_b && t > i && t <= j)
            ok = false;  // entered from outside, not at i
          if (inside_b && t >= i && t <= j && t < b && t != i)
            ok = false;  // a back edge to another of its blocks
        }
      }
      if (!ok)
        continue;
      loop_end[i] = j;
      for (u32 b = i; b <= j; b++)
      {
        used[b] = true;
        loop_header[b] = i;
        if (b != i)
          loop_interior[b] = true;
      }
    }
  }

  // Whether the block being compiled is a loop of its own, and the depth of that loop.
  bool self_loop = false;
  u32 self_loop_depth = 0;
  // The depth of each block's label (code after it runs that block), and the block being compiled.
  std::vector<u32> label_depths;
  u32 current_block = 0;
  bool unexpected_write = false;

  u32 downcount = 0;
  u32 num_load_stores = 0;
  u32 num_fp = 0;
};

// ---- Verification against the Interpreter ($DOLPHIN_JITWASM_VERIFY) ----------------------------
//
// The dispatcher's call of a compiled function (RunWasmBlock) runs VerifyCall instead: it saves
// the PowerPC state, runs the function (which counts the guest instructions it runs and journals
// its stores to guest memory), undoes the stores and restores the state, runs the Interpreter for
// as many instructions, and compares registers and every byte either side wrote. The
// Interpreter's result is kept, so a difference doesn't spread. Calls that touched hardware
// (MMIO, the EFB, the gather pipe) can't be run twice and keep the function's result.
// Sampling: the first 64 calls of each function, then 1 in 32 ($DOLPHIN_JITWASM_VERIFY_ALL checks
// every call). The first difference is dumped in full and ends the program with exit code 3
// ($DOLPHIN_JITWASM_VERIFY_CONTINUE goes on, reporting up to 100).

struct VerifyStats
{
  u64 calls = 0;
  u64 checked = 0;
  u64 hardware = 0;
  u64 time_reads = 0;
  u64 instructions = 0;
  u64 mismatching_calls = 0;
};
VerifyStats s_verify_stats;

// The part of PowerPCState that instructions change (not the TLB or the caches).
constexpr size_t VERIFY_STATE_SIZE = offsetof(PowerPC::PowerPCState, tlb);

void ReportVerifyStats(bool force)
{
  static auto last = std::chrono::steady_clock::now();
  const auto now = std::chrono::steady_clock::now();
  if (!force && now - last < std::chrono::seconds(5))
    return;
  last = now;
  const VerifyStats& v = s_verify_stats;
  std::fprintf(stdout,
               "[verify] %llu calls, %llu checked (%llu instructions), %llu touched hardware, "
               "%llu read the time, %llu with differences\n",
               static_cast<unsigned long long>(v.calls), static_cast<unsigned long long>(v.checked),
               static_cast<unsigned long long>(v.instructions),
               static_cast<unsigned long long>(v.hardware),
               static_cast<unsigned long long>(v.time_reads),
               static_cast<unsigned long long>(v.mismatching_calls));
}

void VerifyCall(void (*function)())
{
  static const bool every_call = std::getenv("DOLPHIN_JITWASM_VERIFY_ALL") != nullptr;
  static const bool keep_going = std::getenv("DOLPHIN_JITWASM_VERIFY_CONTINUE") != nullptr;
  static std::unordered_map<void (*)(), u32> calls_of;
  s_verify_stats.calls++;
  if (JitWasmVerify::g_failed)
  {
    // Emulation is stopping after a difference.
    function();
    return;
  }
  u32& calls = calls_of[function];
  const bool sample = every_call || calls < 64 || (calls - 64) % 32 == 0;
  calls++;
  if (!sample)
  {
    function();
    return;
  }
  ReportVerifyStats(false);

  Core::System& system = Core::System::GetInstance();
  PowerPC::PowerPCState& ppc = system.GetPPCState();
  alignas(16) static u8 before[VERIFY_STATE_SIZE];
  alignas(16) static u8 after_jit[VERIFY_STATE_SIZE];
  std::memcpy(before, static_cast<const void*>(&ppc), VERIFY_STATE_SIZE);

  // The function.
  s_verify_journal.clear();
  s_verify_hardware = false;
  s_verify_count = 0;
  JitWasmVerify::g_journaling = true;
  function();
  JitWasmVerify::g_journaling = false;
  const u32 count = s_verify_count;
  if (s_verify_hardware || count == 0)
  {
    s_verify_stats.hardware++;
    return;
  }
  std::memcpy(after_jit, static_cast<const void*>(&ppc), VERIFY_STATE_SIZE);
  const auto& jit = *reinterpret_cast<const PowerPC::PowerPCState*>(after_jit);
  const auto& start = *reinterpret_cast<const PowerPC::PowerPCState*>(before);

  // What it wrote, then undone (in reverse, so the oldest contents win).
  std::vector<VerifyWrite> jit_journal = std::move(s_verify_journal);
  std::unordered_map<const u8*, u8> jit_bytes, start_bytes;
  for (const VerifyWrite& w : jit_journal)
  {
    for (u32 k = 0; k < w.size; k++)
      jit_bytes[w.host + k] = w.host[k];
  }
  for (auto it = jit_journal.rbegin(); it != jit_journal.rend(); ++it)
  {
    std::memcpy(it->host, it->old.data(), it->size);
    for (u32 k = 0; k < it->size; k++)
      start_bytes[it->host + k] = it->old[k];
  }
  std::memcpy(static_cast<void*>(&ppc), before, VERIFY_STATE_SIZE);

  // The Interpreter, for as many instructions.
  s_verify_journal.clear();
  s_verify_hardware = false;
  JitWasmVerify::g_journaling = true;
  Interpreter& interpreter = system.GetInterpreter();
  // The instructions run, for the report (the last TRAIL of them).
  constexpr u32 TRAIL = 1024;
  static std::array<std::pair<u32, u32>, TRAIL> trail{};
  // Whether the time base or the decrementer was read or written: generated code advances
  // downcount at block boundaries inside a function, the replay doesn't, so those differ.
  bool reads_time = false;
  {
    const Core::CPUThreadGuard guard(system);
    for (u32 i = 0; i < count; i++)
    {
      const u32 hex = PowerPC::MMU::HostRead<u32>(guard, ppc.pc);
      trail[i % TRAIL] = {ppc.pc, hex};
      const UGeckoInstruction inst{hex};
      if (inst.OPCD == 31 && (inst.SUBOP10 == 371 || inst.SUBOP10 == 339 || inst.SUBOP10 == 467))
      {
        // mftb, mfspr, mtspr
        const u32 spr = (inst.SPRU << 5) | (inst.SPRL & 0x1F);
        if (inst.SUBOP10 == 371 || spr == SPR_DEC || spr == SPR_TL || spr == SPR_TU ||
            spr == SPR_TL_W || spr == SPR_TU_W)
        {
          reads_time = true;
        }
      }
      interpreter.SingleStepInner();
    }
  }
  JitWasmVerify::g_journaling = false;
  const bool interpreter_hardware = s_verify_hardware;
  for (const VerifyWrite& w : s_verify_journal)
  {
    for (u32 k = 0; k < w.size; k++)
      start_bytes.emplace(w.host + k, w.old[k]);
  }
  // Timing stays the function's (the Interpreter's steps don't count cycles here).
  ppc.downcount = jit.downcount;

  if (reads_time)
  {
    // Keep the function's result: undo the Interpreter's writes, redo the function's.
    for (auto it = s_verify_journal.rbegin(); it != s_verify_journal.rend(); ++it)
      std::memcpy(it->host, it->old.data(), it->size);
    for (const auto& [host, value] : jit_bytes)
      *const_cast<u8*>(host) = value;
    std::memcpy(static_cast<void*>(&ppc), after_jit, VERIFY_STATE_SIZE);
    s_verify_stats.time_reads++;
    return;
  }

  s_verify_stats.checked++;
  s_verify_stats.instructions += count;

  std::vector<std::string> differences;
  const auto check = [&](const std::string& name, u64 jit_value, u64 interpreter_value) {
    if (jit_value != interpreter_value)
    {
      differences.push_back(fmt::format("{}: JIT {:08x}, Interpreter {:08x}", name, jit_value,
                                        interpreter_value));
    }
  };
  check("pc", jit.pc, ppc.pc);
  for (u32 r = 0; r < 32; r++)
    check(fmt::format("r{}", r), jit.gpr[r], ppc.gpr[r]);
  for (u32 r = 0; r < 32; r++)
  {
    check(fmt::format("f{}.ps0", r), jit.ps[r].PS0AsU64(), ppc.ps[r].PS0AsU64());
    check(fmt::format("f{}.ps1", r), jit.ps[r].PS1AsU64(), ppc.ps[r].PS1AsU64());
  }
  check("cr", jit.cr.Get(), ppc.cr.Get());
  check("msr", jit.msr.Hex, ppc.msr.Hex);
  // Rounding mode, NI and the exception enables: the JIT's fast paths don't set FPSCR's status
  // bits (FPRF, FI, FR, sticky exceptions), like Dolphin's other JITs.
  check("fpscr control", jit.fpscr.Hex & 0xFF, ppc.fpscr.Hex & 0xFF);
  check("xer", jit.GetXER().Hex, ppc.GetXER().Hex);
  check("exceptions", jit.Exceptions, ppc.Exceptions);
  check("reserve", jit.reserve ? jit.reserve_address : 1, ppc.reserve ? ppc.reserve_address : 1);
  check("feature flags", static_cast<u32>(jit.feature_flags),
        static_cast<u32>(ppc.feature_flags));
  for (u32 i = 0; i < 16; i++)
    check(fmt::format("sr{}", i), jit.sr[i], ppc.sr[i]);
  for (u32 i = 0; i < 1024; i++)
  {
    // Time and performance counters change with timing, and XER is checked above.
    if (i == SPR_XER || i == SPR_DEC || i == SPR_TL || i == SPR_TU || i == SPR_TL_W ||
        i == SPR_TU_W || i == SPR_PMC1 || i == SPR_PMC2 || i == SPR_PMC3 || i == SPR_PMC4 ||
        i == SPR_SIA)
    {
      continue;
    }
    check(fmt::format("spr{}", i), jit.spr[i], ppc.spr[i]);
  }
  std::unordered_map<const u8*, u8> all = start_bytes;
  for (const auto& [host, value] : jit_bytes)
    all.emplace(host, value);
  u32 memory_differences = 0;
  Memory::MemoryManager& memory = system.GetMemory();
  for (const auto& [host, unused] : all)
  {
    const auto jit_it = jit_bytes.find(host);
    const u8 jit_value = jit_it != jit_bytes.end() ? jit_it->second : start_bytes.at(host);
    if (jit_value != *host && memory_differences++ < 64)
    {
      // As a physical address where it's RAM.
      std::string where = fmt::format("host {:08x}", reinterpret_cast<uintptr_t>(host));
      if (host >= memory.GetRAM() && host < memory.GetRAM() + memory.GetRamSizeReal())
        where = fmt::format("physical {:08x}", host - memory.GetRAM());
      else if (memory.GetEXRAM() && host >= memory.GetEXRAM() &&
               host < memory.GetEXRAM() + memory.GetExRamSizeReal())
        where = fmt::format("physical {:08x}", 0x10000000 + (host - memory.GetEXRAM()));
      differences.push_back(fmt::format("memory {}: before {:02x}, JIT {:02x}, Interpreter {:02x}",
                                        where, start_bytes.at(host), jit_value, *host));
    }
  }
  if (memory_differences > 64)
    differences.push_back(fmt::format("... {} differing bytes in all", memory_differences));
  if (interpreter_hardware)
    differences.push_back("the Interpreter touched hardware, the JIT didn't");
  if (differences.empty())
    return;

  s_verify_stats.mismatching_calls++;
  static u32 reports = 0;
  if (reports++ >= 100)
    return;
  std::string text = fmt::format("[verify] DIFFERENCE after {} instructions of the function "
                                 "entered at {:08x} (feature flags {}):",
                                 count, start.pc, static_cast<u32>(start.feature_flags));
  for (const std::string& d : differences)
    text += "\n  " + d;
  text += "\n  state before:";
  for (u32 r = 0; r < 32; r += 4)
  {
    text += fmt::format("\n    r{:<2} {:08x} {:08x} {:08x} {:08x}", r, start.gpr[r],
                        start.gpr[r + 1], start.gpr[r + 2], start.gpr[r + 3]);
  }
  for (u32 r = 0; r < 32; r++)
  {
    text += fmt::format("\n    f{:<2} {:016x} {:016x}", r, start.ps[r].PS0AsU64(),
                        start.ps[r].PS1AsU64());
  }
  text += fmt::format("\n    cr {:08x} xer {:08x} lr {:08x} ctr {:08x} msr {:08x} fpscr {:08x}",
                      start.cr.Get(), start.GetXER().Hex, start.spr[SPR_LR], start.spr[SPR_CTR],
                      start.msr.Hex, start.fpscr.Hex);
  text += "\n    gqr";
  for (u32 i = 0; i < 8; i++)
    text += fmt::format(" {:08x}", start.spr[SPR_GQR0 + i]);
  text += fmt::format("\n  instructions run{}:", count > TRAIL ? " (the last 1024)" : "");
  for (u32 i = count > TRAIL ? count - TRAIL : 0; i < count; i++)
  {
    const auto [pc, hex] = trail[i % TRAIL];
    text += fmt::format("\n    {:08x} {:08x} {}", pc, hex,
                        PPCTables::GetInstructionName(UGeckoInstruction{hex}, pc));
  }
  text += "\n  (the function's listing: $DOLPHIN_JITWASM_DUMP; its module: $DOLPHIN_JITWASM_DUMP_DIR)";
  std::fprintf(stderr, "%s\n", text.c_str());
  if (!keep_going)
  {
    ReportVerifyStats(true);
    std::fflush(stdout);
    std::fflush(stderr);
    // Stop emulation; the program exits with code 3 afterwards (MainNoGUI).
    JitWasmVerify::g_failed = true;
    Core::QueueHostJob([](Core::System& s) { Core::Stop(s); });
  }
}
}  // namespace

namespace JitWasmVerify
{
bool g_journaling = false;
bool g_failed = false;

void OnWrite(const void* host, u32 size)
{
  const u8* bytes = static_cast<const u8*>(host);
  while (size > 0)
  {
    const u32 n = std::min<u32>(size, 32);
    VerifyWrite& w = s_verify_journal.emplace_back();
    w.host = const_cast<u8*>(bytes);
    w.size = n;
    std::memcpy(w.old.data(), bytes, n);
    bytes += n;
    size -= n;
  }
}

void OnHardware()
{
  s_verify_hardware = true;
}
}  // namespace JitWasmVerify

JitWasm::JitWasm(Core::System& system) : CachedInterpreter(system)
{
  // The return address stack of an earlier game names link slots that are gone.
  NewLinkGeneration();
  // A block compiled to WebAssembly is one callback there (under 250 KiB for a game). The rest
  // is for blocks left to the Cached Interpreter (debugging, HLE hooks).
  m_code_space_size = 8 * 1024 * 1024;
  // $DOLPHIN_JITWASM_TIER_UP: the runs before a block is compiled, 0 for at its first.
  if (const char* const runs = std::getenv("DOLPHIN_JITWASM_TIER_UP"))
    m_tier_up_runs = static_cast<u32>(std::strtoul(runs, nullptr, 10));
  // Every block starts in the Cached Interpreter then.
  if (m_tier_up_runs != 0)
    m_code_space_size = 32 * 1024 * 1024;
  // $DOLPHIN_JITWASM_BUSY_TIER_UP: the same while a lot is being compiled, 0 for no difference.
  // $DOLPHIN_JITWASM_BUSY_FACTOR: how long that lasts, in times the compiling took.
  if (const char* const runs = std::getenv("DOLPHIN_JITWASM_BUSY_TIER_UP"))
    m_busy_tier_up_runs = static_cast<u32>(std::strtoul(runs, nullptr, 10));
  if (const char* const factor = std::getenv("DOLPHIN_JITWASM_BUSY_FACTOR"))
    m_busy_factor = static_cast<u32>(std::strtoul(factor, nullptr, 10));
  // $DOLPHIN_JITWASM_BATCH: the most blocks that got hot to compile into one module, 1 for a
  // module each. $DOLPHIN_JITWASM_BATCH_US: how long the first of them waits for more.
  if (const char* const functions = std::getenv("DOLPHIN_JITWASM_BATCH"))
    m_batch_functions = std::max<u32>(static_cast<u32>(std::strtoul(functions, nullptr, 10)), 1);
  if (const char* const wait = std::getenv("DOLPHIN_JITWASM_BATCH_US"))
    m_batch_wait_us = std::strtoll(wait, nullptr, 10);
  // $DOLPHIN_JITWASM_URGENT: the runs after which a block doesn't wait for others, 0 for never.
  if (const char* const urgent = std::getenv("DOLPHIN_JITWASM_URGENT"))
    m_urgent_runs = static_cast<u32>(std::strtoul(urgent, nullptr, 10));
  // $DOLPHIN_JITWASM_URGENT_US: in how long it has to have them.
  if (const char* const time = std::getenv("DOLPHIN_JITWASM_URGENT_US"))
    m_urgent_us = std::strtoll(time, nullptr, 10);
  // $DOLPHIN_JITWASM_NO_FIRST_CALLS: functions are called here first, for comparisons. Without
  // tier-up as well: then little of a short test would reach generated code.
  m_first_calls_elsewhere =
      m_tier_up_runs != 0 && std::getenv("DOLPHIN_JITWASM_NO_FIRST_CALLS") == nullptr;
  // $DOLPHIN_JITWASM_DETERMINISTIC: the same run compiles the same blocks at the same points every
  // time (for comparing runs, Tools/web/web-bisect.sh): each block is compiled on its own when it
  // gets hot, and called first here, instead of after a batch timer or by a helper thread.
  if (std::getenv("DOLPHIN_JITWASM_DETERMINISTIC"))
  {
    m_deterministic = true;
    m_batch_functions = 1;
    m_first_calls_elsewhere = false;
  }
}

JitWasm::~JitWasm()
{
  if (VerifyMode())
    ReportVerifyStats(true);
  for (const auto& [function, data] : m_functions)
    dolphin_jit_wasm_release(FunctionPtr(function));
  for (const Orphaned& orphan : m_orphaned)
    dolphin_jit_wasm_release(FunctionPtr(orphan.function));
}

u64 JitWasm::GetExecutedInstructions()
{
  return s_executed_instructions;
}

u64 JitWasm::GetExecutedBlocks()
{
  return s_executed_blocks;
}

std::array<u64, 2> JitWasm::GetYieldCounts()
{
  return {s_yield_returns, s_yield_skips};
}

std::array<u64, 4> JitWasm::GetCompileCounts()
{
  return {s_compiled_blocks, s_cache_clears, s_code_bytes, s_functions};
}

void JitWasm::ClearCache()
{
  s_cache_clears++;
  NewLinkGeneration();
  m_pending_blocks.clear();
  m_due_blocks.clear();
  m_urgent_block.reset();
  m_new_region_blocks.clear();
  if (m_deterministic)
  {
    // Forget which blocks got hot, too: a state load clears the cache at a point of the boot that
    // varies between runs, and blocks compiled or not run with different timeslice boundaries.
    m_hot_blocks.clear();
    m_respeculations.clear();
  }
  CachedInterpreter::ClearCache();
  // Every stub's block is gone.
  for (const Orphaned& orphan : m_orphaned)
    dolphin_jit_wasm_release(FunctionPtr(orphan.function));
  m_orphaned.clear();
  m_region_entries.clear();
  m_aging = false;
  // What was compiled for the next module is gone with its blocks (the function pointers were
  // released as they were destroyed).
  m_batch.reset();
}

std::array<u64, 7> JitWasm::GetExitCounts()
{
  return {s_exit_counts[0], s_exit_counts[1], s_exit_counts[2], s_exit_counts[3], s_exit_counts[4],
          s_exit_counts[5], s_dispatcher_entries};
}

void JitWasm::WriteBlockProfile()
{
  const char* path = std::getenv("DOLPHIN_JITWASM_PROFILE");
  if (!path)
    return;
  std::vector<const BlockCounter*> sorted;
  u64 total = 0;
  for (const auto& counter : s_block_counters)
  {
    sorted.push_back(counter.get());
    total += counter->count * counter->num_instructions;
  }
  std::sort(sorted.begin(), sorted.end(), [](const BlockCounter* a, const BlockCounter* b) {
    return a->count * a->num_instructions > b->count * b->num_instructions;
  });
  std::FILE* file = std::fopen(path, "w");
  if (!file)
    return;
  for (size_t i = 0; i < std::min<size_t>(sorted.size(), 3000); i++)
  {
    const BlockCounter& c = *sorted[i];
    fmt::print(file, "{:5.2f}% {:08x} r{:08x} x{} n={}:{}\n",
               total ? 100.0 * c.count * c.num_instructions / total : 0.0, c.address, c.region, c.count,
               c.num_instructions, c.listing);
  }
  std::fclose(file);
}

bool JitWasm::Init()
{
  if (!CachedInterpreter::Init())
    return false;
  // Longer blocks: follow unconditional branches and calls (like Jit64). With regions (see
  // GatherRegion), blocks end at conditional branches, and the region holds both ways: each
  // address is compiled once. Without them, blocks go on after conditional branches that aren't
  // taken. $DOLPHIN_JITWASM_NO_REGIONS / _NO_CONTINUE / _NO_FOLLOW turn these off, for comparisons.
  if (!UseRegions() && std::getenv("DOLPHIN_JITWASM_NO_CONTINUE") == nullptr)
    analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_CONDITIONAL_CONTINUE);
  if (std::getenv("DOLPHIN_JITWASM_NO_FOLLOW") == nullptr)
    analyzer.SetOption(PPCAnalyst::PPCAnalyzer::OPTION_BRANCH_FOLLOW);
  // Generated code links exits with fixed targets straight to the next block (WriteLinkBlock).
  // $DOLPHIN_JITWASM_NO_LINK turns that off, for comparisons.
  jo.enableBlocklink = std::getenv("DOLPHIN_JITWASM_NO_LINK") == nullptr && !VerifyMode();
  return true;
}

s32 JitWasm::RunWasmBlock(PowerPC::PowerPCState& ppc_state, const RunWasmBlockOperands& operands)
{
  // The dispatcher enters a block after every CoreTiming slice (over 100,000 times per second),
  // so counting entries samples where the time goes. Functions seen a few times are hot: get V8
  // to optimize them now (see WarmUpCalls). The operands live in the block's code, which is
  // ordinary memory.
  constexpr u32 HOT_SAMPLES = 8;
  if (operands.samples < HOT_SAMPLES) [[unlikely]]
  {
    RunWasmBlockOperands& counter = const_cast<RunWasmBlockOperands&>(operands);
    if (++counter.samples == HOT_SAMPLES)
      dolphin_jit_wasm_warm_up(FunctionPtr(operands.function));
  }

  if (CountInstructions())
    s_dispatcher_entries++;
  s_entry_generation = s_link_generation;
  if (VerifyMode()) [[unlikely]]
    VerifyCall(operands.function);
  else
    CallGenerated(operands.function);
  // Generated code always ends the block itself.
  return 0;
}

s32 JitWasm::RunNewWasmBlock(PowerPC::PowerPCState& ppc_state,
                             const RunNewWasmBlockOperands& operands)
{
  // Not called elsewhere yet: on to the Cached Interpreter code.
  if (!IsCalled(operands.module))
    return sizeof(AnyCallback) + sizeof(operands);

  // From now on the block is its function: for the dispatcher, for the blocks that exit to it,
  // which get linked, and for generated code that looks blocks up.
  const AnyCallback callback = AnyCallbackCast(RunWasmBlock);
  std::memcpy(operands.block->normalEntry, &callback, sizeof(callback));
  // No new link generation: nothing cached can name this function yet.
  if (operands.jit->jo.enableBlocklink)
    operands.jit->GetBlockCache()->RelinkBlock(*operands.block);
  s_entry_generation = s_link_generation;
  if (VerifyMode()) [[unlikely]]
    VerifyCall(operands.function);
  else
    CallGenerated(operands.function);
  return 0;
}

bool JitWasm::IsBusyCompiling(s64 now_us) const
{
  return !m_deterministic &&
         (now_us < m_busy_until_us || m_pending_blocks.size() >= m_busy_pending_blocks);
}

s32 JitWasm::CountRun(PowerPC::PowerPCState& ppc_state, const CountRunOperands& operands)
{
  // The operands live in the block's code, which is ordinary memory.
  CountRunOperands& counter = const_cast<CountRunOperands&>(operands);
  JitWasm& jit = *counter.jit;
  if (++counter.runs < counter.hot_runs) [[likely]]
    return sizeof(AnyCallback) + sizeof(operands);

  // Hot. It waits here for others to share a module with (see m_batch), and when there are
  // enough or the first has waited long enough, the next of them to run sets it off.
  // Not steady_clock: this runs at every run of a waiting block, and steady_clock takes about a
  // microsecond in a browser (see WebStats::ScopedTimer), 40% of the pauses when a game enters a
  // new scene. Looking at the time less often instead changes which block sets it off, and made
  // races up to 5% slower.
  const s64 now = static_cast<s64>(emscripten_get_now() * 1000.0);

  // Not now: look again after as many runs as it had.
  if (counter.runs == counter.hot_runs && counter.hot_runs < jit.m_busy_tier_up_runs &&
      jit.IsBusyCompiling(now))
  {
    counter.hot_runs = std::min(counter.hot_runs * 2, jit.m_busy_tier_up_runs);
    return sizeof(AnyCallback) + sizeof(operands);
  }

  // So hot that waiting for the others costs more than a module of its own: a loop that
  // decompresses a file when a game enters a new scene would spend the whole wait, 50 ms, in the
  // Cached Interpreter. The others go on waiting: compiling them early too makes other regions,
  // and slower races. So does taking blocks that run as often, but over several frames.
  if (counter.runs == counter.hot_runs)
  {
    counter.since_us = static_cast<u32>(now);
  }
  else if (jit.m_urgent_runs != 0 && counter.runs % jit.m_urgent_runs == 0 && !jit.m_deterministic)
  {
    if (static_cast<u32>(now) - counter.since_us < jit.m_urgent_us)
    {
      jit.m_urgent_block = counter.block->effectiveAddress;
      jit.m_hot_blocks.insert(counter.block->effectiveAddress);
      jit.GetBlockCache()->EraseSingleBlock(*counter.block);
      return sizeof(AnyCallback) + sizeof(operands);
    }
    counter.since_us = static_cast<u32>(now);
  }

  if (counter.runs == counter.hot_runs)
  {
    // Part of a region whose function isn't in use yet (see RunNewWasmBlock)? Then these runs
    // came from the region's entry block running as Cached Interpreter code.
    if (const auto it = jit.m_new_region_blocks.find(counter.block->effectiveAddress);
        it != jit.m_new_region_blocks.end())
    {
      if (!IsCalled(it->second))
      {
        counter.runs = 0;
        return sizeof(AnyCallback) + sizeof(operands);
      }
      jit.m_new_region_blocks.erase(it);
    }
    if (jit.m_pending_blocks.empty())
      jit.m_pending_since_us = now;
    jit.m_pending_blocks.push_back(counter.block->effectiveAddress);
  }
  // One block is enough to set it off: the others only follow if that one doesn't run again.
  // Deterministic runs don't wait on the clock: every hot block is due at once.
  const bool ripe = jit.m_deterministic ? true :
                    jit.m_due_blocks.empty() ?
                        jit.m_pending_blocks.size() >= jit.m_batch_functions ||
                            now - jit.m_pending_since_us >= jit.m_batch_wait_us :
                        now - jit.m_due_since_us >= jit.m_batch_wait_us;
  if (ripe)
  {
    jit.m_due_since_us = now;
    // The block is compiled at its next run. All blocks need the same number of runs: the first
    // of a function or a loop then gets there first, and its region takes the others along (see
    // CompileBlock). In any other order those get regions of their own first: 15% more code.
    // Only this block goes, not the regions that cover its address (InvalidateICache would take
    // those too, and they would be compiled again). It is running: its code stays valid until
    // the next block is compiled.
    jit.m_hot_blocks.insert(counter.block->effectiveAddress);
    jit.m_due_blocks.insert(counter.block->effectiveAddress);
    jit.GetBlockCache()->EraseSingleBlock(*counter.block);
  }
  return sizeof(AnyCallback) + sizeof(operands);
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

void JitWasm::Jit(u32 address)
{
  // The engine keeps several times a module's size per function (baseline code, optimized code
  // and metadata: about 15 bytes per byte of WebAssembly in V8), and nothing else bounds it: a
  // game goes through tens of thousands of blocks. Like the native JITs when their code space
  // is full, start over, here from a size that keeps the process well within what a browser tab
  // can have. $DOLPHIN_JITWASM_CACHE_MB changes the limit (megabytes of WebAssembly).
  static const u64 limit = [] {
    const char* const text = std::getenv("DOLPHIN_JITWASM_CACHE_MB");
    return (text ? std::strtoull(text, nullptr, 0) : 128) << 20;
  }();
  // Only blocks written for a first call elsewhere have room for RunNewWasmBlock's operands.
  // $DOLPHIN_JITWASM_NO_EVICT: clear the whole cache at the limit, as before.
  static const bool evict = std::getenv("DOLPHIN_JITWASM_NO_EVICT") == nullptr;
  const bool can_age = evict && m_first_calls_elsewhere && !VerifyMode();
  bool evicted = false;
  if (m_aging && m_pinned_bytes > m_evict_at)
  {
    evicted = true;
    const auto start = std::chrono::steady_clock::now();
    const u64 before = m_pinned_bytes;
    const size_t functions = m_functions.size();
    EvictUnusedFunctions(limit / 4 * 3);
    m_aging = false;
    std::fprintf(stdout,
                 "[jit] cache at %llu MiB: dropped %zu of %zu functions that hadn't run lately, "
                 "%llu MiB left, %.1f ms\n",
                 static_cast<unsigned long long>(before >> 20), functions - m_functions.size(),
                 functions, static_cast<unsigned long long>(m_pinned_bytes >> 20),
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                     .count());
  }
  if (m_pinned_bytes > limit && !m_aging)
  {
    // Nothing was aged (the cache passed the limit in one step): age now, with some room to see
    // what runs. Or too much is in use even so: start over.
    if (can_age && !evicted && m_pinned_bytes <= limit / 8 * 9)
    {
      AgeFunctions();
      m_evict_at = m_pinned_bytes + limit / 8;
    }
    else
    {
      INFO_LOG_FMT(DYNA_REC, "JitWasm: clearing the cache at {} MiB of WebAssembly in {} functions",
                   m_pinned_bytes >> 20, m_functions.size());
      // Everything hot is compiled again right after, which the player sees as a pause: say why.
      std::fprintf(stdout, "[jit] cache full: clearing %llu MiB of WebAssembly in %zu functions\n",
                   static_cast<unsigned long long>(m_pinned_bytes >> 20), m_functions.size());
      ClearCache();
    }
  }
  else if (can_age && !m_aging && m_pinned_bytes > limit / 4 * 3)
  {
    AgeFunctions();
    m_evict_at = std::max(limit, m_pinned_bytes + limit / 8);
  }
  // $DOLPHIN_JITWASM_STATS: a line for every 8 MiB the code grows or shrinks by.
  static const bool stats = std::getenv("DOLPHIN_JITWASM_STATS") != nullptr;
  if (stats)
  {
    static u64 s_reported = 0;
    if (m_pinned_bytes >> 23 != s_reported)
    {
      s_reported = m_pinned_bytes >> 23;
      std::fprintf(stdout,
                   "[jit] code %llu MiB (%llu MiB with modules partly released) in %zu functions, "
                   "%zu hot blocks\n",
                   static_cast<unsigned long long>(m_code_bytes >> 20),
                   static_cast<unsigned long long>(m_pinned_bytes >> 20), m_functions.size(),
                   m_hot_blocks.size());
    }
  }

  Common::WebStats::ScopedTimer timer(Common::WebStats::jit_all_us);
  Common::WebStats::jit_all_blocks++;
  const u64 compiled_blocks = s_compiled_blocks;
  const double compile_start = emscripten_get_now();
  // All that is compiled here goes into one module (see m_batch).
  m_batch_open = true;
  if (m_urgent_block == address)
  {
    // Its entry in m_pending_blocks is skipped later (see GetPendingBlock).
    m_urgent_block.reset();
    m_compiling_pending = true;
    CachedInterpreter::Jit(address);
    m_compiling_pending = false;
  }
  else if (m_due_blocks.erase(address) != 0)
  {
    m_compiling_pending = true;
    // A block that got hot is due, and with it the others that wait: in the order they got hot,
    // so that the first of a function or a loop gets the region (see CountRun).
    const std::vector<u32> pending = std::move(m_pending_blocks);
    m_pending_blocks.clear();
    const u64 cache_clears = s_cache_clears;
    bool compiled = false;
    for (const u32 pending_address : pending)
    {
      if (pending_address == address)
      {
        if (!compiled)
          CachedInterpreter::Jit(address);
        compiled = true;
        continue;
      }
      // Clearing the cache took the pending blocks along.
      if (s_cache_clears != cache_clears)
        break;
      // Not what a region compiled meanwhile took along (it reset the count), and only what
      // can't fail to be read, which would raise an exception in the middle of nowhere.
      JitBlock* const cold = GetPendingBlock(pending_address);
      if (cold == nullptr || !m_system.GetMMU().TryReadInstruction(pending_address).valid)
        continue;
      m_hot_blocks.insert(pending_address);
      GetBlockCache()->EraseSingleBlock(*cold);
      CachedInterpreter::Jit(pending_address);
    }
    if (!compiled)
      CachedInterpreter::Jit(address);
    m_compiling_pending = false;
  }
  else
  {
    CachedInterpreter::Jit(address);
  }
  m_batch_open = false;
  InstallBatch();
  if (s_compiled_blocks != compiled_blocks)
  {
    const double now = emscripten_get_now();
    m_busy_until_us = std::max(m_busy_until_us, static_cast<s64>(now * 1000.0)) +
                      static_cast<s64>((now - compile_start) * 1000.0 * m_busy_factor);
  }
}

bool JitWasm::DoJit(u32 em_address, JitBlock* b, u32 next_pc)
{
  // The data of destroyed blocks is freed here: the block cache is done unlinking them, and none
  // of their functions is running (see OnBlockDestroyed). A function destroyed while it ran can
  // still have pushed return address stack entries or filled inline caches after that, in the
  // new link generation, naming its link slots: start another one, or a return predicted later
  // would call whatever the freed memory then holds ("table index is out of bounds" in Twilight
  // Princess's opening).
  ReleaseOrphaned();
  if (!m_block_data_to_free.empty())
  {
    NewLinkGeneration();
    m_block_data_to_free.clear();
  }

  // The debugger and profiler rely on Cached Interpreter code, and HLE hooks are rare.
  if (IsDebuggingEnabled() || IsProfilingEnabled() || BlockHasFunctionHooks())
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  // Compiling a block to WebAssembly takes about 100 microseconds (most of it the browser's
  // part), 100 times what the Cached Interpreter needs, and the browser keeps several times the
  // module's size in memory. Half of a game's blocks run only a few times (boot, loading), so a
  // block starts in the Cached Interpreter, behind a callback that counts its runs.
  // Hot blocks stay hot: when they are invalidated, or the cache is cleared, they are due again
  // at their first run. They also wait for others to share a module with (see m_batch): the
  // game loading code, or the cache being cleared, makes hundreds of them due in one frame.
  if (m_failed_blocks.contains(em_address))
    return CachedInterpreter::DoJit(em_address, b, next_pc);
  if (m_tier_up_runs != 0 && !m_compiling_pending)
  {
    const bool hot = m_hot_blocks.contains(em_address);
    if (!hot || m_batch_functions > 1)
    {
      Write(CountRun, {this, b, hot ? m_tier_up_runs - 1 : 0, 0, m_tier_up_runs});
      return CachedInterpreter::DoJit(em_address, b, next_pc);
    }
  }

  js.blockStart = em_address;
  js.curBlock = b;
  s_compiled_blocks++;
  Common::WebStats::ScopedTimer timer(Common::WebStats::jit_compile_us);
  Common::WebStats::jit_compiles++;

  BlockData data;
  std::vector<JitBlock::LinkData> links;
  void (*const function)() = CompileBlock(next_pc, data, links);
  if (!function)
    return CachedInterpreter::DoJit(em_address, b, next_pc);

  if (m_first_calls_elsewhere)
  {
    // The module this function goes into is the next.
    Write(RunNewWasmBlock, {function, 0, this, b, s_installed_modules + 1});
    m_batch->first_calls_elsewhere = true;
  }
  else
  {
    Write(RunWasmBlock, {function});
  }
  if (HasWriteFailed())
  {
    m_batch->functions.pop_back();
    dolphin_jit_wasm_release(FunctionPtr(function));
    return false;
  }

  for (auto& [address, entry] : m_new_region_entries)
  {
    data.region_entries.push_back(address);
    m_region_entries.insert_or_assign(address, std::move(entry));
  }
  m_new_region_entries.clear();
  b->linkData = std::move(links);
  // The module this function goes into is the next.
  data.module = s_installed_modules + 1;
  CountFunction(data);
  data.block = b;
  if (data.owner)
    m_functions.at(data.owner).stubs.push_back(function);
  m_functions.emplace(function, std::move(data));
  s_code_bytes = m_code_bytes;
  s_functions = m_functions.size();
  // The block's Cached Interpreter code, for until the function has been called elsewhere.
  if (m_first_calls_elsewhere && !CachedInterpreter::DoJit(em_address, b, next_pc))
  {
    // No room for it. The block is not made: its function goes like a destroyed block's.
    m_batch->functions.pop_back();
    const auto it = m_functions.find(function);
    DiscountFunction(it->second);
    for (const u32 address : it->second.region_entries)
    {
      const auto entry = m_region_entries.find(address);
      if (entry != m_region_entries.end() && entry->second.function == function)
        m_region_entries.erase(entry);
    }
    if (it->second.owner)
      std::erase(m_functions.at(it->second.owner).stubs, function);
    m_block_data_to_free.push_back(std::move(it->second));
    m_functions.erase(it);
    dolphin_jit_wasm_release(FunctionPtr(function));
    return false;
  }
  if (!m_batch_open)
    InstallBatch();
  return true;
}

void JitWasm::InstallBatch()
{
  if (!m_batch)
    return;
  ModuleBatch& batch = *m_batch;
  if (!batch.functions.empty())
  {
    Common::WebStats::ScopedTimer timer(Common::WebStats::jit_compile_us);
    std::vector<ModuleBuilder::DefinedFunction> defined;
    std::vector<u32> functions, warm_up_calls;
    for (const ModuleBatch::Function& function : batch.functions)
    {
      defined.push_back({&function.body, function.type, fmt::format("blk_{:08x}", function.address)});
      functions.push_back(function.function);
      warm_up_calls.push_back(WarmUpCalls(function.body.GetCode().size()));
    }
    const std::vector<u8> bytes = batch.module.Build(defined);
    const u32 first = batch.functions[0].address;

    // Debug aid: $DOLPHIN_JITWASM_DUMP_DIR gets each module as blk_<address of its first block>.wasm.
    static const char* const dump_dir = std::getenv("DOLPHIN_JITWASM_DUMP_DIR");
    if (dump_dir)
    {
      if (std::FILE* file = std::fopen(fmt::format("{}/blk_{:08x}.wasm", dump_dir, first).c_str(), "wb"))
      {
        std::fwrite(bytes.data(), 1, bytes.size(), file);
        std::fclose(file);
      }
    }
    s_installed_modules++;
    Common::WebStats::jit_modules++;
    Common::WebStats::ScopedTimer install_timer(Common::WebStats::jit_install_us);
    if (!dolphin_jit_wasm_install(bytes.data(), static_cast<u32>(bytes.size()),
                                  batch.imports.data(), static_cast<u32>(batch.imports.size()),
                                  functions.data(), warm_up_calls.data(),
                                  static_cast<u32>(functions.size()),
                                  batch.first_calls_elsewhere ? s_installed_modules : 0,
                                  &CalledSlot(s_installed_modules)))
    {
      // A bug in the code generator. The function pointers don't work: the blocks go, and are
      // left to the Cached Interpreter from now on.
      ERROR_LOG_FMT(DYNA_REC, "JitWasm: the module of {} blocks from {:08x} failed to install",
                    functions.size(), first);
      std::vector<JitBlock*> blocks;
      for (const ModuleBatch::Function& function : batch.functions)
      {
        m_failed_blocks.insert(function.address);
        JitBlock* const block =
            GetBlockCache()->GetBlockFromStartAddress(function.address, m_ppc_state.feature_flags);
        if (block && GetWasmFunction(*block, false) ==
                         reinterpret_cast<void (*)()>(static_cast<uintptr_t>(function.function)))
        {
          blocks.push_back(block);
        }
      }
      for (JitBlock* const block : blocks)
        GetBlockCache()->EraseSingleBlock(*block);
    }
  }
  m_batch.reset();
}

JitBlock* JitWasm::GetPendingBlock(u32 address)
{
  JitBlock* const block =
      GetBlockCache()->GetBlockFromStartAddress(address, m_ppc_state.feature_flags);
  if (block == nullptr || block->normalEntry == nullptr)
    return nullptr;
  AnyCallback callback;
  std::memcpy(&callback, block->normalEntry, sizeof(callback));
  if (callback != AnyCallbackCast(CountRun))
    return nullptr;
  CountRunOperands operands;
  std::memcpy(&operands, block->normalEntry + sizeof(callback), sizeof(operands));
  return operands.runs >= operands.hot_runs ? block : nullptr;
}

void (*JitWasm::GetWasmFunction(const JitBlock& block, bool callable))()
{
  if (block.normalEntry == nullptr || block.near_begin == block.near_end)
    return nullptr;

  AnyCallback callback;
  std::memcpy(&callback, block.normalEntry, sizeof(callback));
  if (callback != AnyCallbackCast(RunWasmBlock) &&
      (callable || callback != AnyCallbackCast(RunNewWasmBlock)))
  {
    return nullptr;
  }

  RunWasmBlockOperands operands;
  std::memcpy(&operands, block.normalEntry + sizeof(callback), sizeof(operands));
  return operands.function;
}

bool JitWasm::ContinueTimeslice(u32 target)
{
  // What CachedInterpreter::Run does between two blocks when downcount runs out, without
  // leaving the generated code: go on only if the next block is the one at `target` (no
  // exception was taken), the CPU still runs, and no code was compiled or invalidated meanwhile.
  m_ppc_state.pc = target;
  m_ppc_state.npc = target;
  const CPU::State* const state = m_system.GetCPU().GetStatePtr();
  if (*state != CPU::State::Running)
    return false;
  const u32 generation = s_link_generation;
  const u64 cache_clears = s_cache_clears;
  m_system.GetCoreTiming().Advance();
  // Code destroyed since the dispatcher entered generated code may be the function asking to go
  // on (an icbi, a respeculation...): only the dispatcher can tell, so go back to it.
  return *state == CPU::State::Running && m_ppc_state.pc == target &&
         m_ppc_state.downcount > 0 && s_link_generation == generation &&
         s_link_generation == s_entry_generation && s_cache_clears == cache_clears;
}

void JitWasm::OnBlockDestroyed(const JitBlock& block)
{
  void (*const function)() = GetWasmFunction(block, false);
  const auto it = function ? m_functions.find(function) : m_functions.end();
  if (it == m_functions.end())
    return;
  // Only blocks with a function can be named by inline caches and return address stack entries
  // (Cached Interpreter blocks are destroyed on their way to being compiled, all the time).
  NewLinkGeneration();

  // The block cache unlinks the block's exits after this, which writes to its link slots. And the
  // block's function may be the one running: an Interpreter store that fills the gather pipe
  // invalidates the block at pc (JitInterface::CompileExceptionCheck), and the function still
  // reads its instructions and writes its exit caches on the way out. Keep all of it until the
  // next DoJit, which the dispatcher calls with no generated code on the stack.
  DiscountFunction(it->second);
  for (const u32 address : it->second.region_entries)
  {
    const auto entry = m_region_entries.find(address);
    if (entry != m_region_entries.end() && entry->second.function == function)
      m_region_entries.erase(entry);
  }
  // Entry stubs call this function through its table slot, and nothing stops them from running
  // before their blocks are gone: the slot keeps the function until then (ReleaseOrphaned).
  const bool has_stubs = !it->second.stubs.empty();
  if (has_stubs)
    m_orphaned.push_back({function, std::move(it->second.stubs)});
  if (it->second.owner)
  {
    // A stub: its region's function has one less, whether that is still in use or not.
    const auto owner = m_functions.find(it->second.owner);
    if (owner != m_functions.end())
      std::erase(owner->second.stubs, function);
    for (Orphaned& orphan : m_orphaned)
    {
      if (orphan.function == it->second.owner)
        std::erase(orphan.stubs, function);
    }
  }
  m_block_data_to_free.push_back(std::move(it->second));
  m_functions.erase(it);
  s_code_bytes = m_code_bytes;
  s_functions = m_functions.size();
  if (!has_stubs)
    dolphin_jit_wasm_release(FunctionPtr(function));
}

void JitWasm::ReleaseOrphaned()
{
  // Called with no generated code on the stack. Destroying a stub's block orphans nothing.
  const std::vector<Orphaned> orphaned = std::move(m_orphaned);
  m_orphaned.clear();
  for (const Orphaned& orphan : orphaned)
  {
    // Every one of them has to go before the function's table slot is used again. Not looked up
    // by address: that finds nothing while an exception handler runs with translation off.
    // The stubs stay hot: at its next run each is made again, for a new region or as one.
    for (void (*const stub)() : orphan.stubs)
      GetBlockCache()->EraseSingleBlock(*m_functions.at(stub).block);
    dolphin_jit_wasm_release(FunctionPtr(orphan.function));
  }
}

void JitWasm::CountFunction(const BlockData& data)
{
  m_code_bytes += data.code_size;
  m_pinned_bytes += data.code_size;
  ModuleUse& use = m_modules[data.module];
  use.total += data.code_size;
  use.live += data.code_size;
}

void JitWasm::DiscountFunction(const BlockData& data)
{
  m_code_bytes -= data.code_size;
  const auto it = m_modules.find(data.module);
  if (it == m_modules.end())
    return;
  it->second.live -= data.code_size;
  if (it->second.live == 0)
  {
    m_pinned_bytes -= it->second.total;
    m_modules.erase(it);
  }
}

void JitWasm::AgeFunctions()
{
  const AnyCallback run = AnyCallbackCast(RunWasmBlock);
  const AnyCallback aged = AnyCallbackCast(RunNewWasmBlock);
  const Core::CPUThreadGuard guard(m_system);
  GetBlockCache()->RunOnBlocks(guard, [&](const JitBlock& const_block) {
    JitBlock& block = const_cast<JitBlock&>(const_block);
    if (GetWasmFunction(block, false) == nullptr)
      return;
    // Nothing jumps straight into a function from here on: the next run of each goes through
    // the dispatcher, where RunNewWasmBlock makes it the block's function again and links it.
    for (JitBlock::LinkData& exit : block.linkData)
    {
      WriteLinkBlock(exit, nullptr);
      exit.linkStatus = false;
    }
    AnyCallback callback;
    std::memcpy(&callback, block.normalEntry, sizeof(callback));
    if (callback == run)
      std::memcpy(block.normalEntry, &aged, sizeof(aged));
  });
  // Inline caches and return address stack entries name functions, too.
  NewLinkGeneration();
  m_aging = true;
}

void JitWasm::EvictUnusedFunctions(u64 target)
{
  struct Entry
  {
    JitBlock* block;
    u32 module;
    u32 code_size;
    void (*function)();
  };
  std::vector<Entry> unused, used;
  // Regions entered through their stubs only are in use, too.
  std::unordered_set<void (*)()> entered;
  const AnyCallback aged = AnyCallbackCast(RunNewWasmBlock);
  const Core::CPUThreadGuard guard(m_system);
  GetBlockCache()->RunOnBlocks(guard, [&](const JitBlock& const_block) {
    JitBlock& block = const_cast<JitBlock&>(const_block);
    void (*const function)() = GetWasmFunction(block, false);
    const auto it = function ? m_functions.find(function) : m_functions.end();
    if (it == m_functions.end())
      return;
    AnyCallback callback;
    std::memcpy(&callback, block.normalEntry, sizeof(callback));
    bool waiting = false;
    if (callback == aged)
    {
      // Not one that still waits for its first call elsewhere: that one is new.
      RunNewWasmBlockOperands operands;
      std::memcpy(&operands, block.normalEntry + sizeof(callback), sizeof(operands));
      waiting = IsCalled(operands.module);
    }
    (waiting ? unused : used).push_back({&block, it->second.module, it->second.code_size, function});
    if (!waiting && it->second.owner)
      entered.insert(it->second.owner);
  });

  for (const Entry& entry : unused)
  {
    if (entered.contains(entry.function))
    {
      used.push_back(entry);
      continue;
    }
    // Cold again: back to counting runs in the Cached Interpreter.
    m_hot_blocks.erase(entry.block->effectiveAddress);
    GetBlockCache()->EraseSingleBlock(*entry.block);
  }

  // Modules that are mostly gone still take their whole size: their other functions go as well,
  // and are compiled again at their next run (they stay hot), into a new module. The emptiest
  // first, as far as it takes.
  if (m_pinned_bytes <= target)
    return;
  std::unordered_map<u32, std::vector<const Entry*>> by_module;
  for (const Entry& entry : used)
    by_module[entry.module].push_back(&entry);
  std::vector<std::pair<double, u32>> sparse;
  for (const auto& [module, use] : m_modules)
  {
    if (use.live * 2 < use.total && by_module.contains(module))
      sparse.emplace_back(static_cast<double>(use.live) / use.total, module);
  }
  std::ranges::sort(sparse);
  u64 compiled_again = 0;
  for (const auto& [fraction, module] : sparse)
  {
    if (m_pinned_bytes + compiled_again <= target)
      break;
    for (const Entry* const entry : by_module[module])
    {
      compiled_again += entry->code_size;
      GetBlockCache()->EraseSingleBlock(*entry->block);
    }
  }
}

void JitWasm::WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest)
{
  // Only Cached Interpreter blocks run by the WebAssembly code have no slots. A destination that
  // isn't compiled to WebAssembly stays unlinked (0): the exit goes through the dispatcher.
  if (source.exitPtrs == nullptr)
    return;
  void (*const function)() = dest ? GetWasmFunction(*dest, true) : nullptr;
  u32 slot = function ? FunctionPtr(function) : 0;
  // A block inside another's region: straight there instead of through its stub.
  if (function && UseMultiEntry() && UseDirectEntry())
  {
    const auto it = m_functions.find(function);
    if (it != m_functions.end() && it->second.owner)
      slot = it->second.owner_entry;
  }
  std::memcpy(source.exitPtrs, &slot, sizeof(slot));
}

bool JitWasm::MayRespeculate(u32 address) const
{
  constexpr u32 MAX_RESPECULATIONS = 3;
  const auto it = m_respeculations.find(address);
  return it == m_respeculations.end() || it->second < MAX_RESPECULATIONS;
}

void JitWasm::PromoteStub(u32 address)
{
  m_promoted_entries.insert(address);
  s_promoted_stubs++;
  // The stub is running: like a block that got hot (see CountRun), only this block goes, and it
  // is compiled at its next run, which it stays hot for.
  JitBlock* const block =
      GetBlockCache()->GetBlockFromStartAddress(address, m_ppc_state.feature_flags);
  void (*const stub)() = block ? GetWasmFunction(*block, false) : nullptr;
  const auto it = stub ? m_functions.find(stub) : m_functions.end();
  if (it != m_functions.end() && it->second.owner)
    GetBlockCache()->EraseSingleBlock(*block);
}

void JitWasm::Respeculate(u32 address)
{
  ++m_respeculations[address];
  // Like JitInterface::CompileExceptionCheck: the block is running, and stays valid until the
  // next one is compiled (see OnBlockDestroyed).
  GetBlockCache()->InvalidateICache(address, 4, true);
}

void JitWasm::GatherRegion(std::vector<RegionBlock>& blocks)
{
  // Limits: blocks per region, instructions in all of them, instructions per added block, and how
  // far from the first block a target may be.
  // $DOLPHIN_JITWASM_REGION_BLOCKS / _REGION_INSTRUCTIONS change the first two, for comparisons.
  static const auto limit = [](const char* name, u32 value) {
    const char* const text = std::getenv(name);
    return text ? static_cast<u32>(std::strtoul(text, nullptr, 0)) : value;
  };
  static const size_t MAX_BLOCKS = limit("DOLPHIN_JITWASM_REGION_BLOCKS", 96);
  static const u32 MAX_INSTRUCTIONS = limit("DOLPHIN_JITWASM_REGION_INSTRUCTIONS", 2048);
  constexpr u32 MAX_BLOCK_INSTRUCTIONS = 256;
  constexpr u32 WINDOW = 0x2000;

  // $DOLPHIN_JITWASM_FOLLOW_CALLS: where a call returns to belongs to the region as well, and
  // the function starts there through an entry stub (see RegionEntry). Off: the race of Mario
  // Kart Wii is 9% slower with it and its code no smaller. Regions then span whole functions,
  // and every call and return loads and stores all the registers one uses.
  static const bool follow_calls =
      UseMultiEntry() && std::getenv("DOLPHIN_JITWASM_FOLLOW_CALLS") != nullptr;
  const u32 entry = blocks[0].start;
  u32 total = blocks[0].num_instructions;
  const auto add = [&](u32 target) {
    if (blocks.size() >= MAX_BLOCKS || target - (entry - WINDOW) > 2 * WINDOW)
      return;
    for (const RegionBlock& block : blocks)
    {
      if (block.start == target)
        return;
    }
    const size_t slot = blocks.size() - 1;
    if (slot >= m_region_analysis.size())
    {
      auto analysis = std::make_unique<RegionAnalysis>();
      analysis->code_buffer.resize(MAX_BLOCK_INSTRUCTIONS);
      analysis->code_block.m_stats = &analysis->stats;
      analysis->code_block.m_gpa = &analysis->gpa;
      analysis->code_block.m_fpa = &analysis->fpa;
      m_region_analysis.push_back(std::move(analysis));
    }
    RegionAnalysis& analysis = *m_region_analysis[slot];
    analysis.code_block.m_physical_addresses = {};
    const u32 next_pc = analyzer.Analyze(target, &analysis.code_block, &analysis.code_buffer,
                                         analysis.code_buffer.size());
    const u32 n = analysis.code_block.m_num_instructions;
    if (analysis.code_block.m_memory_exception || n == 0 || total + n > MAX_INSTRUCTIONS)
      return;
    for (u32 i = 0; i < n; i++)
    {
      if (HLE::TryReplaceFunction(m_ppc_symbol_db, analysis.code_buffer[i].address,
                                  PowerPC::CoreMode::JIT))
      {
        return;
      }
    }
    total += n;
    blocks.push_back({&analysis.code_buffer, n, analysis.code_block.m_broken, target, next_pc});
  };

  for (size_t k = 0; k < blocks.size(); k++)
  {
    // A copy: adding blocks can move the vector.
    const RegionBlock block = blocks[k];
    const PPCAnalyst::CodeBuffer& code = *block.code_buffer;
    const PPCAnalyst::CodeOp* last = nullptr;
    for (u32 i = 0; i < block.num_instructions; i++)
    {
      const PPCAnalyst::CodeOp& op = code[i];
      if (op.skip)
        continue;
      last = &op;
      // b and bc without LK (calls stay separate).
      if ((op.inst.OPCD != 18 && op.inst.OPCD != 16) || op.inst.LK)
        continue;
      const u32 target = (op.inst.AA ? 0 : op.address) +
                         (op.inst.OPCD == 18 ? SignExt26(op.inst.LI << 2) :
                                               SignExt16(s16(op.inst.BD << 2)));
      // A branch the analyzer followed goes on in the block.
      u32 j = i + 1;
      while (j < block.num_instructions && code[j].skip)
        j++;
      if (j < block.num_instructions && code[j].address == target)
        continue;
      add(target);
    }
    // Where the block runs on to: after its end, or after a last branch that isn't always taken.
    const auto always_taken = [](UGeckoInstruction inst) {
      if (inst.OPCD == 18)
        return true;
      const u32 bo = inst.OPCD == 16 ? inst.BO : inst.BO_2;
      return (bo & BO_DONT_DECREMENT_FLAG) != 0 && (bo & BO_DONT_CHECK_CONDITION) != 0;
    };
    if (block.broken)
      add(block.next_pc);
    else if (last && last->opinfo->type == OpType::Branch &&
             (!always_taken(last->inst) || (last->inst.LK && follow_calls)))
      add(last->address + 4);
    // mtmsr ends its block (OSDisableInterrupts, OSRestoreInterrupts); its fast path goes on at
    // the next instruction (EmitMtmsr), which can then be a branch in this function.
    else if (last && last->inst.OPCD == 31 && last->inst.SUBOP10 == 146)
      add(last->address + 4);
  }
}

// Where games write GX commands (the gather pipe), through the uncached BAT mapping.
constexpr u32 GATHER_PIPE_ADDRESS = 0xCC008000;

void (*JitWasm::CompileBlock(u32 next_pc, BlockData& data,
                             std::vector<JitBlock::LinkData>& links))()
{
  const u32 num_instructions = code_block.m_num_instructions;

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

  // $DOLPHIN_JITWASM_NO_GATHER_PIPE sends FIFO writes through the MMU, for comparisons.
  static const bool inline_gather_pipe =
      std::getenv("DOLPHIN_JITWASM_NO_GATHER_PIPE") == nullptr && !VerifyMode();

  data.speculation_misses = std::make_unique<u32>(0);
  const BlockCompiler::Context context{m_ppc_state,
                                       m_system.GetInterpreter(),
                                       power_pc,
                                       m_system.GetMMU(),
                                       m_system.GetCoreTiming(),
                                       page_mappings,
                                       jo.memcheck,
                                       VerifyMode() ? nullptr :
                                                      GetBlockCache()->GetFastBlockMapFallback(),
                                       FunctionPtr(AnyCallbackCast(RunWasmBlock)),
                                       (m_ppc_state.feature_flags & FEATURE_FLAG_PERFMON) != 0,
                                       static_cast<u32>(m_ppc_state.feature_flags),
                                       m_system.GetGPFifo(),
                                       inline_memory && inline_gather_pipe &&
                                               m_system.GetMMU().IsOptimizableGatherPipeWrite(
                                                   GATHER_PIPE_ADDRESS) ?
                                           GATHER_PIPE_ADDRESS :
                                           0,
                                       this,
                                       data.speculation_misses.get()};
  m_new_region_entries.clear();
  if (UseMultiEntry() && !context.perfmon)
  {
    const auto entry = m_region_entries.find(js.blockStart);
    const auto owner =
        entry == m_region_entries.end() ? m_functions.end() : m_functions.find(entry->second.function);
    // The address can be mapped to other memory since the region was compiled.
    if (owner != m_functions.end() && entry->second.feature_flags == m_ppc_state.feature_flags &&
        entry->second.ranges->overlaps(js.curBlock->physicalAddress,
                                       js.curBlock->physicalAddress + 4) &&
        !m_promoted_entries.contains(js.blockStart) && StubRuns() != 1)
    {
      if (!m_batch)
        m_batch = std::make_unique<ModuleBatch>();
      BlockCompiler compiler(context, *m_batch);
      compiler.CompileEntryStub(js.blockStart, FunctionPtr(entry->second.function),
                                entry->second.index, data.speculation_misses.get());
      // This block runs the region's code: it goes when any of that changes.
      for (const auto& [range_start, range_end] : *entry->second.ranges)
        code_block.m_physical_addresses.insert(range_start, range_end);
      s_entry_stubs++;
      data.code_size = compiler.CodeSize();
      data.owner = entry->second.function;
      data.owner_entry = PackRegionEntry(FunctionPtr(entry->second.function), entry->second.index);
      links.clear();
      return reinterpret_cast<void (*)()>(static_cast<uintptr_t>(compiler.Commit()));
    }
  }

  std::vector<RegionBlock> blocks{{&m_code_buffer, num_instructions, code_block.m_broken,
                                   js.blockStart, next_pc}};
  // Performance monitor counts are per block; keep those blocks alone.
  if (UseRegions() && !context.perfmon)
    GatherRegion(blocks);
  // The block is invalidated when any of the region's code changes.
  for (size_t k = 1; k < blocks.size(); k++)
  {
    for (const auto& [range_start, range_end] :
         m_region_analysis[k - 1]->code_block.m_physical_addresses)
    {
      code_block.m_physical_addresses.insert(range_start, range_end);
    }
  }
  // The region's other blocks start counting again: they have run about as often as this one,
  // and would otherwise each get a region of their own at their next run from somewhere else.
  if (m_tier_up_runs != 0)
  {
    for (size_t k = 1; k < blocks.size(); k++)
    {
      // And until the region's function is in use, they are reached through the dispatcher,
      // which doesn't make them hot (see CountRun).
      if (m_first_calls_elsewhere)
        m_new_region_blocks[blocks[k].start] = s_installed_modules + 1;
      const JitBlock* const cold =
          GetBlockCache()->GetBlockFromStartAddress(blocks[k].start, m_ppc_state.feature_flags);
      if (cold == nullptr || cold->normalEntry == nullptr)
        continue;
      AnyCallback callback;
      std::memcpy(&callback, cold->normalEntry, sizeof(callback));
      if (callback != AnyCallbackCast(CountRun))
        continue;
      CountRunOperands operands;
      std::memcpy(&operands, cold->normalEntry + sizeof(callback), sizeof(operands));
      operands.runs = 0;
      operands.hot_runs = m_tier_up_runs;
      std::memcpy(cold->normalEntry + sizeof(callback), &operands, sizeof(operands));
    }
  }
  // Address order, so that most branches within the region go forward (see EndBlockTo).
  std::sort(blocks.begin(), blocks.end(),
            [](const RegionBlock& a, const RegionBlock& b) { return a.start < b.start; });
  const u32 entry_index = static_cast<u32>(
      std::find_if(blocks.begin(), blocks.end(),
                   [this](const RegionBlock& block) { return block.start == js.blockStart; }) -
      blocks.begin());

  // The blocks that calls in the region return to.
  std::vector<bool> return_points(blocks.size(), false);
  for (const RegionBlock& block : blocks)
  {
    const PPCAnalyst::CodeOp* last = nullptr;
    for (u32 i = 0; i < block.num_instructions; i++)
    {
      if (!(*block.code_buffer)[i].skip)
        last = &(*block.code_buffer)[i];
    }
    if (last == nullptr || last->opinfo->type != OpType::Branch || !last->inst.LK)
      continue;
    for (size_t k = 0; k < blocks.size(); k++)
    {
      if (blocks[k].start == last->address + 4)
        return_points[k] = true;
    }
  }

  u32 total_instructions = 0;
  // Dynamic exits: at most one per instruction that can end a block, plus the end of each block.
  u32 max_exit_caches = static_cast<u32>(blocks.size());
  for (const RegionBlock& block : blocks)
  {
    total_instructions += block.num_instructions;
    for (u32 i = 0; i < block.num_instructions; i++)
      max_exit_caches += (*block.code_buffer)[i].canEndBlock ? 1 : 0;
  }
  data.instructions = std::make_unique<UGeckoInstruction[]>(std::max<u32>(total_instructions, 1));
  // At most one exit with a fixed target per instruction, plus the end of each block, plus a
  // return address stack slot per call (BlockCompiler::PushReturn).
  data.link_slots = std::make_unique<u32[]>(2 * total_instructions + blocks.size());
  data.exit_caches = std::make_unique<u32[]>(4 * max_exit_caches);

  if (!m_batch)
    m_batch = std::make_unique<ModuleBatch>();
  u32 function = 0;
  for (const bool conservative_writes : {false, true})
  {
    BlockCompiler compiler(context, *m_batch);
    compiler.Compile(
        blocks, entry_index, data.instructions.get(), data.link_slots.get(),
        data.exit_caches.get(), max_exit_caches,
        [this](const PPCAnalyst::CodeOp& op) { return ShouldHandleFPExceptionForInstruction(&op); },
        conservative_writes, return_points);
    if (compiler.NeedsConservativeWrites())
      continue;
    links = compiler.TakeLinks();
    data.code_size = compiler.CodeSize();
    function = compiler.Commit();
    if (compiler.HasEntryCheck() && !context.perfmon)
    {
      s_entry_check_functions++;
      const auto ranges =
          std::make_shared<const Common::RangeSet<u32>>(code_block.m_physical_addresses);
      const std::vector<bool>& interior = compiler.LoopInterior();
      for (u32 k = 0; k < blocks.size(); k++)
      {
        // The parameter has 8 bits for the block.
        if (k == entry_index || k >= 255 || (interior[k] && !return_points[k]))
          continue;
        m_new_region_entries.emplace_back(
            blocks[k].start,
            RegionEntry{reinterpret_cast<void (*)()>(static_cast<uintptr_t>(function)), k,
                        m_ppc_state.feature_flags, ranges});
      }
    }
    // $DOLPHIN_JITWASM_STATS: how much of the code is the same block in several regions.
    static const bool stats = std::getenv("DOLPHIN_JITWASM_STATS") != nullptr;
    if (stats)
    {
      static std::unordered_map<u32, u32> s_copies;
      static u64 s_functions_made = 0, s_blocks = 0, s_instructions = 0, s_distinct = 0;
      static u64 s_bytes = 0, s_single = 0, s_single_bytes = 0, s_single_instructions = 0;
      static u64 s_covered = 0, s_covered_bytes = 0, s_returns = 0, s_return_bytes = 0;
      if (s_copies.contains(js.blockStart))
      {
        s_covered++;
        s_covered_bytes += data.code_size;
      }
      {
        const auto before = m_system.GetMMU().TryReadInstruction(js.blockStart - 4);
        const UGeckoInstruction inst{before.valid ? before.hex : 0};
        if (inst.LK && (inst.OPCD == 18 || inst.OPCD == 16 ||
                        (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528))))
        {
          s_returns++;
          s_return_bytes += data.code_size;
        }
      }
      s_functions_made++;
      s_bytes += data.code_size;
      if (blocks.size() == 1)
      {
        s_single++;
        s_single_bytes += data.code_size;
        s_single_instructions += total_instructions;
      }
      for (const RegionBlock& block : blocks)
      {
        s_blocks++;
        s_instructions += block.num_instructions;
        if (s_copies[block.start]++ == 0)
          s_distinct += block.num_instructions;
      }
      if (s_functions_made % 2000 == 0)
      {
        std::fprintf(stdout,
                     "[jit] made %llu functions: %llu blocks, %llu instructions (%llu distinct), "
                     "%llu bytes, %.1f bytes per instruction; one-block functions %llu, "
                     "%llu instructions, %llu bytes\n",
                     s_functions_made, s_blocks, s_instructions, s_distinct, s_bytes,
                     double(s_bytes) / s_instructions, s_single, s_single_instructions,
                     s_single_bytes);
        std::fprintf(stdout,
                     "[jit] entries already inside an earlier region: %llu functions, %llu bytes; "
                     "entries after a call: %llu functions, %llu bytes\n",
                     s_covered, s_covered_bytes, s_returns, s_return_bytes);
        ReportOpBytes();
      }
    }
    break;
  }
  if (function == 0)
  {
    WARN_LOG_FMT(DYNA_REC, "JitWasm: failed to compile block at {:08x}", js.blockStart);
    return nullptr;
  }
  return reinterpret_cast<void (*)()>(static_cast<uintptr_t>(function));
}
