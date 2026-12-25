# Web port: follow-ups

Open work on the WebAssembly port, most useful first. Measurements are Mario Kart Wii in a
freshly started Chrome unless it says otherwise. The JIT's background is in
`Source/Core/Core/PowerPC/JitWasm/WASM_BATCHING_DESIGN.md`.

## 1. Shaders compile all at once at boot

Fixed: the pipeline list (`User/Cache/<game id>.uidcache`) was never written, because the browser's
user directory had no `Cache` folder (DolphinNoGUI didn't create the user folders). Now every
boot after the first compiles the known pipelines before the game starts, and a race loaded from
a save state has 7 shaders compiled in its pauses instead of about 120. They are compiled in a
batch (all compiles and links started before any result is asked for), which lets the browser
work on them at the same time: 368 pipelines take 210 - 225 ms instead of 720 - 775 ms. Left:
the first frame after a state is loaded still takes 630 - 660 ms (see 2).

Tried and dropped: not asking for each shader's compile result while the game runs. The pauses
got longer (233 - 285 ms of shader time in pauses against 157 - 177 ms).

Shaders the game hasn't used before compile in the browser's background now
(KHR_parallel_shader_compile, with Dolphin's "asynchronous (skip drawing)" mode, which the page's
"Compile shaders in the background" setting turns on): without a shader cache, the shader time
in a race's pauses went from 245 ms to 30 ms. Not measured on a quiet machine yet.

General shaders (ubershaders) compile in the background too and stand in meanwhile: section 16.

## 2. The pause when a save state is loaded

The first frame after a state is loaded takes 330 - 360 ms with nothing in the pause log to
account for it (no JIT, 9 shaders in 7 ms). Not looked at yet.

## 3. First calls in the worker cost memory

Discarded JIT code and the helper worker (2026-12-13): the worker never freed a module it was
sent. Its instances are garbage at once, but it allocates too little for V8 to collect it, and
until then the module's compiled code stays although the JIT dropped it. Nothing showed while the
JIT's cache (128 MiB of WebAssembly, which a race fills to 96 MiB in a minute) wasn't cleared;
with a 32 MiB cache Chrome's renderer grew by 50 MiB a second to 9.3 GB in 160 s. So every cache
clear, state load and invalidation left its code behind for good. Now the page retires the worker
every 256 modules (it finishes what it has and closes, which frees them): with a 64 MiB cache the
renderer moves between 2.6 and 4.8 GB over 100 s where it grew to 5.5 GB and on; race speed is the
same (174.2% against 173.6%).
- What is left: the modules also pass through the page's main thread on their way to the worker
  (the emulation thread's postMessage goes there), and stay alive there until the page collects
  garbage, which is where the peaks of 4.8 GB come from. To try: send the worker the module's
  bytes (a transferred ArrayBuffer) instead of the module; V8 gives the same compiled module for
  the same bytes while it is alive. The warm-up message would need the bytes too.
- Not a way out: a worker started by the emulation thread itself. That thread never returns to
  its event loop, and its workers are never cleaned up (13 GB in 80 s, then the tab crashed).
- Forced collections on the emulation thread free nothing: it isn't that thread holding them.
- Measured in Node 24 (Tools/web/web-memory.sh, 60 s of the race): the process is 1.4 GB, of which
  linear memory 540 MiB; with the JIT never compiling, 0.8 GB. So V8's code for 86 MiB of
  WebAssembly is about 0.6 GB, 7 bytes per byte, not the 15 measured under Node 20, whose own
  leak (modules importing a table were never freed) was in that number.

Having the warm-up worker make each new function's first call costs 100 - 140 MiB in Chrome's
renderer after 90 s of a race (220 MiB in Node). It is the calls, not the worker's instances:
instantiating without calling costs nothing. A forced collection in the worker gets about half
of it back in Node. To try: one instance per several modules is not possible, so drop the
instance at once and see whether V8 frees the code's per-thread data; or call only functions
above a size.

## 4. Slow `new WebAssembly.Module`

Some installs take 20 - 120 ms ("[jit] slow install" in the log). One kind is understood: a
region of one function of 80 - 200 KiB. To try: a cap on a region's size. The others (ordinary
modules, 60 - 120 ms) are not explained.

## 5. The frame readback still copies every frame

The backbuffer is now no taller than the EFB, but every presented frame is still copied from the
GPU process into linear memory and uploaded again by the page (about 1.2 ms of getBufferSubData
a frame at 704x528 on the slower machine). Nothing known avoids the copy while the video thread
never returns to its event loop (see dolphin_webgl_present in library_dolphin.js).

## 6. GPU stalls of 400 - 500 ms on Intel graphics during a cold boot

On the slower machine (Core Ultra 5 235T, Intel graphics, Chrome 159 on ANGLE/D3D11) a cold boot
of Mario Kart Wii has three pauses of 380 - 560 ms in which Dolphin does almost nothing (no JIT,
no shader compiles, 17 ms of emulated time). A trace with `disabled-by-default-gpu.decoder` shows
each as one kGetBufferSubDataCHROMIUM (the frame readback) taking 400 - 500 ms in the GPU
process: mapping the buffer waits for the GPU, which is busy. Chrome's own page rasterizing
stalls the same way (a 371 ms DoEndRasterCHROMIUM::Flush). Ruled out: the readback's size
(704x528 now), how many swaps later the frame is taken, background shader compiling (the same
with ShaderCompilationMode=0, when every pipeline was compiled at boot), and a driver shader cache
being filled (every boot has them). Needs a GPU-side tool (PIX or GPUView) on that machine.

## 7. Smaller things

- The minimap's track outline is missing in a race loaded from `mkw_race.sav`: the state was made
  by the Node build, which draws nothing, and the outline is a copy of the screen made once when
  the race starts. In a race started in the browser it is there. A state saved in the browser
  has the same problem while EFB copies go to textures only (the default): the copy isn't in
  the emulated memory that a state saves.
- The cold boot's remaining real pause (about 155 ms, 1650 blocks in one frame when the game
  loads its main code).
- Sound: done (2026-12-14). Dolphin's "Web" backend (AudioCommon/WebAudioStream.cpp) mixes on its
  own thread into a ring buffer in the WebAssembly memory; the page's AudioWorklet
  (Source/Web/audio-worklet.js) plays from it; the page has a volume slider. On the test machine at
  normal speed: 48000 frames a second played and none missing over 30 s in Mario Kart Wii, Wii
  Sports and The Simpsons Game (the remote `audio` command reports this). Nobody has listened to
  it yet. Uncapped, the race is 1.6% slower with sound (176.9% against 179.8%, two pairs;
  `?sound=0` starts without it). About 40 ms are buffered (more since section 21), plus the browser's own output delay
  (48 ms there). Not done: Dolphin's volume and mute settings, audio stretching, and what happens
  when the tab is hidden (the worklet keeps playing; the game may not keep up).
- DONE (2026-12-14): the mouse over the canvas is the pointer, left/right/middle button are
  A/B/shake; checked in Wii Sports with real mouse events (pointer follows, A+B opens the save
  prompt). Still missing: tilt and swing (motion), the Nunchuk, a way to remap. Was:
  No mouse input, so Wii games can't be played properly. The only input device is the "Web"
  keyboard (InputCommon/ControllerInterface/Web), and the emulated Wii Remote's default mapping
  (WiimoteEmu::LoadDefaults) puts the pointer on `Cursor X-/X+/Y-/Y+`, A and B on `Click 0` and
  `Click 1` and shake on `Click 2`, none of which exist; only 1, 2, - (Q), + (E), Home (Return)
  and the D-pad (arrows) work. Fix: give the web device those inputs and have the page send the
  mouse's position over the canvas and its buttons, so the defaults work without remapping.
- Dual core is the web default; Pokemon XD needs single core (its game settings ask for it).
- `Tools/web/node-pre.js` and `Source/Web/jit-warmup-worker.js` have the first-calls code twice.

## 8. Browsers without JSPI

