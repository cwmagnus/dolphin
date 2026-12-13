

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

## Session 5 (2026-12-10晚) -- batched experiments round

Strategy (user): try multiple improvements at once, test batched; bisect only if a big jump shows.
Correctness gate on every batch: selftest checksums.

### Results so far
- Region+batch selftest (FP_BATCH=1 BATCH_REGIONS=1, local): 32/32 checksums match. Short
  workloads do not trigger the old region fault.
- Local bench back-to-back (same machine state): region control vs region+batch = NOISE
  (+-6%, mixed signs across 11 jobs; bench_jitwasm 608 vs 625, blocks 699 vs 744,
  fp_jitwasm_noreg 120 vs 113...). Batching does not move synthetic benches.
  Logs: bench_region_ctrl.log / bench_region_batch.log (repo root).
- 150s MKW A/B (contaminated by a zombie selftest process from 8:11PM stealing CPU, but both
  variants equally): control median 104% vs batch median 561%. CONFOUNDED: block counts diverged
  (control compiled 50k blocks = raced; batch 10k = stayed in light menu section). Not conclusive.
- Clean 600s A/B on node b (ab3_ctrl/ab3_batch, Core 6, cold boot, sequential): control done --
  median 105%, p10 56, p90 163, peak 1151, emulated 171.5s/600s wall. Batch run pending
  (marker C:\dev\dolphin\wasm-tests\ab3.done). THIS is the decisive noreg comparison.

### NEW FINDING: region+batch OOM (node a, first MKW run ever on that machine)
- MKW 600s region+batch (-Count) on node a: booted fine (86% speed, 3618 blocks compiled,
  counters worked) then crashed ~1min in: "Fatal process out of memory: Zone" (V8 compiler Zone).
- Node a has 24GB free RAM, node v24.16.0 (same as node b) -- not a RAM-shortage issue.
- Plain MKW control on node a (300s, Core 6): healthy, 18k+ blocks compiled, no OOM ->
  OOM is region+batch-specific.
- Mechanism hypothesis: in region mode every batched sub-block doubles emitted code inside one
  giant region function (inline fast path + per-op replay slow path with branch/exception
  checks). V8's wasm compiler allocates from Zones on huge functions -> Zone OOM. Also explains
  the session-4 "region+batch faults on long runs": same unbounded growth, different failure
  depending on workload. replay_buffer also points at the transient PPCAnalyst::CodeBuffer
  (JitWasm.cpp CompileBlock ~4106) -- suspect for region correctness too.
- Consequence: region+batch is NOT shippable as implemented; needs bounded region accumulation
  (split regions / replay without code doubling) before it can be considered. Gate stays.

### Harness fixes this session
- run_remote.ps1: -BatchRegions/-Count switches; param comma bug fixed (parser-verified);
  -Dol comment corrected (paths are /host/<name> via -HostDir, emscripten FS mount).
- Detached remote jobs: Start-Process from ssh does NOT survive channel close; use
  Invoke-CimMethod Win32_Process Create (WMI) + marker files. Runner scripts:
  runner_ab3.ps1 / runner_region_a.ps1 / runner_plain_a.ps1 (repo root, untracked).
- MKW runs MUST use -Core 6 (Core 0 = no JIT, 4% crawl, compiled 0 -- burned two launch rounds).
- kill_and_clean.ps1 kills node + runner powershells and clears logs/markers (repo root).
- Commits: e4d7656 (region gate+doc), fe986f5 (512MB), 62c6088 (harness switches).

### Session 6 (2026-12-11) -- corrections + relaunch
- **OOM repro CONFIRMED** (2nd data point): node a region+batch, `Fatal process out of memory:
  Zone` via `v8::base::FatalOOM`, crash ~2.5 min in, log mkw_region_batch.log (node a).
  Plain control on same machine never crashes -> batch-specific (giant region function).
- **Node b ab3 run was NOT clean-600s**: the previous session's belief that a batch arm was in
  flight was wrong. Facts on node b: ab3_ctrl.log exists (171.5s emulated, 51k blocks) but the
  run stopped after ~163s wall; ab3_batch.log never existed (only a stale 0-byte .err from an
  aborted first launch at 21:47:44); no ab3.done; no node/powershell running; no reboot since
  20:07. Cause of the runner death unknown (WMI launch should survive ssh drop). So the
  "median 105% control" is a valid ~170s-window control, not a 600s one.
- **A/B relaunched 21:52:19 node-b time** via WMI (rc=0, PID 4784 verified alive): ctrl 600s
  then batch 600s, markers ab3.done. ETA ~22:13 node-b time.
- Node a plain_a (300s control): at 163s emulated, 32.3k blocks compiled, speed ~77% -- still
  running, finishes ~00:55 node-a time.
- Instrumentation verified: [exits] breakdown (linked/map/cached/returned/downcount/exceptions/
  dispatcher entries) prints every 2s in PlatformHeadless when DOLPHIN_JITWASM_COUNT set;
  run_remote.ps1 has -Count switch. Profile via DOLPHIN_JITWASM_PROFILE (no runner switch yet).

### Next
1. ab3 A/B verdict (~22:13 node-b): batch >> control -> bisect; noise -> batching closes,
   default-on = NO (env-gated only).
2. Node a after plain_a: 300s MKW with -Count (default config) for the exit breakdown ->
   pick the next optimization target (what caps MKW at ~105%).
3. Compare node a vs node b plain profiles for machine spread.

