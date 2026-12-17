// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitWasm/JitWasmWaitRounds.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "Common/BitSet.h"
#include "Common/Swap.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/JitWasm/JitWasmVerify.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace
{
using PowerPC::PowerPCState;

// Register states seen this many timeslices ago still count as a loop.
constexpr u32 SEEN_TIMESLICES = 1024;
// Timeslices between two looks for an unknown loop, and after a round that can't go on forever,
// doubled each time. Some games have 200,000 timeslices a second: looking at each, and trying
// whatever comes back, made Wii Sports 10% slower.
constexpr u32 LOOK_INTERVAL = 8;
constexpr u32 FIRST_PAUSE = 4;
constexpr u32 MAX_PAUSE = 2048;
constexpr u32 MAX_INSTRUCTIONS = 4000;
// An instruction touches up to 17 chunks (stmw), and its own.
constexpr u32 MAX_CHUNKS = 1024;

// What a round can change, for undoing it: all registers (not the TLB and the caches).
constexpr size_t STATE_SIZE = offsetof(PowerPCState, tlb);

// Writes the bytes of `value` in `mask`, and no others: the video thread may be writing next to
// them.
void WriteBytes(u8* host, u64 value, u64 mask)
{
  if (mask == ~u64{0})
  {
    std::memcpy(host, &value, 8);
    return;
  }
  for (u32 i = 0; i < 8; i++)
  {
    if ((mask >> (8 * i) & 0xFF) != 0)
      host[i] = static_cast<u8>(value >> (8 * i));
  }
}

// The memory touched by the round being run.
struct Recorder
{
  std::array<const u8*, 4096> host{};
  std::array<u64, 4096> value;
  std::array<u64, 4096> read_mask;
  std::array<u64, 4096> write_mask;
  std::array<u64, 4096> code_mask;
  std::array<u16, MAX_CHUNKS + 64> used;
  u32 count = 0;
  bool hardware = false;

  // A word that is loaded into a register and never used doesn't matter (switching threads restores
  // registers that the thread overwrites next): its bytes count as read at the register's first
  // use.
  struct Load
  {
    u32 slot;
    u64 mask;
  };
  std::array<Load, 32> loads{};
  // Whether the instruction that runs is such a load, and what it read.
  bool defer = false;
  // Whether an instruction is being fetched.
  bool code = false;
  Load last_load{};
  u32 gprs_read = 0;
  u32 gprs_written = 0;

  void Clear()
  {
    for (u32 i = 0; i < count; i++)
      host[used[i]] = nullptr;
    count = 0;
    hardware = false;
    loads.fill({});
    defer = false;
    gprs_read = gprs_written = 0;
  }
  void UseGpr(u32 r)
  {
    if ((gprs_written & (1u << r)) == 0)
      gprs_read |= 1u << r;
    UseLoad(r);
  }
  void UseLoad(u32 r)
  {
    read_mask[loads[r].slot] |= loads[r].mask;
    loads[r].mask = 0;
  }
  void WriteGpr(u32 r, Load load)
  {
    gprs_written |= 1u << r;
    loads[r] = load;
  }
  void Touch(const u8* bytes, u32 size, bool write)
  {
    const uintptr_t start = reinterpret_cast<uintptr_t>(bytes);
    const uintptr_t end = start + size;
    for (uintptr_t at = start & ~uintptr_t{7}; at < end; at += 8)
    {
      const u8* const chunk = reinterpret_cast<const u8*>(at);
      u32 slot = static_cast<u32>((at >> 3) * 2654435761u >> 20);
      while (host[slot] && host[slot] != chunk)
        slot = (slot + 1) % host.size();
      if (!host[slot])
      {
        host[slot] = chunk;
        std::memcpy(&value[slot], chunk, 8);
        read_mask[slot] = 0;
        write_mask[slot] = 0;
        code_mask[slot] = 0;
        used[count++] = static_cast<u16>(slot);
      }
      // The first byte is the lowest of the u64.
      const u32 first = start > at ? static_cast<u32>(start - at) : 0;
      const u32 last = std::min<u32>(static_cast<u32>(end - at), 8);
      const u64 touched = (~u64{0} >> (64 - 8 * (last - first))) << (8 * first);
      if (code)
        code_mask[slot] |= touched;
      else if (write)
        write_mask[slot] |= touched;
      else if (defer && size == 4 && first + 4 <= 8)
        last_load = {slot, touched & ~write_mask[slot]};
      else
        read_mask[slot] |= touched & ~write_mask[slot];
    }
  }
  void Undo()
  {
    for (u32 i = 0; i < count; i++)
      WriteBytes(const_cast<u8*>(host[used[i]]), value[used[i]], write_mask[used[i]]);
  }
};
Recorder s_recorder;

// What a round may depend on or change besides memory and general purpose registers: what address
// translation depends on, and the groups of registers that it uses. What it doesn't use may have
// any value (a scratch register that an interrupt handler left, another thread's floating point).
enum RegisterGroup : u32
{
  USES_FP = 1 << 0,
  USES_CTR = 1 << 1,
  USES_XER = 1 << 2,
  USES_SRR = 1 << 3,
  USES_SPRG = 1 << 4,
  USES_GQR = 1 << 5,
  USES_RESERVATION = 1 << 6,
};

void GetRegisters(const PowerPCState& ppc, u32 used, std::vector<u32>* out)
{
  out->clear();
  const auto add = [out](const u32* from, size_t count) {
    out->insert(out->end(), from, from + count);
  };
  const auto add_sprs = [&](u32 first, u32 count) { add(&ppc.spr[first], count); };
  // It has several forms for the same value.
  out->push_back(ppc.cr.Get());
  out->push_back(ppc.msr.Hex);
  out->push_back(static_cast<u32>(ppc.feature_flags));
  out->push_back(ppc.Exceptions);
  add_sprs(SPR_LR, 1);
  add(ppc.sr.data(), ppc.sr.size());
  add_sprs(SPR_SDR, 1);
  add_sprs(SPR_IBAT0U, 16);
  add_sprs(SPR_IBAT4U, 16);
  add_sprs(SPR_HID0, 1);
  add_sprs(SPR_HID2, 1);
  add_sprs(SPR_HID4, 1);
  add_sprs(SPR_WPAR, 1);
  add_sprs(SPR_MMCR0, 1);
  add_sprs(SPR_MMCR1, 1);
  // Stores end a reservation.
  out->push_back(ppc.reserve);
  if (used & USES_RESERVATION)
    out->push_back(ppc.reserve_address);
  if (used & USES_FP)
  {
    out->push_back(ppc.fpscr.Hex);
    add(reinterpret_cast<const u32*>(ppc.ps), sizeof(ppc.ps) / (sizeof(u32)));
  }
  if (used & USES_CTR)
    add_sprs(SPR_CTR, 1);
  if (used & USES_XER)
    out->push_back(ppc.GetXER().Hex);
  if (used & USES_SRR)
    add_sprs(SPR_SRR0, 2);
  if (used & USES_SPRG)
    add_sprs(SPR_SPRG0, 4);
  if (used & (USES_GQR | USES_FP))
    add_sprs(SPR_GQR0, 8);
}

// Whether an instruction only changes registers that GetRegisters knows and memory. Adds the groups
// that it uses.
bool IsPlainInstruction(UGeckoInstruction inst, const GekkoOPInfo& info, u32* used)
{
  switch (info.type)
  {
  case OpType::Integer:
    // The carry, the summary overflow.
    *used |= USES_XER;
    return true;
  case OpType::CR:
    return true;
  case OpType::Load:
  case OpType::Store:
    // lwarx, stwcx., and the string instructions, whose length is in XER
    if (inst.OPCD == 31)
      *used |= USES_RESERVATION | USES_XER;
    return true;
  case OpType::LoadFP:
  case OpType::StoreFP:
  case OpType::LoadPS:
  case OpType::StorePS:
  case OpType::DoubleFP:
  case OpType::SingleFP:
  case OpType::PS:
    *used |= USES_FP | USES_XER;
    return true;
  case OpType::Branch:
    *used |= USES_CTR;
    return true;
  default:
    break;
  }
  if (inst.OPCD == 46 || inst.OPCD == 47)  // lmw, stmw
    return true;
  if (inst.OPCD == 19 && inst.SUBOP10 == 50)  // rfi
  {
    *used |= USES_SRR;
    return true;
  }
  if (inst.OPCD == 19)
    return inst.SUBOP10 == 150;  // isync
  if (inst.OPCD != 31)
    return false;
  switch (inst.SUBOP10)
  {
  case 512:  // mcrxr
    *used |= USES_XER;
    return true;
  case 19:   // mfcr
  case 83:   // mfmsr
  case 144:  // mtcrf
  case 146:  // mtmsr
  case 598:  // sync
  case 854:  // eieio
    return true;
  case 339:  // mfspr
  case 467:  // mtspr
    switch (const u32 spr = (inst.SPRU << 5) | (inst.SPRL & 0x1F))
    {
    case SPR_LR:
      return true;
    case SPR_CTR:
      *used |= USES_CTR;
      return true;
    case SPR_XER:
      *used |= USES_XER;
      return true;
    case SPR_SRR0:
    case SPR_SRR1:
      *used |= USES_SRR;
      return true;
    case SPR_HID2:
      return inst.SUBOP10 == 339;
    default:
      if (spr >= SPR_SPRG0 && spr < SPR_SPRG0 + 4)
        *used |= USES_SPRG;
      else if (spr >= SPR_GQR0 && spr < SPR_GQR0 + 8)
        *used |= USES_GQR;
      else
        return false;
      return true;
    }
  default:
    return false;
  }
}

// The general purpose registers that a plain instruction reads and writes.
void GetGprs(UGeckoInstruction inst, const GekkoOPInfo& info, u32* in, u32* out)
{
  *in = *out = 0;
  if ((info.flags & FL_IN_A) || ((info.flags & FL_IN_A0) && inst.RA != 0))
    *in |= 1u << inst.RA;
  if (info.flags & FL_IN_B)
    *in |= 1u << inst.RB;
  if (info.flags & FL_IN_C)
    *in |= 1u << inst.RC;
  if (info.flags & FL_IN_S)
    *in |= 1u << inst.RS;
  if (info.flags & FL_OUT_A)
    *out |= 1u << inst.RA;
  if (info.flags & FL_OUT_D)
    *out |= 1u << inst.RD;
  if (inst.OPCD == 46)  // lmw
    *out |= ~0u << inst.RD;
  if (inst.OPCD == 47)  // stmw
    *in |= ~0u << inst.RS;
}

bool LogEnabled()
{
  static const bool enabled = std::getenv("DOLPHIN_JITWASM_WAIT_LOG") != nullptr;
  return enabled;
}
}  // namespace