The build needs JSPI (frames are drawn into the page's canvas by the rendering thread, which
suspends once per frame; see WASM_BATCHING_DESIGN.md session 17): Chrome 137+, Firefox 153+,
not Safari yet. A second build without -sJSPI (readback path only) would cover the rest.
(With the readback, a visible page on the slower machine stayed near 100%; this path doesn't.)

## 9. Correctness issues found by the reviews

- Integer loads and stores in JitWasm have no page-crossing check (FPMemoryAccess has one): an
  unaligned lwz/stw in the last bytes of a 128 KiB BAT page uses the next host bytes. Pages are
  contiguous inside each region, so this is only wrong at a region's end; past MEM2's end the
  allocation is now padded (c3240d1ba4), but the result still differs from the Interpreter's.
- Games that use the MMU page table (Rogue Squadron II/III...) take the slow path on every
  access: on wasm32 WantsPageTableMappings() is false and the JIT's table only holds BAT
  mappings. A 4 KiB-granular table filled from MMU::PageTableUpdated would fix it.
- -sGROWABLE_ARRAYBUFFERS=2 together with the garbage-free WebGL calls (-sMIN_FIREFOX_VERSION=151)
  gives a black picture: WebGL doesn't take views of a resizable buffer. Only the second is used.

Open findings of the 12-agent correctness review (2026-12-13); the fixed ones are in
c3240d1ba4 and 4d09e43a19:
- Missing kart previews on Mario Kart Wii's vehicle screen: FIXED 2026-12-14 by making
  "Compile shaders in the background" off by default. Reproduced with the shader cache off:
  empty in that mode, there with synchronous compiles. Cost with a cold cache: none through
  the menus, about 0.8 s more pauses in all at a first race start (3.1 s against 2.3 s), once,
  since the cache is saved. To make the mode safe it would have to draw a skipped draw before
  an EFB copy captures it (or use the ubershaders for those draws). What was written before:
  (reported by the user, not yet reproduced). Lead: in "Compile shaders in the background" mode, draws whose pipeline isn't
  ready are skipped while EFB copies still run, so a preview rendered once and copied keeps an
  old image; AsyncShaderCompiler retrieves finished programs strictly in order, once a frame,
  so one slow program holds back ready ones. Test with the setting off; fix by retrieving
  ready programs out of order.
- The two-pass zcomploc draw changes perf query counts (only the colour pass is counted, after
  the alpha test), and for Pretest == Fail the colour pass has no alpha test (redundant, not
  wrong).
- Logic ops through the framebuffer copy: overlapping primitives of one draw read the copy made
  before the draw (split the draw per primitive to fix).
- Without EXT_depth_clamp/WEBGL_clip_cull_distance, reversed depth ranges are rejected by
  glDepthRange (near > far) again.
- The palette texture is one 4096-texel row: C14X2 palettes (16384 entries) fail to upload.
- `o.pos.z = clipDepth` (VertexShaderGen, UberShaderVertex) is guarded by
  !backend_reversed_depth_range, so it also applies to D3D/Vulkan/Metal builds, not only WebGL.
- Depth peeks read R32F as RED/FLOAT, which WebGL 2 only allows if the implementation reports
  it; RGBA/FLOAT is the guaranteed combination.
- User mode: supervisor-only mfspr/mfmsr, rfi and mtmsr fall back to the Interpreter, whose
  program exception is taken late (as in the Cached Interpreter). Alignment exceptions from
  Interpreter fallbacks (unaligned lmw/stmw, dcbz with DCE off) aren't checked (as in upstream).
- An external interrupt pending at rfi's slow path waits for the next timeslice; CP/PE
  interrupts after a gather pipe flush wait likewise.
- JitBaseBlockCache::RelinkBlock relinks by effective address without checking translation
  (MMU games only).
- The JIT's code budget counts function bodies, but V8 keeps a whole module while any of its
  functions is in the table; a module that fails to install leaves its blocks in the Cached
  Interpreter for the session (m_failed_blocks is never cleared). In the Node build one
  exception in the first-calls worker stops first calls for good (Tools/web/node-pre.js).
- PlatformWeb's stats read CoreTiming::GetTicks() from the host thread (a racy, possibly torn
  64-bit read); emulated_us overflows after about 3.5 hours.
- Save states: a failed write (storage quota) still replaces the good state and its backup
  (upstream State.cpp); dolphinSaveState(name) can return the old file when the name exists.
- Pressing Stop while emulation is shutting down can write into the freed platform object.
- Deterministic runs (Tools/web/web-bisect.sh, 2026-12-13): with and without the return address
  stack, block linking, exit tails, SIMD, inline quantization and the inline gather pipe the race
  state's trace of every timeslice is identical. Without the timeslice helper it isn't: going on
  inside a region function and going back to the dispatcher (which runs the function compiled
  for that address, with other block boundaries and so other places where cycles are charged)
  end timeslices a few cycles apart, so interrupts land a few cycles differently. Not a wrong
  result, but timing that depends on how code was compiled; an exact-timing mode (downcount
  checks at every block boundary inside regions too) would make them agree.
- The test suite can't catch what happens after a lag spike: the selftest runs straight-line
  code with interrupts off, never runs invalidated code again, never forms multi-block region
  loops, and nothing compares the JIT with the Interpreter in a real game. Proposed, in order of
  value: a per-block shadow verifier (run each function, undo, run the Interpreter for the same
  instructions, compare; ~25 min per emulated minute, or sampled), an exact-timing lockstep
  against a Cached Interpreter trace, a link-transfer audit, and selftest programs with
  interrupts and a lazy FPU switch, region loop shapes, self-modifying code run again, and
  memory edges.

## 10. Untested ideas from three rounds of code review (2026-12-12)

36 read-only reviews; what was measured is in WASM_BATCHING_DESIGN.md, sessions 14-16. Left,
roughly by expected value (estimates from reading code, not measured):

- **JIT code:**
  - Compile-time FPSCR[NI] as a feature flag (FEATURE_FLAG_FPSCR_NI set only for JitWasm,
    updated in RoundingModeUpdated/RecalculateAllFeatureFlags; mtfs* leave the block when the
    flags change): with NI clear, plain arithmetic, frsp and ps_sum drop their tiny checks (a
    runtime check of NI was 7% slower). Not for MKW: it runs with NI set (FPSCR a6304004).
  - The link test at each exit, sharing only the outcome (three exit tails: link slot, dynamic,
    exception) instead of five exit locals as phis and run-time tests of them.
  - Bulk byte/word copy self-loops (lbzu/stbu/bdnz), like the bulk cache loops (done).
  - CTR and downcount in locals inside self-loops.
  - Returns that stay in the function when the return address is a block of the region.
  - Regions with several entries (thunks), for memory and compiles; don't follow calls into
    big or looping callees (the IDCT is compiled 16 times).
  - A lwz whose register is only stored again (struct copies) keeps the loaded bytes: no swaps.
  - lfd/stfd with a v128 byte reverse; cror/crxor on the 64-bit CR form; the HID2[LSQE] check
    at compile time and the GQR compare without shifts; inline frsqrte/fres; static branch hints
    from the PowerPC prediction bit.
  - The warm-up worker is only sent functions entered 8 times from the dispatcher, which hardly
    happens now that nearly all exits are linked.
  - Respeculation counts misses over a function's whole life (never reset), so rare misses
    eventually recompile.
- **CPU thread:** DSP HLE's accelerator reads inlined (std::function and virtual calls per
  sample, ~1%); idle skip waiting for the FIFO to drain rather than a whole video loop pass;
  fewer locked operations per 32-byte gather pipe burst.
- **Compile pauses:** wasm generation on a helper thread while blocks run in the Cached
  Interpreter; new WebAssembly.Module in the worker (if V8 shares the compiled module); compiled
  functions kept across cache clears and state loads; cheaper analysis (HLE map lookups, RangeSet
  inserts per instruction).
- **Video thread (matters for single core):** the vertex loader running one attribute over all
  vertices (2-3x on vertex loading); XF/CP writes of unchanged values not flushing; shader UIDs
  only rebuilt when their inputs change; XXH3 when the sampled texture hash reads every byte
  anyway; the bound-texture re-hash once per frame; primitive restart on WebGL; the video loop's
  empty passes; FIFO data consumed in bigger chunks.
- **Frame path:** read back only the picture, not the letterbox bars (the race is 16:9 in a 4:3
  canvas: about a quarter of every frame is black); acknowledge only frames the page drew; render
  into the visible canvas through JSPI: done (session 17); the readback path is now only the
  fallback.
- **Loading pauses:** compile Source/Core/VideoCommon/TextureDecoder_ARM64.cpp (NEON) on
  Emscripten, whose arm_neon.h emulation maps vqtbl1q_u8 to i8x16.swizzle (generic C decoding
  now).
- **Boot (~1.3 s to the first frame on a slower machine):** SYSCONF written about 7 times per
  boot; the apploader while the video backend initializes; fewer stats per file check on OPFS.
- **Build:** ThinLTO; -mtail-call.

## 11. Rendering checked against the software renderer (FIFO-CI logs, 2026-12-13)

