

---

## Session 4 addendum — Step 2 deep-dive: CORRECTED execution model (IMPORTANT)

The earlier model ("post-dirty fast paths keep running on garbage; replay at block exit overwrites
everything") is **UNSOUND**. Post-dirty fast-path writes pollute state that replayed *earlier* ops
read from memory:

1. **Guest memory**: post-dirty `stfd` (fast path executes, mapped RAM) writes a garbage value;
   replay re-runs an *earlier* `lfs` from the same address → reads the garbage → wrong result that
   propagates. (Store-then-load ordering within the block breaks replay.)
2. **ps registers**: post-dirty FP arith writes garbage to `ppc.ps`; an earlier replayed op that
   reads the same register (before its writer is replayed) reads garbage.
3. **CTR**: a fall-through `bdnz` decrements CTR in memory on the fast path; replay re-runs the
   branch → decrements CTR *again* (and may flip the taken decision).

### Corrected model: mark-and-exit (per-op dirty check)

- Mark sites emit only `block_slow |= 1` (no interpreter execution — replay runs the op later).
- After an op whose emission *can* mark (tracked by a compile-time `op_may_go_slow` flag set by
  `MarkBlockSlow()`), the main loop emits `EmitDirtyCheck()`:
  `If(block_slow) { FlushGprs(written_gprs); FlushCRs(written_crs); EmitReplay(); <exception check>; ReloadGprs(written_gprs); ReloadCRs(written_crs); EndBlockFromNpcImpl(); }`.
- Because the check exits immediately, **block_slow == 0 is guaranteed at every op boundary**:
  - the deferred-FPU flag (bit 2) and replay prologue FPU recheck are UNNECESSARY — the existing
    FPU check stays as-is;
  - EndBlockTo/EndBlockToLocal/EndBlockFromNpc need NO replay wrappers;
  - post-dirty ops never execute → no ps/guest-memory pollution; flush-before-replay sees only
    clean (correct) locals.
- Replay re-runs ops 0..i inclusive (i = marking op): StoreConst pc/npc + `GetInterpreterOp` call +
  npc-divergence break (`I32Ne`→If→Br) + exception break (any nonzero `Exceptions` → BrIf break).
  Break paths StoreConst(&ppc.pc, op.address) so the exit's CheckExceptions kind has the right pc;
  wrapper exit check masks DSI|PROGRAM|FPU_UNAVAILABLE → `ExitBlock(CheckExceptions)`.
- `written_gprs`/`written_crs` at emit time vs. the full set: consistent — registers only written
  by *later* ops keep locals == memory == entry value on the dirty path (later ops never ran).
- Replay snapshot: when batching, CompileBlock fills `instructions[index_base + i] = op.inst` for
  every non-skip op (EmitInterpreterCall no longer fills it in batch mode).

### Branch handling in batch mode (CTR fix)

- Conditional branches that decrement CTR — OPCD 16 with `(inst.BO & BO_DONT_DECREMENT_FLAG) == 0`,
  and bclr (19/16) with `(inst.BO_2 & ...) == 0` — must **force-exit on both paths** in batch mode:
  taken → `EndBlockTo(target)`, not-taken → `EndBlockTo(op.address + 4)`, and end the block
  (`unconditional = true` out-param reused as "block ends here"). Cost: one extra exit per loop
  *exit* (taken branches already exited every iteration) — negligible.
- CR-only conditional branches (no CTR decrement; also bcl 19/528 — `allow_ctr=false`) MAY fall
  through: replay is safe (same inputs → same decision → npc = addr+4 → no divergence).
- Yield blr (0x4E800020): HelperYieldReturn side effect runs on the clean path then exits — fine.

### Mark-site conversion table (all under the main loop's EmitInline)

| Site | Ops | Conversion |
|---|---|---|
| `FastOrInterpreter` (2243) | int alu/cmp, FP compares | batch → `MarkBlockSlow()` only |
| `FPMemoryAccess` (2460) | lfs/lfsu/lfd/lfdu/stfs…/stfdu…, indexed | skip gather-pipe section when batching (`store && c.gather_pipe_page && !batching`); fallback → mark. Mapped-RAM fast path kept (clean = correct; replay re-store idempotent; MMIO/unmapped never fast). |
| `EmitQuantizedLoadStore` (~2530) | psq_l/st w/ integer type | same gather-pipe skip; fallback (2606) → mark; HelperQuantizeStore/DequantizeLoad fast path kept. |
| Main loop `!inlined` (4078) | anything EmitInline declines | batch → mark |
| `SupervisorOnly` (3594/3733/3767) | mfspr/mtspr (339/467) | **excluded by whitelist — no conversion** |
| `EmitLoadStoreMultiple` fallback (1548) | lmw/stmw (46/47) | **excluded — no conversion** |
| rfi / mtmsr (EmitRfi/EmitMtmsr) | 19/50, 31/146 | **excluded by whitelist — no conversion** |
| sc/tw/trap/dcbf | not whitelisted | excluded — blocks rejected by analysis |

### Step 2 wiring decision

All mark sites + replay machinery land in step 2, so `batching = FPBatchingEnabled() &&
AnalyzeBatchSafe(...)` (current wiring) is COMPLETE in step 2 — testable now via
`DOLPHIN_JITWASM_FP_BATCH=1` (Mario Kart Wii .rvz ready in C:\dev\dolphin\build\wasm-tests).
Step 3 then narrows to FP-family-only mode, tunes, and makes it default. The doc's earlier
"keep batching false in step 2" caution is superseded: the machinery is whole, not partial.

### Remaining verifications before/while coding

- `LoadCRBit` reads the cr *local* (flush-before-replay makes it correct) — confirm.
- `FPMemoryAccess` call sites 2614/2645/2700: whether any pass a custom `fallback` (6th arg) and
  what it does (must be mark-converted too if it executes anything impure).
- `StoreConst`, `FlushCRs`, `EmitIdle`, `BrIf` definitions (emit patterns).


---

## Step 2 implementation record (session 4)

**Model (final):** mark-and-exit. A fast path that can't run an instruction sets `block_slow`
instead of calling the Interpreter (`MarkBlockSlow`). The main loop emits `EmitDirtyCheck` after
every op that can mark (`op_may_go_slow` flag): if the mark is set, `EmitReplay` re-runs ops
`[0, replay_count)` through the raw Interpreter (snapshot words in `instructions[index_base+i]`),
breaking on npc divergence or a raised exception, then the block exits via
`ExitBlock(CheckExceptions)` / `EndBlockFromNpc`. Because the check sits immediately after the
marking op and all post-dirty fast paths are pure, `block_slow == 0` holds at every op boundary:
no deferred-FPU-flag needed (the FPU-unavailable check is untouched), no post-dirty writes, replay
inputs are exactly the clean state.

**Changes in JitWasm.cpp:**
- Members: `op_may_go_slow`, `replay_count`, `replay_index_base`, `replay_buffer` (declared with
  the batching methods); `block_slow` local reused from step 1, reset at each block's code start.
- `MarkBlockSlow` / `EmitReplay` / `EmitDirtyCheck` (before `EmitInterpreterCall`).
- Converted mark sites: `FastOrInterpreter`, `FPMemoryAccess` fallback (batch takes precedence over
  any custom `fallback` lambda), `EmitQuantizedLoadStore` fallback, main-loop `!inlined`.
  Gather-pipe fast-path sections skipped when batching in both FP-memory emitters (double FIFO
  writes on replay otherwise).
- CTR safety: conditional branches that decrement CTR (OPCD 16 with `(BO &
  BO_DONT_DECREMENT_FLAG) == 0`; `bclr` with `BO_2`) force-exit on BOTH paths when batching
  (`Else -> EndBlockTo(op.address + 4)`, `unconditional = true`) — a replayed fall-through would
  decrement CTR twice. CR-only branches fall through safely.
- Snapshot fill + `block_slow` reset before the main loop; `replay_count = i + 1` per dirty check.
- `SupervisorOnly` / `EmitRfi` / `EmitMtmsr` / load-store-multiple Interpreter sites are all
  excluded by the step-1 whitelist (mfspr/mtspr/rfi/mtmsr/lmw/stmw not batch-safe) — untouched.

**Build:** `JitWasm.cpp.o` compiles clean (only two pre-existing `-Wshadow` warnings). Full wasm
build + Mario Kart Wii test pending; step 3 = default-on decision + perf tuning.

**Gotcha:** ninja needs emsdk's Python on PATH (`/c/dev/emsdk/python/3.13.3_64bit`) or the
WindowsApps stub hijacks `em++`.

---

## Session 5 addendum — region gating + debug dump hook

**Region gating (`FPBatchingEnabled() && !region`).** Region functions share the `block_slow`
local across sub-blocks and re-enter through the dispatch BrTable; the replay path there faulted
in the Interpreter on long runs (signature: replay exits landed mid-region). Region mode itself is
proven clean (matches control checksums and gives the regions speedup), so batching is limited to
plain (non-region) blocks until the region interaction is debugged. Non-region + batching on MKW
ran 130-140% speed over 180s with no faults; region + batch is the open work item.

**Debug hook.** When `dolphin_jit_wasm_install` returns 0 (module rejected), the bytes are dumped
to `$DOLPHIN_JITWASM_DUMP_DIR/failed_<pc>.wasm` for post-mortem (`wasm-validate` /
`wasm2wat`). Kept: cheap (only on failure), invaluable for the region debugging next.

**Test matrix (this session):**
- selftest seeds 1-8 x {interp, ci, jit, noreg} with `DOLPHIN_JITWASM_FP_BATCH=1`: checksums vs
  selftest_expected.txt (jit = region path = gating-neutral control; noreg = batch active).
- MKW on node b (100.106.34.55), 150s, NO_REGIONS control vs NO_REGIONS+FP_BATCH A/B
  (`run_remote.ps1 -FpBatch` switch added for this).

**Memory default.** `DOLPHIN_WASM_INITIAL_MEMORY` 1536MB -> 512MB (MKW verified on 256MB initial
with ALLOW_MEMORY_GROWTH; 512MB keeps browser/machine commit down, growth is lazy).


## Session 5 status (in flight)

- Region batching gated behind `DOLPHIN_JITWASM_BATCH_REGIONS` env override (default off; the
  gate exists because region+batch faulted on long runs). `BatchRegionsAllowed()` next to
  `FPBatchingEnabled()`.
- Harness: `run_remote.ps1` gained `-FpBatch`; `run_tests.sh` got a local-mode no-op
  `flush_remote` (was "command not found" noise).
- **Selftest with FP_BATCH=1 (gated build): 32/32 checksums match** (region variant = control
  behavior, noreg variant exercises the replay path).
- Selftest with FP_BATCH=1 + BATCH_REGIONS=1: running (fault repro / checksum gate for
  region+batch).
- MKW 150s A/B on node b (same build, sequential, cold boot): noreg control median 104%,
  noreg+batch median 561% -- BUT confounded: control compiled 50232 blocks vs batch 10033
  (different game phases; batch run sat in menu/attract at ~530%, control reached racing).
  Not a confirmed 5x. Phase-matched 600s sequential A/B (ab2_ctrl_nr.log / ab2_batch_nr.log
  on node b) is running to settle it.
- Bench (local, today): control vs FP_BATCH=1 within noise (+-5%); noreg+batch ~+4% on
  bench/blocks. Old baseline (608% bench_jitwasm) is ~18% above today's machine state
  (memory pressure; CI runs dropped equally) -- baselines are not comparable across sessions.
- MKW image uploading to node a (100.93.224.52) for a parallel region+batch 600s run.
- RESOLVED: `instructions 0.0M blocks 0.0M` is expected -- counters are compiled in only when
  `DOLPHIN_JITWASM_COUNT` is set (CountInstructions(), JitWasm.cpp ~line 4560 area); the
  increment sites are wasm-global add/store pairs emitted per block. Set that env var on a
  run to get per-run instruction/block totals. Not a bug; no action.
