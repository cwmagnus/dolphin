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

## 5. Frames are read back at the canvas's full device-pixel size

Each frame is read back at the size of the visible canvas in device pixels: 2232x1674 (15 MB a
frame) on a display at 300% scaling, for a game that outputs 640x528. Since the readback stopped
waiting for the GPU it costs no emulation speed (744x558 measured the same), but it is copying
and uploading for nothing (the page's main thread spends 5% of its time in texSubImage2D). To
try: a backbuffer no bigger than the output at the internal resolution, scaled up by the page.

## 6. Smaller things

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
