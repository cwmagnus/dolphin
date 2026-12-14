// Pre-js for the Node.js test build of dolphin-emu-nogui.
//
// Mounts a host directory at /host so files can be passed on the command line, e.g.
// `node dolphin-emu-nogui.js -p headless -v Null -e /host/game.dol`. The directory is
// $DOLPHIN_HOST_DIR if set, otherwise the current working directory. $DOLPHIN_HOST_DIR2, if set,
// is mounted at /host2 (e.g. `-s /host2/state.sav` with a state saved by the page).
//
// $DOLPHIN_INPUT_SCRIPT replays keyboard input on the Web keyboard device (which the default
// GameCube controller mapping uses: X = A, Z = B, Return = Start, Up/Down/Left/Right = stick...).
// It's a comma-separated list of `time_ms:key[:hold_ms]`, times counted from startup, e.g.
// `8000:Return,12000:X,13000:Up:2000`. Hold time defaults to 150 ms. `time_ms:@save:/path.sav`
// saves a state instead, e.g. `90000:@save:/host2/after-intro.sav`, and `time_ms:@exit` ends the
// run (so that --cpu-prof writes its profiles).

// The JIT marks its slow paths with branch hints (the "metadata.code.branch_hint" section, see
// WasmModuleBuilder.h), which V8 only reads with this flag where the feature hasn't shipped: it's
// worth 30% in games. It applies to modules compiled from here on, on every thread (this file also
// runs in the workers). $DOLPHIN_NO_BRANCH_HINTS leaves it off, for comparisons.
if (!process.env.DOLPHIN_NO_BRANCH_HINTS) {
  require('v8').setFlagsFromString('--experimental-wasm-branch-hinting');
}

// $DOLPHIN_MEM_REPORT=<seconds> prints the size of the linear memory and the process's memory
// at that interval, to tell the emulator's own allocations from the engine's (JIT code): the
// linear memory and what malloc has handed out of it, the process's resident memory and its
// peak so far, and V8's JavaScript heap (Tools/web/web-memory.sh compares these across variants).
if (process.env.DOLPHIN_MEM_REPORT && !ENVIRONMENT_IS_PTHREAD) {
  let peak = 0;
  const mb = (bytes) => (bytes / 1048576).toFixed(0);
  const report = () => {
    const m = process.memoryUsage();
    peak = Math.max(peak, m.rss);
    console.log(`[mem] linear ${mb(wasmMemory.buffer.byteLength)} MiB  ` +
                `malloc ${mb(Module['_dolphin_web_malloc_in_use']())} MiB  rss ${mb(m.rss)} MiB  ` +
                `peak ${mb(peak)} MiB  jsheap ${mb(m.heapTotal)} MiB`);
  };
  // Sampled often so that short peaks (a state load) show; printed at the interval. Past
  // $DOLPHIN_MEM_LIMIT_MB the run stops (exit code 4) rather than push the machine into swapping.
  const limit = Number(process.env.DOLPHIN_MEM_LIMIT_MB || 0) * 1048576;
  setInterval(() => {
    peak = Math.max(peak, process.memoryUsage().rss);
    if (limit && peak > limit) {
      report();
      console.log(`[mem] over the limit of ${mb(limit)} MiB, stopping`);
      process.exit(4);
    }
  }, 100).unref();
  setInterval(report, 1000 * Number(process.env.DOLPHIN_MEM_REPORT)).unref();
}

