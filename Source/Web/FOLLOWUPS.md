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

Ubershaders work on WebGL now (ShaderCompilationMode=1 and 2 render the race correctly), but
WebGL can't compile them in the background, so the ones a game needs compile at first use: a
2.7 s pause after loading the race state with hybrid ubershaders (mode 2), and 166.5% against
169.5% uncapped. The default stays "asynchronous (skip drawing)" (mode 3): with the pipeline
cache saved, objects only go missing the first time their shader is seen.

## 2. The pause when a save state is loaded

The first frame after a state is loaded takes 330 - 360 ms with nothing in the pause log to
account for it (no JIT, 9 shaders in 7 ms). Not looked at yet.

## 3. First calls in the worker cost memory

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
- No audio backend on web.
- No mouse input, so Wii games can't be played properly. The only input device is the "Web"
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
  unaligned lwz/stw in the last bytes of a 128 KiB BAT page uses the next host bytes, which is
  only right where pages are contiguous on the host (inside MEM1, not at its end or MEM2's).
- Games that use the MMU page table (Rogue Squadron II/III...) take the slow path on every
  access: on wasm32 WantsPageTableMappings() is false and the JIT's table only holds BAT
  mappings. A 4 KiB-granular table filled from MMU::PageTableUpdated would fix it.
- -sGROWABLE_ARRAYBUFFERS=2 together with the garbage-free WebGL calls (-sMIN_FIREFOX_VERSION=151)
  gives a black picture: WebGL doesn't take views of a resizable buffer. Only the second is used.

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
