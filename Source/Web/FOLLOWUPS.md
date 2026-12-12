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

Ubershaders (Graphics.Settings.ShaderCompilationMode=1) draw nothing at all on WebGL.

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
- Dual core is the web default; Pokemon XD needs single core (its game settings ask for it).
- `Tools/web/node-pre.js` and `Source/Web/jit-warmup-worker.js` have the first-calls code twice.

## 8. Untested ideas from the code review (2026-12-12)

Twelve read-only reviews; what was measured is in WASM_BATCHING_DESIGN.md, session 14. Left,
roughly by expected value (estimates from reading code, not measured):

- **JIT code (the CPU thread's 88%):**
  - Compile for FPSCR[NI] = 0 and drop the tiny-result checks (needs invalidation when NI changes).
  - Keep downcount in a local per function (store/reload around every helper call).
  - Page table entries holding host - guest offsets (saves the mask and add of every access).
  - lfd/stfd with v128 (byte-swap shuffle); cror/crxor on the 64-bit CR form; the HID2/GQR check
    of psq_l/psq_st once per function; inline frsqrte/fres (count them first).
  - Region br_table listing only the blocks that loops branch back to (fewer phis; code size).
- **Compile pauses:** move wasm generation to a helper thread while blocks run in the Cached
  Interpreter (most of the JIT part of a load pause); inline byte emission in WasmModuleBuilder;
  mimalloc (`-sMALLOC=mimalloc`, guard the mallinfo call); fewer HLE lookups during analysis.
- **Video thread:** a vertex loader that runs one attribute over all vertices (2-3x on vertex
  loading, matters for single core); XXH3 for small texture hashes; primitive restart on WebGL
  (WebGL 2 always has it); skipping index/uniform uploads equal to the last one; the BlockingLoop
  idle spin re-running the whole loop body (power, not speed).
- **Boot (~1.3 s to the first frame on a slower machine):** SYSCONF is written about 7 times per
  boot (skip unchanged saves); start the apploader while the video backend initializes; one stat
  per file check instead of two to four on OPFS; skip the Wii settings backup/restore on web.
- **Build:** LTO (off now) for the C++ parts; a cheaper clock_gettime than Emscripten's JS one.
