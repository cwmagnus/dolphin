// What a block exit costs in the engine, by how it is made: a ring of 64 functions that tail-call
// each other N times, each in its own module (as the JIT's are) unless said otherwise.
//   node wasm-exit-test.mjs [hops, default 2e8]
//   funcref    return_call_indirect through an imported growable funcref table (what JitWasm does)
//   fixed      the same, the table with a fixed size
//   typed      through an imported fixed-size table of (ref null $t): no signature check needed
//   same       all 64 in one module, still through the table
//   split M    M modules of 64 / M functions, every hop to another module
//   padded M   the same, the modules' code at different offsets
//   direct     return_call inside one module
const HOPS = Number(process.argv[2] ?? 2e8), N = Number(process.argv[3] ?? 64);
const leb = (n) => { const out = []; do { let b = n & 0x7f; n >>>= 7; if (n) b |= 0x80; out.push(b); } while (n); return out; };
const sleb = (n) => { const out = []; for (;;) { const b = n & 0x7f; n >>= 7; if ((n === 0 && !(b & 0x40)) || (n === -1 && (b & 0x40))) { out.push(b); return out; } out.push(b | 0x80); } };
const section = (id, body) => [id, ...leb(body.length), ...body];
const vec = (items) => [...leb(items.length), ...items.flat()];
const str = (s) => [...leb(s.length), ...[...s].map((c) => c.charCodeAt(0))];
const TYPES = section(1, vec([[0x60, 1, 0x7f, 0]]));  // type 0: (i32) -> ()
// if (n == 0) return; then the tail call given by `call` with n - 1.
const body = (call) => { const code = [0, 0x20, 0, 0x45, 0x04, 0x40, 0x0f, 0x0b, 0x20, 0, 0x41, 1, 0x6b, ...call, 0x0b]; return [...leb(code.length), ...code]; };
const mod = (bytes) => new WebAssembly.Module(new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, ...bytes]));

function ring(tableType, table) {
  const fns = [];
  for (let i = 0; i < N; i++) {
    const m = mod([...TYPES,
      ...section(2, vec([[...str('e'), ...str('t'), 1, ...tableType]])),
      ...section(3, vec([[0]])),
      ...section(7, vec([[...str('f'), 0, 0]])),
      ...section(10, vec([body([0x41, ...sleb((i + 1) % N), 0x13, 0, 0])]))]);
    fns.push(new WebAssembly.Instance(m, { e: { t: table } }).exports.f);
  }
  fns.forEach((f, i) => table.set(i, f));
  return fns[0];
}
// M modules of N / M functions; function i is in module i % M, so every hop goes to another
// module (for M > 1).
// With `pad`, each module starts with an unused function of a different size, so that the
// modules' code isn't at the same offsets in every module.
function split(M, pad = false) {
  const table = new WebAssembly.Table({ element: 'anyfunc', initial: N });
  const es = Array.from({ length: M }, (_, part) => {
    const filler = Array.from({ length: pad ? 1 + (part * 37) % 251 : 1 }, () => [0x41, 1, 0x1a]).flat();
    const unused = [...leb(filler.length + 2), 0, ...filler, 0x0b];
    const m = mod([...TYPES,
      ...section(2, vec([[...str('e'), ...str('t'), 1, 0x70, 0x00, 1]])),
      ...section(3, vec(Array.from({ length: N / M + 1 }, () => [0]))),
      ...section(7, vec(Array.from({ length: N / M }, (_, i) => [...str('f' + i), 0, ...leb(i + 1)]))),
      ...section(10, vec([unused, ...Array.from({ length: N / M }, (_, i) => body([0x41, ...sleb((M * i + part + 1) % N), 0x13, 0, 0]))]))]);
    return new WebAssembly.Instance(m, { e: { t: table } }).exports;
  });
  for (let i = 0; i < N; i++) table.set(i, es[i % M]['f' + Math.floor(i / M)]);
  return es[0].f0;
}
const variants = {
  'split 2': () => split(2), 'split 4': () => split(4), 'split 8': () => split(8),
  'split 16': () => split(16), 'split 32': () => split(32), 'split 64': () => split(64),
  'padded 32': () => split(32, true), 'padded 64': () => split(64, true),
  'split 200': () => split(200),
  funcref: () => ring([0x70, 0x00, 1], new WebAssembly.Table({ element: 'anyfunc', initial: N })),
  fixed: () => ring([0x70, 0x01, N, N], new WebAssembly.Table({ element: 'anyfunc', initial: N, maximum: N })),
  typed: () => {
    const type = [0x63, 0x00, 0x01, N, N];  // (ref null 0), N..N
    const owner = mod([...TYPES, ...section(4, vec([type])), ...section(7, vec([[...str('t'), 1, 0]]))]);
    return ring(type, new WebAssembly.Instance(owner).exports.t);
  },
  // One module of all 64, still through the table: what crossing modules costs.
  same: () => {
    const table = new WebAssembly.Table({ element: 'anyfunc', initial: N });
    const m = mod([...TYPES,
      ...section(2, vec([[...str('e'), ...str('t'), 1, 0x70, 0x00, 1]])),
      ...section(3, vec(Array.from({ length: N }, () => [0]))),
      ...section(7, vec(Array.from({ length: N }, (_, i) => [...str('f' + i), 0, ...leb(i)]))),
      ...section(10, vec(Array.from({ length: N }, (_, i) => body([0x41, ...sleb((i + 1) % N), 0x13, 0, 0]))))]);
    const e = new WebAssembly.Instance(m, { e: { t: table } }).exports;
    for (let i = 0; i < N; i++) table.set(i, e['f' + i]);
    return e.f0;
  },
  direct: () => {
    const m = mod([...TYPES, ...section(3, vec(Array.from({ length: N }, () => [0]))),
      ...section(7, vec([[...str('f'), 0, 0]])),
      ...section(10, vec(Array.from({ length: N }, (_, i) => body([0x12, ...leb((i + 1) % N)]))))]);
    return new WebAssembly.Instance(m).exports.f;
  },
};
for (const [name, make] of Object.entries(variants)) {
  let f;
  try { f = make(); } catch (e) { console.log(`${name.padEnd(8)} not supported: ${e.message}`); continue; }
  f(HOPS / 4); f(HOPS / 4);
  const times = [];
  for (let run = 0; run < 3; run++) { const t = performance.now(); f(HOPS); times.push((performance.now() - t) * 1e6 / HOPS); }
  console.log(`${name.padEnd(8)} ${Math.min(...times).toFixed(2)} ns a hop`);
}
