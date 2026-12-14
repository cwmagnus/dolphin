// Does V8 give back the memory of WebAssembly modules that are no longer referenced? Builds
// modules like the JIT's (64 functions of straight-line code each), calls every function enough
// to get it optimized, drops them, and prints the process's memory as it goes.
//   node --expose-gc wasm-release-test.mjs [modules] [keep] [gc-every] [imports]
// keeps the newest `keep` modules alive (like the JIT's cache) and, with gc-every, collects
// garbage every that many modules. imports: "table" and/or "memory" (comma-separated) make each
// module import a function table and a shared memory, as the JIT's modules do.
const total = Number(process.argv[2] || 3000);
const keep = Number(process.argv[3] || 200);
const gcEvery = Number(process.argv[4] || 0);
const imports = new Set((process.argv[5] || '').split(',').filter(Boolean));
const table = new WebAssembly.Table({ initial: 16, element: 'anyfunc' });
const memory = new WebAssembly.Memory({ initial: 16, maximum: 65536, shared: true });

const leb = (n) => { const out = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; out.push(b); } while (n); return out; };
const sleb = (n) => { const out = []; for (;;) { const b = n & 0x7f; n >>= 7; if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) { out.push(b); return out; } out.push(b | 0x80); } };
const section = (id, bytes) => [id, ...leb(bytes.length), ...bytes];
const vec = (items) => [...leb(items.length), ...items.flat()];

function buildModule(seed) {
  const funcs = 64;
  const type = [0x60, 1, 0x7f, 1, 0x7f];  // (i32) -> i32
  const body = [];
  for (let i = 0; i < 120; i++) body.push(0x20, 0, 0x41, ...sleb(seed + i), 0x6a, 0x21, 0);  // x = x + k
  body.push(0x20, 0, 0x0b);
  const code = [0, ...body];  // no locals besides the parameter
  const fn = [...leb(code.length), ...code];
  const exports = [];
  for (let i = 0; i < funcs; i++) {
    const name = [...Buffer.from('b' + i)];
    exports.push([...leb(name.length), ...name, 0x00, ...leb(i)]);
  }
  const importEntries = [];
  const str = (t) => [...leb(t.length), ...Buffer.from(t)];
  if (imports.has('table')) importEntries.push([...str('e'), ...str('t'), 0x01, 0x70, 0x00, ...leb(16)]);
  if (imports.has('memory')) importEntries.push([...str('e'), ...str('m'), 0x02, 0x03, ...leb(16), ...leb(65536)]);
  return new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0,
    ...section(1, vec([type])),
    ...(importEntries.length ? section(2, vec(importEntries)) : []),
    ...section(3, vec(Array.from({ length: funcs }, () => [0]))),
    ...section(7, vec(exports)),
    ...section(10, vec(Array.from({ length: funcs }, () => fn)))]);
}

const live = [];
const mb = (b) => (b / 1048576).toFixed(0);
for (let m = 1; m <= total; m++) {
  const instance = new WebAssembly.Instance(new WebAssembly.Module(buildModule(m)), { e: { t: table, m: memory } });
  for (let i = 0; i < 64; i++) {
    const f = instance.exports['b' + i];
    for (let c = 0; c < 2000; c++) f(c);
  }
  live.push(instance);
  if (live.length > keep) live.shift();
  if (gcEvery && m % gcEvery === 0) gc();
  if (m % 250 === 0) console.log(`${m} modules, ${live.length} alive: rss ${mb(process.memoryUsage().rss)} MiB`);
}
live.length = 0;
if (typeof gc === 'function') gc();
await new Promise((r) => setTimeout(r, 2000));
if (typeof gc === 'function') gc();
console.log(`all dropped: rss ${mb(process.memoryUsage().rss)} MiB`);
