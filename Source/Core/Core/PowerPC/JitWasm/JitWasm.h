// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <iosfwd>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Common/CommonTypes.h"
#include "Common/RangeSet.h"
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

  void Jit(u32 address) override;
  bool DoJit(u32 address, JitBlock* b, u32 nextPC) override;
  void OnBlockDestroyed(const JitBlock& block) override;
  void WriteLinkBlock(const JitBlock::LinkData& source, const JitBlock* dest) override;
  void ClearCache() override;
  // Generated code doesn't keep ppc_state.pc up to date, so CompileExceptionCheck would invalidate
  // whatever block pc last named; and it doesn't read the exception address sets anyway.
  bool UsesExceptionAddresses() const override { return false; }
  // Called by generated code when downcount ran out at an exit to `target`: starts the next
  // timeslice (CoreTiming::Advance) with pc = npc = target, and returns whether the code can go
  // on to the block at `target` instead of returning to the dispatcher.
  bool ContinueTimeslice(u32 target);

  const char* GetName() const override { return "WebAssembly JIT"; }

  // Guest instructions run by generated code so far, if $DOLPHIN_JITWASM_COUNT is set (counted
  // per block entry, so blocks left early count fully).
  static u64 GetExecutedInstructions();
  static u64 GetExecutedBlocks();
  // Block exits so far: through a link slot, the fast block map, back to the dispatcher, and to
  // the exception check.
  static std::array<u64, 7> GetExitCounts();
  // Debug: blocks compiled and full cache clears so far, and the bytes of WebAssembly and the
  // number of functions installed now.
  static std::array<u64, 4> GetCompileCounts();
  // Debug: returns from OSYieldThread, and how many skipped to the next event.
  static std::array<u64, 2> GetYieldCounts();
  // Debug: writes the most run blocks to $DOLPHIN_JITWASM_PROFILE, if set.
  static void WriteBlockProfile();

  // Code is specialized for values registers have when it's compiled (the GQRs of psq_l and
  // psq_st). When the instruction at `address` keeps finding other values, its blocks are
  // compiled again, a limited number of times: generated code calls Respeculate.
  bool MayRespeculate(u32 address) const;
  void Respeculate(u32 address);
  // The entry stub of the block at `address` has run often: the block gets a region of its own
  // (see RegionEntry).
  void PromoteStub(u32 address);

private:
  struct RunWasmBlockOperands
  {
    void (*function)();
    // Runs from the dispatcher, up to HOT_SAMPLES (see RunWasmBlock).
    u32 samples;
  };
  static s32 RunWasmBlock(PowerPC::PowerPCState& ppc_state, const RunWasmBlockOperands& operands);

  // The browser compiles a function at its first call, which takes as long as installing it
  // did. So a helper thread calls the functions of a new module first (see
  // dolphin_jit_wasm_install), and until it has, their blocks run as Cached Interpreter code,
  // which follows this callback. Then the callback becomes RunWasmBlock: the start of the
  // operands is the same.
  struct RunNewWasmBlockOperands
  {
    void (*function)();
    u32 samples;
    JitWasm* jit;
    JitBlock* block;
    // The module's number (see InstallBatch).
    u32 module;
  };
  static s32 RunNewWasmBlock(PowerPC::PowerPCState& ppc_state,
                             const RunNewWasmBlockOperands& operands);

  // Blocks start in the Cached Interpreter and are compiled to WebAssembly once they have run
  // m_tier_up_runs times (see DoJit).
  struct CountRunOperands
  {
    JitWasm* jit;
    const JitBlock* block;
    u32 runs;
    // When it got hot, or had the last m_urgent_runs runs: microseconds, wrapping around.
    u32 since_us = 0;
    // The runs that make it hot: m_tier_up_runs, or more when it got there while JitWasm was busy
    // compiling (see IsBusyCompiling).
    u32 hot_runs = 0;
  };
  static s32 CountRun(PowerPC::PowerPCState& ppc_state, const CountRunOperands& operands);
  // Whether so much was compiled lately, or is due, that only the hottest blocks should be now.
  bool IsBusyCompiling(s64 now_us) const;
  // The cold block at an address that has run often enough to be compiled, or nullptr.
  JitBlock* GetPendingBlock(u32 address);

  // Builds one module of the functions compiled since the last, and installs it: their function
  // pointers work from then on.
  void InstallBatch();


