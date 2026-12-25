# Environment switches of the web build

Every experimental or comparison-worthy behaviour has a switch, so one build covers both sides of
an A/B. In Node set them as environment variables; on the page pass `?env=NAME=VALUE` (several
`env=` parameters are allowed). Dolphin settings go through `?config=Section.Key=Value` instead.
New experimental changes get a switch in the same commit.

## JIT (`DOLPHIN_JITWASM_*`, Source/Core/Core/PowerPC/JitWasm/JitWasm.cpp)

Turn a feature off, for comparisons:

| Switch | Effect |
|---|---|
| `NO_REGIONS` | One block per function (no regions) |
| `NO_CONTINUE` | Without regions: blocks end at conditional branches |
| `NO_FOLLOW` | Don't follow unconditional branches and calls |
| `NO_REGION_LOOPS` | No wasm loops for loops of region blocks |
| `NO_BULK_LOOPS` | No bulk execution of cache-flush loops |
| `NO_LINK` | No block linking |
| `NO_EXIT_TAILS` | No shared exit tails |
| `NO_RAS` | No return address stack |
| `NO_TIMESLICE_HELPER` | Out of cycles: always back to the dispatcher |
| `NO_FP` | Floating point left to the Interpreter |
| `NO_SIMD` | Paired singles one lane at a time instead of v128 |
| `NO_SIMD_SWAP` | lfs, lfd and stfd swap bytes in integer registers instead of v128 (1% slower) |
| `NO_INLINE_QUANT` | Quantized psq_l/psq_st always through helpers |
| `INLINE_FP_RARE` | The rare cases of FP loads and stores (NaNs, inexact values) inline in every load and store instead of in helpers (10% more WebAssembly) |
| `NO_PAGE_REUSE` | Every inline load and store looks its page up, instead of reusing the entry of the access before it through the same base register |
| `NO_GATHER_PIPE` | FIFO writes through the MMU |
| `NO_WARMUP` | No TurboFan warm-up calls on the helper worker |
| `NO_WAIT_SKIP` | Loops in which a game waits for an event run round by round, instead of being skipped once one round is proved to change nothing (JitWasmWaitRounds; The Simpsons Game is less than half as fast) |
| `NO_FIRST_CALLS` | New functions' first calls on the CPU thread |

Turn something on or tune it:

