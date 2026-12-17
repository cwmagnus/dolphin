// The full correctness run on the test machine, on whatever builds are deployed there
// (Tools/web/web-deploy.sh): the selftest on every CPU core, the JIT verifier, deterministic runs
// with JIT features switched off that must not change anything (traces compared, as
// Tools/web/web-bisect.sh does), and the FIFO logs on test pages 2 and 3 compared with the
// software renderer and with the previous run
// on an earlier day. Started by Tools/web/web-full.sh; it ran every night until 2026-12-16.
// Writes nightly/YYYY-MM-DD.txt (and nightly/latest.txt) under the web folder.
//
//   node nightly.mjs [--web C:\dev\web] [--skip selftest,verify,consistency,fifo] [--verify-seconds N]
//                    [--fifo-limit N]
//
// Run by the scheduled task DolphinNightly (in the signed-in session: the pages need a desktop).
// Expects: the Node build in --node-build, the selftest DOLs, selftest_expected.txt, the game and
// save states in --tests, FIFO logs in WEB\library, the software renderer's frames in
// WEB\nightly\sw (web-fifo.sh --backend SW makes them; copy build/wasm-tests/fifo/sw there).
import { spawn, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import http from 'node:http';

const opt = (name, value) => {
  const i = process.argv.indexOf(`--${name}`);
  return i >= 0 ? process.argv[i + 1] : value;
};
const WEB = opt('web', 'C:\\dev\\web');
const NODE_BUILD = opt('node-build', 'C:\\dev\\dolphin\\build\\wasm-node-release\\Binaries');
const TESTS = opt('tests', 'C:\\dev\\dolphin\\wasm-tests');
const SKIP = new Set((opt('skip', '') || '').split(',').filter(Boolean));
const VERIFY_SECONDS = Number(opt('verify-seconds', 1800));
const NIGHTLY = path.join(WEB, 'nightly');
const date = new Date().toISOString().slice(0, 10);
const RUN = path.join(NIGHTLY, date);
fs.mkdirSync(RUN, { recursive: true });

const report = [];
const say = (line) => { report.push(line); console.log(line); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Runs the Node build with a time limit; resolves to { code, out, err } (code null on timeout).
function runNode(args, env, seconds) {
  return new Promise((resolve) => {
    const child = spawn(process.execPath, ['dolphin-emu-nogui.js', ...args],
                        { cwd: NODE_BUILD, env: { ...process.env, DOLPHIN_HOST_DIR: TESTS, ...env } });
    let out = '', err = '';
    child.stdout.on('data', (d) => { out += d; });
    child.stderr.on('data', (d) => { err += d; });
    const timer = setTimeout(() => child.kill('SIGKILL'), seconds * 1000);
    child.on('exit', (code) => { clearTimeout(timer); resolve({ code, out, err }); });
  });
}
const emu = (image, extra = []) =>
  ['-p', 'headless', '-v', 'Null', '-e', image, '-C', 'Dolphin.Core.EmulationSpeed=0', ...extra];

async function selftest() {
  const expected = new Map();
  for (const line of fs.readFileSync(path.join(TESTS, 'selftest_expected.txt'), 'utf8').split('\n')) {
    const m = /seed=(\d+) core=(\d+) checksum ([0-9a-f]+)/.exec(line);
    if (m) expected.set(`${m[1]}/${m[2]}`, m[3]);
  }
  // Cores: 0 Interpreter, 5 Cached Interpreter, 6 JitWasm (plus its variants).
  const variants = [
    ['interp', 0, {}], ['ci', 5, {}], ['jit', 6, { DOLPHIN_JITWASM_TIER_UP: '0' }],
    ['noreg', 6, { DOLPHIN_JITWASM_TIER_UP: '0', DOLPHIN_JITWASM_NO_REGIONS: '1' }],
    ['respec', 6, { DOLPHIN_JITWASM_TIER_UP: '0', DOLPHIN_JITWASM_RESPECULATE_MISSES: '1' }],
    ['tier', 6, { DOLPHIN_JITWASM_TIER_UP: '3' }],
    ['verify', 6, { DOLPHIN_JITWASM_TIER_UP: '0', DOLPHIN_JITWASM_VERIFY: '1' }],
  ];
  // All seeds at once: each run is one busy thread for a few seconds.
  let runs = 0, bad = 0;
  const jobs = [];
  for (let seed = 1; seed <= 8; seed++) {
    for (const [name, core, env] of variants) {
      jobs.push(runNode(emu(`/host/selftest_${seed}.dol`, ['-C', `Dolphin.Core.CPUCore=${core}`]), env, 60)
        .then((r) => ({ seed, name, core, r })));
    }
  }
  for (const { seed, name, core, r } of await Promise.all(jobs)) {
    runs++;
    const got = /checksum ([0-9a-f]+)/.exec(r.out)?.[1];
    const want = expected.get(`${seed}/${core}`);
    const difference = /\[verify\] DIFFERENCE/.test(r.err);
    if (got !== want || difference) {
      bad++;
      say(`  selftest ${seed} ${name}: checksum ${got ?? `none (${r.code === null ? 'timed out' : `exit code ${r.code}`})`}, expected ${want}` +
          (difference ? ', verifier found a difference' : ''));
    }
  }
  say(`selftest: ${runs} runs, ${bad ? `${bad} FAILED` : 'all checksums match'}`);
}

async function verify() {
  const r = await runNode(emu('/host/mkwii-usa.rvz', ['-s', '/host/mkw_race.sav', '-C', 'Dolphin.Core.CPUCore=6']),
                          { DOLPHIN_JITWASM_VERIFY: '1', DOLPHIN_INPUT_SCRIPT: '3000:X:30000000' },
                          VERIFY_SECONDS);
  fs.writeFileSync(path.join(RUN, 'verify.txt'), r.out + '\n' + r.err);
  const summary = r.out.split('\n').filter((l) => l.startsWith('[verify]')).pop() ?? '(no summary)';
  say(`verifier, race state, ${VERIFY_SECONDS} s: ${summary.replace('[verify] ', '')}`);
  const i = r.err.indexOf('[verify] DIFFERENCE');
  if (i >= 0) say(r.err.slice(i, i + 3000));
}

// Deterministic runs (see web-bisect.sh) of the race state with JIT features off that must not
// change what the game does: their traces of every timeslice must match the run with everything on.
async function consistency() {
  const args = emu('/host/mkwii-usa.rvz', ['-s', '/host/mkw_race.sav', '-C', 'Dolphin.Core.CPUCore=6',
    '-C', 'Dolphin.Core.CPUThread=False', '-C', 'Dolphin.Core.EnableCustomRTC=True',
    '-C', 'Wiimote.Wiimote1.Source=0']);
  const base = { DOLPHIN_JITWASM_DETERMINISTIC: '1', DOLPHIN_INPUT_EMULATED: '1',
                 DOLPHIN_INPUT_SCRIPT: '3000:X:3000000,20000:@exit' };
  // Not NO_TIMESLICE_HELPER: going on inside a region function and going back to the dispatcher
  // (which runs the function compiled for that address, with other block boundaries) end
  // timeslices at different instructions, so its timeline differs by design.
  const variants = ['', 'DOLPHIN_JITWASM_NO_RAS', 'DOLPHIN_JITWASM_NO_LINK', 'DOLPHIN_JITWASM_NO_EXIT_TAILS',
                    'DOLPHIN_JITWASM_NO_SIMD', 'DOLPHIN_JITWASM_NO_INLINE_QUANT',
                    'DOLPHIN_JITWASM_NO_GATHER_PIPE'];
  const trace = (v) => path.join(TESTS, `nightly_trace_${v || 'base'}.txt`);
  await Promise.all(variants.slice(0, 4).map((v) =>
    runNode(args, { ...base, DOLPHIN_TRACE: `/host/nightly_trace_${v || 'base'}.txt`, ...(v ? { [v]: '1' } : {}) }, 900)));
  await Promise.all(variants.slice(4).map((v) =>
    runNode(args, { ...base, DOLPHIN_TRACE: `/host/nightly_trace_${v}.txt`, [v]: '1' }, 900)));
  const bad = [];
  for (const v of variants.slice(1)) {
    const r = spawnSync(process.execPath, [path.join(WEB, 'trace-diff.mjs'), trace(''), trace(v)], { encoding: 'utf8' });
    if (r.status !== 0) bad.push(`${v}: ${r.stdout.split('\n')[0]}`);
  }
  say(`consistency (deterministic race, 20 s, ${variants.length - 1} switches): ` +
      (bad.length ? `${bad.length} DIFFER` : 'all traces match'));
  for (const line of bad) say(`  ${line}`);

  // Skipping the rounds of waiting loops (JitWasmWaitRounds) must not change a single timeslice.
  // Mario Kart Wii and Wii Sports hardly have any; The Simpsons Game does (the game is in the
  // library, its state among the page's captures; the state is copied to the tests folder).
  const library = path.join(WEB, 'library');
  for (const [game, state] of [['simpsons.rvz', 'simpsons_play']]) {
    const sav = path.join(WEB, 'site', 'captures', `${state}.sav`);
    if (!fs.existsSync(path.join(library, game)) || !fs.existsSync(sav)) {
      say(`waiting loops, ${state}: FAILED: ${game} or ${state}.sav missing`);
      continue;
    }
    fs.copyFileSync(sav, path.join(TESTS, `nightly_${state}.sav`));
    const waitArgs = emu(`/host2/${game}`, ['-s', `/host/nightly_${state}.sav`, ...args.slice(args.indexOf('-s') + 2)]);
    const waitBase = { ...base, DOLPHIN_HOST_DIR2: library, DOLPHIN_INPUT_SCRIPT: '20000:@exit' };
    const runs = await Promise.all([{}, { DOLPHIN_JITWASM_NO_WAIT_SKIP: '1' }].map((env, i) =>
      runNode(waitArgs, { ...waitBase, DOLPHIN_TRACE: `/host/nightly_trace_wait${i}.txt`, ...env }, 900)));
    const r = spawnSync(process.execPath, [path.join(WEB, 'trace-diff.mjs'), trace('wait0'), trace('wait1')], { encoding: 'utf8' });
    const skipped = [...runs[0].out.matchAll(/^\[wait\].*skipped (\d+) times/gm)].pop()?.[1] ?? 0;
    say(`waiting loops, ${state}: ${skipped} skips, ` +
        (r.status !== 0 ? `DIFFER: ${r.stdout.split('\n')[0]}` :
         skipped == 0 ? 'FAILED: nothing skipped' : `trace matches (${r.stdout.trim()})`));
  }
}

// Remote control of a test page through its development server on this machine.
const PAGES = { 2: { port: 8090, channel: 'two', site: 'site2', task: 'DolphinWeb2' },
                3: { port: 8092, channel: 'three', site: 'site3', task: 'DolphinWeb3' } };
function request(port, method, url, body) {
  return new Promise((resolve, reject) => {
    const req = http.request({ host: '127.0.0.1', port, method, path: url,
                               headers: { 'X-Dolphin-Control': '1', 'Content-Type': 'application/json' } },
                             (res) => { let d = ''; res.on('data', (c) => { d += c; });
                                        res.on('end', () => resolve({ status: res.statusCode, body: d })); });
    req.on('error', reject);
    if (body) req.write(body);
    req.end();
  });
}
async function control(page, op, args = {}, seconds = 30) {
  const p = PAGES[page];
  const posted = await request(p.port, 'POST', '/control', JSON.stringify({ op, args, channel: p.channel }));
  const id = posted.body.replace(/[^0-9]/g, '');
  for (let i = 0; i < seconds * 4; i++) {
    const r = await request(p.port, 'GET', `/control/result?id=${id}`);
    if (r.status === 200) return JSON.parse(r.body);
    await sleep(250);
  }
  throw new Error(`page ${page}: timeout waiting for ${op}`);
}

async function fifo() {
  const SW = path.join(NIGHTLY, 'sw');
  const frames = path.join(RUN, 'fifo');
  fs.mkdirSync(frames, { recursive: true });
  let logs = fs.readdirSync(path.join(WEB, 'library')).filter((f) => f.endsWith('.dff')).sort();
  const limit = Number(opt('fifo-limit', 0));  // for testing this script
  if (limit) logs = logs.slice(0, limit);
  const settings = ['Dolphin.Movie.DumpFrames=True', 'Graphics.Settings.DumpFramesAsImages=True',
    'Dolphin.Movie.DumpFramesSilent=True', 'Dolphin.FifoPlayer.LoopReplay=False',
    'Graphics.Settings.ShaderCompilationMode=0', 'Graphics.Hacks.EFBScaledCopy=False',
    'Graphics.Hacks.EFBEmulateFormatChanges=True', 'Graphics.Hacks.ImmediateXFBEnable=True']
    .map((c) => `&config=${c}`).join('');
  const failed = [];
  const work = async (page, list) => {
    const p = PAGES[page];
    // Once more if it fails: the first page load after a while can take longer than the limit.
    const again = new Set();
    for (const dff of list) {
      const name = dff.replace(/\.dff$/, '');
      try {
        spawnSync('schtasks', ['/Run', '/TN', p.task]);
        await sleep(8000);
        await control(page, 'reload', { query: `remote=${p.channel}${settings}` }, 20);
        await sleep(5000);
        await control(page, 'uploadDumps', { prefix: 'stale' }, 60);
        await control(page, 'importGame', { name: dff }, 120);
        await control(page, 'boot', { game: dff, threading: 'single', backend: 'OGL' }, 60);
        for (let t = 0; t < 400; t += 2) {
          if (!(await control(page, 'status', {}, 10)).value.running) break;
          await sleep(2000);
        }
        await control(page, 'uploadDumps', { prefix: `${name}-OGL` }, 300);
        const captures = path.join(WEB, p.site, 'captures');
        const mine = fs.readdirSync(captures).filter((f) => f.startsWith(`${name}-OGL-framedump_`));
        if (!mine.length) failed.push(name);
        for (const f of mine) fs.copyFileSync(path.join(captures, f), path.join(frames, f));
      } catch (e) {
        if (again.has(dff)) {
          failed.push(`${name} (${e.message})`);
        } else {
          again.add(dff);
          list.push(dff);
        }
      }
    }
  };
  await Promise.all([work(2, logs.filter((_, i) => i % 2 === 0)), work(3, logs.filter((_, i) => i % 2 === 1))]);
  // The references of the logs that ran.
  const ran = new Set(fs.readdirSync(frames).map((f) => f.replace(/-OGL-framedump_.*/, '')));
  for (const f of fs.readdirSync(SW)) {
    if (ran.has(f.replace(/-SW-framedump_.*/, ''))) fs.copyFileSync(path.join(SW, f), path.join(frames, f));
  }
  const table = spawnSync(process.execPath, [path.join(WEB, 'fifo_compare.mjs'), '--dir', frames,
                                             path.join(RUN, 'fifo-worst')], { encoding: 'utf8' }).stdout;
  fs.writeFileSync(path.join(RUN, 'fifo-table.txt'), table);
  say(`FIFO logs: ${logs.length}, ${failed.length ? `no frames from ${failed.join(', ')}` : 'all produced frames'}`);
  // Against the last run before today.
  const earlier = fs.readdirSync(NIGHTLY).filter((d) => /^\d{4}-\d{2}-\d{2}$/.test(d) && d < date).sort().pop();
  const load = (file) => new Map([...fs.readFileSync(file, 'utf8').matchAll(/([\d.]+)%\s+mean\s+[\d.]+\s+frame \S+\s+(\S+)/g)]
    .map((m) => [m[2], Number(m[1])]));
  const previous = earlier && path.join(NIGHTLY, earlier, 'fifo-table.txt');
  if (previous && fs.existsSync(previous)) {
    const a = load(previous), b = load(path.join(RUN, 'fifo-table.txt'));
    const changed = [...a].filter(([k, v]) => b.has(k) && Math.abs(b.get(k) - v) >= 0.2);
    say(`  against ${earlier}: ${changed.length ? '' : 'no log changed by 0.2% or more'}`);
    for (const [k, v] of changed) say(`    ${k}: ${v.toFixed(2)}% -> ${b.get(k).toFixed(2)}%`);
  }
}

say(`full run ${date}`);
for (const [name, step] of [['selftest', selftest], ['verify', verify], ['consistency', consistency],
                            ['fifo', fifo]]) {
  if (SKIP.has(name)) continue;
  try {
    await step();
  } catch (e) {
    say(`${name}: ERROR ${e.stack}`);
  }
}
const text = report.join('\n') + '\n';
// --no-report: a quick check during the day (Tools/web/web-quick.sh) isn't a full run's report.
if (!process.argv.includes('--no-report')) {
  fs.writeFileSync(path.join(NIGHTLY, `${date}.txt`), text);
  fs.writeFileSync(path.join(NIGHTLY, 'latest.txt'), text);
}