The 141 FIFO logs Dolphin's FIFO-CI uses (fifo.ci/dff/) were played in Chrome on the slower
machine with WebGL and with the software renderer, dumping every frame
(Dolphin.Movie.DumpFrames, Graphics.Settings.DumpFramesAsImages, Dolphin.FifoPlayer.LoopReplay=
False; the page's remote "uploadDumps" command fetches them), and compared with
`Tools/web/fifo_compare.mjs`. FIFO-CI's own reference images are behind a bot check, so the
software renderer is the reference, and it is wrong itself in many of the largest differences
(Pokemon Channel's TV is black, EA's games pink, Kirby striped, Rogue Squadron's glass noise).

Fixed (share of differing pixels in the worst frame, before -> after):
- Wide lines and large points: WebGL has no geometry shaders or storage buffers, so they were 1
  pixel. The vertex shader now expands them, reading the draw's vertices from a texture (also in
  ubershaders). LineWidthTest 5.1% -> 0.5%, gx-points 22% -> 1.3%.
- Depth ranges: WebGL refuses reversed ranges (glDepthRange with near > far), which games use;
  depth clamping with clip distances (EXT_depth_clamp, WEBGL_clip_cull_distance) lets the vertex
  shader apply them, and EXT_clip_control spares it the conversion to -1..1. Samurai Warriors 3
  94% -> 14% (the scene was black), Zfighting2 28% -> 0.5%, Spider-Man 2 22% -> 6%,
  inverted_depth_range 10% -> 0.3%.
- Palette conversion of EFB copies (paletted textures made from the screen) reads the palette
  from a 2D texture: WebGL has no texture buffers, and the copies came from RAM, which has
  nothing while copies go to textures only. Mini Ninjas 60% -> 3%, The Simpsons Game 62% -> 6%.

No speed change in the race (169.0% against 168.4% over four alternating pairs).

- Early depth with an alpha test (zcomploc): the GPU tests and writes depth before the alpha test,
  so a rejected fragment still writes depth. WebGL has no early fragment tests, and Dolphin's
  fallback for that (the ZCOMPLOC HACK in PipelineUtils.cpp) makes the alpha test always pass, so
  fragments meant to be invisible were drawn: Mario Super Sluggers' white-out test had a pale box
  over the top of the picture (a quad with alpha 0). Such draws (depth writes on, alpha test not
  known to pass) are now drawn twice: colour with the alpha test, then depth only with the alpha
  test passing, which adds the depth of the rejected fragments (VertexManagerBase, any backend
  without early depth). Drawing colour first keeps overlapping triangles of one draw in order (a
  depth-first version lost the back faces of Lesson08's see-through cube); what is still lost is a
  rejected fragment hiding a later triangle of the same draw. Sluggers 63.8% -> 1.3%, no other log
  changed; the race is about 0.6% slower (175.7% -> 174.6%, three alternating runs). Ubershaders
  don't use the hack and so respect the alpha test but write no depth for rejected fragments.
- Logic ops (354f078251): OR, AND and the other inexact ones are done in the pixel shader,
  reading a copy of the EFB made before the draw ($DOLPHIN_WEB_NO_LOGIC_OP_COPY turns it off).
  Only fifolog_missing_bridge changed (4.2% -> 4.0%); that commit also credits SpyroEFB2RAM's
  68.8% -> 67.2% to it, but the switch shows that came from the two-pass zcomploc draw.
- NaN checks: ANGLE translates the shaders to HLSL on Windows, whose compiler assumes values are
  never NaN and drops isnan() (it warns X3577). The web build now uses the bit-pattern check
  Dolphin uses for D3D (texture coordinates are set to 1 when NaN). No log changed.

Left:
- Spyro (SpyroTest): a dark band across the middle where the fog should be smooth.
- oversized_depth_range draws nothing (a viewport 1.2 times the hardware's depth range): the
  vertex shader's depth range is applied, but the triangle is lost. Not seen in a game.
- Fortune Street's blurred background differs a little more since palette conversion
  (7.5% -> 9.5%); not visible as a fault.
- Logic ops: WebGL has none and no framebuffer fetch; Dolphin approximates them with blending.
- Primitive restart (always on in WebGL 2) is behind $DOLPHIN_WEB_PRIMITIVE_RESTART, untested.

The 20 Wii games tried (Galaxy 1 and 2, Twilight Princess, Skyward Sword, Brawl, NSMBW, DKCR,
Metroid Prime 3, both Kirbys, Sonic Colors, Super Paper Mario, Wii Sports, Punch-Out, RE4, MH3,
Muramasa, Fire Emblem, Black Ops, Rayman Origins) boot and render their title screens and
attract modes for 4 minutes at full speed. Twilight Princess crashed after about 200 s in its
opening (a JIT bug, fixed in 1fbb187051).

## 12. Backlog: larger performance ideas (2026-12-13)

Proposed by the user; not started. Notes in brackets are what is already known from this work.

1. Flatten guest memory into linear memory, so a load is a bare `i32.load` at the guest address
   (or a fixed offset from it), deleting the BAT check, the table walk and the host address
   computation: about 5 of the ~11 overhead instructions per access, with memory operations
   about 24% of the race. MMIO keeps a range check and the slow path.
   [WebAssembly memory can't alias pages: the cached and uncached mirrors (0x8xxxxxxx and
   0xCxxxxxxx of the same physical RAM) can't both map 1:1 without copying, so a flat layout
   would map physical addresses and mask the effective address (one `and` per access), or keep
   one mirror flat and the other slow. The emulator's own heap shares the same 4 GB, and
   `memory.grow` commits what it grows to, so the layout needs reserving a fixed range early.]
   [Measured 2026-12-18, not worth doing: every page table lookup done twice (the second load's
   result ANDed with a zero V8 can't see, so it can't be dropped; lwz 104 -> 116 bytes) costs
   0.5% in the race (156.3% -> 155.5%, 3 pairs) and 1.7% in Super Mario Galaxy (118.2% -> 116.2%,
   2 pairs). So the whole lookup is worth about that, and flat memory would still need a mask
   and a range check for hardware and remapped pages. Page reuse and the biased entries already
   made it cheap; the byte swaps and the exits are the bigger costs per access.]
2. Profile-guided ahead-of-time compilation at boot: record the hot regions of a game's
   startup, then compile game-specialized code before gameplay, so there is no JIT during
   play. Removes the 110-152 ms compile pauses and allows unbounded compile time per region.
3. Narrow exits: exits already tail-call (ReturnCallIndirect, JitWasm.cpp LinkToNextBlock),
   but each carries about 55 host instructions (GPR writeback, five exit locals, downcount, the
   link-slot test), about 2.3 per guest instruction. Emit smaller epilogues for blocks that
   touch few registers or exit to known targets. Unlike the rejected register caching, this
   skips writeback the next block doesn't need.
4. Use the idle core: the video thread is 55% idle while the CPU thread is the bottleneck.
   First step: move dispatch, DSP and gather-pipe bookkeeping (about 5% of the CPU thread) to
   it. Research-grade: speculative parallel emulation with rollback.
5. Remove the EFB/XFB to RAM round trip: every XFB copy runs TexDecoder_DecodeXFB,
   CalculateHash and a VRAM upload on the CPU (TextureCacheBase). Keep the framebuffer in VRAM
   and serve guest reads from a translated texture cache.
6. Byte swap with SIMD: ByteSwap32 is 6 scalar operations (no bswap in WebAssembly);
   `v128.load32_zero`, `i8x16.swizzle`, `i32x4.extract_lane 0` is 3. Must be measured: TurboFan
   may not compile it cheaper [the 16-bit multiply swap was neutral].
7. A vector JIT: recognize independent operation sequences (DSP, graphics, matrix code) and
   emit v128 operations. High ceiling, high effort.

Research on each (seven read-only agents, 2026-12-13; nothing implemented yet):
1. Flat memory: a literal 1:1 layout gains nothing over a range check, because WebAssembly
   can't trap on a bad page and recover, so an "is RAM" check stays on every access; and it
   would commit about 1.8 GB more and need a patched sbrk. Worth one experiment: a MEM1 range
   check (`t = ea + 0x80000000; t <u size`) in place of the table lookup, with no layout change.
   Expected +1-4% (session 14's compile-time translation of r2/r13 accesses measured nothing,
   which points low). First count MEM1 hits in the race (DOLPHIN_JITWASM_COUNT); under ~60%,
   drop it.
   MEASURED 2026-12-14 and rejected: a range check for 0x80000000 up ahead of the table lookup
   in integer loads and stores (offset into main memory as the load's index, its host address as
   the constant offset) is 3.5% slower in the race (148.9% against 154.4%, quick runs, two
   each; same timeline). Checking MEM2's range first instead: 107.5%, so nearly every access is
   to MEM1 and a mispredicted hinted branch is that expensive. The table lookup isn't what costs.
2. Ahead-of-time compilation: the 110-152 ms is total JIT time in all pauses over 100 ms of a
   70 s cold boot, not one pause, and most pause time isn't compiling. AOT moves work to load
   time and does nothing for steady-state speed (compile time doesn't limit code quality).
   Worth doing instead: keep compiled functions across the cache clear a state load causes
   (ClearSafe destroys everything today), and record/replay the compile order at a state load
   (about 1-2 days as an experiment). Module bytes can't be reused across sessions without
   relocation (about 91 baked pointers); V8 caches compiled wasm only for streaming compiles.
3. Narrow exits: about 36 of the ~52 host instructions per exit plus entry are V8's call and
   frame machinery and the entry loads, which an epilogue change doesn't touch. Skipping
   writebacks isn't safe (interrupts, timeslice ends, exceptions; the native JITs never do it)
   and stores are the cheapest part. Worth doing: drop the generation and feature-flag checks
   from the return address stack (clear it at every generation bump), and a tail for exits
   through the inline cache. Together +0.5-2%; price first with a probe that stores twice.
4. Idle core: of the ~5% (dispatch/timing 2.3, DSP HLE 1.8, gather pipe 1.3) only DSP HLE can
   usefully overlap (about +1.6%, with a deterministic join like DVDThread). Batching the gather
   pipe at 128-256 bytes saves up to 1.3% without threads. The real use of the idle core is JIT
   code generation on a helper thread (shorter pauses, not more speed). Speculative emulation
   with rollback has no credible path in a browser.
5. XFB/EFB to RAM: with the web settings Mario Kart Wii never decodes or uploads an XFB from RAM
   (copies stay in VRAM); the 3-4% in the design log was measured with the Null backend. What
   is left is a fill and two hashes per frame (0.1-0.3 ms) on the video thread. More useful:
   games that need RAM copies (about 156 game INIs) stall the GPU on every copy on WebGL,
   because readback is synchronous, so DeferEFBCopies gains nothing; async readback into a
   pixel pack buffer would fix that. Depth peeks read RED/FLOAT, not guaranteed by WebGL 2.
6. SIMD byte swap, measured in V8 13.6: loses for integer loads and stores (7 vs 3 cycles of
   latency: the value has to go to an XMM register and back), wins for FP (lfd 17 x86
   instructions to 4-7, ~40% faster in a microbenchmark; lfs ~15%), because the value ends in
   an XMM register anyway. V8 doesn't pattern-match the scalar swap into bswap; importing
   DataView.getInt32 does get a real bswap (V8 only, mixed trade). Expected +0.5-1.5% for the
   FP and paired paths together. Kernels and disassembly: scratchpad bswap/.
7. Vector JIT: the race's FP is mostly scalar compiled C (paired-single code is ~6% of
   executed instructions and already v128); integer code doesn't pack; v128 locals for paired
   registers were measured three times and lost. Ceiling about +5%, realistic +0.5-1.5%. Gate
   first with an offline pairing count over a race profile with operands.

## 13. Memory: where it goes and what to do (five code reviews, 2026-12-14)

Measured (Mario Kart Wii race, Chrome on the test machine): renderer 1.6 - 2.1 GB, GPU process
about 550 MB. Linear memory 540 MiB (512 at start), of which malloc has 270 - 290 handed out; V8
keeps about 7 bytes per byte of JIT WebAssembly (86 - 96 MiB after a minute of the race). Sizes
below are from constants in the code unless marked measured; "checked" means I read the code
myself after the review.

Done (2026-12-14): points 1 - 3. Chrome's renderer in the race, 1.62 - 1.65 GB before and
1.39 - 1.44 GB after; linear memory in Node after a state save and a load 451 MiB (540 before);
race speed the same (174.1% against 173.7%); the 37 FIFO logs that expand lines and points
render the same. Point 4 too: linear memory starts at 256 MB and grows in steps of 16 MB;
the renderer is at 1.29 - 1.32 GB in the race (1.40 - 1.45 before), speed the same (173.9% against
174.2%). A state saved in Chrome in the new blocks loads there and renders right. Together the
four points took the renderer from about 1.63 to 1.31 GB. Not tried with a GameCube game (none
on the test machine), where the lower start should save more.

Point 6, first half (2026-12-14): the rare arms of lfs, stfs, psq_l and psq_st call helpers
($DOLPHIN_JITWASM_INLINE_FP_RARE for the old code). 10.5% less WebAssembly (91.9 to 82.2 MiB
after 40 s of the race), identical traces in a deterministic run, speed 174.2% against 173.1%.
But Chrome's renderer is the same within its noise (1.29 - 1.35 GB both ways, two runs each):
bytes on paths that never run don't cost seven times their size, so the estimate of 60 - 85 MiB
was wrong, and the gather-pipe half of the point isn't worth doing for memory. What the smaller
code does give: the cache limit is reached later.

Point 7 (2026-12-14): not needed any more. Under the stress setting (64 MiB cache, 100 s) the
renderer swung between 2.4 and 5.3 GB before points 1 - 3 and stays at 1.5 - 2.3 GB since (builds
compared the same hour, two or three runs each). A direct channel from the emulation thread to the
helper worker (the page only passing on a MessagePort) worked and made no difference (1.3 - 2.3 GB
either way), so it isn't in. Why the buffer and state fixes ended the swings isn't known; a guess
is that the browser collects more eagerly when less is committed.

Ranked, cheapest and surest first:

1. Stream buffers on WebGL: 120 MiB reserved, under 17 used (checked). BufferData allocates
   `new u8[m_size]` for the vertex (48 MiB), index (8) and uniform (64) buffers and Map always
   returns offset 0 (OGLStreamBuffer.cpp, VertexManagerBase.h:102-104, ProgramShaderCache.cpp:622),
   so one upload's worth is all that is used: MAXVBUFFERSIZE, MAXIBUFFERSIZE * 2 and the three
   constant blocks. Untouched pages cost address space and linear size more than resident memory.
   Look at Map's callers for larger requests first (utility draws).
2. State load keeps the undo copy until the load is done: about 100 MiB of a 258 MiB peak
   (checked: State.cpp:822, freed at :853). Not taking it on the web loses the way back from a
   failed load; headers are validated before. Linear memory never shrinks, so the peak stays.
3. States are one LZ4 block: a load reads the whole compressed file (28 MiB) into memory, and
   through WasmFS's OPFS blob read once more in JS; a save reserves LZ4_compressBound of the whole
   state (about 100 MiB, State.cpp:340). Blocks of a few MiB fix both, and the reader already
   loops over blocks.
4. After 1 - 3, a lower INITIAL_MEMORY (512 MB now; the comment in DolphinNoGUI/CMakeLists.txt
   says Mario Kart Wii ran in 256): up to 150 MiB less for GameCube games.
5. Smaller, in linear memory: the Cached Interpreter's code space is 32 MiB, a game needs 5 - 10
   (16 would do; watch for more cache clears); m_cpu_vertex_buffer and m_cpu_index_buffer, 16.5 MiB
   zero-filled, are only used for draws that are culled whole; the texture decoding buffer starts
   at 16 MiB; link_slots are 8 bytes per instruction, most unused (about 4 MiB).
6. JIT code size (7 times its bytes in the browser), estimates from counting the emitters:
   - the rare arms of floating-point loads and stores are in every copy: the scalar arm of paired
     accesses (about 400 of psq_st's 1055 bytes, 240 of psq_l's 568), the NaN arm of lfs (70 of
     236), the inexact arm of stfs (140 of 356). In helper functions: 9 - 12 MiB of WebAssembly
     less, 60 - 85 MiB of process memory, nothing on the fast paths.
   - the gather-pipe copy in stores only where a store has hit the pipe (respeculate): 4 - 5 MiB,
     partly the same bytes. Measure in dual core.
7. The helper worker's messages (measured, 64 MiB cache, renderer over 100 s): no helper at all
   1.5 - 2.3 GB; first calls only 2.4 - 3.9; first calls and warm-up 1.7 - 4.8. Retiring the worker
   every 32, 64 or 256 modules makes no difference, and sending bytes instead of modules is worse.
   So the swing is what the messages leave on the page's main thread (a Module per message until
   that thread collects), and there are many: one per module for first calls and one per hot
   function for the warm-up, up to 65 per module. To try, in this order: one warm-up message per
   module instead of per function; a MessagePort from the emulation thread to the worker, handed
   over through the page once (posting needs no event loop; only the port passes through the
   main thread).
8. Cache policy: OnBlockDestroyed subtracts a function's bytes from the total, but V8 frees code
   per module, when the last of its up to 64 functions is released. So the limit undercounts by
   the dead functions in live modules, and hot blocks recompile into new modules at once. Count
   installed bytes since the last clear to see how much. Evicting the oldest modules instead of
   clearing everything would avoid the recompile storm and the two generations alive at a clear;
   it needs each function's module number and block address in BlockData.
9. GPU process: the code accounts for about 20 MiB of render targets at 640x528. The rest is
   textures (kept 64 frames), GL programs for about 760 pipelines and Chrome itself; it takes a
   memory-infra trace to split. From the code: the page's 2D canvas is at display size times
   device pixel ratio (8 MiB a buffer at 1080p, 32 at 4K, two or three of them) and could be at
   picture size; the 2560x1024 EFB encoding texture (10 MiB) is always made but only EFB copies
   to RAM use it.

Found fine: imports never tie one JIT module to another (they are all C++ helpers); the function
table and Emscripten's mirror are nulled on release; ClearCache releases every function; game
imports and state uploads stream to and from OPFS; the page's log is bounded; ubershaders aren't
compiled in the default mode; the readback buffers exist only without direct presentation; the
texel buffer isn't made on the web.

MEMORY_REVIEW.md's claims against the code: the 16 MiB valid_block, texture and vertex buffers
are right; "code space 8 MiB" is 32 by default; "undo freed on web" is after the load, so it
still counts in the peak; "decompress in chunks" needs the block change of point 3 first; the
worker's extra memory is not Cached Interpreter code (about 2 MiB of that is kept).

## 14. Radical ideas, researched (2026-12-14)

Six read-only agents, one direction each; then the experiments that needed no code, on the test
machine. Quick speed runs read lower than full ones (see Tools/web/TESTING.md).

Measured:
- Deterministic dual core for games that force single core (Core.GPUDeterminismMode =
  fake-completion with CPUThread on: the CPU thread only preprocesses the FIFO, vertex loading
  and drawing go to the video thread; Fifo.cpp). Race, quick runs, two each: single core 111.3%,
  this mode 147.8%, plain dual core 153.8%. So about a third faster for the 98 games whose INI
  forces single core, IF they are forced for FIFO timing, which this keeps. Not tested with any
  of those games (none on the test machine). Next: boot a few of them with it.
- Tier-up threshold (DOLPHIN_JITWASM_TIER_UP, 32 by default). Race:
    threshold   wasm MiB   Node rss   Chrome renderer   speed (one full run)
    32            82.7      1329       1282 - 1335       173.8%
    500           66.8      1213       1189 - 1236       170.5%
    5000          44.7      1098       1045 - 1133       160.0%
  The speed is from 15 - 45 s after a state load, where a higher threshold costs most. Not
  changed: 500 is 90 MiB for 2%. A threshold that rises as the cache fills could have both.
- V8 with one compiler tier only (Node, --liftoff-only / --no-liftoff): rss 1318 / 1239 MiB
  against 1329. Neither tier alone holds the memory; nothing to gain from steering tiers.

Worth an experiment, by expected gain (estimates, not measured):
1. Direct `return_call` for a linked exit whose target is in the same module, with the indirect
   call as the fallback (V8 never inlines across instances and pays the table and instance
   switch on every exit). +3 - 8% if a third of exits stay in their module; count them first
   (DOLPHIN_JITWASM_COUNT).
2. A typed, fixed-size table for block exits ((table N N (ref null $v))): V8 then drops the
   signature compare and the length load. +1 - 2%. Needs typed function references (Chrome 119).
3. Guest calls and returns as real WebAssembly calls and returns (depth-limited, falling back to
   today's path): removes the return address stack work and makes returns predictable. +1 - 4%;
   every "back to the dispatcher" becomes an unwind, and native stack depth needs a cap.
4. Downcount as a parameter through the tail calls: +0.5 - 1.5%. Probe first with a wider
   signature that passes values through unused; if that costs over 0.5%, drop it and 5.
5. Hot GPRs (r1, r3, r4) as parameters: +0.5 - 1.5%, could be negative.
6. Regions with several entries, so a block isn't compiled into many regions (45% of block
   copies are duplicates): 100 - 250 MiB by estimate, 1 - 2% slower by estimate.
7. A vertex loader specialised per format: +4 - 5% single core only.
8. `f64x2.relaxed_madd` for fmadd where the machine fuses it: +1 - 2% in FP-heavy code.
9. A compilation-hints section instead of the warm-up worker: only if Chrome has it on (not
   confirmed for 159).

Not worth it: HLE of SDK functions (all recognizable library code is 4 - 5% of the race; only a
bulk memcpy loop, +1%); whole-function compilation beyond point 3 (regions already are that, and
larger functions measured flat or worse); a flat or masked guest memory layout (see 12.1); lazy
flags (CR already is); WebGPU (months, and the video thread is idle half the time); a thin WebGL
glue (measured before); multi-memory, memory64, call_ref, wide arithmetic.

Direct exits (14, points 1 and 2), measured 2026-12-14 and dropped:
- Counted in the race (Node): 24% of linked exits go to a function of the same module (65M of
  268M). A direct `return_call` can only be emitted for targets compiled earlier in the module,
  about half of those, so point 1 is worth well under 1%.
- Tools/web/dell/wasm-exit-test.mjs (a ring of functions that tail-call each other, Node 24):
  a typed or fixed-size table changes nothing (16.1 and 15.9 ns a hop against 16.8), so point 2
  is dead. What the hop costs depends on how many modules the functions are in: 64 functions in
  1 - 16 modules 1.8 - 2.0 ns, in 32 or 64 modules 14 - 17 ns (sometimes 16 modules too, from
  run to run), a direct `return_call` in one module 0.2 ns. With 12800 functions it is 19 ns in
  one module (direct or through the table) and 65 ns in 200 modules. So it is locality, each
  module bringing its own pages of code and tables, which a ring of tiny functions exaggerates;
  the JIT's functions are about 7 KB of WebAssembly each.
- The race by functions per module ($DOLPHIN_JITWASM_BATCH): 1: 171.7%, 8: 174.5%, 64 (the
  default): 174.6% (one run each). 512 with a 50 ms wait ($DOLPHIN_JITWASM_BATCH_US=50000):
  176.0% against 174.7%, three pairs, ahead in each. So larger modules are worth about 0.7%;
  not made the default, because a longer wait and larger modules also mean later and longer
  installs, and the pauses weren't measured.

Deterministic dual core (14, first measurement), tried on games whose INI forces single core
(2026-12-14). Chrome on the test machine, uncapped, cold boot to the title screen, emulated
against real time from 25 s to 55 s (Wii Sports 20 s to 45 s), one run each:

  game                 single core   deterministic   plain dual core
  Wii Sports             520.9%         643.8%          560.5%
  Wii Play               594.5%         794.1%          653.4%
  Wii Music              820.2%        1300.9%          965.6%
  The Simpsons Game      176.3%         189.4%          187.3%

All render the same picture in the three modes and log no errors. It is faster than plain dual
core at these screens because the CPU thread doesn't wait for the GPU thread's finish events.
The page has it as a threading choice ("Dual core, single-core timing"), and since 2026-12-14 it
is what "Game default" means for the games whose settings ask for single core
(BootManager::BootCore; `DOLPHIN_WEB_NO_SINGLE_CORE_TIMING_DEFAULT=1` keeps single core, and so
does choosing "Single core" on the page). With the default: Wii Sports tennis 266% (single core
175%), The Simpsons Game 166% (143%), Mario Kart Wii unchanged (178%, not a forced game).
Still to play with it: the games whose INI says what dual core breaks (Red Steel 2 hangs on New
Game; 14 INIs say "FIFO error"), and the GameCube ones (Pokemon XD). Only two of the 98 forced
games have been played.

Played with it (2026-12-14, Chrome on the test machine, uncapped from a state saved in play, two
runs each; single core / single-core timing / plain dual core):

| Game, where | single | single-core timing | dual |
|---|---|---|---|
| Wii Sports, tennis match (serve, rally, replay) | 170 - 172% | 256 - 260% | 274 - 275% |
| The Simpsons Game, first level, walking | 143 - 144% | 161 - 164% | no picture |

The Simpsons Game from that state in plain dual core runs on but never draws a frame (the page's
screenshot says "No frame was rendered"), which is what its INI forces single core for; with
single-core timing it draws and plays the same as single core (new game, name entry, save,
cutscene, walking with the Nunchuk stick). So in play it is behind plain dual core where that
works (Wii Sports, as in Mario Kart Wii), ahead of single core in both, and it worked where
plain dual core did not. Still two games of 98, a few minutes each: no long session, no
GameCube game, none of the INIs that name a hang or a FIFO error.

Larger modules made the default (2026-12-14): up to 512 functions a module and a 50 ms wait
(were 64 and 4 ms). The race: 176.3% against 174.7% (three pairs, and ahead in the five pairs
before with the switches). Chrome's renderer 1283 - 1320 MiB against 1309 - 1346. The quick
check's timelines are the same. Pauses over 45 s after a state load: 2.5 - 3.1 s in all against
2.4 - 2.6 s, at a cold boot over 60 s 2.4 - 3.0 s against 1.4 - 3.2 s (two runs each; they
vary more from run to run than between the two). Either setting alone gains nothing (174.1%,
174.4%), and 512 with 16 ms measured slower (172.5%, two pairs), which isn't explained.

Biased page table entries (2026-12-14, done): on the web the BAT page tables hold each page's
host pointer minus the page's guest address, so an inline load or store adds the whole address
to the entry instead of masking the offset in the page first (two instructions fewer per
access). The race: 178.3% against 175.2% with $DOLPHIN_WEB_NO_BIASED_PAGES (three pairs, ahead
in each). Selftest and the quick check's timelines unchanged; Wii Sports and The Simpsons Game
boot to their title screens.

Page reuse (2026-12-14, done): an integer load or store with a displacement, through the same
base register as the one before it in the block, uses that one's page table entry (from a
second table that is null for pages at the edge of a mapping, so it stays exact; without an
entry it looks the page up). The race: 179.4% against 177.8% with $DOLPHIN_JITWASM_NO_PAGE_REUSE
(three pairs). The Simpsons Game in single core: 175 - 183% against 175 - 178% (two runs each);
a first version that took the slow path without an entry was 6% slower there, so that game's
hot data is in an edge page. Not done yet for indexed, floating-point and lmw/stmw accesses.
Extended to floating-point, psq and lmw/stmw accesses with a displacement (the reuse entry
loaded before their checks): correct (selftest, timelines), but the race is the same (179.7%
against 179.6%, three pairs), so it was left out. Those accesses spend more on their other
checks, and a pair of accesses gains nothing: only runs of three or more do.

