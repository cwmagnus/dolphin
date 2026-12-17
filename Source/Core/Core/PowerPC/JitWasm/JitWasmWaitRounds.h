// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

// Skips the rounds of loops in which a game waits for something only an event can change, where the
// analyzer's idle loop detection can't see it: a loop that calls functions, or threads that hand
// the CPU to each other until one of them has something to do (The Simpsons Game spent 65% of the
// CPU thread on that).
//
// Not a guess: one round is run in the Interpreter, which notes every byte of memory it reads,
// writes or executes. If the registers it uses and the memory it reads end up as they were, and the
// round touched no hardware and didn't read the time, then every further round does the same, until
// the timeslice ends. So the rounds that fit in the timeslice are only counted, and what they write
// is written once: emulation goes on exactly as if they had run.
class JitWasmWaitRounds
{
public:
  explicit JitWasmWaitRounds(Core::System& system);

  // At the start of a timeslice, with no exception pending: skips the rounds that fit in it, if the
  // CPU is in such a loop.
  void Skip();

  struct Stats
  {
    u64 tries = 0;
    u64 proofs = 0;
    u64 skips = 0;
    u64 rounds = 0;
    u64 cycles = 0;
  };
  static const Stats& GetStats() { return s_stats; }

private:
  // Bytes of memory: the ones in `mask` of the eight at `host`.
  struct Bytes
  {
    u8* host;
    u64 mask;
    u64 value;
    bool operator==(const Bytes&) const = default;
  };
  // A round that can go on forever: it ends in a state that it starts from.
  struct Round
  {
    u32 pc = 0;
    u32 cycles = 0;
    // General purpose registers it reads before it writes them, and the ones it writes. Their
    // values at the start, and at the end.
    u32 gprs_read = 0;
    u32 gprs_written = 0;
    std::array<u32, 32> gprs;
    std::array<u32, 32> gprs_result;
    // The others that it may depend on or change (see GetRegisters in the .cpp).
    u32 registers_used = 0;
    std::vector<u32> registers;
    // The instructions, the same list for all rounds of a loop.
    std::shared_ptr<const std::vector<Bytes>> code;
    // What it reads before it writes it, and what it has written at the end.
    std::vector<Bytes> reads;
    std::vector<Bytes> writes;
  };
  // Register states seen at the start of timeslices.
  struct Seen
  {
    u32 hash = 0;
    u32 timeslice = 0;
  };

  u32 HashRegisters() const;
  bool IsSameState(const Round& round) const;
  bool RunRound(Round* round, u32 max_instructions);
  std::shared_ptr<const std::vector<Bytes>> ShareCode(std::vector<Bytes> code);
  void SkipRounds(const Round& round);

  Core::System& m_system;
  bool m_enabled;
  u32 m_timeslice = 0;
  // When to try a round next, and how long to wait if that fails: anywhere, and where one was
  // proved before from another state.
  struct Pause
  {
    u32 next = 0;
    u32 length = 0;
  };
  Pause m_look;
  Pause m_retry;
  u64 m_idle_ticks = 0;
  bool m_waiting = false;
  // The most instructions in a round proved so far.
  u32 m_longest_round = 0;
  std::array<Seen, 1024> m_seen{};
  // A loop has many points where a timeslice can start, and a few variants from each (which thread
  // used the floating point registers last, say).
  static constexpr u32 ROUND_WAYS = 8;
  std::array<Round, 256 * ROUND_WAYS> m_rounds{};
  // Their addresses and stack pointers, mixed, 0 for none: most timeslices only look at these.
  alignas(64) std::array<u32, 256 * ROUND_WAYS> m_round_keys{};
  u32 m_next_way = 0;
  Round m_new_round;
  std::array<std::shared_ptr<const std::vector<Bytes>>, 64> m_codes;
  u32 m_next_code = 0;
  static Stats s_stats;
};
