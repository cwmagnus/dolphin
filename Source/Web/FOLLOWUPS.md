# Web port: follow-ups

Open work on the WebAssembly port, most useful first. Measurements are Mario Kart Wii in a
freshly started Chrome unless it says otherwise. The JIT's background is in
`Source/Core/Core/PowerPC/JitWasm/WASM_BATCHING_DESIGN.md`.

## 1. The shader pipeline cache is never saved

A boot reads 0 pipeline UIDs from `User/Cache/<game id>.uidcache`
(`ShaderCache::LoadPipelineUIDCache`), on every run. So every pipeline is compiled when the game
first draws with it: about 120 shaders in the first seconds of a race loaded from a save state,
110 - 335 ms per pause, the largest pauses left there.

Likely cause, not confirmed: `AppendGXPipelineUID` writes through a buffered `IOFile` that is
only flushed when the file is closed, and the page is closed or reloaded without Dolphin
shutting down. To check: whether the file exists in OPFS and how big it is after a session;
flush after each append on web.

When it is saved, a boot compiles every known pipeline before the game starts
(`CompileMissingPipelines`, synchronously: the backend has no background compiling). That moves
the pauses to the start; see whether the start then needs a progress display.

Tried and dropped: not asking for each shader's compile result (so that a pipeline's shaders
compile at the same time in the browser's GPU process). The pauses got longer, 233 - 285 ms of
shader time in pauses against 157 - 177 ms.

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

## 5. Smaller things

- The cold boot's remaining real pause (about 155 ms, 1650 blocks in one frame when the game
  loads its main code).
- No audio backend on web.
- Dual core is the web default; Pokemon XD needs single core (its game settings ask for it).
- `Tools/web/node-pre.js` and `Source/Web/jit-warmup-worker.js` have the first-calls code twice.
