// Gets V8 to compile JIT functions with its optimizing compiler (see WarmUpCalls in JitWasm.cpp).
//
// Each message has a module compiled by the JIT and the index of one of its functions. This makes
// another instance of the module, with the imported global "w" = 1 so that the function (export
// b<index>) only runs to a return after all its code. Enough
// calls use up V8's tiering budget for it, and V8 then optimizes it in the background. The
// optimized code belongs to the module, so the emulation thread's instance uses it too.
//
// The JIT only sends functions that run often. Optimizing compiles share V8's compile threads with
// the emulation thread's own module compiles, so this takes a few at a time, oldest first.
const STEP_MS = 25;
const MODULES_PER_STEP = 4;

const warmUp = new WebAssembly.Global({ value: 'i32', mutable: false }, 1);
const table = new WebAssembly.Table({ initial: 1, element: 'anyfunc' });
const unused = () => 0;
let queue = [];

function warm({ module, numFuncs, calls, index, memory }) {
  // The imported functions are never called; V8 only needs them to be callable.
  const env = { m: memory, t: table, w: warmUp };
  for (let i = 0; i < numFuncs; i++) env['f' + i] = unused;
  const run = new WebAssembly.Instance(module, { e: env }).exports['b' + index];
  for (let i = 0; i < calls; i++) run();
}

function step() {
  for (const data of queue.splice(0, MODULES_PER_STEP)) {
    // One module that can't be instantiated (out of memory...) must not stop the others.
    try {
      warm(data);
    } catch (e) {
      console.warn('JIT warm-up failed:', e);
    }
  }
  if (queue.length > 0) setTimeout(step, STEP_MS);
  else if (retired) close();
}

// The newest module called so far, never an older one: a retired worker finishing its queue and
// its replacement store at the same time.
function storeCalled(memory, called, number) {
  const heap = new Uint32Array(memory.buffer);
  for (;;) {
    const old = Atomics.load(heap, called >> 2);
    if (((number - old) | 0) <= 0) return;
    if (Atomics.compareExchange(heap, called >> 2, old, number) === old) return;
  }
}

// A new module (see dolphin_jit_wasm_install): the browser compiles a function at its first call,
// so make that call here, for each of its `count` functions, and then store the module's number
// at `called`, which tells the emulation thread that it can use them. That thread is waiting:
// these don't queue.
function firstCalls({ module, numFuncs, count, number, called, memory }) {
  const env = { m: memory, t: table, w: warmUp };
  for (let i = 0; i < numFuncs; i++) env['f' + i] = unused;
  try {
    const exports = new WebAssembly.Instance(module, { e: env }).exports;
    for (let i = 0; i < count; i++) exports['b' + i]();
  } finally {
    storeCalled(memory, called, number);
  }
}

// A worker never frees the modules it was sent: its instances of them are garbage, but nothing
// here allocates enough for the browser to collect it, and until then they keep the modules'
// compiled code alive after the JIT has dropped it (gigabytes once the JIT's cache has been
// cleared a few times). So the page retires each worker after some modules (see main.js): it
// finishes what it has and closes, which frees them all.
let retired = false;

onmessage = ({ data }) => {
  if (data.retire) {
    retired = true;
    if (queue.length === 0) close();
    return;
  }
  if (data.number) {
    firstCalls(data);
    return;
  }
  queue.push(data);
  if (queue.length === 1) setTimeout(step, 0);
};