| Switch | Effect |
|---|---|
| `VERIFY=1` | Check compiled functions against the Interpreter (see below) |
| `VERIFY_ALL` | With VERIFY: check every call instead of sampling |
| `VERIFY_CONTINUE` | With VERIFY: report up to 100 differences instead of stopping at the first |
| `VERIFY_PLANT` | A deliberate bug (every addi adds one more), to check that VERIFY catches it |
| `DETERMINISTIC` | Blocks compile at the same points every run (one at a time, no batch timer, first calls on the CPU thread) |
| `TIER_UP=N` | Runs before a block is compiled (0 = at its first run) |
| `BUSY_TIER_UP=N`, `BUSY_FACTOR=N` | The same (default 1000; 0: no difference) while a lot is being compiled, which is for that many times (default 10) as long as the compiling took |
| `BATCH=N`, `BATCH_US=N` | Blocks per module, and how long the first waits for more |
| `URGENT=N`, `URGENT_US=N` | A waiting block that runs N times (default 1000; 0: never) within that many microseconds (4000) is compiled at once, alone |
| `CACHE_MB=N` | Limit on installed WebAssembly, counting whole modules (default 128): functions that have not run lately are evicted there, and the cache is cleared if that frees too little |
| `NO_EVICT` | A full cache is cleared whole instead of evicting what has not run lately |
| `STATS` | Logs the installed WebAssembly at every 8 MiB, and every 2000 functions: blocks compiled more than once, bytes per guest instruction and by instruction, entry stubs |
| `NO_MULTI_ENTRY` | Every hot block gets a region of its own, also one inside a region compiled earlier (by default that region is entered at the block: 15% less code) |
| `NO_DIRECT_ENTRY` | Links and returns enter such regions through a stub instead of directly (slower) |
| `STUB_RUNS=N` | Runs of an entry stub before its block gets a region of its own after all (default 0: never; 1: no stubs, only the regions' entry check) |
| `ENTRY_CHECK_CALLS` | Only regions that a call returns into can be entered elsewhere (as fast as without, no smaller) |
| `FOLLOW_CALLS` | Regions go on past calls (9% slower, no smaller) |
| `REGION_BLOCKS=N`, `REGION_INSTRUCTIONS=N` | Region size limits |
| `RESPECULATE_MISSES=N` | GQR speculation misses before a recompile |
| `FP_BATCH`, `BATCH_REGIONS` | The (unfinished) FP batching replay path |
| `COUNT` | Counts instructions, blocks and exits |
| `PROFILE` | Per-block execution counts |
| `DISASSEMBLE` | With DUMP: addresses and operands in the listings |
| `WAIT_LOG` | The first 400 loops tried for `NO_WAIT_SKIP`'s feature, and why one isn't skipped |
| `DUMP`, `DUMP_DIR=path` | Block listings; each module as a .wasm file |

`VERIFY`: compiled functions the dispatcher runs are undone and run again by the Interpreter, and
registers and every written byte are compared (JitWasm::VerifyCall): the first 64 calls of each
function, then 1 in 32. Calls that touch hardware (MMIO, EFB, gather pipe) or read the time base
keep the compiled result unchecked. The first difference is printed in full (every difference,
the registers before, the instructions run) and the program exits with code 3. Linking, exit
caches, the return address stack, exit tails, the timeslice helper, bulk loops and the inline
gather pipe are off meanwhile. Use it in Node (Tools/web/web-verify.sh): it runs at a few percent
of full speed, and Node's numbers don't count for speed anyway.

## WebGL and the page (`DOLPHIN_WEB_*`)

| Switch | Effect |
|---|---|
| `NO_ZCOMPLOC_PASSES` | Early depth + alpha test in one draw with the alpha test forced to pass (the old hack) |
| `NO_LOGIC_OP_COPY` | Logic ops approximated with blending instead of done in the shader |
| `NO_VS_EXPAND` | No wide line / large point expansion in the vertex shader |
| `NO_DEPTH_CLAMP` | No depth ranges through depth clamp and clip distances |
| `NO_CLIP_CONTROL` | No 0..1 clip-space depth (EXT_clip_control) |
| `NO_PALETTE_CONVERSION` | No palette conversion of EFB copies |
| `NO_DUAL_SOURCE` | No dual-source blending |
| `NO_BACKGROUND_SHADERS` | No background (parallel) shader compiles |
| `SHADERS_AHEAD` | How many of the saved shaders the browser gets at a time when a game starts (default 2 with general shaders as stand-ins, else 8; 0: all at once, which freezes the start while they compile) |
| `ONLY_STANDINS` | With `config=Graphics.Settings.ShaderCompilationMode=2`: draw with general shaders wherever they may stand in, never with the exact ones, to check their picture (web-fifo.sh) |
| `NO_SHADER_BATCH` | Check each shader compile at once instead of in batches |
| `NO_BIASED_PAGES` | Page table entries are plain host pointers; inline loads and stores mask the offset in the page (the old code) |
| `NO_SINGLE_CORE_TIMING_DEFAULT` | Games whose settings ask for single core run in single core, not in dual core with single-core timing |
| `NO_TEXTURE_COPY_WAIT` | In dual core with single-core timing: `1` the CPU thread never waits for the drawing after it queued an EFB copy to a texture (Wii Sports' first Miis then get garbled eyes), `0` it always does, not only for copies that aren't made anew every frame |
| `NO_DIRECT` | Present frames by readback instead of drawing into the canvas |
| `SYNC_STAGING` | Readbacks (EFB peeks, EFB copies to RAM) straight into CPU memory, waiting for the GPU, instead of into a pixel pack buffer fetched when read |
| `GAME_EFB_COPIES` | Mario Party 9 writes its EFB copies to RAM, as its game settings ask, instead of keeping them on the GPU |
| `DBAT_CLEAR` | Drop all compiled code whenever a game changes its data mapping (a freeze in Mario Kart Wii ten seconds in) |
| `COARSE_SLEEP` | Ordinary sleeps for frame timing: late frames where the browser rounds them up to 15.6 ms (Chrome on Windows) |
| `OLD_MIXER` | Dolphin's own sound buffer: short, and it repeats or skips sound when the game stalls |
| `SYNC_READBACK` | Read each frame back at once (readback path) |
| `READBACK_DEPTH=N` | Swaps before a frame is read back (readback path) |
| `FULL_BACKBUFFER` | Backbuffer at the canvas's full size |
| `PRIMITIVE_RESTART` | Use WebGL 2's primitive restart (untested) |
| `GL_ERRORS` | Log the first GL errors after draws (slow) |
| `GL_PROFILE=1/2` | Log where WebGL time goes; 2 also checks every draw |
| `DUMP_SHADERS` | Write every vertex shader's source to User/Dump |
| `FEATURE_LOG` | Print `[feature] NAME` the first time each feature is used (for fifo_features.txt) |

## Node runs (`DOLPHIN_*`, Tools/web/node-pre.js and DolphinNoGUI/PlatformHeadless.cpp)

| Switch | Effect |
|---|---|
| `INPUT_SCRIPT` | Keyboard input, state saves and exit: `time:key[:hold],time:@save:/host/x.sav,time:@exit` |
| `INPUT_EMULATED` | INPUT_SCRIPT's times are emulated milliseconds from the run's start (or its state load) |
| `TRACE=path` | One `ticks pc hash` line per timeslice (compare with Tools/web/dell/trace-diff.mjs) |
| `TRACE_DUMP=ticks` | Print all registers at the first timeslice at or after that emulated time |
| `HOST_DIR`, `HOST_DIR2` | Host folders mounted at /host and /host2 |
| `MEM_REPORT=seconds` | Print linear memory, malloc'd bytes, resident memory, its peak (sampled every 100 ms) and the JS heap at that interval |
| `MEM_LIMIT_MB=n` | With MEM_REPORT: stop the run (exit code 4) when resident memory passes n MiB |
| `JITWASM_NO_WORKER_RECYCLE` | Keep one JIT helper worker for the whole run (the page replaces its own every 256 modules, see main.js) |