namespace JitWasmVerify
{
bool g_recording = false;

void OnTouch(const void* host, u32 size, bool write)
{
  s_recorder.Touch(static_cast<const u8*>(host), size, write);
}

void OnRecordedHardware()
{
  s_recorder.hardware = true;
}
}  // namespace JitWasmVerify

JitWasmWaitRounds::JitWasmWaitRounds(Core::System& system)
    : m_system(system), m_enabled(std::getenv("DOLPHIN_JITWASM_NO_WAIT_SKIP") == nullptr &&
                                  std::getenv("DOLPHIN_JITWASM_VERIFY") == nullptr)
{
}

JitWasmWaitRounds::Stats JitWasmWaitRounds::s_stats;

u32 JitWasmWaitRounds::HashRegisters() const
{
  const PowerPCState& ppc = m_system.GetPPCState();
  u32 hash = ppc.pc * 2654435761u + ppc.spr[SPR_LR];
  for (const u32 r : ppc.gpr)
    hash = (hash ^ r) * 16777619u + (hash >> 15);
  return hash ? hash : 1;
}

bool JitWasmWaitRounds::IsSameState(const Round& round) const
{
  const PowerPCState& ppc = m_system.GetPPCState();
  if (ppc.pc != round.pc)
    return false;
  for (u32 r = 0; r < 32; r++)
  {
    if ((round.gprs_read >> r & 1) != 0 && round.gprs[r] != ppc.gpr[r])
      return false;
  }
  const auto unchanged = [](const std::vector<Bytes>& bytes) {
    for (const Bytes& b : bytes)
    {
      u64 value;
      std::memcpy(&value, b.host, 8);
      if ((value & b.mask) != b.value)
        return false;
    }
    return true;
  };
  if (!unchanged(round.reads) || !unchanged(*round.code))
    return false;
  static std::vector<u32> registers;
  GetRegisters(ppc, round.registers_used, &registers);
  return registers == round.registers;
}