## 15. Half-second stalls that nothing in the stutter report explains

On the Dell, Mario Kart Wii stalls for about 400-540 ms a few times in the first minutes after a
state load, in a still menu as well as in a race. The `[hitch]` line shows no JIT and no shader
time. A Chrome trace showed one long `CommandBuffer::Flush` task in the GPU process with the
video thread waiting for it, and no ANGLE shader compile inside it.

Ruled out by measurement: sound (`?sound=0`), input, Dolphin's shader cache, a single slow draw
or framebuffer operation (every one was timed), and the way frames reach the canvas (a
`bitmaprenderer` canvas stalled the same). Not tried in the menu: `DOLPHIN_WEB_NO_DIRECT=1`,
which had no stall in one race run. The stalls did not happen in three runs under V8's sampling
profiler, so that hasn't shown where the threads are. Whether this is what a first banana hit
looks like on other machines is not known.

Looked into again on 2026-12-17: one of 330 - 500 ms in about half of the Mario Kart Wii runs that
go from the menus into a race. Chrome's GPU process is stuck in one call without using the CPU, in
`Present` of Chrome's own window or in a WebGL command. In three of five stalls no thread of that
process ran, the Intel driver's included. Of four stalls recorded together with the GPU's running
time (the "GPU Engine" counters), the GPU was idle for about half a second in three. In the fourth no
blocked call was recorded, and the GPU was idle for 0.2 s about then. So probably nothing drawn is too
slow, and the "link result" waits in the log are the game waiting behind the stuck process.
Windows logs no driver reset. It isn't how the picture is shown either; runs with a stall, of 8 each:
4 as it is, 5 with `DOLPHIN_WEB_NO_DIRECT=1`, 6 with a window that fits the screen, 8 with
`--disable-direct-composition`. Left: the driver, or the GPU's power saving (a smaller window, less
work, had more). Only seen on the Dell so far.

