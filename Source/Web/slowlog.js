// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// The slowdown log: once a second, how fast the game ran and what the emulator's threads did. Slow
// stretches are kept with their likely cause, shown in the panel behind the "Slowdowns" button, and
// "Copy report" puts all of it on the clipboard as text, for a bug report or for analysis.
//
// Loaded after main.js, whose `ui`, `running`, `log` and so on it uses.

const slowLog = (() => {
  // The order of dolphin_web_perf (Source/Core/DolphinNoGUI/PlatformWeb.cpp). Times in microseconds.
  const COUNTERS = ['emulated', 'frames', 'longest', 'throttle', 'videoWait', 'videoBusy', 'swap',
    'jit', 'jitBlocks', 'jitInstall', 'jitModules', 'shader', 'shaders', 'readback', 'readbacks',
    'texture', 'draws', 'prims', 'jitClears', 'jitBytes', 'jitFunctions', 'dualCore', 'late', 'discWait', 'discRead', 'discBytes', 'ios',
    'soundGaps', 'soundGap', 'soundSkips', 'soundSkip', 'soundWait', 'soundBuffered', 'soundTarget'];
  // Not counted up since the start, but as they are now.
  const LEVELS = new Set(['longest', 'jitBytes', 'jitFunctions', 'dualCore', 'soundWait', 'soundBuffered', 'soundTarget']);
  const MAX_SAMPLES = 600, MAX_PERIODS = 100, MAX_ROWS = 60;
  const STARTING_SECONDS = 10;
  const STORED = 'dolphin.slowReport';

  const $ = (id) => document.getElementById(id);
  let samples = [], periods = [], marks = [], open = null, good = 0;
  let last = null, bootedAt = 0, values = 0, stalls = [], gpuName = null;
  let buildDate = '', totals = { real: 0, emulated: 0, gaps: 0, skips: 0 }, notes = [], saving = false, steps = [];

  const median = (list) => [...list].sort((a, b) => a - b)[list.length >> 1];
  const sum = (list, key) => list.reduce((total, s) => total + s[key], 0);
  const clock = (seconds) => `${Math.floor(seconds / 60)}:${(seconds % 60).toFixed(0).padStart(2, '0')}`;
  const percent = (x) => `${Math.round(x * 100)}%`;

  // A fixed bit of work: takes longer when the computer itself has slowed down.
  function probe() {
    const start = performance.now();
    let x = 1;
    for (let i = 0; i < 400000; i++) { x ^= x << 13; x ^= x >>> 17; x ^= x << 5; }
    probe.sink = x;
    return performance.now() - start;
  }
  function usualProbe() {
    const good = samples.filter((s) => !s.slow && !s.starting);
    return good.length >= 10 ? median(good.map((s) => s.probe)) : Infinity;
  }

  function read() {
    values ||= Module._malloc(COUNTERS.length * 8);
    const count = Module._dolphin_web_perf(values, COUNTERS.length);
    const array = new Float64Array(Module.HEAPU8.buffer, values, count);
    const result = { time: performance.now() };
    COUNTERS.forEach((name, i) => { result[name] = array[i]; });
    result.silence = audio && !audio.error ? soundRing().missed : 0;
    return result;
  }

  function started() {
    samples = []; periods = []; marks = []; open = null; good = 0; stalls = []; notes = []; steps = [{ name: 'start', at: Date.now() }];
    totals = { real: 0, emulated: 0, gaps: 0, skips: 0 };
    last = null;
    bootedAt = performance.now();
    update();
  }

  function tick() {
    if (!running) {
      if (last) { close(); last = null; update(); }
      return;
    }
    const now = read();
    const before = last;
    last = now;
    if (!before) return;
    const real = (now.time - before.time) / 1000;
    const s = { at: (now.time - bootedAt) / 1000, real, clock: new Date(), limited: ui.speedLimit.checked,
                hidden: document.visibilityState !== 'visible', probe: probe(), stalls, saving };
    stalls = [];
    for (const name of [...COUNTERS, 'silence']) s[name] = LEVELS.has(name) ? now[name] : now[name] - before[name];
    s.speed = s.emulated / 1e6 / real;
    // Loading a save state moves the emulated clock.
    if (s.speed < 0 || s.speed > 50) return;
    s.starting = s.at < STARTING_SECONDS;
    // What to expect: the game's own speed, or without the limit what it ran at lately too.
    const lately = samples.slice(-60).filter((o) => !o.slow && o.limited === s.limited).map((o) => o.speed);
    s.usual = !s.limited && lately.length >= 10 ? median(lately) : 1;
    // The sound breaking up counts too, unless it's only from running faster than normal.
    s.broken = s.limited && s.soundGaps + s.soundSkips > 0;
    s.slow = s.speed < (s.limited ? 0.95 : Math.max(1, 0.75 * s.usual)) || s.stalls.length > 0 || s.broken;
    samples.push(s);
    if (samples.length > MAX_SAMPLES) samples.shift();
    totals.real += real;
    totals.emulated += s.emulated / 1e6;
    if (s.limited) {
      totals.gaps += s.soundGaps;
      totals.skips += s.soundSkips;
    }

    if (s.slow) {
      open ??= { id: (periods.at(-1)?.id ?? 0) + 1, samples: [], before: samples.slice(-6, -1) };
      if (!periods.includes(open)) periods.push(open);
      if (periods.length > MAX_PERIODS) periods.shift();
      open.samples.push(...(open.pending ?? []), s);
      open.pending = [];
      good = 0;
    } else if (open) {
      // A good second or two in between still belongs to the same stretch.
      open.pending = [...(open.pending ?? []), s];
      if (++good >= 3) close();
    }
    update();
  }

  function close() {
    if (!open) return;
    delete open.pending;
    open = null;
    good = 0;
    store();
  }

  // Kept for after a crash or a reload.
  function store() {
    try { localStorage.setItem(STORED, report()); } catch { /* full: then it isn't kept */ }
  }

  // "[hitch] 443 ms between frames (emulated 20 ms): ..." (ReportHitch in WebGL.cpp). A gap in
  // which the game's clock went on as usual is the game showing nothing new, not a stall.
  function line(text) {
    const step = /^\[boot\] (\d+) (.*)/.exec(text);
    if (step) steps.push({ name: step[2], at: Number(step[1]) });
    // "[shader] program 12 took 400 ms ..." (FinishProgram in ProgramShaderCache.cpp).
    if (text.startsWith('[shader] ') && notes.length < 50)
      notes.push(`${clock((performance.now() - bootedAt) / 1000)} ${text.slice(9)}`);
    const match = /^\[hitch\] (\d+) ms between frames \(emulated (\d+) ms\): (.*)/.exec(text);
    if (match && Number(match[2]) < 0.7 * Number(match[1]))
      stalls.push({ ms: Number(match[1]), emulated: Number(match[2]), detail: match[3] });
  }

  // Shares of the real time, for a list of samples.
  function shares(list) {
    const us = sum(list, 'real') * 1e6;
    const of = (key) => sum(list, key) / us;
    const r = { throttle: of('throttle'), videoWait: of('videoWait'), videoBusy: of('videoBusy'),
                swap: of('swap'), jit: of('jit'), shader: of('shader'), readback: of('readback'),
                texture: of('texture'), discWait: of('discWait'), ios: of('ios') };
    r.game = Math.max(0, 1 - r.throttle - r.videoWait - r.discWait - r.ios - r.jit);
    r.speed = sum(list, 'emulated') / us;
    r.fps = sum(list, 'frames') / (us / 1e6);
    r.draws = sum(list, 'draws') / Math.max(1, sum(list, 'frames'));
    r.prims = sum(list, 'prims') / Math.max(1, sum(list, 'frames'));
    r.longest = Math.max(...list.map((s) => s.longest)) / 1000;
    return r;
  }

  function cause(period) {
    const list = period.samples, r = shares(list);
    const found = [];
    if (list.some((s) => s.hidden)) found.push('the page was in the background');
    if (list.some((s) => s.saving)) found.push('a state was being saved');
    if (list[0].starting) found.push('the game was starting');
    if (r.shader > 0.1) found.push(`compiling new shaders (${percent(r.shader)} of the time)`);
    if (r.jit > 0.15) found.push(`compiling the game's code (${percent(r.jit)})`);
    if (!list[0].starting && list.some((s) => s.jitClears > 0)) found.push('the code cache was cleared');
    if (r.discWait > 0.1) found.push(`reading the game file (${percent(r.discWait)})`);
    if (r.ios > 0.1) found.push(`the Wii's system calls, mostly saved data (${percent(r.ios)})`);
    if (r.readback > 0.1) found.push(`reading pictures back from the graphics card (${percent(r.readback)})`);
    if (r.swap > 0.4 && r.videoWait > 0.2) found.push(`waiting for the browser to show frames (${percent(r.swap)})`);
    if (list.length >= 3 && median(list.map((s) => s.probe)) > 1.6 * usualProbe())
      found.push('the computer itself ran slower than usual');
    if (!found.length) {
      const total = list.flatMap((s) => s.stalls).reduce((t, s) => t + s.ms - s.emulated, 0);
      const lost = (1 - Math.min(1, r.speed)) * sum(list, 'real') * 1000;
      if (total > 0.5 * lost) found.push('a stall with no cause the emulator can see');
      else if (r.videoWait > 0.25) found.push(`drawing (the game waited for graphics ${percent(r.videoWait)} of the time)`);
      else if (r.game > 0.8) found.push("running the game's code (the processor was the limit)");
      else found.push('not clear');
    }
    if (list.some((s) => s.broken)) {
      found.push(`the sound broke up (${sum(list, 'soundGaps')} gaps, ${sum(list, 'soundSkips')} skips; ` +
        `the game stopped for up to ${Math.round(Math.max(...list.map((s) => s.soundWait)) / 1000)} ms)`);
    }
    return found.join('; ');
  }

  function gpu() {
    if (gpuName !== null) return gpuName;
    try {
      const gl = new OffscreenCanvas(1, 1).getContext('webgl2');
      const info = gl.getExtension('WEBGL_debug_renderer_info');
      gpuName = gl.getParameter(info ? info.UNMASKED_RENDERER_WEBGL : gl.RENDERER);
      gl.getExtension('WEBGL_lose_context')?.loseContext();
    } catch { gpuName = 'unknown'; }
    return gpuName;
  }

  const COLUMNS = [
    ['time', (s) => clock(s.at)],
    ['speed', (s) => Math.round(s.speed * 100)],
    ['fps', (s) => Math.round(s.frames / s.real)],
    ['longest_ms', (s) => Math.round(s.longest / 1000)],
    ['over25ms', (s) => s.late],
    ...['throttle', 'videoWait', 'discWait', 'ios', 'videoBusy', 'swap', 'jit', 'shader', 'readback', 'texture', 'discRead']
      .map((name) => [`${name}%`, (s) => Math.round(s[name] / s.real / 1e4)]),
    ['discKiB', (s) => Math.round(s.discBytes / 1024)], ['blocks', (s) => s.jitBlocks], ['shaders', (s) => s.shaders], ['readbacks', (s) => s.readbacks],
    ['draws/f', (s) => Math.round(s.draws / Math.max(1, s.frames))],
    ['prims/f', (s) => Math.round(s.prims / Math.max(1, s.frames))],
    ['jitMiB', (s) => Math.round(s.jitBytes / 1048576)],
    ['silence_ms', (s) => Math.round(s.silence / 48)],
    ['soundGaps', (s) => s.soundGaps], ['gap_ms', (s) => Math.round(s.soundGap / 1000)],
    ['soundSkips', (s) => s.soundSkips], ['skip_ms', (s) => Math.round(s.soundSkip / 1000)],
    ['soundWait_ms', (s) => Math.round(s.soundWait / 1000)],
    ['buffered_ms', (s) => Math.round(s.soundBuffered / 1000)], ['target_ms', (s) => Math.round(s.soundTarget / 1000)],
    ['probe_ms', (s) => s.probe.toFixed(1)],
  ];
  function table(list) {
    const rows = list.slice(0, MAX_ROWS).map((s) => COLUMNS.map(([, value]) => value(s)).join(','));
    if (list.length > MAX_ROWS) rows.push(`(${list.length - MAX_ROWS} more seconds)`);
    return [COLUMNS.map(([name]) => name).join(','), ...rows].join('\n');
  }

  function describe(period) {
    const list = period.samples, r = shares(list), first = list[0];
    const lines = [`#${period.id}  ${clock(first.at - first.real)} to ${clock(list.at(-1).at)} (${first.clock.toLocaleTimeString()}), ` +
      `${sum(list, 'real').toFixed(0)} s: speed ${percent(r.speed)}, lowest ${percent(Math.min(...list.map((s) => s.speed)))}, ` +
      `usual ${percent(first.usual)}, ${r.fps.toFixed(0)} FPS, longest frame ${r.longest.toFixed(0)} ms`,
      `cause: ${cause(period)}`,
      `CPU thread: game ${percent(r.game)}, compiling ${percent(r.jit)}, waiting for video ${percent(r.videoWait)}, for the disc ${percent(r.discWait)}, in system calls ${percent(r.ios)}, ahead of the limit ${percent(r.throttle)}`,
      first.dualCore ? `video thread: busy ${percent(r.videoBusy)} (shaders ${percent(r.shader)}, readbacks ${percent(r.readback)}, textures ${percent(r.texture)}, presenting ${percent(r.swap)})` :
        `video (single core, in the CPU thread's time): shaders ${percent(r.shader)}, readbacks ${percent(r.readback)}, textures ${percent(r.texture)}, presenting ${percent(r.swap)}`];
    for (const s of list.flatMap((sample) => sample.stalls))
      lines.push(`stall: ${s.ms} ms (emulated ${s.emulated} ms): ${s.detail}`);
    lines.push('seconds before:', table(period.before), 'seconds in it:', table(list));
    return lines.join('\n');
  }

  function report() {
    const limit = ui.speedLimit.checked ? 'normal speed' : 'unlimited';
    const lines = ['=== Dolphin web slowdown report ===',
      `game: ${ui.title.textContent || selectedGame || 'none'}`,
      `build: ${buildDate || 'unknown'}; page: ${location.pathname}${location.search}`,
      `computer: ${navigator.hardwareConcurrency} threads; ${gpu()}; ${navigator.userAgent}`,
      `settings: ${ui.backend.value}, threads ${ui.threading.value || 'game default'}, speed ${limit}, ` +
        `new shaders ${ui.shaders.value || 'pause'}, picture ${ui.screen.clientWidth}x${ui.screen.clientHeight} at ${devicePixelRatio}`,
      `played: ${clock(totals.real)}, average speed ${percent(totals.emulated / Math.max(totals.real, 1e-3))}; ` +
        `${periods.length} slow stretches, ${periods.reduce((t, p) => t + sum(p.samples, 'real'), 0).toFixed(0)} s in all; usual probe ${usualProbe().toFixed(1)} ms`,
      `sound: ${totals.gaps} gaps and ${totals.skips} skips at normal speed`];
    if (steps.length > 1) {
      lines.push(`start-up, ${steps.at(-1).at - steps[0].at} ms: ` +
        steps.slice(1).map((step, i) => `${step.name} ${step.at - steps[i].at}`).join(', '));
    }
    for (const note of notes) lines.push(`note: ${note}`);
    for (const mark of marks) {
      lines.push('', `marked by hand at ${clock(mark.at)} (${mark.clock.toLocaleTimeString()}), the seconds around it:`,
                 table(samples.filter((s) => s.at > mark.at - 15 && s.at < mark.at + 5)));
    }
    for (const period of periods) lines.push('', describe(period));
    lines.push('', 'last 30 seconds:', table(samples.slice(-30)), '=== end ===');
    return lines.join('\n');
  }

  // The report of now, or the one kept from before a reload.
  const current = () => samples.length ? report() : localStorage.getItem(STORED) ?? report();

  function draw() {
    const canvas = $('slowGraph'), g = canvas.getContext('2d');
    const list = samples.slice(-canvas.width / 4);
    const top = Math.max(1.2, ...list.map((s) => s.speed));
    g.clearRect(0, 0, canvas.width, canvas.height);
    list.forEach((s, i) => {
      const height = Math.max(1, s.speed / top * canvas.height);
      g.fillStyle = s.slow ? '#e05252' : '#4b8f5a';
      g.fillRect(i * 4, canvas.height - height, 3, height);
    });
    g.fillStyle = '#8b93a1';
    g.fillRect(0, canvas.height - canvas.height / top, canvas.width, 1);
  }

  function update() {
    $('slowOpen').textContent = periods.length ? `Slowdowns (${periods.length})` : 'Slowdowns';
    if ($('slowPanel').hidden) return;
    draw();
    const now = samples.at(-1);
    $('slowNow').textContent = now ? `Now ${percent(now.speed)}, ${Math.round(now.frames / now.real)} FPS, longest frame ${Math.round(now.longest / 1000)} ms` :
      localStorage.getItem(STORED) ? 'Nothing running. "Copy report" copies the one of the last game.' : 'Start a game first.';
    $('slowList').replaceChildren(...periods.slice(-30).reverse().map((period) => {
      const item = document.createElement('li'), r = shares(period.samples), first = period.samples[0];
      const head = document.createElement('b');
      head.textContent = `${clock(first.at - first.real)} · ${sum(period.samples, 'real').toFixed(0)} s · ${percent(r.speed)}`;
      const copy = document.createElement('button');
      copy.textContent = 'Copy';
      copy.title = 'Copy only this one';
      copy.addEventListener('click', () => toClipboard([report().split('\n\n')[0], describe(period), '=== end ==='].join('\n\n')));
      item.append(head, ` longest frame ${r.longest.toFixed(0)} ms. Cause: ${cause(period)}. `, copy);
      return item;
    }));
  }

  function say(text) {
    $('slowSaid').textContent = text;
  }

  async function toClipboard(text) {
    $('slowText').hidden = true;
    try {
      await navigator.clipboard.writeText(text);
      say(`Copied (${Math.ceil(text.length / 1024)} KB). Paste it into the chat.`);
    } catch {
      // Not allowed by the browser: show it for copying by hand.
      $('slowText').hidden = false;
      $('slowText').value = text;
      $('slowText').select();
      say('The browser did not allow copying. The text is selected below: press Ctrl+C.');
    }
  }

  function mark() {
    if (!running || !samples.length) return;
    marks.push({ at: samples.at(-1).at, clock: new Date() });
    if (marks.length > 20) marks.shift();
    say(`Marked ${clock(samples.at(-1).at)}.`);
    $('slowOpen').textContent = 'Marked';
  }

  async function saveState() {
    if (!running || !samples.length) return;
    const at = samples.at(-1).at;
    const button = $('slowState');
    button.disabled = true;
    saving = true;
    say('Saving the state…');
    try {
      const path = await dolphinSaveState(`slow_${new Date().toISOString().slice(0, 19).replace(/\D/g, '')}`);
      notes.push(`state saved at ${clock(at)}: ${path}`);
      say(`State saved: ${path}. The report names it.`);
    } catch (error) {
      say(`Not saved: ${error.message}`);
    }
    button.disabled = false;
    saving = false;
  }

  $('slowOpen').addEventListener('click', (e) => {
    $('slowPanel').hidden = !$('slowPanel').hidden;
    e.currentTarget.blur();
    update();
  });
  $('slowClose').addEventListener('click', () => { $('slowPanel').hidden = true; });
  $('slowCopy').addEventListener('click', (e) => { toClipboard(current()); e.currentTarget.blur(); });
  $('slowMark').addEventListener('click', (e) => { mark(); e.currentTarget.blur(); });
  $('slowState').addEventListener('click', (e) => { saveState(); e.currentTarget.blur(); });
  window.addEventListener('keydown', (e) => {
    if (e.code !== 'F9' || e.repeat || !running) return;
    e.preventDefault();
    mark();
  });
  fetch('dolphin-emu-nogui.wasm', { method: 'HEAD' })
    .then((r) => { buildDate = r.headers.get('Last-Modified') ?? ''; }).catch(() => {});
  setInterval(() => {
    try {
      tick();
    } catch (error) {
      // Never in the way of the game.
      console.error(error);
    }
  }, 1000);

  return { started, line, report: current, mark };
})();