public:
  // The functions compiled since the last module was installed (see InstallBatch).
  struct ModuleBatch;

  // One block of a region compiled into one function (see GatherRegion).
  struct RegionBlock
  {
    const PPCAnalyst::CodeBuffer* code_buffer;
    u32 num_instructions;
    bool broken;
    u32 start;
    u32 next_pc;
  };

private:
  // Memory a block's generated code refers to, which must live as long as the function.
  struct BlockData
  {
    // Instruction words passed to Interpreter functions.
    std::unique_ptr<UGeckoInstruction[]> instructions;
    // Link slots: function pointers of the blocks that exits with fixed targets go to, or 0
    // (JitBlock::LinkData::exitPtrs points here).
    std::unique_ptr<u32[]> link_slots;
    // Inline caches of dynamic exits (4 words each).
    std::unique_ptr<u32[]> exit_caches;
    // How often the function's specialized code didn't apply (see Respeculate).
    std::unique_ptr<u32> speculation_misses;
    // Size of the function's module.
    u32 code_size = 0;
    // The number of the module the function is in (see m_modules).
    u32 module = 0;
    // The block it is the function of.
    JitBlock* block = nullptr;
    // Addresses this function is the m_region_entries entry of, and the entry stubs (their
    // functions) that enter it. For a stub: the function it enters, and that with the block to
    // start at.
    std::vector<u32> region_entries;
    std::vector<void (*)()> stubs;
    void (*owner)() = nullptr;
    u32 owner_entry = 0;
  };

  // A block that gets hot inside a region compiled earlier doesn't get a region of its own (most
  // of the same code again: every return from a call is such a block). The region's function
  // takes the block to start at as its parameter (see REGION_ENTRY_SHIFT in JitWasm.cpp), which
  // links and return address stack entries to the block pass directly. The dispatcher and inline
  // caches go through the block's own function, a stub that calls the region's with it. By the
  // block's address.
  struct RegionEntry
  {
    void (*function)();
    u32 index;
    CPUEmuFeatureFlags feature_flags;
    // Code the region was compiled from: a change to any of it invalidates the stub's block too.
    std::shared_ptr<const Common::RangeSet<u32>> ranges;
  };
  std::unordered_map<u32, RegionEntry> m_region_entries;
  // Blocks whose stubs ran often enough for a region of their own (see PromoteStub).
  std::unordered_set<u32> m_promoted_entries;
  // What CompileBlock found for the function it made, entered once the block is made.
  std::vector<std::pair<u32, RegionEntry>> m_new_region_entries;
  // Destroyed functions that stubs may still call: released, with the stubs' blocks, at the next
  // DoJit (see ReleaseOrphaned).
  struct Orphaned
  {
    void (*function)();
    std::vector<void (*)()> stubs;
  };
  std::vector<Orphaned> m_orphaned;
  void ReleaseOrphaned();

  // The engine frees a module only once all of its functions are released, so what counts
  // against the cache's limit is the size of every module that still has one.
  struct ModuleUse
  {
    u64 total = 0;
    u64 live = 0;
  };
  std::unordered_map<u32, ModuleUse> m_modules;
  u64 m_pinned_bytes = 0;
  void CountFunction(const BlockData& data);
  void DiscountFunction(const BlockData& data);

  // Instead of clearing a full cache, which has everything hot compiled again at once (a pause
  // of a second), only the functions that haven't run for a while go. AgeFunctions makes every
  // function wait for its next call from the dispatcher, like a new one (see RunNewWasmBlock);
  // EvictUnusedFunctions later destroys the blocks whose functions are still waiting, and the
  // rest of modules that are mostly gone, to get the pinned bytes down to `target`.
  void AgeFunctions();
  void EvictUnusedFunctions(u64 target);
  // Functions were aged, and are evicted once the pinned bytes pass m_evict_at.
  bool m_aging = false;
  u64 m_evict_at = 0;

  // Compiles the analyzed block (code_block / m_code_buffer) and returns a function pointer to
  // it, or nullptr. Fills `data` and the block's exits to link.
  void (*CompileBlock(u32 next_pc, BlockData& data, std::vector<JitBlock::LinkData>& links))();

  // The WebAssembly function of a block compiled by this JIT, or nullptr. `callable`: only if
  // the block runs it already (see RunNewWasmBlock).
  static void (*GetWasmFunction(const JitBlock& block, bool callable))();

  bool BlockHasFunctionHooks() const;

  // Adds blocks that the region's blocks branch to with fixed targets, close to the first block,
  // up to a size limit. Their code buffers are m_region_buffers.
  void GatherRegion(std::vector<RegionBlock>& blocks);
  // Analyzer output for the region's other blocks (the first is code_block / m_code_buffer).
  struct RegionAnalysis
  {
    PPCAnalyst::CodeBlock code_block;
    PPCAnalyst::CodeBuffer code_buffer;
    PPCAnalyst::BlockStats stats;
    PPCAnalyst::BlockRegStats gpa;
    PPCAnalyst::BlockRegStats fpa;
  };
  std::vector<std::unique_ptr<RegionAnalysis>> m_region_analysis;

  // Installed functions (by function pointer) and their data.
  std::unordered_map<void (*)(), BlockData> m_functions;
  // Bytes of WebAssembly in the installed functions' modules (see Jit).
  u64 m_code_bytes = 0;
  // Data of destroyed blocks, kept until the block cache has unlinked them and their functions
  // can't be running any more (see OnBlockDestroyed).
  std::vector<BlockData> m_block_data_to_free;
  // Times blocks were compiled again for the instruction at an address (see Respeculate).
  std::unordered_map<u32, u32> m_respeculations;
  // Addresses of blocks that have run m_tier_up_runs times. Kept when the cache is cleared.
  std::unordered_set<u32> m_hot_blocks;
  u32 m_tier_up_runs = 32;
  // When a game enters a new scene, thousands of blocks get hot within a second, most of them only
  // used to set it up. While that goes on, a block needs up to this many runs, and the rest is
  // compiled afterwards if it still runs (see CountRun). 0: always m_tier_up_runs.
  u32 m_busy_tier_up_runs = 1000;
  // JitWasm is busy for this many times as long as the compiling took, and with this many blocks
  // waiting. Loading a course in Mario Kart Wii loses 0.3 - 0.4 s instead of 1 s; the race is 0.5%
  // slower a minute later (1.2% with a factor of 4).
  u32 m_busy_factor = 10;
  u32 m_busy_pending_blocks = 64;
  s64 m_busy_until_us = 0;

  // The browser's cost of a module is mostly per module, not per function or byte (45
  // microseconds for a module of one function, 5 per function in a module of 64). So blocks that
  // get hot wait in the Cached Interpreter, in m_pending_blocks, until there are
  // m_batch_functions of them or the first has waited m_batch_wait_us: then they are compiled
  // into one module, in the order they got hot (see Jit).
  std::unique_ptr<ModuleBatch> m_batch;
  // Jit is compiling: DoJit leaves installing the module to it.
  bool m_batch_open = false;
  // Whether new functions wait for a helper thread's first call (see RunNewWasmBlock).
  bool m_first_calls_elsewhere = false;
  // $DOLPHIN_JITWASM_DETERMINISTIC (see the constructor).
  bool m_deterministic = false;
  // The other blocks of regions compiled lately, by address, with the number of the module the
  // region's function is in.
  std::unordered_map<u32, u32> m_new_region_blocks;
  std::vector<u32> m_pending_blocks;
  // The blocks that CountRun erased to have Jit compile them, and with them the pending blocks,
  // at their next run, and whether Jit is doing that.
  std::unordered_set<u32> m_due_blocks;
  s64 m_due_since_us = 0;
  bool m_compiling_pending = false;
  // A block that runs this often in this time while it waits for the batch is compiled at once,
  // alone (see CountRun), and the one that is due for that.
  u32 m_urgent_runs = 1000;
  s64 m_urgent_us = 4000;
  std::optional<u32> m_urgent_block;
  s64 m_pending_since_us = 0;
  // Up to 512 functions and a wait of 50 ms: the race of Mario Kart Wii is 0.7 - 0.9% faster than
  // with 64 and 4 ms (jumps between functions of one module are cheaper than between modules),
  // with the same pauses after a state load. Either one alone gains nothing.
  u32 m_batch_functions = 512;
  s64 m_batch_wait_us = 50000;
  // Blocks of a module the browser rejected: they stay in the Cached Interpreter.
  std::unordered_set<u32> m_failed_blocks;
};