void JitWasmWaitRounds::Skip()
{
  if (!m_enabled)
    return;
  m_timeslice++;
  PowerPCState& ppc = m_system.GetPPCState();

  // The analyzer's idle loops are skipped already.
  const u64 idle_ticks = m_system.GetCoreTiming().GetIdleTicks();
  if (idle_ticks != m_idle_ticks)
  {
    m_idle_ticks = idle_ticks;
    m_waiting = false;
    return;
  }
  // Nor are exception handlers loops: the loop goes on after them.
  if (ppc.pc < 0x3000 || ppc.Exceptions != 0 || ppc.pagetable_update_pending ||
      ppc.m_enable_dcache || (ppc.feature_flags & FEATURE_FLAG_PERFMON) != 0)
  {
    return;
  }

  const u32 key = (ppc.pc ^ std::rotl(ppc.gpr[1], 13)) * 2654435761u | 1;
  const u32 set = key >> 24;
  bool known = false;
  for (u32 i = set * ROUND_WAYS; i < (set + 1) * ROUND_WAYS; i++)
  {
    if (m_round_keys[i] != key)
      continue;
    if (IsSameState(m_rounds[i]))
    {
      SkipRounds(m_rounds[i]);
      return;
    }
    known = true;
  }

  // Elsewhere in a loop that was just skipped, most likely: try at once. Otherwise where a round
  // was proved from another state, or the registers were the same not long ago.
  const auto due = [this](const Pause& pause) {
    return static_cast<s32>(m_timeslice - pause.next) >= 0;
  };
  Pause* pause = nullptr;
  if (!m_waiting)
  {
    if (known && due(m_retry))
    {
      pause = &m_retry;
    }
    else
    {
      if (!due(m_look))
        return;
      m_look.next = m_timeslice + LOOK_INTERVAL;
      const u32 hash = HashRegisters();
      Seen& seen = m_seen[hash % m_seen.size()];
      const bool again = seen.hash == hash && m_timeslice - seen.timeslice <= SEEN_TIMESLICES;
      seen = {hash, m_timeslice};
      if (!again)
        return;
      pause = &m_look;
    }
  }

  s_stats.tries++;
  // Most of a loop's rounds are of a length.
  const u32 max_instructions =
      pause == &m_look ? MAX_INSTRUCTIONS : std::min(m_longest_round * 2, MAX_INSTRUCTIONS);
  if (!RunRound(&m_new_round, max_instructions))
  {
    // After waiting it just means that the wait is over.
    m_waiting = false;
    if (pause)
    {
      pause->length = std::clamp(pause->length * 2, FIRST_PAUSE, MAX_PAUSE);
      pause->next = m_timeslice + pause->length;
    }
    return;
  }
  s_stats.proofs++;
  if (pause)
    pause->length = 0;
  const u32 index = set * ROUND_WAYS + m_next_way++ % ROUND_WAYS;
  std::swap(m_rounds[index], m_new_round);
  m_round_keys[index] = key;
  SkipRounds(m_rounds[index]);
}