### Region+batch OOM fix design (only if the A/B justifies batching)
Why it explodes: EmitDirtyCheck inlines EmitReplay after EVERY marking op, each window covering
[0, ops-so-far) -> emitted size O(markable_ops x block_len) (quadratic). Region functions chain
sub-blocks with a shared block_slow, so one function carries the whole region's quadratic blowup
and V8's TurboFan Zone dies (confirmed twice: `Fatal process out of memory: Zone`).
Key semantic: the FIRST mark exits the block through the replay, so only one window ever RUNS --
the emission at every marking op is dead weight for all but the first mark.
Fix options, cheapest first:
- **B4 native replay helper** (preferred): a C++ function in the module,
  `ReplayOps(interp, instructions, base, count, ppc*)`, that loops and calls
  `Interpreter::GetInterpreterOp(inst)` through a plain C function pointer (emscripten: table
  index, call_indirect -- same ABI as the emitter's type_ii Call). Each dirty check then emits
  O(1): flush regs, store base/count, call helper, handle exit. Removes the quadratic term
  entirely; no dynamic wasm loop or opcode dispatch table needed.
- B2 single epilogue + dynamic wasm loop: one shared loop body per function, but needs runtime
  opcode->function dispatch (call_indirect via a filled table) -- more machinery than B4.
- B1 bounded region functions: split a region when emitted size crosses a budget. Papering over
  the blowup, costs extra inter-region dispatch; only as a fallback.
Validation if implemented: selftest 32/32, then MKW 600s region+batch on node a (the machine
that OOM'd) -- survival past 300s emulated is the gate.
B4 feasibility CONFIRMED: Source/Web/library_dolphin.js resolves the emitted imports with
`getWasmTableEntry(HEAPU32[...])` -- the interpreter ops are in-module table functions
(FunctionPtr = raw C fn ptr = table index under emscripten). A C++ helper can call
`Interpreter::GetInterpreterOp(inst)` directly; no JS glue needed. Needs the op.skip flags too
(parallel bitmap in memory or skip-aware instruction snapshot).

### Session 6 data
- Node a plain (REGIONS on, 300s wall, 263.9s emulated): median **67%**, flat 64-69% after a
  197% boot spike; 32.8k blocks compiled. No crash, no drop phase. Node a is a slower machine
  than node b (or regions cost; confounded -- no same-machine noreg baseline on node a yet).
- Node b old ctrl (noreg): median 105%, drop to 57% at 120-150s emulated; 51.3k blocks at 171s.
- Node a count run (regions, -Count) FIRST SAMPLES at 42.8s emulated (boot phase, 400% spike):
  exits: linked 30%, cached/exit-IC 39%, map 15%, returned 8% (downcount 7%), exceptions 0%,
  dispatcher entries 3.0M. => exit-IC + linked dominate; dispatcher round-trips are the small
  slice. Full-log analysis when the run lands (~01:00 node a).
- RESOLVED: the "4.4x inconsistency" (184.6M executed blocks vs 42.3M counted exits) is not a
  counter bug. The block prologue counter is emitted per BLOCK ("Emits one block of the region"),
  while exit kinds count FUNCTION-level exits. In region mode the ~142M difference = internal
  region-chain transitions between sub-blocks that never leave the function. 4.4 blocks per exit
  = average region chain length. Prediction to verify: node b's noreg count run should show
  blocks ~= exits + dispatcher entries (ratio ~1).
- Queued: node b runner_count_b.ps1 waits for ab3.done then runs 300s noreg -Count (matches
  the ctrl arm; same-machine exits baseline). Example committed as
  Tools/web/example_runner_count_b.ps1.
- Machines identified: node a = Intel Core Ultra 5 235T (32GB), node b = AMD Ryzen 5 9600X
  (64GB). Node b's single-core is far faster -> explains node a's flat 67% vs node b's 105%
  without any regions cost. Node b is the perf reference; node a stays the stability/crash box.
- Node b queue (all WMI-detached watchers, chained on .done markers): ab3 ctrl (ends 22:02:19)
  -> ab3 batch (~22:12) -> count_b noreg -Count 300s (~22:17) -> regions_b DEFAULT-config 300s
  (~22:23, same-machine regions-vs-noreg answer). Examples: example_runner_count_b.ps1,
  example_runner_regions_b.ps1.

---

## Session 7 (2026-12-11) -- batching was never a speedup: replay model corrected again

### Findings
1. **The "561%/583%" batch result was a hung game, not speed.** ab3 batch arm (node b, noreg):
   compiled blocks stall at ~10.0k (control: 27.7k by 30 s emulated, 56k by 570 s) and the PC
   sits at 80226194 for the rest of the run. Cause: the mark-and-exit replay re-ran ops
   `[0, i]` through the Interpreter although ops `[0, i)` had already run on their fast paths
   and their results were in the locals/ps registers -- every non-idempotent op before the mark
   was applied twice (`addi r3,r3,1`, update forms, `fadd f1,f1,f2`...). The session-4 model is
   UNSOUND as well. The selftest never caught it because its blocks rarely mark at run time.
   Always compare `[jit] compiled` at matched emulated time before quoting a speed.
2. **Corrected model: the replay is the marking op alone.** State before op i is clean, so the
   dirty path is: flush, set pc/npc, one Interpreter call for op i, reload (written registers
   plus op i's outputs -- the shared exit code writes back the block's whole written set), leave
   through npc. Emission is O(1) per mark, which also removes the quadratic blowup behind the
   region+batch `Zone` OOM. No native helper (B4) is needed; B4 was implemented, validated on the
   selftest, and then dropped as dead weight once the window became one op.
3. With a one-op replay the batch-only special cases are gone: CTR-decrementing branches fall
   through as usual, and the inline gather pipe paths stay on (no double FIFO write).
4. **Latent use-after-free fixed (affects non-batch mode too).** An Interpreter store that fills
   the gather pipe runs `GPFifo::CheckGatherPipe -> JitInterface::CompileExceptionCheck`, which
   invalidates the block at `ppc.pc` when that address holds a store. If that is the block whose
   function is running, `OnBlockDestroyed` freed its `instructions`/`exit_caches` at once (only
   `link_slots` were deferred) and the function then wrote its exit inline cache into freed heap
   -> corrupted malloc metadata -> `memory access out of bounds` in an unrelated `operator new`
   seconds later. The replay made it deterministic (pc = the store's address; MKW block
   0x80173224, psq_st x4 into the pipe); with EmitInterpreterCall pc is stale and it only fires
   when the stale pc happens to be a store. Now the whole BlockData is kept until the next DoJit.
5. **Consequence for the project:** corrected batching = "Interpreter call, then leave the block"
   where the non-batched path is "Interpreter call, then carry on". It cannot win. Local MKW,
   4 runs in parallel, 110 s wall: noreg 142.9 s emulated vs noreg+batch 131.5 s (-8%); regions
   147.3 s vs region+batch 133.8 s (-9%); compiled-block curves identical (27658/27660 at 30 s).
   Default-on = NO, and the env-gated path has no upside left; candidates are removal, or a real
   transactional design (entry snapshot + rollback), which is a different project.

### Harness
- run_tests.sh selftest gained `regbatch` (FP_BATCH + BATCH_REGIONS): 48-run matrix, all match.
- run_remote.ps1 sets its `$env:` switches in the CALLING process: arms run with `&` from one
  runner inherit earlier arms' switches (mkw_regions_b2 silently ran with NO_REGIONS). One runner
  process per configuration, or clear `Env:DOLPHIN_JITWASM_*` between arms.
- node-pre.js only forwards `DOLPHIN_*` variables to getenv(); other names are silently dropped.
- build.ps1 needs `-Emsdk C:\dev\emsdk` on this machine (default is D:\emsdk).

### Perf lead: the ~106% plateau (RESOLVED in session 8: it is CPU-bound, not a wait)
The 64/60 timer-tick theory that stood here was wrong. A CPU profile of the emulation thread in
the plateau shows it ~99% busy, ~88% of it in generated code. See session 8.

### Session 7 gate results
- Node a, region+batch 600 s wall (the config that OOM'd at 0.7 s emulated): 483 s emulated,
  35.2k blocks, no OOM, no fault. Median 60% vs 67% for plain regions on the same machine.
- Node b, clean 600 s each, alone on the machine: regions ON vs OFF both sit on the 106% plateau;
  in the CPU-bound dips regions run 73/91, 77/70, 87/88, 82/78% where noreg runs 58/64, 60/65,
  85/84, 72/74% (30 s buckets at 120, 270, 390, 540 s). Regions earn their complexity.

## Session 8 (2026-12-11 night) -- local-only testing, where the time goes, FP codegen

### Decision: test on this machine only
The dev machine (Ryzen 7 9800X3D, 8c/16t, 64 GB) is faster than both remote nodes, and the remote
harness produced several invalid runs (stale .done markers, env switches leaking between arms of
one runner, overlapping runs). `Tools/web/mkw_local.sh` replaces it: N configurations of a game
image, speed per 30 s of emulated time, mean speed over emulated 40-100 s, and compiled blocks at
matched emulated times (same blocks = same emulation). The remote scripts stay but aren't needed.

Measuring rules learned the hard way:
- ONE instance at a time for numbers. Four at once slow each other by 10-20% and compress every
  difference to nothing (they share L3 and the V8 compile threads): a night of "no change" A/Bs.
- The same binary drifts 124% -> 135% over hours. Compare a saved baseline build against the new
  one in alternation (`label:BUILD=<dir>`), at least two pairs; +-3% is noise.
- Mario Kart Wii headless: emulated 30-110 s is the intro movie (THP video decode), CPU-bound.

### Where the time goes (MKW intro movie)
- ~400M PPC instructions per wall second: ~12 host cycles per instruction, ~9 instructions per
  block, one function exit per ~80 instructions.
- 62% of the thread is six regions that each contain the same IDCT routine (entered from six call
  sites; each entry address gets its own region with everything reachable). Plus ten more regions
  entered in the middle of it. Each is ~250 KB of TurboFan code, ~24 x86 instructions per PPC
  instruction, 37% of them moves.
- The routine is paired singles: psq_l/psq_st with an integer GQR type, ps_add/sub/msub/madd.

Tools that showed this: `node --cpu-prof` names every block (`blk_<address>`), so self time per
region is in the profile. `--print-wasm-code` prints V8's machine code; switched on late with
`v8.setFlagsFromString` from a `-r` preload (after ~8 s) it skips the main module and stays
manageable. `DOLPHIN_JITWASM_DUMP_DIR` + emsdk's `wasm-dis --enable-simd` shows the wasm.

### What V8 does with our code (drives the design)
- An `if`'s arms are laid out in source order, cold calls inline. With the Interpreter call in
  the first arm, every FP instruction jumped over it. Fast path first now (FastOrInterpreter).
- A value that is live across a call in a non-deferred block gets a stack slot, and paths that
  merge after a call reload from it. Every cold-call diamond (Interpreter fallbacks, MMU helpers)
  is such a merge. This is why caching the FP registers in locals LOSES: whole-function caching
  like the GPRs was 25% slower (loads at entry, stores at exit, reloads after every cold arm);
  per-block lazy caching with reloads limited to the written register was still ~10% slower than
  plain loads/stores from PowerPCState. Don't retry without getting calls off the merging paths.
- f32.min/max compile to ~8 branchy instructions each, i32.trunc_sat_f32_s to ~6 with a round
  trip check; the rotl/rotr byte swap is 6 instructions (no bswap). v128 ops map 1:1 to SSE/AVX.
- Constants are materialized per use (movq + punpcklqdq for a v128 splat).

### Changes (selftest 48/48 after each; means are MKW emulated 40-100 s, one instance)
- Inline integer quantization for the GQR's compile-time type and scale, guarded: ~0 by itself
  (the helper's time moved inline).
- v128 paired single arithmetic (ps_add/sub/mul/div, muls0/1, madd family): lane masks +
  any_true instead of per-lane checks. With the inline quantization: 107.5% -> ~115%.
- Speculated quantized path before the float path; fast path first: ~119%.
- v128 quantized psq_l/psq_st (saturating truncation + saturating narrowing = the clamp): ~125%.
- lfs / float psq_l: f64.promote_f32 unless the value is a NaN, instead of building the double's
  bits (and calling a helper for subnormals): ~130%.
- Respeculation: a block compiled before the game set the GQR never matched its speculation; 64
  misses now invalidate it (JitWasm::Respeculate, at most 3 times per instruction address).
- The selftest ends the block after half of its GQR writes so that speculation is exercised.

### Negative results (don't repeat)
- FP register caching in wasm locals: see above.
- --wasm-tiering-budget (10x, 100x lower): no change. --no-liftoff: no change in steady state.
- Region size limits (2048/96 down to 64/6): no speed difference four at a time; alone, 2048
  looked ~10% faster than 512 in one pair (noise not excluded) and used ~0.5 GB more
  (2.0-2.3 GB vs 1.7 GB private at 75 s). Defaults unchanged; $DOLPHIN_JITWASM_REGION_BLOCKS /
  _REGION_INSTRUCTIONS are there for more tests.
- FP batching stays off: 8-10% slower (session 7).

### Next (by expected value)
1. Slow paths that LEAVE the function instead of merging (run the instruction in the
   Interpreter in shared exit code, continue at pc + 4 in another block): no call on any merging
   path for FP instructions, so no spills and smaller code. Only for genuinely rare paths
   (NaN/subnormal); MMIO loads/stores must keep their inline call or they'd leave every time.
   After that, FP register caching can be retried.
2. Regions with several entries (one body taking the entry index, a thunk per entry in the
   same module): the IDCT is compiled 16 times today. Cuts compile time and ~1 GB of code.
3. Hoist per-instruction checks that can't change inside a block (HID2[LSQE], the GQR compare)
   to once per block when no instruction between can write them.
4. Float psq_l/psq_st with v128 (byte swap shuffle, promote/demote both lanes).

## Session 9 (2026-12-11/12) -- gameplay benchmark, cache bound, branch hints

### Gameplay benchmark (use this, not only the intro movie)
The intro movie is THP decoding: paired-single loops in six hot regions. A race is the opposite:
4700 distinct regions in a minute, the top 10 are 4% of the time, 8.5 instructions per block,
24 instructions per function entry, and the mix is lwz 12%, addi 10%, bcx 8%, stw 7%, lfs 5%.
`Tools/web/mkw_local.sh` documents the recipe: the A button every 1.5 s gets from the title screen
into a Grand Prix race, `@save` writes a state there, and runs start from it
(`DOLPHIN_STATE=/host/mkw_race.sav DOLPHIN_INPUT_SCRIPT=3000:X:600000 DOLPHIN_MEAN=240-310`).
60 s runs repeat within 1%.

### Memory: the cache is bounded now
Private memory was 3.0 GB at 40k compiled blocks (1.3 GB with the Cached Interpreter). It follows
the bytes of WebAssembly installed, about 12-15 bytes per byte (Liftoff code + TurboFan code +
metadata; `--liftoff-only` and `--no-liftoff` each save ~0.7 GB, the warm-up nothing); an
uncalled 800-5000 byte module alone is only ~5 KB. `JitWasm::Jit` clears the cache above 128 MiB
of installed WebAssembly (`$DOLPHIN_JITWASM_CACHE_MB`): 2.4 GB in the same run, same speed. A
40 MiB limit survives 81 clears (slowly), which exercises the clear path. The headless status line
shows `installed N (M MiB)`.

### Branch hints: +31% in the race
Every memory access, FP operation and exit has a slow path that calls a helper and merges back.
V8 laid the slow code out in line and, because of its call, spilled the values live across it on
the fast path too. The functions now have a `metadata.code.branch_hint` section
(`FunctionBody::IfLikely/IfUnlikely/Likely/Unlikely`) marking 40 tests. Slow paths are rare in
fact: 0.9M helper reads/writes per ~2000M loads and stores.
- Race: 162% -> 212%. Intro movie: unchanged (148 -> 151%), its loops had no slow paths that
  mattered.
- V8 13.6 (Node 24) needs `--experimental-wasm-branch-hinting`; `Tools/web/node-pre.js` sets it
  with `v8.setFlagsFromString` before any module is compiled (`$DOLPHIN_NO_BRANCH_HINTS` leaves
  it off). Chrome ships the feature from about 136/137, Firefox has an implementation, Safari
  doesn't; engines without it ignore the section.
- New code generator rule: every `If` whose direction is known gets a hint. An unhinted slow
  path costs spills on the fast path.

### Dual core is the default on WebAssembly now: +30% in the race
GPU emulation (vertex loaders, texture decoding, BP/XF loads) is a third of the emulation thread
in a race. `Dolphin.Core.CPUThread` now defaults to True for Emscripten builds, as it does on
Android: race 215% -> 284%, intro movie 150% -> 157%. Games that can't take dual core have
`CPUThread = False` in their game settings (98 of them, Pokemon XD included), and those override
the default; the page's "Dual core (forced)" overrides the game settings. Boot -> menus -> race
with scripted input and a 28 emulated minute soak (305-320%) ran without errors, selftest 56/56.
Benchmarks: `DOLPHIN_EXTRA_ARGS="-C Dolphin.Core.CPUThread=False"` for single core.

Also: dcbf/dcbi inline (Jit64's valid_block test): +1.4%.

### Soak
Nine minutes of wall time in races from the state (24 emulated minutes): 220-232%, private
memory flat at 2.36-2.40 GB, 11k functions / 93 MiB installed, no errors.

### Measured and rejected
- Register transfer at function boundaries: 9.0 loads per entry and 6.9 stores per exit for 24
  instructions. That is under 3% of the executed x86 instructions, so per-exit flush sets or
  live-in loads aren't worth their dataflow analysis.
- A MEM1 range check instead of the page table lookup saves 2 of ~14 instructions per access.
- `--wasm-tiering-budget` 10x lower/100x lower/4x higher: 134%/122%/152% vs 162% (race). The
  default is right. Region limits 512..4096: flat. No regions: 109% vs 162%. No SIMD: 158%.
- TexDecoder_DecodeXFB + ReadTexels are 3-4% with the Null backend only (it can't copy to
  VRAM, so EFB/XFB copies go through RAM).
- Returns that stay in the function: adding the return address of each call the analyzer
  followed to the region, and comparing LR against those at a blr. Unbounded, regions swallow
  whole call trees (37 KB modules, a cache clear every few seconds, 2% speed). With the added
  blocks terminal: 273% vs 283% and 30% more code. Function returns leave the function about
  once per 36 instructions; that needs another idea.
- An unlikely hint on the gather pipe's flush (every 32 bytes): no change.
- Sharing one address translation among accesses off the same base register: estimated at
  ~2%, because the first access pays 4 extra instructions for the range check.

- FP register caching, third attempt, with the slow paths deferred by hints: each FP register
  a function uses in a v128 local (both halves), loaded on entry, written back in the exit
  code and around Interpreter calls, like the GPRs. Correct (selftest 56/56), but the intro
  movie is unchanged (153.6% vs 154.1%; single core 150.8% vs 149.8%) and the race is 1.5%
  slower (276.7% vs 281.6%, two pairs) with 7% more code. Store-to-load forwarding already
  hides the memory round trips, and functions are entered every 24 instructions. Stop trying.
  (The patch is small because every access goes through LoadPS/StorePS/LoadPSBits/
  StorePSBits/LoadPSVector/StorePSVector; the helpers that take &ps[r] are the exceptions.)

### Next
1. With dual core the emulation thread is 86% JIT code and the GPU thread is half idle. What
   is left per instruction: the page table lookup (5 instructions) and byte swap (6, V8 has
   no bswap for wasm) of every load and store, the NaN/subnormal checks of every FP result
   (~11), and an exit + entry (~55) every 24 instructions, most of them returns (blr).
2. DSP HLE (AX mixing) is ~3% of the emulation thread; it could run on its own thread.
3. Regions with several entries (session 8's item 2) for memory.

## Session 10 (2026-12-11) -- memory

`DOLPHIN_MEM_REPORT=<seconds>` (Node) prints the linear memory's size, the bytes allocated with
malloc and the process's memory. Linear memory never shrinks and every page ever written stays
in the process, so peaks count, not only what stays allocated.

### What was found (Mario Kart Wii, race from a save state, process memory in Node)
| | linear | malloc | process |
|---|---|---|---|
| before | 1054 MiB | | 2108 MiB |
| sparse instruction bit sets | 637 MiB | 480 MiB | 1750 MiB |
| + undo-load buffer freed, code space 8 MiB | 506 MiB | 259 MiB | 1632 MiB |
Boot without a state: 1.4 GB -> 1.05 GB (Cached Interpreter alone: 567 MiB).

- JitBase's three bit sets with a bit per instruction in the address space (fifoWriteAddresses,
  pairedQuantizeAddresses, noSpeculativeConstantsAddresses) were 128 MiB each, really allocated
  (LazyMemoryRegion is calloc here) and zeroed again on every cache clear. JitWasm never sets
  a bit in them. LazyMemoryRegionBitSet now keeps sets of more than 2^27 bits as 64 KiB chunks
  allocated on first write. valid_block (16 MiB) stays contiguous: generated code reads it.
- The Cached Interpreter's code space was Jit64's CODE_SIZE (128 MiB), which Emscripten's mmap
  allocates and zeroes, and which every cache clear fills with poison callbacks. JitWasm uses
  12 bytes of it per block (under 250 KiB in a game): 8 MiB now, 32 MiB for the Cached
  Interpreter itself on the web.
- Loading a state kept a copy of the previous state for undoing the load (101 MiB). Freed after
  a successful load on the web. The load still peaks at about 230 MiB of buffers (the undo
  copy, the file, the decompressed state), which is why a run from a state has 200 MiB more
  linear memory than a boot.
- What is left in malloc after a boot (253 MiB): emulated memory 96 MiB + 20, valid_block 16,
  the texture cache's temporary buffer 16, the vertex manager's buffers 16.5, and many small ones.
- The engine's share is the rest: about 730 MiB for 80 MiB of installed WebAssembly.

### Code size (it is memory: the engine keeps about nine times the module's size)
Bytes of WebAssembly by instruction, in the race (69 MiB in 9000 regions before): psq_st 12%
(1055 bytes each), stw 11% (179), lwz 10.5% (104), lfs 10% (236), psq_l 10% (568), stfs 9%
(356), exit code 4% (339 per function), bcx 3.6% (57). Loads and stores are three quarters.
- Stores have a second copy of their code for the gather pipe. Not emitted any more when the
  base register is r1, r2 or r13: 4.5% less code (86.2 -> 82.3 MiB installed), same speed.
- Emitting the store's code once for RAM and the pipe (the host address and a "pipe" flag set
  first, the pipe pointer advanced after the store if the flag is set) saves another 4%
  (psq_st 665 bytes, stfs 245) but the race is 1.5% slower (275.4% vs 279.7%, two pairs each):
  the flag test is on every FP store's fast path. Not kept.
- A region's entry is already a block of another region in 14% of the compiles (16% of the
  bytes), which is all that entries sharing one body would save. But 45% of the block copies
  are duplicates (67,600 copies of 37,200 blocks): regions that start at different return
  sites of one function overlap. Deduplicating that needs regions that end where another
  region's block begins, and those exits cost time (see "in-region returns" above).

### Exits
In the race: 204M linked, 327M through the inline cache, 94M through the block map (15%), per
15.4G instructions. A second entry in the inline cache (most recent first) takes the map's
share to 10%, and the speed doesn't change (278.8% vs 280.3%, three pairs). Not kept.

### Tests
The selftest now fails when a module doesn't compile ("failed to install block" in a log).
Such a block runs in the Interpreter and gets the right checksum: a code generation bug that
made 40 of 56 runs fall back passed before.

## Session 11 (2026-12-11) -- the browser: frame presentation leaked GPU memory

First runs of the full game in a real browser (Chrome 158, WebGL, dual core, the race save
state, unthrottled: 155-168 FPS, 260-280%, the same as Node). The tab crashed after 200-250
seconds, every time.

### Cause
The rendering thread took each frame with `OffscreenCanvas.transferToImageBitmap()` and posted
the bitmap to the page. Chrome only frees such an image in its GPU process from a task on the
thread that made it, and the rendering thread never returns to its event loop. So every frame
stayed allocated: the GPU process grew by 290 MB a second (1.8 MB a frame), reached 53 GB of
commit after three minutes, failed to create a shared image, the context was lost, and the
renderer crashed in the worker (a null dereference inside Chrome).

Ruled out on the way:
- What the page does with the bitmap (close() at once, or one per animation frame): same growth.
- `new VideoFrame(canvas)` instead of the bitmap: same growth.
- The stream buffers (800k `bufferData` calls and 3 GB of orphaned storage per 5 seconds):
  no growth with the transfer removed. `bufferSubData` into small buffers is the same speed,
  into the full-size buffers 2 FPS, appending into 1 MiB buffers 70 FPS. `bufferData` stays.

### Fix
`glReadPixels` of the finished frame into one of two buffers in linear memory, which the page
draws with a WebGL texture on the visible canvas (it reads the shared memory directly). The
page acknowledges a frame when it has drawn it in an animation frame, and the thread reads
back only while fewer than two are unacknowledged: at most one readback per display refresh
(0.8 ms each at 740x555), none in a background tab.

Nine minutes of the race at full speed (73k frames shown, 255-280%): GPU process flat at
235 MB, renderer flat at 1.76 GB. A new ArrayBuffer per frame, transferred to the page, also
worked, but the renderer's memory then swung between 1.8 and 3.4 GB with the garbage.

`$DOLPHIN_WEB_GL_PROFILE` now also lists the objects created and deleted and the bytes
allocated per interval.

### Draws rejected for a feedback loop
Chrome's log had "Feedback loop formed between Framebuffer and active Texture" for
glDrawElements, about one draw every other frame of the race. WebGL checks every unit a
program's samplers point to, used or not, and the game shaders declare the samplers as one
array: a draw that uses stages 1 and 2 still "samples" unit 0, where the EFB copy before it
had left the EFB color texture bound. The draw was dropped. OGLGfx::SetFramebuffer now unbinds
the framebuffer's attachments from the texture units (Emscripten only). Found with
`$DOLPHIN_WEB_GL_PROFILE=2`, which checks each draw for an error and prints the bindings and
the calls before the first that fail.

### Tier-up: blocks start in the Cached Interpreter
Where the compile time goes (Node, intro movie, 18000 modules): 2030 ms, of which 1513 ms is
`new WebAssembly.Module` + `Instance` (the browser's part) and the rest our code generation.
About 0.1 ms a module, and the browser keeps several times the module's size.

Half of the blocks of a boot run only a few times. So a block is now compiled by the Cached
Interpreter first, behind a callback that counts its runs (`JitWasm::CountRun`), and compiled
to WebAssembly at run 32 (`$DOLPHIN_JITWASM_TIER_UP`, 0 = at the first run, as before). The
block is erased alone (`EraseSingleBlock`) and compiled at its next run; its address stays in
`m_hot_blocks`, so that it is compiled at once after an invalidation or a cache clear.

| | before | tier-up at 32 |
|---|---|---|
| intro movie, 70 s of wall time: emulated | 141.7 - 148.4 s | 148.9 - 153.6 s |
| speed over the first 30 emulated seconds (boot) | 331 - 361% | 917 - 1116% |
| modules compiled / alive at the end | 31150 / 18528 | 15308 / 10910 |
| WebAssembly code alive | 108.9 MiB | 82.3 MiB |
| process memory at the end | 1290 - 1575 MiB | 1220 - 1270 MiB |
| race from the save state (mean, two pairs) | 273.5, 276.9% | 275.3, 273.7% |
| race: code alive after 60 s | 83.1 MiB | 77.7 MiB |
| Chrome, cold boot at normal speed, 70 s: pauses over 100 ms | 13 (3.8 s in all) | 8 - 10 (2.2 - 2.6 s) |

Thresholds 4 / 16 / 64 in the movie: 13725 / 11907 / 7404 modules alive, the same speed.

What didn't work:
- `InvalidateICache` to get rid of the cold block: it also destroys every region that covers
  the address, which are then compiled again (13300 modules instead of 10000 in the race, -5%).
- A compile time budget (a quarter of wall time, blocks waiting in the Cached Interpreter).
  Whoever asks first when there is budget again gets it, so regions start at arbitrary blocks:
  more modules than without tier-up, 4% slower. With a queue in the order the blocks got hot
  the code is the same again, but the first seconds after a state load run at 105 - 114%
  instead of 150 - 160%, and the Chrome boot has as many pauses as without (the longest 370 ms
  instead of 550 ms). The pauses that are left are frames in which a thousand blocks get hot
  at once (loading), and those are slow in the Cached Interpreter as well.
- Different thresholds per block (so that code that runs once per frame doesn't all get hot in
  the same frame), and a low threshold after a cache clear instead of compiling at once: the
  order is arbitrary again, 92 MiB of code in the race instead of 78.

The selftest's variants compile at the first run (`TIER_UP=0`), or little of such a short test
would reach generated code; a new variant `tier` (3 runs) covers the transition.

Machine note: the benchmark machine had two speeds that night (race 250% or 280% for the same
build, minutes apart; another program was using it). Compare runs that alternate.

### Left in the browser
- `new WebAssembly.Module` sometimes takes 70 - 130 ms for a module of a few KiB in Chrome
  (about twice a minute while booting; logged as "[jit] slow install"). A trace shows the
  compile itself done after 0.2 ms and nothing else on the thread until it returns. Not the
  warm-up worker (same with `DOLPHIN_JITWASM_NO_WARMUP`), no garbage collection in the trace.
- Single core in the browser: 107% in the race (dual core 265%). The CPU thread then also
  decodes the graphics and makes the WebGL calls (20% of its time, half of that readPixels).
- There is no audio backend in the web build.

## Session 12 (2026-12-11) -- several functions per module

The browser's cost of a module is mostly per module. A benchmark (Node, 1024 functions of 7 KiB,
`new WebAssembly.Module` + `Instance` + table): 45 microseconds per function with a module each,
19 with 4 per module, 8 with 16, 5 with 64.

So blocks that get hot (see tier-up) wait in the Cached Interpreter, in `m_pending_blocks`,
until there are 64 of them or the first has waited 4 ms (32 and 2 ms in the table below). The next of them to run is erased as
before, and `JitWasm::Jit` then compiles all that wait, in the order they got hot, into one
module (`ModuleBatch`: the functions share the module's types and imports). Function pointers
are reserved first (`dolphin_jit_wasm_reserve`), so that blocks are written and linked as
before, and the module is installed at the end. `$DOLPHIN_JITWASM_BATCH=1` is a module each.

| | a module each | up to 32 per module |
|---|---|---|
| race from the save state (mean, two pairs) | 236.7, 240.8% | 247.5, 246.0% |
| race: process memory after 60 s | 1572, 1586 MiB | 1482, 1472 MiB |
| race: functions | 9857 | 10436 |
| Chrome cold boot, 70 s: JIT time within pauses over 100 ms | 622, 638 ms | 515, 485 ms |
| Chrome cold boot: pauses over 100 ms | 7 (1.8 s in all) | 7 - 8 (1.7 - 1.9 s) |

The pauses of a cold boot are not shorter: most of their time is not compiling (a pause of 342 ms
has 149 ms of it). What is left is the game's new code running in the Cached Interpreter, and
Chrome's stalls of 60 - 120 ms in `new WebAssembly.Module` (see above), which also hit modules of
one function.

A module the browser rejects takes its blocks back to the Cached Interpreter for good
(`m_failed_blocks`).

Chrome note: the same Chrome process gets slower with every reload of the page (race 250% in a
fresh one, 215% after some twenty sessions, and then the warm-up worker costs another 25%
instead of nothing). Measure in a Chrome that was just started.

### Hot blocks that are compiled again wait too
The big pauses of a boot had as many modules as blocks (675 blocks, 675 modules, 155 ms): blocks
that were hot before, compiled at their first run after the game loaded code over them or the
cache was cleared. They now start as a cold block that is one run short of hot, and so share
modules like the others. One block sets off the compiling (`m_due_blocks`); the others only
follow if that one doesn't run again within the wait.

### The first call is made by a helper thread
V8 compiles a function at its first call (lazy compilation), on the thread that calls: 42
microseconds for 7 KiB of WebAssembly, as much as installing it in a module of its own took,
and nothing in the pause log showed it. A first call from another thread (the module is shared)
leaves 1.6 microseconds for this one.

So a new function's block is `RunNewWasmBlock` followed by the block's Cached Interpreter
code. The module goes to the warm-up worker, which calls each function once (with the global
`w` = 1 they return at once) and stores the module's number in `s_called_modules`. Until then
the callback goes on to the Cached Interpreter code; after that it turns itself into
`RunWasmBlock` and links the exits to the block (`JitBaseBlockCache::RelinkBlock`: the block
cache had those down as linked). The other blocks of a new region don't get hot meanwhile
(`m_new_region_blocks`), or they would get regions of their own: 18% more code.
`$DOLPHIN_JITWASM_NO_FIRST_CALLS` turns it off; without tier-up it is off.

Chrome just started, Mario Kart Wii, pauses over 100 ms (the pause log now has the modules
installed and all blocks made):

| | cold boot, 70 s at normal speed | race from the save state, 90 s without limit |
|---|---|---|
| a module per block | 7 (1.8 s in all) | |
| modules of up to 32 | 7 - 8 (1.7 - 1.9 s) | |
| with blocks compiled again | 5 - 6 (1.2 - 1.3 s) | 7 - 8 (1.7 - 1.8 s) |
| with first calls by the worker | 3 (0.85 s) | 4 - 5 (0.95 - 1.4 s) |

Two of the cold boot's three are the game's own (as much emulated time passes). The race runs
at the same speed or 2% faster (261 - 267% against 254 - 262%); in Node the same in the end
(273 - 278%), 10% slower in the first 30 s after the state is loaded, and the first 30
emulated seconds of a boot at 1280% instead of 930%. It costs memory: 100 - 140 MiB more in
Chrome's renderer after 90 s of the race (1655 against 1515 - 1550 MiB), 220 MiB in Node. Not
understood yet: the worker's instances, or the Cached Interpreter code that the blocks keep.

Left: a module of one function of 198 KiB took 29 ms to install (a region that big compiles
slowly however it is called).

## Session 13 (2026-12-12) -- a slower machine: the frame readback held up the CPU thread

Chrome on node a (Core Ultra 5 235T, Intel graphics, display at 300%) ran the race from the save
state at 94-98% even without a speed limit. A trace with V8's sampling profiler
(`disabled-by-default-v8.cpu_profiler`, Chrome started with `--remote-debugging-port`, a build
with `-Profiling` for names) gave each thread's time:
- The CPU thread: 85% JIT code, waiting 4.4%, all of it in `CoreTiming::Idle` (the idle skip
  syncs the GPU: the CPU thread waits for the video thread).
- The video thread: 47% in `readPixels`, all of it the presented frame in
  `GLContextWebGL::Swap`. A readback into memory waits for the GPU to finish the frame.

Shrinking the backbuffer to a ninth (744x558) changed nothing: the wait is for the GPU, not the
bytes. So the frame is now read into a pixel pack buffer, which doesn't wait, and taken from it
with getBufferSubData at the next swap; the page shows each frame one swap later. Fences would
say when it is ready, but WebGL updates their status only between tasks.
`$DOLPHIN_WEB_SYNC_READBACK` brings back the old readback.

| node a, race uncapped, a fresh Chrome each run | sync readback | pixel pack buffer |
|---|---|---|
| speed over 15-45 s, three pairs | 93.5, 94.6, 94.0% | 108.3, 106.0, 107.3% |

### The readback still blocked: it was the bytes
The pixel pack buffer didn't stop the video thread from blocking: getBufferSubData took 4.6 s of
12 s in a capped race, the same when the frame was taken two or three swaps later
(`$DOLPHIN_WEB_READBACK_DEPTH`, 1 by default). So it isn't the GPU running behind but the copy:
the backbuffer was the canvas's size in device pixels, 2232x1674 at 300% (15 MB a frame, about
6.4 ms each through Chrome's GPU process).

The earlier "a ninth of the size changed nothing" was wrong: nothing on the web called
`Presenter::ResizeSurface`, so `dolphin_web_set_display_size` after the boot never reached the
backbuffer (a resized window was only stretched by the page). `OGLGfx::CheckForSurfaceResize`
now looks at the canvas size every frame on the web, and the backbuffer is no taller than the
EFB (528 lines at 1x, more at higher internal resolutions), at the canvas's aspect ratio; the
page scales it up. `$DOLPHIN_WEB_FULL_BACKBUFFER` keeps the full size.

| node a, race uncapped, a fresh Chrome each run | full size (2232x1674) | EFB height (704x528) |
|---|---|---|
| video thread presenting, capped race, per 12 s | 4.7, 4.8 s | 0.97, 0.98 s |
| speed over 15-45 s | 106.9, 98.4% | 144.3, 144.0% (release build: 143.2, 144.8%) |

The CPU thread's own profile never showed this: the copies cost it through memory bandwidth and
the GPU process (integrated graphics share the memory), not in any function of its own.

### Single core gains more
The two readback changes in single core (the CPU thread also does the video work there), node a,
race uncapped, fresh Chrome each run: 64.5, 63.6% with the old readback at full size, 96.7, 96.7%
now. Games that force single core in their settings (98 of them) see this.

## Session 14 (2026-12-12) -- code review by twelve agents, then measurements

Twelve read-only reviews of separate areas gave about sixty proposals. What was measured (node a,
Chrome, race uncapped, a fresh Chrome each run, three alternating pairs):

- XER[SO] off the fast path of cmp and the Rc forms (UpdateCR0): the SO bit and the "equal with
  SO set" bit 63 are only added in an unlikely arm, as SO is practically never set. The values
  are the same as before. 143.9, 143.7, 144.4% -> 145.6, 145.8, 146.3% (+1.9%). Selftest 64/64.
- Fewer clock reads, atomic stores and GL calls per draw (texture stats timer only on real loads,
  FIFO watermark flags stored only on change, input display strings only with the display on,
  repeated uniform block bindings skipped): video thread clock reads 277 -> 128 ms per 15 s,
  bindBufferRange 104 -> 13 ms, UpdateGatherPipe 192 -> 141 ms; speed the same (the CPU thread
  is bound by JIT code).
- Rejected: r2/r13 accesses translated at compile time behind a check of the register's value
  (integer and FP loads and stores): 146.0/145.7/146.5% vs 146.0/147.0/146.3%, no difference.
  The page table lookup is cheap in practice.
- Rejected: a larger fast block map. With DOLPHIN_JITWASM_COUNT, of about 400M exits in 70 s only
  4.7M returned to the dispatcher, 3.6M of them at the end of a timeslice: misses are ~0.3%.
- Node on node a (Node 20) runs the race at ~85% where Chrome runs 144%: its V8 doesn't take the
  branch hints. A/B JIT changes in Chrome there, not in Node.
- Three small code generation changes together: a region function's entry branches straight to
  its entry block (a compare and br_if) instead of going through the br_table; stfs of a double
  that is exactly a single uses f32.demote, checked by promoting it back (NaNs and inexact values
  take the old code; not for psq_st, which flushes subnormals); the exit code's downcount check
  uses the value it just stored instead of loading it again. 145.9, 146.2, 144.8% -> 150.1,
  149.8, 148.9% (+4%). Selftest 64/64.
- Singles skip identity work, like Jit64 with fprIsSingle: fmuls/ps_mul skip Force25Bit of a
  single frC, and the madd family skips frA's bit-count check for a single frA and the
  underflow check when both factors are singles (the product is exact, at least 2^-298). The
  analyzer's fprIsSingle is only good for lane 0 (scalar fmr/fneg/fsel leave lane 1 as it was),
  so the paired paths use their own both-lanes mask (BlockCompiler::ps_single_lanes). 150.8,
  149.8, 151.7% -> 153.6, 152.3, 152.4% (+2%). Selftest 64/64.
- Rejected: dropping the exit code's "has a link slot" / "has an inline cache" tests by giving
  every exit a nonzero pointer (a static zero slot, one inline cache entry shared by the exits
  without their own). 153.1, 152.4, 151.8% -> 147.4, 147.3, 149.5% (-3.5%): the shared entry
  misses nearly every time and is rewritten on every block map lookup.

## Session 15 (2026-12-12) -- a return address stack

- Calls (any branch with LK) push their return address, a link slot for it, the link generation
  and the feature flags on a 32-entry stack in memory; a blr whose target is the top entry (same
  generation and flags) leaves through that slot, otherwise through its inline cache as before.
  Counted with DOLPHIN_JITWASM_COUNT in Node on node a, per instruction: fast block map lookups
  -73%, inline cache exits -65%, nearly all of them linked now. Chrome on node a, race uncapped:
  150.0, 152.8, 152.4% -> 155.2, 155.7, 155.5% (+2.5%). Selftest 64/64. Off with
  $DOLPHIN_JITWASM_NO_RAS.
- Rejected: mimalloc (-sMALLOC=mimalloc). Race 152.3/151.8% vs 150.9/151.5%, and cold boot JIT
  time in pauses 110-112 ms vs 137-152 ms, with more pause time in all.
- Fix: calls whose blr the analyzer also followed (PPCAnalyst sets skipLRStack) pushed a return
  address stack entry that nothing popped, so every return up the call chain missed. 158.6 ->
  164.6% (three runs each), the biggest gain of the session.

## Session 16 (2026-12-12) -- two more rounds of code review, timeslices

Twelve more reviews, then twelve more (exits, loads/stores, scalar FP, paired singles, ALU and
branches, the CPU thread's loop, DSP, vertex loading, OGL draws, frame path, build flags, compile
pauses; then HLE, regions, V8 code shape, tier-up, Interpreter fallbacks, MMIO, CPU/GPU sync,
single core, GPU command decoding, texture decoding, allocation, graphics defaults). Measured on
node a, Chrome, race uncapped, three alternating runs each:

- Timeslices of 24,000 cycles instead of 20,000 (web only): a Wii VI half-line is 23,166 cycles,
  so every half-line took two timeslices. 155.2 -> 156.6% (+1.2%).
- When downcount runs out at an exit, generated code starts the next timeslice itself
  (JitWasm::ContinueTimeslice: CoreTiming::Advance) and goes on to the next block, instead of
  returning to the dispatcher; it returns only if an exception was taken, the CPU stops, or code
  was compiled or invalidated meanwhile. In regions the out-of-cycles back edges do the same.
  155.5 -> 159.5% (+2.6%). A first version went through the exit code after a "no" from the
  helper and lost interrupts (wrong code at the exception vector): the selftest has no
  interrupts, the Node race showed it. $DOLPHIN_JITWASM_NO_TIMESLICE_HELPER turns it off.
- Link generation bumped only when a block with a function is destroyed (it was bumped for every
  Cached Interpreter block destroyed on its way to compilation, and when a new function went
  live, throwing away all inline caches and return stack entries each time): 163.7 -> 164.0%.
- A region goes on after mtmsr (OSDisable/RestoreInterrupts), glFlush after the frame readback,
  WebGL calls without a typed array per call (-sMIN_FIREFOX_VERSION=151 lets Emscripten use the
  garbage-free WebGL 2 entry points with memory over 2 GB): 164.0 -> 166.2%, but measured with
  -sGROWABLE_ARRAYBUFFERS=2 too, and that combination shows a black picture (the garbage-free
  calls pass views of the resizable buffer, which WebGL doesn't take); the readback failing may
  account for the gain. Growable buffers were dropped (155.1 -> 155.9%, noise); the rest stays,
  NOT measured in the working configuration.
- Neutral, kept (correct, selftest 64/64): a shorter Force25Bit ((x + 2^27) & ~(2^28 - 1)),
  16-bit byte swaps with a multiply, nonzero v128 constants loaded from a table, XER[SO] tested
  with an AND, the decremented CTR reused, blocks that branch to their own start as wasm loops,
  register halves written with one v128 store, clock_gettime without BigInts.
- Rejected: following up to 8 branches per block (PPCAnalyst's limit is 2): 164.6 -> 134.5%.
  A runtime FPSCR[NI] check in front of the tiny-result checks (a load and a typed if per FP
  op): 155 -> 144%. No GPRs cached in locals: 166 -> 158%; caching only written ones: noise.
  mimalloc (session 15).
- Benchmarks on node a are only comparable with the page hidden: with the test Chrome visible on
  that machine's desktop the race stays near 100% even uncapped (minimizing the window took a
  running game from 100% to 118%). All numbers above are from the hidden state.
- Exit tails: exits to a fixed target and predicted returns take the cycles off downcount and test
  their link slot where they are, then branch to one tail per function that writes the registers
  back and tail calls the function in exit_fn; only the rest (not linked, out of cycles, dynamic
  exits, exceptions) set the five exit locals and go through the shared exit code. Same build,
  $DOLPHIN_JITWASM_NO_EXIT_TAILS off/on, alternating: Chrome on node a 107.2/109.7/105.2% ->
  118.6/116.0/111.6% (+7.5%; node a was in its slower state, see below); Node on node a, six
  pairs, +1.8% (Node ignores the branch hints). Selftest 64/64.
- MKW runs with FPSCR[NI] set (FPSCR a6304004 in the race; NI changed once, at the state load):
  a compile-time NI = 0 would not help this game.
- From the afternoon on, node a ran every build (old baselines too) at ~100% with the test page
  visible and 100-118% minimized, against 164% before: someone on its desktop (the console
  session active, AnyDesk running). Comparisons since are same-build switches or alternating
  pairs in that state, or Node runs there (Node's race on node a is stable to ~0.5%).
- Bulk cache loops: a block that is exactly `dcbf/dcbi/dcbst rA,rB; addi rP,rP,32; bdnz` runs
  all its iterations but the last at once at its start when none of them would do anything
  (page mapped; for dcbf no compiled code in the lines; dcbi in supervisor mode); the block's
  code runs the last one with its usual exits, so iterations, CTR and downcount end as before.
  The selftest now has such loops (short, long, across a BAT page, longer than a timeslice, a
  dcbf over its own code): 19 loop blocks take the bulk path, all cores agree (new expected
  checksums). Node, same build switched: +1.2% (3 pairs); Chrome: 110.8 -> 114.4% (4 pairs, two
  of them slightly the other way). $DOLPHIN_JITWASM_NO_BULK_LOOPS turns it off.
- Neutral (kept, selftest): CR logical instructions set the bit in the 64-bit form like
  Jit64::SetCRFieldBit; HID2[LSQE] tested as a sign and the GQR compared without shifts; the AX
  resampler takes its sample callback as a template (was std::function).
- Rejected: returns to a block of the same region branching inside the function (no change in
  Node or Chrome); static branch hints from the PowerPC prediction rule (Chrome -8%, Node
  slower too); growable array buffers (see above).

## Session 17 (2026-12-12) -- frames drawn straight into the page's canvas (JSPI)

The slower machine's "~100% with the page visible" (session 16) was the frame readback: with the
page shown, the GPU served the desktop too, and each getBufferSubData waited for it. Now the
build uses JSPI (-sJSPI; thread entry points become promising): GLContextWebGL::Swap draws the
frame into the page's canvas, which the page hands to the rendering thread's worker
(transferControlToOffscreen, sent by a proxied call through PThread.pthreads), with
drawImage (a GPU copy), then suspends until its worker's event loop has run once: a canvas drawn
from another thread is shown at the end of a task, and the thread's other tasks (which the
transferToImageBitmap leak of session 11 waited for) run then. No readback. Needed first: no
invoke_* trampolines (JS frames, which JSPI can't suspend across): cpp-optparse built with
-fwasm-exceptions, curl without sigsetjmp/alarm.

Chrome on node a, race uncapped, page visible: 100.9/100.8/136.3% -> 167.5/166.7/166.0%;
single core 100.5/100.8% -> 116.6/116.6%; minimized 115.1% -> 111.4% (not how anyone plays).
Capped: a steady 60 FPS. GPU process 541-569 MB and renderer ~1.55-1.61 GB flat over two
minutes. The picture follows window resizes. JSPI alone (before the direct path) was neutral.
The readback stays for browsers where the page can't give its canvas ($DOLPHIN_WEB_NO_DIRECT).
The page now needs JSPI (Chrome 137+, Firefox 153+; not Safari yet).
- With the page visible and frames drawn directly, node a measures to about +-1%. Garbage-free
  WebGL calls (-sMIN_FIREFOX_VERSION=151), measured again: dual core 166.4 -> 167.4% (3 pairs),
  single core 117.0 -> 115.6% (2 pairs): dropped.
- Region loops: TurboFan's code for the hottest region (Node 24, --no-liftoff --print-wasm-code
  on a dumped module) has ~23% of its instructions on stack slots, much of it edge blocks of
  10-15 moves where the cached registers meet at the dispatch loop's header. Blocks i..j that are
  consecutive in the region, entered from outside only at i and branching back only to i, now get
  a wasm loop of their own (FindLoops; their labels inside it): back edges go there. Chrome, page
  visible, same build switched ($DOLPHIN_JITWASM_NO_REGION_LOOPS), six pairs: 166.2 -> 167.0%
  (five of six). Selftest 64/64.
- Rejected again, now measurable: caching only the registers a function writes (167.6 -> 166.3%).
- Neutral, not kept (page visible, +-1% runs): each slow-path condition of scalar arithmetic and
  frsp as its own unlikely br_if instead of or-ed 0/1 values (167.7 vs 167.4%, V8 already does
  fine with the or); DSP HLE reading MEM1 straight from RAM instead of Read_U8 (167.8 vs 167.7%).
- Where the time goes now (Chrome, page visible, race uncapped, 12 s): CPU thread 89% JIT blocks,
  2.3% dispatch/timing, 1.8% DSP HLE, 1.3% gather pipe; the video thread is idle 55%. Single core
  (117%): vertex loading ~7% and bufferData 3.6% of the thread.
- lfs converts to an f64 local (the NaN arm reinterprets its bits) and stores it with f64x2.splat,
  instead of going through an i64 local: TurboFan's code moved the double to a GPR and straight
  back (vmovq r, xmm; vmovq xmm, r) on every lfs. 167.4 -> 169.4% (four of four pairs).
  Selftest 64/64.
- OGL on web binds the sampler uniforms with WebGL's getUniformLocation directly: Emscripten's
  glGetUniformLocation first lists every active uniform of the program (the uniform blocks'
  members too), 245 ms of the video thread during a state load. Pauses unchanged (the video
  thread isn't what the CPU thread waits for then).
- stfs converts from an f64 local (bits only taken on its rare path) and the scalar psq_l float
  path converts into f64 locals, like lfs: 168.2 -> 169.1% (eight pairs, six won). Selftest 64/64.