## 16. Pauses for new shaders

A shader a game uses for the first time used to be compiled while the game waited (Dolphin's
synchronous mode): 0.1 to 0.25 s each on the Dell, 0.2 to 0.45 s each in a user's log of a Mario
Kart Wii race. The list of shaders is saved per game (`User/Cache/<ID>.uidcache`) and compiled when
the game starts, so each one pauses once per browser profile; clearing the site's data starts over.

Now a general shader (ubershader) stands in until the exact one is ready (2026-12-17), by default
where the browser has KHR_parallel_shader_compile. The page's "New shaders" setting has the old
pause and "skip drawing" too.

- The general shaders compile in the background after the game starts, those the saved list needs
  most first. Each keeps a core busy for 1 to 3 s in ANGLE's D3D compiler. Eight at a time froze the
  start for longer than pausing did; two at a time (`SHADERS_AHEAD`) leave the game its cores.
- While neither shader is ready, the game still waits for the exact one.
- Logic ops that read the framebuffer always wait: only exact shaders can do them.
- Early depth with an alpha test takes a second pass that writes the depth of the rejected fragments
  (GetZComplocPasses). With a general shader that is the same program with the alpha test off in its
  uniforms. Without it, a backdrop covered the room in Shadow_Issue_007_Everything_or_Nothing;
  making these draws wait instead lost the gain in races.