// Runs one round in the Interpreter, and undoes it. Whether it ends in a state that it starts from.
bool JitWasmWaitRounds::RunRound(Round* round, u32 max_instructions)
{
  PowerPCState& ppc = m_system.GetPPCState();
  Interpreter& interpreter = m_system.GetInterpreter();
  alignas(16) static u8 before[STATE_SIZE];
  std::memcpy(before, static_cast<const void*>(&ppc), STATE_SIZE);
  const u32 start_pc = ppc.pc;
  const u32 start_sp = ppc.gpr[1];

  const char* reason = "too long";
  s_recorder.Clear();
  u32 cycles = 0;
  u32 instructions = 0;
  u32 used = 0;
  static std::vector<u32> registers;
  bool same = false;
  UGeckoInstruction inst{};
  {
    const Core::CPUThreadGuard guard(m_system);
    JitWasmVerify::g_recording = true;
    while (instructions < max_instructions && s_recorder.count < MAX_CHUNKS)
    {
      // Two rounds have to fit, or there is nothing to gain.
      if (static_cast<s64>(cycles) * 2 >= ppc.downcount)
      {
        reason = "longer than the timeslice";
        break;
      }
      if (HLE::TryReplaceFunction(m_system.GetPPCSymbolDB(), ppc.pc, PowerPC::CoreMode::JIT))
      {
        reason = "HLE";
        break;
      }
      s_recorder.code = true;
      inst = UGeckoInstruction{PowerPC::MMU::HostRead<u32>(guard, ppc.pc)};
      s_recorder.code = false;
      const GekkoOPInfo* const info = PPCTables::GetOpInfo(inst, ppc.pc);
      if (s_recorder.hardware || !IsPlainInstruction(inst, *info, &used) ||
          ((info->flags & FL_USE_FPU) != 0 && !ppc.msr.FP))
      {
        reason = "instruction";
        break;
      }
      u32 gprs_in, gprs_out;
      GetGprs(inst, *info, &gprs_in, &gprs_out);
      for (const int r : BitSet32(gprs_in))
        s_recorder.UseGpr(r);
      s_recorder.defer = inst.OPCD == 32;  // lwz
      s_recorder.last_load = {};
      ppc.npc = ppc.pc + 4;
      Interpreter::RunInterpreterOp(interpreter, inst);
      s_recorder.defer = false;
      for (const int r : BitSet32(gprs_out))
        s_recorder.WriteGpr(r, s_recorder.last_load);
      if (s_recorder.hardware || ppc.Exceptions != 0)
      {
        reason = s_recorder.hardware ? "hardware" : "exception";
        break;
      }
      ppc.pc = ppc.npc;
      cycles += info->num_cycles;
      instructions++;
      if (ppc.pc == start_pc && ppc.gpr[1] == start_sp)
      {
        const PowerPCState& start = *reinterpret_cast<const PowerPCState*>(before);
        bool same_gprs = true;
        for (const int r : BitSet32(s_recorder.gprs_read))
          same_gprs = same_gprs && ppc.gpr[r] == start.gpr[r];
        if (!same_gprs)
          continue;
        GetRegisters(start, used, &round->registers);
        GetRegisters(ppc, used, &registers);
        if (registers == round->registers)
        {
          same = true;
          break;
        }
      }
    }
    JitWasmVerify::g_recording = false;
  }

  const u32 end_pc = ppc.pc;
  std::string changes;
  std::vector<Bytes> code;
  round->reads.clear();
  round->writes.clear();
  if (same)
  {
    round->gprs_read = s_recorder.gprs_read;
    round->gprs_written = s_recorder.gprs_written;
    std::copy_n(reinterpret_cast<const PowerPCState*>(before)->gpr, 32, round->gprs.begin());
    std::copy_n(ppc.gpr, 32, round->gprs_result.begin());
    // A register that still has a loaded word at the end uses it.
    for (u32 r = 0; r < 32; r++)
      s_recorder.UseLoad(r);
    for (u32 i = 0; i < s_recorder.count; i++)
    {
      const u32 slot = s_recorder.used[i];
      u64 value;
      std::memcpy(&value, s_recorder.host[slot], 8);
      const u64 read_mask = s_recorder.read_mask[slot];
      const u64 write_mask = s_recorder.write_mask[slot];
      const u64 code_mask = s_recorder.code_mask[slot];
      if (((value ^ s_recorder.value[slot]) & (read_mask | code_mask)) == 0)
      {
        u8* const host = const_cast<u8*>(s_recorder.host[slot]);
        if (code_mask != 0)
          code.push_back({host, code_mask, value & code_mask});
        if (read_mask != 0)
          round->reads.push_back({host, read_mask, value & read_mask});
        if (write_mask != 0)
          round->writes.push_back({host, write_mask, value & write_mask});
        continue;
      }
      same = false;
      reason = "memory";
      if (!LogEnabled())
        break;
      changes += fmt::format(" {:08x}: {:016x} -> {:016x}",
                             s_recorder.host[slot] - m_system.GetMemory().GetRAM(),
                             Common::swap64(s_recorder.value[slot]), Common::swap64(value));
    }
  }
  s_recorder.Undo();
  std::memcpy(static_cast<void*>(&ppc), before, STATE_SIZE);

  if (LogEnabled())
  {
    static u32 lines = 0;
    if (lines++ < 400)
    {
      std::fprintf(stdout,
                   "[wait] %08x: %s after %u instructions, %u cycles, %u chunks, at %08x %08x%s\n",
                   start_pc, same ? "same" : reason, instructions, cycles, s_recorder.count, end_pc,
                   inst.hex, changes.c_str());
    }
  }
  if (!same)
    return false;

  round->code = ShareCode(std::move(code));
  m_longest_round = std::max(m_longest_round, instructions);
  round->pc = start_pc;
  round->cycles = cycles;
  round->registers_used = used;
  return true;
}