// Optimizes JIT functions off the emulation thread, like the page does with
// Source/Web/jit-warmup-worker.js (see WarmUpCalls in JitWasm.cpp).
// Replaced every JIT_WORKER_MODULES messages: only a worker's end frees the modules it was sent
// (see jit-warmup-worker.js). $DOLPHIN_JITWASM_NO_WORKER_RECYCLE keeps one for the whole run.
let jitWarmUpWorker;
let jitWarmUpMessages = 0;
const JIT_WORKER_MODULES = process.env.DOLPHIN_JITWASM_NO_WORKER_RECYCLE ? Infinity : 256;
function getJitWarmUpWorker() {
  if (jitWarmUpWorker && ++jitWarmUpMessages > JIT_WORKER_MODULES) {
    jitWarmUpWorker.postMessage({ retire: true });
    jitWarmUpWorker = null;
    jitWarmUpMessages = 0;
  }
  if (!jitWarmUpWorker) {
    const { Worker } = require('worker_threads');
    jitWarmUpWorker = new Worker(`
      const { parentPort } = require('worker_threads');
      const warmUp = new WebAssembly.Global({ value: 'i32', mutable: false }, 1);
      const table = new WebAssembly.Table({ initial: 1, element: 'anyfunc' });
      const unused = () => 0;
      parentPort.on('message', ({ module, numFuncs, calls, index, memory, count, number, called, retire }) => {
        if (retire) process.exit(0);
        const env = { m: memory, t: table, w: warmUp };
        for (let i = 0; i < numFuncs; i++) env['f' + i] = unused;
        if (number) {
          // First calls (see firstCalls in jit-warmup-worker.js).
          try {
            const exports = new WebAssembly.Instance(module, { e: env }).exports;
            for (let i = 0; i < count; i++) exports['b' + i]();
          } finally {
            const heap = new Uint32Array(memory.buffer);
            for (;;) {
              const old = Atomics.load(heap, called >> 2);
              if (((number - old) | 0) <= 0 ||
                  Atomics.compareExchange(heap, called >> 2, old, number) === old) break;
            }
          }
          return;
        }
        const run = new WebAssembly.Instance(module, { e: env }).exports['b' + index];
        for (let i = 0; i < calls; i++) run();
      });`, { eval: true });
    jitWarmUpWorker.unref();
  }
  return jitWarmUpWorker;
}
Module['dolphinJitWarmUp'] = (module, numFuncs, calls, index, memory) => {
  getJitWarmUpWorker().postMessage({ module, numFuncs, calls, index, memory });
};
Module['dolphinJitFirstCalls'] = (module, numFuncs, count, number, called, memory) => {
  getJitWarmUpWorker().postMessage({ module, numFuncs, count, number, called, memory });
};

Module['preRun'] = Module['preRun'] || [];
Module['preRun'].push(function () {
  FS.mkdir('/host');
  FS.mount(NODEFS, { root: process.env.DOLPHIN_HOST_DIR || process.cwd() }, '/host');
  // Optional second directory, e.g. for save states kept apart from the game.
  if (process.env.DOLPHIN_HOST_DIR2) {
    FS.mkdir('/host2');
    FS.mount(NODEFS, { root: process.env.DOLPHIN_HOST_DIR2 }, '/host2');
  }

  // Pass DOLPHIN_* variables through to getenv() (e.g. DOLPHIN_JITWASM_DUMP).
  for (const [name, value] of Object.entries(process.env)) {
    if (name.startsWith('DOLPHIN_')) ENV[name] = value;
  }

  const script = process.env.DOLPHIN_INPUT_SCRIPT;
  // $DOLPHIN_INPUT_EMULATED: the emulator replays the script on emulated time itself (see
  // DolphinNoGUI/PlatformHeadless.cpp, WebDeterminism).
  if (!script || process.env.DOLPHIN_INPUT_EMULATED) return;
  for (const entry of script.split(',')) {
    const [time, key, hold] = entry.trim().split(':');
    if (!key) continue;
    if (key === '@exit') {
      setTimeout(() => process.exit(0), Number(time));
      continue;
    }
    if (key === '@save') {
      setTimeout(() => {
        Module['ccall']('dolphin_web_save_state', null, ['string'], [hold]);
        console.log(`[input] ${(performance.now() / 1000).toFixed(1)}s save state ${hold}`);
      }, Number(time));
      continue;
    }
    const press = (pressed) => {
      Module['ccall']('dolphin_web_set_key', 'number', ['string', 'number'], [key, pressed]);
      console.log(`[input] ${(performance.now() / 1000).toFixed(1)}s ${key} ${pressed ? 'down' : 'up'}`);
    };
    setTimeout(() => press(1), Number(time));
    setTimeout(() => press(0), Number(time) + Number(hold || 150));
  }
});