Measured on the Dell with the browser's shader cache empty, three runs each, total of the freezes
over 100 ms in Mario Kart Wii:

| | Stand-ins | Pause |
|---|---|---|
| New player, first 70 s | 103, 243, 742 ms | 480, 592, 699 ms |
| Saved list, first 70 s | 114, 122, 234 ms | 411, 470, 957 ms |
| A race from a save state, no list, 60 s | 3.7, 4.6, 4.7 s | 5.9, 6.1, 6.5 s |

About 2 s of each race run is the state being loaded, before any general shader is ready. The speed
of the race is the same (171.6% against 168.5%, six runs each, within their spread). All 141 FIFO
logs drawn with stand-ins only (`ONLY_STANDINS`) match those drawn with the exact shaders.

Dropped: shipping a list of shaders per game with the page, so a first run compiles them at the
start. With stand-ins a saved list no longer shows: the race above froze for 3.9, 4.1 and 3.9 s with
one and 3.8, 4.1 and 3.9 s without. What is left there is the state being loaded (2.1 to 2.5 s in
two freezes, nearly all of it shaders, before any general one is ready), and then mostly freezes of
100 to 200 ms with no shader time in them. Not tested: going through the menus into the first race.

## 17. The JIT's cache filling up (2026-12-15)

A full cache (128 MiB of WebAssembly) used to be cleared whole. Everything hot is then compiled
again at once: in Mario Kart Wii about 55 MiB within five frames, a freeze of about 1.5 s (the
user's log: 443 + 494 + 221 + 283 + 113 ms). A race alone reaches 96 MiB in four minutes on the
Dell and levels off just under 100; with the menus before it the limit comes after roughly one
race.

Now, at three quarters of the limit every function is made to wait for its next call from the
dispatcher (JitWasm::AgeFunctions, the mechanism new functions already use), and at the limit
only those still waiting are destroyed (EvictUnusedFunctions). Measured on the Dell with the
limit at 96 MiB: 3685 of 13396 functions dropped in 11 ms, no stall reported, the race went on
at full speed. Stress with a 24 MiB limit in Wii Sports and The Simpsons Game: 177 evictions and
112 clears in three minutes, no errors.

What is left:

- The browser frees a module only when all of its functions are released, so the limit counts
  whole modules ("pinned"). After the eviction above 88 of 96 MiB were still pinned though about
  70 were live. Modules less than half live are emptied (their functions are compiled again at
  their next run); a lower bar frees more and compiles more. Not tuned.
- When what is in use is itself close to the limit, the cache is still cleared whole. The lasting
  fix is less WebAssembly per function (about 7 KiB now; regions that overlap are compiled once
  per entry block).
- Not exercised by web-quick.sh: its game runs are deterministic, which never ages. Chrome with
  `env=DOLPHIN_JITWASM_CACHE_MB=24` is the stress test.

## 18. WebAssembly per function: where it goes, and entry stubs (2026-12-15)

Measured in the Mario Kart Wii race with `DOLPHIN_JITWASM_STATS` (12000 functions, 89 MiB):

- 113 bytes of WebAssembly per guest instruction (147 in one-block functions).
- Every block is compiled 2.2 times on average: 784,000 instructions compiled, 362,000 distinct.
  7026 of the 12000 functions, with 56% of the bytes, start right after a call. A return lands
  on such a block from outside, so it gets a region of its own, which gathers most of the
  function it is in again.
- By instruction: lwz 12.7% (104 bytes each), stw 9.8% (131), psq_l 9.7% (450), lfs 8.6% (162),
  psq_st 8.4% (583), stfs 6.8% (221), bc 4.3% (54), block ends 3.8% (35), blr 3.2% (174),
  b 2.9% (56), cmpi 2.8% (71), lfd 2.6% (174). Loads and stores are about 68% of all bytes.

**Now the default: entering regions directly** (2026-12-16; `DOLPHIN_JITWASM_NO_MULTI_ENTRY` turns
it off). Generated functions take a parameter, the value they were called by: the function pointer,
and in its upper 8 bits the block of the region to start at. Link slots and return address stack
entries to a block inside an earlier region hold that value, so they go straight there; only the
dispatcher and inline caches run the block's stub. After 150 s of the race: 79 MiB in 13767
functions against 93 MiB in 13322 (-15%). Speed: 178.6%
against 175.9% and 177.9% around it (three runs each; an earlier comparison had 178.4% against
178.7% and 178.8%), so the same within the noise. The verifier runs with it off: it compares
functions from their start.

A bug on the way, in the stubs as well: a destroyed region's stubs were looked up by address to
erase them before its table slot was reused. With translation off (compiling in an exception
handler) that finds nothing, so a stub stayed and called whatever got the slot (The Simpsons Game
with `CACHE_MB=24` jumped to a garbage address, in about half of the runs). Regions now keep their
stubs' functions, and those their blocks. `CACHE_MB=24` is the test for this kind of bug.

The first try, stubs for every entry (measured 2026-12-15; `NO_DIRECT_ENTRY` is close to it): a
hot block that is inside a region compiled earlier gets a stub that stores the block's index and calls the region's function, which
started by reading it (JitWasm::RegionEntry). Speeds are means of three runs on the Dell, the
variants bracketed by the default (169.3% before and after):

| Variant | Speed | Code per hot block |
| --- | --- | --- |
| default (a region per hot block) | 169.3% | 6.9 - 7.0 KiB |
| stubs, a region of its own after 200 runs | 165.4% | not measured at 200 |
| stubs, after 2000 runs | 162.9% | 5.7 KiB (-17%) |
| entry check only in regions a call returns into | 168.7% (169.0% and 168.1% around it) | no smaller, 370 stubs against 2070 |
| regions go on past calls (`FOLLOW_CALLS`) | 162% against 178% | no smaller |

So the size comes at 2 - 4% of speed: a return through a stub takes two more indirect calls and
the region's br_table, and every region pays a load and a branch at its start (about 1% alone).
Regions past calls are worse: a region then spans a whole function, and each call and return
loads and stores every register the function uses.

Deterministic runs with stubs differ from the kept traces in about 0.1% of timeslices: one ends
a block earlier or later (forward jumps inside a region don't check downcount), and the next
slice matches again, register hash included.

About web-speed.sh: the first run after a deploy is slow (151% against 161% and 163% after it),
and a later variant of a round measures about 1% faster than the first. Bracket variants with
the baseline and discard a warm-up run.

Not tried, for the size:

- Loads and stores as calls to functions of the same module (about 10 bytes a site instead of
  100 - 580), counting on V8 to inline the hot ones. Function indices move with the imports, so
  the calls need patching when the module is built. Speed is the open question: without inlining
  every access is a call that spills the cached registers.
- The slow path of a load is about 30 of its 104 bytes (call, DSI test, assignment); a helper
  that takes the register's old value and returns it on a DSI would save about 20.

## 19. Cheaper returns and FP byte swaps (2026-12-16)

Both in the Mario Kart Wii race, on and off alternating, eight runs each:

- **Return address stack entries of 8 bytes** (were 16): 182.3% against 177.4% (+2.8%, no overlap;
  one run of the old code at 147.8% left out of its mean, unexplained, like one at 142.7% the day
  before). A call stored four words and loaded the link generation and the feature flags; a return
  loaded and compared all four. Now a call is one constant i64 store: the feature flags are known when
  the block is compiled and sit in the address's low bits, and a new link generation empties the
  stack instead of being compared. Predictions are the same, and so are the timelines.
- **lfs, lfd and stfd swap bytes with i8x16.swizzle** (12.6; `DOLPHIN_JITWASM_NO_SIMD_SWAP`):
  183.3% against 181.2% (+1.2%). The values end in an XMM register or memory anyway. The mask
  comes from the constant pool (SimdConst). Not done: stfs, whose value is in an integer register
  after ConvertToSingle.

Left in the same spirit: an exit's inline cache still loads and compares the link generation and the
feature flags. The flags can be a constant in its address like here; the generation can't go as
easily, there are too many caches to empty.

## 20. Freezes, uneven frames and the slowdown log (2026-12-16)

The page has a log of slow stretches ("Slowdowns", `Source/Web/slowlog.js`): once a second, what each
thread did, with the likely cause, and "Copy report" for all of it as text. The counters are in
`Common/WebStats.h`; `dolphin_web_perf` hands them over in the order slowlog.js has them.

Fixed, all seen in such reports and measured on the Dell:

- **Freezes while a game starts.** All saved shaders went to the browser at once, a thousand for
  Mario Kart Wii, and its GPU process draws only after the shaders sent before. With the browser's own
  shader cache empty, 5.7 - 10.5 s of the first 18 were frozen. Now 8 are under way at a time
  (`SHADERS_AHEAD`; 2 since section 16): 1.1 - 2 s.
- **Uneven frames at normal speed.** Chrome on Windows rounds waits up to the clock's tick of
  15.6 ms, except while something has Windows use a fine clock, which changes within a session.
  `SleepBetweenTicks` (Timer.cpp) learns from each wait which it is, and spins where a wait would be
  too long (`COARSE_SLEEP` turns it off). The race had 7.1 - 7.7 frames a second over 25 ms apart, now
  0.1 - 1.1. It costs a quarter of a core on average.
- **A freeze of 310 - 330 ms ten seconds into Mario Kart Wii.** The game maps its locked cache with a
  DBAT then, and every DBAT change dropped all compiled code. JitWasm's code depends on only one entry
  of the table, the gather pipe's, and on memory breakpoints, so it is kept unless those change
  (`DBAT_CLEAR`). Now about 100 ms or nothing.

- **100 - 150 ms when a game enters a new scene.** Hot blocks wait up to 50 ms for others to share a
  module with, in the Cached Interpreter, and a loop that decompresses a file spent all of that there.
  A block that runs 1000 times in 4 ms while it waits is now compiled at once, alone
  (`DOLPHIN_JITWASM_URGENT`, `_URGENT_US`): in cold starts of Mario Kart Wii no freeze over 103 ms, from
  two of 116 - 149 ms a run. 4000 runs bring them back. Without the time limit it
  also takes blocks that run often over several frames, and The Simpsons Game lost 1% of its speed.
  Part of those freezes was `steady_clock` in `CountRun`: about a microsecond a call in Emscripten (a
  system call through JavaScript with a BigInt). `emscripten_get_now` is what hot code should use.

  What not to do: reading the clock only every 32 runs, and a shorter wait for all blocks (5 ms) while
  many are hot. Some races then ran at 174% instead of 181% from start to end: which blocks are
  compiled together, and when, decides the regions.

- **A second lost when a course loads in Mario Kart Wii** (2026-12-17): from the menus into a race, a
  freeze of 380 ms, one of 230 ms and broken sound as the fly-in starts. 10,000 blocks run for the
  first time then, and thousands got hot (32 runs) within a second, most of them used only to set the
  scene up. While a lot is being compiled, a block now needs up to 1000 runs (`BUSY_TIER_UP`,
  `BUSY_FACTOR`). Time lost 0.28 - 0.39 s instead of 0.95 - 1.7, sound gaps 4 - 6 instead of 15 - 21,
  longest freeze 275 - 300 ms. The race is 0.5% slower a minute later (198.4% against 199.4%, six runs each,
  behind in every round), 1.5% in the first 45 s. Setting a postponed block straight to 1000 instead of
  doubling is the same.

  No gain there: three helper workers for the first calls instead of one; asking V8 to optimize every
  new function at once (0.5 s worse); waiting 150 ms for a batch. Once the race runs there is no
  freeze: those of 100 - 200 ms seen after loading a state come from everything being new at once.

  Found on the way: a new helper worker reported its modules as called while the one it replaced
  still had older ones to do, so the CPU thread compiled those itself (66 ms once). Each module has
  its own slot now.

Still there:

- **0.3 - 0.5 s now and then**, in about half of the runs into a race (section 15 has more). The video thread waits for the
  link result of a program the browser had reported as done (`[shader]` lines, also in the report). The same
  length without any shader is in section 15, so probably the GPU process stops for that long and
  whatever asks it something next waits. Not shown yet.
- **Start to the game's first picture: 1.05 - 1.35 s** (2.1 s with cold shader caches), spread over nine
  steps with no large one; the report lists them.

Tried without gain: inline caches for exits that jump through a tail shared by a block's exits
(section 19's last paragraph).

## 21. Sound that breaks up (2026-12-17)

Sound has two buffers in a row: the mixer's queue (Mixer::MixerFifo), and the ring the page's worklet
plays from. Only the ring's dropouts were counted, and there were none. The breaks are in the
mixer: as on the desktop it kept 40 - 80 ms, repeated the last 40 ms when a stall was longer, and
dropped sound when the game caught up after it. In a cold start of Mario Kart Wii (48 s) that was 7 - 9 gaps
and 5 - 7 skips, with stalls that hardly show in the picture. Races, Wii Sports and The Simpsons Game
had none once they were running, with either mixer.

Now, for the game's own sound (`Mixer::MixerFifo::SteadyRate`; `DOLPHIN_WEB_OLD_MIXER` turns it off):

- 120 ms are kept. If a stall empties a full queue, 30 ms more, up to 200, and 30 less after every
  30 s without a gap. A game that is too slow for longer doesn't raise it.
- The queue gets back to that by playing up to 1% faster or slower, not by skipping or repeating. If
  it stays under half, because the game runs too slowly, the sound plays slower with it.
- The worklet wakes the mixing thread (Atomics.notify) instead of a 4 ms sleep, which Windows makes
  15.6, so the ring keeps 24 ms instead of 40, more only if that was too little.

The slowdown report has the gaps and skips, the longest wait for new sound, and the queue's length and
target, and lists seconds with a break as slow ones.

Left: the first seconds after a state is loaded (about 30 gaps in a race: the game really is too slow
while its code is compiled), and stalls over 100 ms, of which Dolphin only catches up 100
(`MaxFallback`). The sound is about 65 ms later than before. If that is felt, less could be kept while
nothing is being loaded.

## 22. Skipping the rounds of waiting loops (2026-12-17)

A profile of the three games (Dell, Chrome, speed limit off) put 91% of Mario Kart Wii's CPU thread
and 84% of Wii Sports' in game code spread over thousands of functions. The Simpsons Game spent
59 - 65% in one place: a job thread that locks, finds nothing to do, unlocks and calls OSYieldThread,
and the thread it yields to does the same. That is about a million context switches per emulated
second until an interrupt changes something.

`JitWasmWaitRounds` (`DOLPHIN_JITWASM_NO_WAIT_SKIP` turns it off; off under VERIFY too) replaces the
guessing YIELD_SKIP, which was off by default. At the start of a timeslice, if the state looks like
it is going round in circles, it runs one round in the Interpreter and records everything it reads
and writes. Only plain instructions are allowed, and hardware, MMIO, the gather pipe, the page table
and the time base end the try before they happen. If the round ends where it started, with the same
registers it read and the same bytes, every further round must do the same until the timeslice
ends. So it skips the whole rounds that fit (`CoreTiming::IdleFor`) and applies what one round
writes. Known rounds are kept by pc and r1 with what must match: the general registers a round reads
before it writes them, the bytes it reads first, its code, and the other registers by group. A later
match is then a few comparisons. Tries back off when they fail, from 4 timeslices to 2048.

Exactness: deterministic traces of every timeslice with the skip on and off are identical in The
Simpsons Game while playing (4.1 million timeslices, 555,000 skips in 20 s) and a Mario Kart Wii race
(3.7 million). The full run (nightly.mjs) checks The Simpsons Game each time. Wii Sports tennis
skips nothing while playing.

Speed (Chrome, Dell, speed limit off):

| | Before | After |
|---|---|---|
| The Simpsons Game, playing | 163.6% | 315.1% |
| Wii Sports tennis | 267.6% | 265.2% |
| Mario Kart Wii race | 174.0% | 173.8% |

In more games (2 pairs each), within the noise: Super Mario Galaxy 106.4% -> 108.5%, New Super
Mario Bros. Wii 277.2% -> 273.9%, Brawl 162.7% -> 165.5%, Xenoblade 161.2% -> 158.1%. Super Mario
Galaxy is the slowest of the seven games measured, and the next one to profile.

In Node The Simpsons Game skips about 90% of its cycles, with about 2,300 proofs for 710,000 skips.

Left: the check itself still costs a little in The Simpsons Game. Loops that read the time base or a
hardware register while waiting (the usual VI or DSP polling) aren't skipped: their rounds aren't
the same. Mario Kart Wii and Wii Sports don't wait like this, so they need the general ideas of
sections 10, 12 and 14.

## 23. Super Mario Galaxy: readbacks into a pixel pack buffer (2026-12-18)

Galaxy is the slowest of the seven games measured (about 106% uncapped on the Dell). A profile in
the castle courtyard (`smg_play`, 12 s) had the video thread spending 42% in one glReadPixels: the
EFB peek cache's refresh at the end of every frame (FramebufferManager::RefreshPeekCache), which
waited for the GPU to finish the frame. The CPU thread spent 25% idle, waiting for the video thread.

Staging textures there now read into a pixel pack buffer, and the data is fetched with
getBufferSubData only when something reads it (OGLStagingTexture::Flush; `DOLPHIN_WEB_SYNC_STAGING`
for the old synchronous read). The 5 s of readPixels per 12 s are gone. But Galaxy peeks the depth
about once a frame right after the refresh, so that fetch now waits instead: 3.1 ms a peek on
average, and the fence was never signaled by then in 2,400 peeks. Result (3 pairs): 108.0% ->
110.4%; Brawl and Mario Kart Wii unchanged. Games whose EFB copies go to RAM (with DeferEFBCopies)
should gain more, as their copies are now read only when needed; not measured yet.

What limits Galaxy now (Dell, uncapped): the CPU thread runs game code about 65% of the time and
waits the rest, for depth peeks (2.2 s per 12 s) and for the video thread when the game idles
(2.3 s, SyncOnSkipIdle). The GPU was 52% busy and Chrome's GPU process 66% of one core, so neither
is saturated: the wait is the frame's latency through the GPU process and the GPU. Flushing every
N draws (15, 50, 200) didn't shorten it.

So there is now an option, off by default: `Graphics.Hacks.EFBAccessLatePeeks`, the page's "Read the
picture a frame late (faster)". A peek at a tile whose copy from the end of the last frame hasn't
been fetched yet answers from the copy before it, which is fetched at the next refresh when the
GPU is long done. Peeks after the game has drawn over a tile still read it at once; a forced
invalidation (a state load) drops the earlier copies. Galaxy (3 pairs): 111.1% -> 118.1%, with the
picture and the pointer right; Brawl, Mario Kart Wii and Xenoblade unchanged. Not exact: the game
sees the EFB a frame late, so it stays an option.

## 24. More games profiled: Strikers and Mario Party 9 (2026-12-18)

New gameplay states on the test machine (library and page 1's captures): `strikers_match`
(strikers.rvz, a Domination match, Mario against Luigi) and `mp9_minigame` (mp9.rvz, Free Play's
Chain Event, four players split screen; it ends after about a minute, so measure early).
GoldenEye 007, Wii Sports Resort, Metroid: Other M and Animal Crossing: City Folk are in the
library without states (GoldenEye's menus take the GameCube pad: the page's X is A).

- Mario Strikers Charged, 117.6% uncapped: bound by game code (86% of the CPU thread in JIT code,
  4152 functions, the 20 hottest 18% of it); the video thread is half idle. Nothing game-specific.
- Mario Party 9, 122 - 183% depending on the moment: the CPU thread waits for the video thread 66%
  of the time, and the video thread spends 53% in getBufferSubData, writing its EFB copies to RAM
  at the game's sync points (a token or draw done right after the copies, every frame).
  Tried, no gain, reverted: with the late option, writing at a sync point only the copies from
  earlier frames (and writing an earlier frame's copy instead of discarding it when a new one
  covers it): 121.4% -> 122.3%. So the wait doesn't depend on how old the data is: a
  getBufferSubData has the video thread wait until Chrome's GPU process has worked through all it
  was sent so far (the fence was never signaled at fetch time in Galaxy either, section 23).
  Only a fetch the browser finishes on its own would avoid that, which means returning to the
  event loop between the copy and its use: a research project (or WebGPU's mapAsync).

  Measured then (a counter in FlushEFBCopies): about 4 EFB copies per sync point; the first
  getBufferSubData waited 7.1 ms on average, each further one 0.8 ms (a round trip to the GPU
  process). So they are now fetched together: OGLStagingTexture::FlushTogether gathers the pending
  reads of all of a sync point's copies into one buffer on the GPU (copyBufferSubData) and fetches
  it with one getBufferSubData (AbstractGfx::FlushStagingTextures, from FlushEFBCopies). Mario
  Party 9 (3 pairs): 124.7% -> 133.6%; Galaxy and Mario Kart Wii unchanged. The 7 ms per sync
  stay. Without its game setting (EFBToTextureEnable = False, from 2015, reason not recorded; the
  wiki lists none), the minigame runs at 307%, and the title, attract demo, hub and minigame
  looked right. 161 games force EFB copies to RAM, many for known effects, so that isn't changed.

  Then (2026-12-19) Mario Party 9's own setting: played with EFBToTextureEnable = True (the page's
  writeGameSettings): the hub, menus, a Party board on Toad Road with its turns, the minigame
  roulette's previews, two minigames (Chain Event, Tumble Temple) and their results with the
  blurred copy of the minigame behind them, and the Home menu over the game (a copy too). All
  right. So on the web its copies now stay on the GPU (BootManager; `DOLPHIN_WEB_GAME_EFB_COPIES`
  keeps the game's setting, and a command-line choice wins): 131.4% -> 288.0% in the minigame
  (3 pairs). Not played: the other boards, Solo, Museum, Extras.

## 25. Garbled Mii eyes in Wii Sports (2026-12-25)

In the Mii list of Wii Sports the first Miis could have speckled, half-covered eyes, for as long
as the game ran. It draws each face once, to a texture, as Tennis loads. From a state saved in the
main menu, each run a fresh Chrome (runs with at least one broken face):

| Threading | Broken runs |
|---|---|
| Single core | 0 of 3 |
| Dual core with single-core timing (the default for this game since section 14's work) | most, 1 face; with EFB copies to RAM, 5 of 6 faces |
| Plain dual core | 3 of 3 |
| Single-core timing with the wait below | 0 of 7, 3 of them with EFB copies to RAM |

Exact shaders, stand-ins only and synchronous readbacks (`SYNC_STAGING`) are all broken too, so it
is neither the shaders nor the readbacks, but the CPU running on before the GPU thread has drawn:
what the INI's single core avoids. Waiting when the draw-done and token events reach the game
didn't help (3 of 4 runs still broken). Waiting at the end of each FIFO slice that has an EFB copy
to a texture does. Which memory the game reuses wasn't traced.

That wait for every copy cost most of the gain in play (tennis 229% -> 178%, three pairs). So
FifoManager::OnEFBCopyQueued only waits for copies to an address that isn't copied to all the time
(60 frames, with gaps of up to 4): a wrong picture that is made anew each frame is gone with the
next. In the tennis match and The Simpsons Game no copy waits after the first 300 frames.
Tennis 239.0% against 245.9% without the wait (five pairs), The Simpsons Game 164.5% against 163.5%
(three pairs). Two of the seven tennis runs with it were low (182%, 195%) and none without; eight
more runs that logged the waits were even (232 - 239%) and had none, so those two aren't explained.
Other games that ask for single core may rely on the same for other things than copies;
`NO_SINGLE_CORE_TIMING_DEFAULT` or "Single core" on the page is the check.

Two dead ends worth knowing: a FIFO log (recordFifo) replays in single core and can't show this,
and VertexShaderGen scales the depth by 1 - 1e-7 where there is no depth clamping while the
ubershader does not, so on such devices the two kinds of shader disagree about depth (seen in the
code only; the test machine has depth clamping).