std::shared_ptr<const std::vector<JitWasmWaitRounds::Bytes>>
JitWasmWaitRounds::ShareCode(std::vector<Bytes> code)
{
  std::sort(code.begin(), code.end(),
            [](const Bytes& a, const Bytes& b) { return a.host < b.host; });
  for (const auto& known : m_codes)
  {
    if (known && *known == code)
      return known;
  }
  auto& entry = m_codes[m_next_code++ % m_codes.size()];
  entry = std::make_shared<const std::vector<Bytes>>(std::move(code));
  return entry;
}

void JitWasmWaitRounds::SkipRounds(const Round& round)
{
  m_waiting = true;
  PowerPCState& ppc = m_system.GetPPCState();
  // The timeslice has to end in the round it would end in.
  const u32 rounds = static_cast<u32>(ppc.downcount - 1) / round.cycles;
  if (rounds == 0)
    return;
  for (const int r : BitSet32(round.gprs_written))
    ppc.gpr[r] = round.gprs_result[r];
  for (const Bytes& b : round.writes)
    WriteBytes(b.host, b.value, b.mask);
  s_stats.skips++;
  s_stats.rounds += rounds;
  s_stats.cycles += u64{rounds} * round.cycles;
  m_system.GetCoreTiming().IdleFor(static_cast<int>(rounds * round.cycles));
  m_idle_ticks = m_system.GetCoreTiming().GetIdleTicks();
}
