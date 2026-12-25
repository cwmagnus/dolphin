// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Page script for the browser build of Dolphin.
//
// - Games are imported into the Origin Private File System (OPFS) under Games/, which the
//   emulator sees at /opfs/Games. Dolphin's user directory is /opfs/User. Both persist.
// - Start runs Dolphin's NoGUI main() (on a worker, -sPROXY_TO_PTHREAD) with the web platform.
// - Frames arrive as ImageBitmaps from the rendering thread (Source/Web/library_dolphin.js) and are
//   drawn into the visible canvas.

'use strict';

const $ = (id) => document.getElementById(id);
const ui = {
  status: $('status'), library: $('library'), importButton: $('import'), file: $('file'),
  progress: $('progress'), backend: $('backend'), threading: $('threading'), extension: $('extension'), speedLimit: $('speedLimit'), volume: $('volume'), soundStatus: $('soundStatus'), soundLevel: $('soundLevel'),
  shaders: $('shaders'), latePeeks: $('latePeeks'), log: $('log'), boot: $('boot'), stop: $('stop'),
  title: $('title'), stats: $('stats'), screen: $('screen'), notice: $('notice'),
};

const GAMES_DIR = 'Games';
// Dolphin's log types shown in the page's log panel. The game's own debug prints (OSREPORT,
// OSREPORT_HLE) are left out; add ?config=Logger.Logs.OSREPORT=True to see them.
const LOG_TYPES = ['BOOT', 'COMMON', 'CORE', 'DIO', 'MI', 'Video', 'VI'];
let runtimeReady = false;
let running = false;
let finished = false;
let selectedGame = null;
// For measuring speed: frames shown, and emulated vs real time at the last stats update.
let presentedFrames = 0;
let emulatedTime = null;

// ---- Logging --------------------------------------------------------------------------------

const MAX_LOG_LINES = 400;
// Dolphin writes every log line to stderr, as "12:34:567 File.cpp:89 N[TYPE]: text", so the stream
// says nothing about severity: the level letter does (Notice, Error, Warning, Info, Debug). Other
// stderr lines (Emscripten's, the WebGL setup's) count as errors only when they read like one.
function logLineClass(text, source) {
  if (source === 'error') return 'err';
  const level = /^\d+:\d+:\d+ \S+ ([NEWID])\[/.exec(text)?.[1];
  if (level === 'E') return 'err';
  if (level === 'W') return 'warn';
  if (level) return '';
  if (source === 'stderr' && /fail|error|abort|exception|cannot|could not|invalid|lost/i.test(text))
    return 'err';
  return '';
}

// `source` is 'error' for the page's own error messages, 'stderr' for the program's stderr.
function log(text, source = '') {
  const line = document.createElement('div');
  // Dolphin's console logger may add ANSI color codes.
  line.textContent = text.replace(/\x1b\[[0-9;]*m/g, '');
  const cls = logLineClass(line.textContent, source === true ? 'error' : source);
  if (cls) line.className = cls;
  ui.log.append(line);
  while (ui.log.childElementCount > MAX_LOG_LINES) ui.log.firstElementChild.remove();
  ui.log.scrollTop = ui.log.scrollHeight;
}

function setStatus(text) {
  ui.status.textContent = text;
}

function showNotice(text, isError = false) {
  ui.notice.textContent = text;
  ui.notice.classList.toggle('error', isError);
  ui.notice.hidden = false;
  ui.screen.hidden = true;
}

// ---- Game library (OPFS) ----------------------------------------------------------------------

async function gamesDirectory() {
  const root = await navigator.storage.getDirectory();
  return root.getDirectoryHandle(GAMES_DIR, { create: true });
}

function formatSize(bytes) {
  const units = ['B', 'KB', 'MB', 'GB'];
  let i = 0;
  while (bytes >= 1024 && i < units.length - 1) { bytes /= 1024; i++; }
  return `${bytes.toFixed(i ? 1 : 0)} ${units[i]}`;
}

async function refreshLibrary() {
  const dir = await gamesDirectory();
  const games = [];
  for await (const [name, handle] of dir.entries()) {
    if (handle.kind === 'file') games.push({ name, size: (await handle.getFile()).size });
  }
  games.sort((a, b) => a.name.localeCompare(b.name));

  ui.library.replaceChildren();
  if (!games.some((g) => g.name === selectedGame)) selectedGame = null;
  if (games.length === 0) {
    const li = document.createElement('li');
    li.className = 'empty';
    li.textContent = 'No games yet.';
    ui.library.append(li);
  }
  for (const game of games) {
    const li = document.createElement('li');
    li.classList.toggle('selected', game.name === selectedGame);

    const name = document.createElement('span');
    name.className = 'name';
    name.textContent = game.name;
    name.title = game.name;

    const size = document.createElement('span');
    size.className = 'size';
    size.textContent = formatSize(game.size);

    const remove = document.createElement('button');
    remove.className = 'icon';
    remove.textContent = '✕';
    remove.title = 'Remove from library';
    remove.addEventListener('click', async (e) => {
      e.stopPropagation();
      if (running || !confirm(`Remove "${game.name}" from the browser's storage?`)) return;
      await (await gamesDirectory()).removeEntry(game.name);
      await refreshLibrary();
    });

    li.append(name, size, remove);
    li.addEventListener('click', () => {
      if (running) return;
      selectedGame = game.name;
      refreshLibrary();
    });
    ui.library.append(li);
  }
  updateButtons();
}

// `file` is a File, or anything with name, size and stream() (see importFromServer).
// Resolves to whether the game was imported.
let importError = null;  // why the last import failed
async function importGame(file) {
  let imported = false;
  importError = null;
  let dir = null;
  ui.importButton.disabled = true;
  ui.progress.hidden = false;
  ui.progress.value = 0;
  ui.progress.max = file.size;
  setStatus(`Importing ${file.name}…`);
  try {
    dir = await gamesDirectory();
    const handle = await dir.getFileHandle(file.name, { create: true });
    const writable = await handle.createWritable();
    let copied = 0;
    const counter = new TransformStream({
      transform(chunk, controller) {
        copied += chunk.byteLength;
        ui.progress.value = copied;
        controller.enqueue(chunk);
      },
    });
    await file.stream().pipeThrough(counter).pipeTo(writable);
    selectedGame = file.name;
    setStatus(`Imported ${file.name}.`);
    log(`Imported ${file.name} (${formatSize(file.size)})`);
    imported = true;
  } catch (e) {
    importError = e;
    setStatus('Import failed.');
    log(`Import failed: ${e}`, true);
    // A failed write leaves what was there before, which is an empty file for a new game.
    const left = await dir?.getFileHandle(file.name).then((h) => h.getFile(), () => null);
    if (left?.size === 0) await dir.removeEntry(file.name).catch(() => {});
  } finally {
    ui.progress.hidden = true;
    await refreshLibrary();
  }
  return imported;
}

// Copies a game from `url` into the library as `name`, e.g. one the development server offers
// at library/<name> (serve.py --library DIR), or the one an embedding page names (embed.js).
async function importFromUrl(url, name) {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`${url}: ${response.status}`);
  const size = Number(response.headers.get('Content-Length'));
  if (!await importGame({ name, size, stream: () => response.body }))
    throw new Error(`${name} could not be stored: ${importError?.message ?? importError}`);
}
async function importFromServer(name) {
  return importFromUrl(`library/${encodeURIComponent(name)}`, name);
}

// ---- Display ---------------------------------------------------------------------------------

// The screen canvas is either drawn here from frames read back by the rendering thread (a WebGL
// context made on first use), or handed to the rendering thread, which then draws into it itself
// (Module.dolphinTakeCanvas, builds with JSPI). A canvas can only do one of the two.
let screenContext = null;
let screenTransferred = false;
function getScreenContext() {
  if (!screenContext && !screenTransferred) {
    screenContext = ui.screen.getContext(
        'webgl2', { alpha: false, antialias: false, depth: false, stencil: false });
  }
  return screenContext;
}

function updateDisplaySize() {
  const rect = ui.screen.getBoundingClientRect();
  const width = Math.max(1, Math.round(rect.width * devicePixelRatio));
  const height = Math.max(1, Math.round(rect.height * devicePixelRatio));
  // A transferred canvas is resized by the rendering thread (to the size given here).
  if (!screenTransferred) {
    ui.screen.width = width;
    ui.screen.height = height;
  }
  if (runtimeReady) Module._dolphin_web_set_display_size(width, height);
}
new ResizeObserver(updateDisplaySize).observe(ui.screen);

// ---- Emulator --------------------------------------------------------------------------------

function updateButtons() {
  // After a game has run, the page must be reloaded before starting another (see onStopped).
  const busy = !runtimeReady || running || finished;
  ui.importButton.disabled = busy;
  ui.boot.disabled = busy || !selectedGame;
  ui.stop.disabled = !running;
  ui.backend.disabled = running || finished;
  ui.threading.disabled = running || finished;
  ui.shaders.disabled = running || finished;
  ui.latePeeks.disabled = running || finished;
  ui.extension.disabled = running || finished;
  if (!running && !finished) ui.threading.value = localStorage.getItem(threadingKey()) ?? '';
  if (!running && !finished) ui.extension.value = localStorage.getItem(extensionKey()) ?? '';
}

// The CPU threading choice is remembered per game.
function threadingKey() {
  return `dolphin.threading.${selectedGame ?? ''}`;
}
$('threading').addEventListener('change', (e) => localStorage.setItem(threadingKey(), e.target.value));
// So is what is plugged into the Wii Remote.
function extensionKey() {
  return `dolphin.extension.${selectedGame ?? ''}`;
}
$('extension').addEventListener('change', (e) => localStorage.setItem(extensionKey(), e.target.value));

// Sound. Dolphin's "Web" sound backend mixes into a ring buffer in the WebAssembly memory, and
// audio-worklet.js plays from it. ?sound=0 starts games without the backend, for comparisons.
const VOLUME_KEY = 'dolphin.volume';
const SOUND = new URLSearchParams(location.search).get('sound') !== '0';
let audio = null;
ui.volume.value = localStorage.getItem(VOLUME_KEY) ?? '100';
ui.volume.addEventListener('input', () => {
  localStorage.setItem(VOLUME_KEY, ui.volume.value);
  if (audio) audio.gain.gain.value = ui.volume.value / 100;
});

function startAudio() {
  if (!SOUND || audio) return;
  // 48000 is the rate Dolphin mixes at.
  const context = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
  const gain = context.createGain();
  gain.gain.value = ui.volume.value / 100;
  gain.connect(context.destination);
  audio = { context, gain };
  // Says in the log whether sound plays: "suspended" means the browser is still waiting for a
  // click or a key press in the page.
  context.addEventListener('statechange', () => log(`Sound: ${context.state}`));
  context.audioWorklet.addModule('audio-worklet.js').then(() => {
    const node = new AudioWorkletNode(context, 'dolphin-audio',
                                      { numberOfInputs: 0, outputChannelCount: [2] });
    // The memory is shared, so the worklet reads what the emulator's thread writes. The ring is
    // in static storage: it stays inside this view when the memory grows later.
    node.port.postMessage({ buffer: Module.HEAPU8.buffer, ring: Module._dolphin_web_audio_ring() });
    node.connect(gain);
    log(`Sound: ${context.state}, ${context.sampleRate} Hz, volume ${ui.volume.value}%`);
  }).catch((e) => {
    audio.error = String(e);
    log(`No sound: ${e}`, 'error');
  });
}

// The emulator's sound ring (see audio-worklet.js): frames written, played and played as silence,
// and the loudest sample among the last tenth of a second written (0 to 1).
function soundRing() {
  const ring = Module._dolphin_web_audio_ring();
  const counters = new Uint32Array(Module.HEAPU8.buffer, ring, 5);
  const samples = new Int16Array(Module.HEAPU8.buffer, ring + 20, counters[2] * 2);
  const written = Atomics.load(counters, 0);
  let peak = 0;
  for (let i = 1; i <= 4800 * 2; i++) {
    peak = Math.max(peak, Math.abs(samples[(written * 2 - i) & (samples.length - 1)]));
  }
  return { written, played: Atomics.load(counters, 1), missed: Atomics.load(counters, 4),
           peak: peak / 32768 };
}

// Shown under the volume slider, so that "no sound" can be told apart: the browser not letting
// the page play, the game being silent, or everything working here and the sound getting lost
// after the browser (then the Beep button is silent too).
let lastPlayed = 0;
let beepResult = '';
let beepUntil = 0;
setInterval(() => {
  if (performance.now() < beepUntil) return;
  if (!audio || !running) {
    ui.soundStatus.textContent = SOUND ? '' : 'Sound is off (?sound=0)';
    ui.soundLevel.style.width = '0';
    return;
  }
  const { played, peak } = soundRing();
  const moving = played !== lastPlayed;
  lastPlayed = played;
  ui.soundStatus.textContent =
      audio.error ? `Sound failed: ${audio.error}` :
      audio.context.state !== 'running' ? 'Sound is blocked by the browser: click the page' :
      !moving ? 'Sound: starting…' :
      peak === 0 ? 'Sound: playing (the game is silent)' : 'Sound: playing';
  ui.soundLevel.style.width = `${Math.min(100, Math.round(Math.sqrt(peak) * 100))}%`;
}, 250);

// A beep straight to the browser's output, to check that without the emulator.
$('soundTest').addEventListener('click', () => {
  const context = audio?.context ?? new AudioContext();
  context.resume();
  const tone = context.createOscillator();
  const gain = context.createGain();
  gain.gain.value = 0.2 * ui.volume.value / 100;
  tone.frequency.value = 440;
  // The analyser says whether the beep left the page, so that silence can be placed before or
  // after the browser's output.
  const meter = context.createAnalyser();
  tone.connect(gain).connect(meter).connect(context.destination);
  tone.start();
  tone.stop(context.currentTime + 0.4);
  const started = context.currentTime;
  setTimeout(() => {
    const wave = new Float32Array(meter.fftSize);
    meter.getFloatTimeDomainData(wave);
    const heard = wave.some((v) => Math.abs(v) > 0.001);
    beepResult =
        ui.volume.value === '0' ? 'Beep: the volume slider is at 0' :
        context.state !== 'running' || context.currentTime === started ?
            `Beep: the browser is not playing this page's sound (${context.state})` :
        !heard ? 'Beep: the page produced no sound' :
        'Beep: sent to the browser\'s output. If you heard nothing, the tab or site is muted ' +
        'in the browser, or the system plays to another device or has it muted';
    ui.soundStatus.textContent = beepResult;
    beepUntil = performance.now() + 8000;
  }, 200);
  tone.onended = () => { if (context !== audio?.context) context.close(); };
});

// A browser keeps a page silent until the user has clicked or typed in it. Starting a game is
// normally that click; this covers the cases where it wasn't (a start by remote control).
for (const type of ['pointerdown', 'keydown']) {
  document.addEventListener(type, () => {
    if (audio?.context.state === 'suspended') audio.context.resume();
  }, true);
}

// "Limit to normal speed", and the Speed button in the toolbar: the game's own speed, or as fast as
// it goes. Remembered, and applied at once to a running game.
const SPEED_LIMIT_KEY = 'dolphin.speedLimit';
function showSpeedLimit() {
  $('speedToggle').textContent = ui.speedLimit.checked ? 'Speed: normal' : 'Speed: unlimited';
}
$('speedToggle').addEventListener('click', (event) => {
  ui.speedLimit.checked = !ui.speedLimit.checked;
  ui.speedLimit.dispatchEvent(new Event('change'));
  event.currentTarget.blur();
});
ui.speedLimit.checked = localStorage.getItem(SPEED_LIMIT_KEY) !== 'off';
showSpeedLimit();
ui.speedLimit.addEventListener('change', () => {
  localStorage.setItem(SPEED_LIMIT_KEY, ui.speedLimit.checked ? 'on' : 'off');
  showSpeedLimit();
  if (running) Module._dolphin_web_set_speed_limit(ui.speedLimit.checked ? 1 : 0);
  // Give the keyboard back to the game: a focused checkbox takes key events (see onKey).
  ui.speedLimit.blur();
});

// "New shaders": what happens when a game draws with a shader it hasn't used before. The shader
// cache is saved, so each shader is new once.
// - "" pauses for the compile (Dolphin's synchronous mode): 0.1 to 0.4 s each time.
// - "uber" draws with a general shader until the exact one is compiled in the browser's GPU process
//   (asynchronous ubershaders), and pauses only while that general shader isn't ready either. They
//   compile in the background after a game starts. The default where the browser can do that.
// - "skip" skips the draw until then (asynchronous, skip drawing): a game that draws something
//   once into a texture then keeps it empty (Mario Kart Wii's kart pictures).
const SHADERS_KEY = 'dolphin.shaders';
const SHADER_MODES = { uber: 2, skip: 3 };  // ShaderCompilationMode
// Without this extension the game would wait for each general shader, for seconds.
function compilesInBackground() {
  const gl = document.createElement('canvas').getContext('webgl2');
  const found = !!gl?.getExtension('KHR_parallel_shader_compile');
  gl?.getExtension('WEBGL_lose_context')?.loseContext();
  return found;
}
ui.shaders.value = localStorage.getItem(SHADERS_KEY) ??
    (localStorage.getItem('dolphin.backgroundShaders2') === 'on' ? 'skip' :
     compilesInBackground() ? 'uber' : '');
ui.shaders.addEventListener('change', () => localStorage.setItem(SHADERS_KEY, ui.shaders.value));

// EFB peeks may answer from the previous frame instead of waiting for the GPU (FramebufferManager,
// Graphics.Hacks.EFBAccessLatePeeks). Off by default: not exact.
const LATE_PEEKS_KEY = 'dolphin.latePeeks';
ui.latePeeks.checked = localStorage.getItem(LATE_PEEKS_KEY) === 'on';
ui.latePeeks.addEventListener('change', () =>
  localStorage.setItem(LATE_PEEKS_KEY, ui.latePeeks.checked ? 'on' : 'off'));

// More --config settings for the next start, as "Section.Key=Value" (see embed.js).
let extraBootConfig = [];

// `state` names a save state in User/StateSaves to boot into (also ?state=NAME).
function boot(state = null) {
  if (!selectedGame || running) return;
  const states = new URLSearchParams(location.search).getAll('state');
  if (typeof state === 'string') states.push(state);
  running = true;
  updateButtons();

  ui.notice.hidden = true;
  ui.screen.hidden = false;
  updateDisplaySize();

  const args = [
    '--platform', 'web',
    '--user', '/opfs/User',
    '--video_backend', ui.backend.value,
    // CPUThread = dual core: GPU emulation on its own thread, which also owns the WebGL context. This
    // overrides the game's default settings on web (see BootManager::BootCore). The two threads can
    // desync ("Unknown Opcode"): seen in Pokemon XD, also with SyncGPU.
    // "deterministic" is Dolphin's deterministic dual core (GPUDeterminismMode fake-completion):
    // the CPU thread reads the FIFO itself and only hands the drawing to the GPU thread, so the
    // timing between the two is that of single core. Meant for the games whose settings ask for
    // single core, and their default (BootManager::BootCore picks it when no choice is made here):
    // an eighth to a half faster than single core in the gameplay of two of them. Not the default
    // for other games: Mario Kart Wii is 4% slower with it than with plain dual core.
    ...{
      dual: ['--config', 'Dolphin.Core.CPUThread=True'],
      deterministic: ['--config', 'Dolphin.Core.CPUThread=True',
                      '--config', 'Dolphin.Core.GPUDeterminismMode=fake-completion'],
      single: ['--config', 'Dolphin.Core.CPUThread=False'],
    }[ui.threading.value] ?? [],
    ...(ui.speedLimit.checked ? [] : ['--config', 'Dolphin.Core.EmulationSpeed=0']),
    ...(SOUND ? ['--config', 'Dolphin.DSP.Backend=Web'] : []),
    ...(SHADER_MODES[ui.shaders.value] ?
        ['--config', `Graphics.Settings.ShaderCompilationMode=${SHADER_MODES[ui.shaders.value]}`] : []),
    ...(ui.latePeeks.checked ? ['--config', 'Graphics.Hacks.EFBAccessLatePeeks=True'] : []),
    // Show Dolphin's log for the main subsystems in the page's log panel.
    ...LOG_TYPES.flatMap((type) => ['--config', `Logger.Logs.${type}=True`]),
    // Settings an embedding page gives (embed.js), e.g. Graphics.Settings.InternalResolution=2
    ...extraBootConfig.flatMap((c) => ['--config', c]),
    // Extra settings for testing, e.g. ?config=Graphics.Hacks.XFBToTextureEnable=False
    ...new URLSearchParams(location.search).getAll('config').flatMap((c) => ['--config', c]),
    // Boot into a save state from User/StateSaves, e.g. ?state=xd-cutscene
    ...states.flatMap((s) => ['--save_state', `/opfs/User/StateSaves/${s}.sav`]),
    '--exec', `/opfs/${GAMES_DIR}/${selectedGame}`,
  ];
  log(`Starting ${selectedGame} (${ui.backend.value})`);
  setStatus('Running');
  // What is plugged into the Wii Remote: 0 nothing, 1 the Nunchuk.
  Module._dolphin_web_set_wiimote_extension(ui.extension.value === 'none' ? 0 : 1);
  startAudio();
  slowLog.started();
  Module.callMain(args);
}

function stop() {
  if (!running) return;
  setStatus('Stopping…');
  Module._dolphin_web_request_shutdown();
}

function onStopped(code) {
  running = false;
  // Dolphin's global state isn't meant to be initialized twice in one process, so starting
  // another game requires a page reload.
  finished = true;
  ui.screen.style.cursor = '';
  audio?.context.close();
  ui.title.textContent = '';
  ui.stats.textContent = '';
  setStatus(`Stopped (exit code ${code}).`);
  showNotice('Emulation stopped. Reload the page to start another game.');
  updateButtons();
}

// Helper worker for Module.dolphinJitWarmUp and dolphinJitFirstCalls. It is replaced every
// JIT_WORKER_MODULES messages, because only its end frees the modules it was sent (see
// jit-warmup-worker.js); the old one finishes what it has first. It has to be this thread's
// worker: the emulation thread never returns to its event loop, and workers it starts are never
// cleaned up (13 GB within 80 s of a race with a 32 MiB JIT cache).
let jitWarmUpWorker;
let jitWarmUpMessages = 0;
const JIT_WORKER_MODULES = 256;
function postToJitWorker(message) {
  if (jitWarmUpWorker && ++jitWarmUpMessages > JIT_WORKER_MODULES) {
    jitWarmUpWorker.postMessage({ retire: true });
    jitWarmUpWorker = null;
    jitWarmUpMessages = 0;
  }
  jitWarmUpWorker ??= new Worker('jit-warmup-worker.js');
  jitWarmUpWorker.postMessage(message);
}

// The newest frame from the rendering thread that hasn't been shown: { memory, pixels, width,
// height }, RGBA in linear memory with the bottom row first (see dolphin_webgl_present in
// library_dolphin.js). The pixels are only valid until the frame is acknowledged.
let pendingFrame = null;
let pendingCanvasCapture = null;
let frameRequested = false;
let screenState = null;

// Sets up drawing a texture over the whole screen canvas.
function initScreen() {
  const gl = getScreenContext();
  const compile = (type, source) => {
    const shader = gl.createShader(type);
    gl.shaderSource(shader, source);
    gl.compileShader(shader);
    return shader;
  };
  const program = gl.createProgram();
  // One triangle that covers the viewport. Texture row 0 is the bottom row, as in the pixels.
  gl.attachShader(program, compile(gl.VERTEX_SHADER, `#version 300 es
    out vec2 uv;
    void main() {
      uv = vec2(gl_VertexID == 1 ? 2.0 : 0.0, gl_VertexID == 2 ? 2.0 : 0.0);
      gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
    }`));
  gl.attachShader(program, compile(gl.FRAGMENT_SHADER, `#version 300 es
    precision mediump float;
    uniform sampler2D frame;
    in vec2 uv;
    out vec4 color;
    void main() { color = vec4(texture(frame, uv).rgb, 1.0); }`));
  gl.linkProgram(program);
  gl.useProgram(program);
  gl.bindTexture(gl.TEXTURE_2D, gl.createTexture());
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
  gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
  return { width: 0, height: 0 };
}
ui.screen.addEventListener('webglcontextlost', (event) => {
  event.preventDefault();
  screenState = null;
});

function showPendingFrame() {
  frameRequested = false;
  const frame = pendingFrame;
  pendingFrame = null;
  if (!frame) return;
  try {
    drawFrame(frame);
  } finally {
    // Lets the rendering thread send another frame. Always: two frames never acknowledged would
    // stop it from sending any.
    Module._dolphin_web_frame_presented();
  }
}

function drawFrame(frame) {
  const gl = getScreenContext();
  if (!ui.screen.hidden && gl && !gl.isContextLost()) {
    screenState ??= initScreen();
    const pixels =
        new Uint8Array(frame.memory.buffer, frame.pixels, frame.width * frame.height * 4);
    if (screenState.width !== frame.width || screenState.height !== frame.height) {
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, frame.width, frame.height, 0, gl.RGBA,
                    gl.UNSIGNED_BYTE, pixels);
      screenState.width = frame.width;
      screenState.height = frame.height;
    } else {
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, frame.width, frame.height, gl.RGBA,
                       gl.UNSIGNED_BYTE, pixels);
    }
    gl.viewport(0, 0, gl.drawingBufferWidth, gl.drawingBufferHeight);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    if (pendingCanvasCapture) {
      // What the visible canvas shows (see dolphinScreenshot): only readable right after drawing.
      const width = gl.drawingBufferWidth, height = gl.drawingBufferHeight;
      const buffer = new ArrayBuffer(width * height * 4);
      gl.readPixels(0, 0, width, height, gl.RGBA, gl.UNSIGNED_BYTE, new Uint8Array(buffer));
      pendingCanvasCapture({ buffer, width, height });
      pendingCanvasCapture = null;
    }
  }
}

var Module = {
  // Debug switches for the C++ side, e.g. ?env=DOLPHIN_WEB_NO_DUAL_SOURCE=1 (read with getenv).
  preRun: [(module) => {
    for (const entry of new URLSearchParams(location.search).getAll('env')) {
      const eq = entry.indexOf('=');
      module.ENV[eq < 0 ? entry : entry.slice(0, eq)] = eq < 0 ? '1' : entry.slice(eq + 1);
    }
  }],
  print: (text) => {
    slowLog.line(text);
    log(text);
  },
  printErr: (text) => log(text, 'stderr'),
  setStatus: (text) => { if (text) setStatus(text); },
  dolphinStopped: onStopped,
  onAbort: (what) => {
    running = false;
    updateButtons();
    setStatus('Crashed.');
    showNotice(`Dolphin crashed: ${what}. See the log; reload the page to try again.`, true);
  },
  onRuntimeInitialized: () => {
    runtimeReady = true;
    setStatus('Ready.');
    updateDisplaySize();
    updateButtons();
  },

  // Called from the rendering thread via library_dolphin.js.
  // Optimizes JIT functions off the emulation thread (see WarmUpCalls in JitWasm.cpp).
  dolphinJitFirstCalls: (module, numFuncs, count, number, called, memory) => {
    postToJitWorker({ module, numFuncs, count, number, called, memory });
  },
  dolphinJitWarmUp: (module, numFuncs, calls, index, memory) => {
    postToJitWorker({ module, numFuncs, calls, index, memory });
  },
  // The rendering thread asks for the screen canvas to draw into it (see library_dolphin.js).
  // Not once frames have been drawn here, nor with ?env=DOLPHIN_WEB_NO_DIRECT=1.
  dolphinTakeCanvas: () => {
    if (screenContext || screenTransferred || !ui.screen.transferControlToOffscreen) return null;
    if (new URLSearchParams(location.search).getAll('env').some((e) => e.startsWith('DOLPHIN_WEB_NO_DIRECT')))
      return null;
    screenTransferred = true;
    return ui.screen.transferControlToOffscreen();
  },
  dolphinPresentFrame: (memory, pixels, width, height) => {
    presentedFrames++;
    // Only the newest frame is kept, and it is drawn once per animation frame.
    if (pendingFrame) Module._dolphin_web_frame_presented();
    pendingFrame = { memory, pixels, width, height };
    if (!frameRequested) {
      frameRequested = true;
      requestAnimationFrame(showPendingFrame);
    }
  },
  // The rendering thread's WebGL context is gone (see dolphin_webgl_present): nothing more will
  // be drawn. The game keeps running, so a state can still be saved.
  dolphinContextLost: () => {
    log('The WebGL context was lost: the browser stopped the graphics for this page.', true);
    showNotice('The browser stopped the graphics for this page (the WebGL context was lost). ' +
               'Reload the page to continue.', true);
  },
  dolphinCapture: (buffer, width, height) => {
    pendingCapture?.({ buffer, width, height });
    pendingCapture = null;
  },
  dolphinSetTitle: (title) => {
    ui.title.textContent = title;
    padConsole = padConsoleOfGame();
    document.title = `${title} — Dolphin`;
  },
  dolphinSetStats: (vps, fps, speed, emulatedSeconds) => {
    ui.stats.textContent = `${fps.toFixed(0)} FPS · ${vps.toFixed(0)} VPS · ${(speed * 100).toFixed(0)}%`;
    emulatedTime = { emulated: emulatedSeconds, real: performance.now() / 1000 };
  },
};

// ---- Startup ---------------------------------------------------------------------------------

ui.importButton.addEventListener('click', () => ui.file.click());
ui.file.addEventListener('change', () => {
  const file = ui.file.files[0];
  ui.file.value = '';
  if (file) importGame(file);
});
ui.boot.addEventListener('click', () => boot());
ui.stop.addEventListener('click', stop);

// ---- Input ------------------------------------------------------------------------------------
//
// Keyboard events go to Dolphin's "Web/0/Keyboard" device (InputCommon/ControllerInterface/Web).
// Its key names match the default GameCube controller mapping (see the Controls list in the page).

const NAMED_KEYS = {
  Enter: 'Return', NumpadEnter: 'Return', ArrowUp: 'Up', ArrowDown: 'Down', ArrowLeft: 'Left',
  ArrowRight: 'Right', ShiftLeft: 'Shift', ShiftRight: 'Shift', ControlLeft: 'Ctrl',
  ControlRight: 'Ctrl', AltLeft: 'Alt', AltRight: 'Alt', Space: 'space', Escape: 'Escape',
  Backspace: 'BackSpace', Tab: 'Tab',
};

function dolphinKeyName(code) {
  if (/^Key[A-Z]$/.test(code)) return code.slice(3);
  if (/^Digit[0-9]$/.test(code)) return code.slice(5);
  return NAMED_KEYS[code] ?? null;
}

function setKey(name, pressed) {
  if (runtimeReady) Module.ccall('dolphin_web_set_key', 'number', ['string', 'number'], [name, pressed ? 1 : 0]);
}

const pressedKeys = new Set();

function onKey(event, pressed) {
  if (!running) return;
  const name = dolphinKeyName(event.code);
  if (!name) return;
  // Keys typed into a field or a menu aren't for the game, but a key held before focus moved
  // there is still released.
  const typing = event.target.closest?.('input:not([type=checkbox]), select, textarea');
  if (typing && (pressed || !pressedKeys.has(name))) return;
  event.preventDefault();
  if (event.repeat) return;
  if (pressed) pressedKeys.add(name);
  else pressedKeys.delete(name);
  setKey(name, pressed);
}

window.addEventListener('keydown', (e) => onKey(e, true));
window.addEventListener('keyup', (e) => onKey(e, false));
// Don't leave keys stuck down when the page loses focus.
window.addEventListener('blur', () => {
  for (const name of pressedKeys) setKey(name, false);
  pressedKeys.clear();
  for (const button of [...pressedMouseButtons]) setMouseButton(button, false);
});

// The mouse over the game's picture is the Wii Remote's pointer; left, right and middle button
// are A, B and shake (the default mapping's "Cursor X/Y", "Click 0/1/2").
// A pointer event's `buttons` has a bit for each held button: 1 left, 2 right, 4 middle, which
// is the order of "Click 0/1/2". It is read on every event, moves included: pressing a second
// button while one is held (A and B together) comes as a move, not as another pointerdown.
const pressedMouseButtons = new Set();

function setMouseButton(button, pressed) {
  if (pressed === pressedMouseButtons.has(button)) return;
  if (pressed) pressedMouseButtons.add(button);
  else pressedMouseButtons.delete(button);
  if (runtimeReady) Module._dolphin_web_set_mouse_button(button, pressed ? 1 : 0);
}

function onPointer(event) {
  if (!running || !runtimeReady) return;
  const rect = ui.screen.getBoundingClientRect();
  if (!rect.width || !rect.height) return;
  const clamp = (v) => Math.max(-1, Math.min(1, v));
  // In a Wii game the game draws its own pointer, and that is the cursor: the browser's arrow is
  // hidden over the picture. The two can't be made to coincide exactly, because each game scales
  // the Wii Remote's pointing to the screen in its own way (see Cursor in Web.cpp). GameCube
  // games (IDs starting with G, D or P) don't use the mouse and keep the arrow.
  const id = /\(([A-Z0-9]{4,6})\)\s*$/.exec(ui.title.textContent)?.[1];
  ui.screen.style.cursor = id && !/^[GDP]/.test(id) ? 'none' : '';
  Module._dolphin_web_set_cursor(clamp((event.clientX - rect.left) / rect.width * 2 - 1),
                                 clamp((event.clientY - rect.top) / rect.height * 2 - 1));
  for (let button = 0; button < 3; button++) setMouseButton(button, (event.buttons & (1 << button)) !== 0);
}

ui.screen.addEventListener('pointermove', onPointer);
ui.screen.addEventListener('pointerdown', (e) => {
  if (!running) return;
  // Keep getting moves and the release while a button is held, also outside the canvas.
  ui.screen.setPointerCapture(e.pointerId);
  onPointer(e);
  e.preventDefault();
});
ui.screen.addEventListener('pointerup', onPointer);
ui.screen.addEventListener('pointercancel', () => {
  for (const button of [...pressedMouseButtons]) setMouseButton(button, false);
});
// The right button is B, not the browser's menu.
ui.screen.addEventListener('contextmenu', (e) => { if (running) e.preventDefault(); });
// The middle button is shake, not autoscroll.
ui.screen.addEventListener('auxclick', (e) => { if (running) e.preventDefault(); });

// For scripting from the console: dolphinPress('Return'), dolphinPress('X', 500).
window.dolphinPress = (name, ms = 150) => new Promise((resolve) => {
  setKey(name, true);
  setTimeout(() => { setKey(name, false); resolve(); }, ms);
});

// ---- Game controllers ---------------------------------------------------------------------------
//
// The first controller with the browser's standard layout (an Xbox or PlayStation controller, and
// most others) plays player 1. Its buttons and sticks press the keys and mouse buttons the default
// mappings use, by how far (dolphin_web_set_pad_input), so sticks stay analog (the GameCube's
// triggers only have a digital default, so they press fully past half way). The
// GameCube and the Wii Remote share some keys (Enter is Start and Home), so the layout depends on
// the console of the game that runs. Standard layout: buttons 0 south, 1 east, 2 west, 3 north,
// 4 and 5 shoulders, 6 and 7 triggers, 8 back, 9 start, 10 and 11 stick clicks, 12 - 15 the d-pad
// (up, down, left, right), 16 home; axes 0 and 1 the left stick, 2 and 3 the right.

const PAD_DEAD_ZONE = 0.15;
// What each button presses: a key name, or "Click N" (the mouse buttons, which are the Wii
// Remote's A, B and shake).
const PAD_LAYOUTS = {
  gamecube: {
    buttons: { 0: 'X', 2: 'Z', 1: 'C', 3: 'S', 5: 'D', 4: 'D', 9: 'Return',
               12: 'T', 13: 'G', 14: 'F', 15: 'H', 6: 'Q', 7: 'W' },
    // Each stick axis: [negative key, positive key].
    axes: { 0: ['Left', 'Right'], 1: ['Up', 'Down'], 2: ['J', 'L'], 3: ['I', 'K'] },
  },
  // The Wii Remote with the Nunchuk: A south, B the right trigger (or east), 1 and 2 west and north,
  // minus and plus back and start, home the home button, the Nunchuk's C and Z the left shoulder
  // and trigger, shake a click of the right stick. The right stick points.
  wii: {
    buttons: { 0: 'Click 0', 7: 'Click 1', 1: 'Click 1', 2: '1', 3: '2', 8: 'Q', 9: 'E',
               16: 'Return', 12: 'Up', 13: 'Down', 14: 'Left', 15: 'Right', 4: 'Ctrl', 6: 'Shift',
               11: 'Click 2', 5: 'Click 2' },
    axes: { 0: ['A', 'D'], 1: ['W', 'S'] },
    pointer: [2, 3],
  },
};
// How far the pointer moves per second with the right stick pushed all the way (the picture is 2).
const PAD_POINTER_SPEED = 1.6;

let padConsole = null;  // 'gamecube' or 'wii', once a game runs (padConsoleOfGame)

// The running game's console, from where its save goes (dolphin_web_game_save_info). Only right
// once the game has started: Dolphin sets the window title then (dolphinSetTitle).
function padConsoleOfGame() {
  const folder = Module.ccall('dolphin_web_game_save_info', 'string', [], []).split('\n')[1] ?? '';
  return folder.startsWith('/opfs/User/Wii/') ? 'wii' : 'gamecube';
}
const padValues = new Map();  // what was last sent, so only changes are sent
let padPointer = [0, 0];
let padLastTime = 0;

function setPadInput(name, value) {
  if ((padValues.get(name) ?? 0) === value) return;
  padValues.set(name, value);
  Module.ccall('dolphin_web_set_pad_input', 'number', ['string', 'number'], [name, value]);
}

// Buttons an embedding page wants for itself (embed.js): each a button's index, which the game then
// doesn't get, or a list of indices held together, which it does. `press` is called with the entry.
const hostPad = { buttons: [], held: new Set(), press: null };

function pollHostPad(pad) {
  const isDown = (index) => (pad?.buttons[index]?.value ?? 0) > 0.5;
  for (const entry of hostPad.buttons) {
    const key = JSON.stringify(entry);
    if (![entry].flat().every(isDown)) {
      hostPad.held.delete(key);
    } else if (!hostPad.held.has(key)) {
      hostPad.held.add(key);
      hostPad.press?.(entry);
    }
  }
}

function releasePad() {
  for (const name of padValues.keys()) setPadInput(name, 0);
}

function stickValue(value) {
  const magnitude = Math.abs(value);
  return magnitude < PAD_DEAD_ZONE ? 0 : (magnitude - PAD_DEAD_ZONE) / (1 - PAD_DEAD_ZONE);
}

function pollGamepads(now) {
  requestAnimationFrame(pollGamepads);
  const dt = Math.min(0.1, (now - padLastTime) / 1000);
  padLastTime = now;
  if (!running || !runtimeReady) return;
  if (!padConsole) return;  // No game yet (see dolphinSetTitle).
  const pad = [...(navigator.getGamepads?.() ?? [])].find((p) => p?.connected && p.mapping === 'standard');
  pollHostPad(document.hidden ? null : pad);
  if (!pad || document.hidden) {
    releasePad();
    return;
  }
  const layout = PAD_LAYOUTS[padConsole];
  const values = new Map();
  const press = (name, value) => values.set(name, Math.max(values.get(name) ?? 0, value));
  for (const [index, name] of Object.entries(layout.buttons))
    press(name, hostPad.buttons.includes(Number(index)) ? 0 : pad.buttons[index]?.value ?? 0);
  for (const [index, [negative, positive]] of Object.entries(layout.axes)) {
    const value = pad.axes[index] ?? 0;
    press(negative, value < 0 ? stickValue(value) : 0);
    press(positive, value > 0 ? stickValue(value) : 0);
  }
  for (const [name, value] of values) setPadInput(name, value);
  if (layout.pointer) {
    const [x, y] = layout.pointer.map((i) => pad.axes[i] ?? 0);
    if (stickValue(x) || stickValue(y)) {
      padPointer = [
        Math.max(-1, Math.min(1, padPointer[0] + Math.sign(x) * stickValue(x) * PAD_POINTER_SPEED * dt)),
        Math.max(-1, Math.min(1, padPointer[1] + Math.sign(y) * stickValue(y) * PAD_POINTER_SPEED * dt)),
      ];
      Module._dolphin_web_set_cursor(padPointer[0], padPointer[1]);
    }
  }
}
requestAnimationFrame(pollGamepads);
window.addEventListener('gamepadconnected', (e) =>
  log(`Controller connected: ${e.gamepad.id} (${e.gamepad.mapping || 'not the standard layout'})`));
window.addEventListener('gamepaddisconnected', () => releasePad());

// ---- Screenshots --------------------------------------------------------------------------------
//
// dolphinScreenshot(name) grabs the next frame from the rendering thread (glReadPixels, so it works
// even when the page isn't being painted), encodes a PNG without a canvas, and uploads it to the
// development server (serve.py saves it as captures/<name>.png). Resolves to the saved path.
// With `canvas` set it takes what the page's canvas shows instead, which needs a painted page.

let pendingCapture = null;

function crc32(bytes) {
  let crc = ~0;
  for (const b of bytes) {
    crc ^= b;
    for (let k = 0; k < 8; k++) crc = (crc >>> 1) ^ (0xEDB88320 & -(crc & 1));
  }
  return ~crc >>> 0;
}

async function encodePng(rgba, width, height) {
  // Rows arrive bottom first (GL); PNG wants top first, each prefixed by filter type 0.
  const stride = width * 4;
  const raw = new Uint8Array((stride + 1) * height);
  for (let y = 0; y < height; y++) {
    raw.set(rgba.subarray((height - 1 - y) * stride, (height - y) * stride), y * (stride + 1) + 1);
  }
  const zlib = new Uint8Array(await new Response(
      new Blob([raw]).stream().pipeThrough(new CompressionStream('deflate'))).arrayBuffer());

  const parts = [new Uint8Array([137, 80, 78, 71, 13, 10, 26, 10])];
  const chunk = (type, data) => {
    const out = new Uint8Array(12 + data.length);
    const view = new DataView(out.buffer);
    view.setUint32(0, data.length);
    out.set(new TextEncoder().encode(type), 4);
    out.set(data, 8);
    view.setUint32(8 + data.length, crc32(out.subarray(4, 8 + data.length)));
    parts.push(out);
  };
  const header = new Uint8Array(13);
  new DataView(header.buffer).setUint32(0, width);
  new DataView(header.buffer).setUint32(4, height);
  header.set([8, 6, 0, 0, 0], 8);  // 8-bit RGBA
  chunk('IHDR', header);
  chunk('IDAT', zlib);
  chunk('IEND', new Uint8Array(0));
  return new Blob(parts, { type: 'image/png' });
}

// The next frame as a PNG blob (see above).
async function capturePng(canvas = false) {
  if (!running) throw new Error('Nothing is running.');
  const frame = await new Promise((resolve, reject) => {
    if (canvas && !screenTransferred) {
      pendingCanvasCapture = resolve;
    } else {
      pendingCapture = resolve;
      Module._dolphin_web_request_capture();
      // Paused, no new frame would come: have the last one presented again.
      Module._dolphin_web_refresh_picture();
    }
    setTimeout(() => reject(new Error('No frame was rendered.')), 20000);
  });
  return encodePng(new Uint8Array(frame.buffer), frame.width, frame.height);
}

window.dolphinScreenshot = async (name = 'screenshot', canvas = false) =>
  uploadCapture(`${name}.png`, await capturePng(canvas));

// Uploads a file to the development server (serve.py saves it in captures/). Returns its path.
async function uploadCapture(fileName, blob) {
  const response = await fetch(`capture?name=${encodeURIComponent(fileName)}`, { method: 'POST', body: blob });
  if (!response.ok) throw new Error(`Upload failed: ${response.status}`);
  return (await response.json()).path;
}

// Saves a state to User/StateSaves/<name>.sav (persistent storage). Resolves to the file once
// Dolphin has written it.
async function saveStateFile(name) {
  if (!running) throw new Error('Nothing is running.');
  const root = await navigator.storage.getDirectory();
  // Not the file of an earlier save, which would be taken for this one's.
  await root.getDirectoryHandle('User').then((d) => d.getDirectoryHandle('StateSaves'))
    .then((d) => d.removeEntry(`${name}.sav`)).catch(() => {});
  Module.ccall('dolphin_web_save_state', null, ['string'], [`/opfs/User/StateSaves/${name}.sav`]);
  // The state is written in the background; wait until the file stops growing.
  let last = -1;
  for (let i = 0; i < 120; i++) {
    await new Promise((r) => setTimeout(r, 500));
    try {
      const dir = await (await root.getDirectoryHandle('User')).getDirectoryHandle('StateSaves');
      const file = await (await dir.getFileHandle(`${name}.sav`)).getFile();
      if (file.size > 0 && file.size === last) return file;
      last = file.size;
    } catch {
      // Not created yet.
    }
  }
  throw new Error('The state was not saved.');
}

// dolphinSaveState(name) saves a state (saveStateFile) and uploads a copy to the development
// server, e.g. to load it in the Node.js build with `--save_state`. Resolves to the uploaded path.
window.dolphinSaveState = async (name = 'state') =>
  uploadCapture(`${name}.sav`, await saveStateFile(name));

// ---- Remote control (development) ----------------------------------------------------------------
//
// With ?remote, the page polls the development server for commands, so tests can drive a browser
// that has no automation attached. serve.py queues them (POST /control) and collects the results.
// Only this fixed set of operations exists.

async function copyServerStateToStorage(name) {
  const response = await fetch(`captures/${encodeURIComponent(name)}.sav`);
  if (!response.ok) throw new Error(`captures/${name}.sav: ${response.status}`);
  const root = await navigator.storage.getDirectory();
  const dir = await (await root.getDirectoryHandle('User', { create: true }))
    .getDirectoryHandle('StateSaves', { create: true });
  const writable = await (await dir.getFileHandle(`${name}.sav`, { create: true })).createWritable();
  await response.body.pipeTo(writable);
}

const remoteCommands = {
  async status() {
    return { status: ui.status.textContent, title: ui.title.textContent, stats: ui.stats.textContent,
             running, ready: runtimeReady, visible: document.visibilityState,
             frames: presentedFrames, now: performance.now() / 1000, emulatedTime };
  },
  async log({ lines = 30 }) {
    return [...ui.log.children].slice(-lines).map((line) => line.textContent);
  },
  async importGame({ name }) {
    const dir = await gamesDirectory();
    const existing = await dir.getFileHandle(name).then((h) => h.getFile(), () => null);
    const head = await fetch(`library/${encodeURIComponent(name)}`, { method: 'HEAD' });
    if (existing && existing.size === Number(head.headers.get('Content-Length'))) return 'present';
    await importFromServer(name);
    return 'imported';
  },
  async importState({ name }) {
    await copyServerStateToStorage(name);
    return 'copied';
  },
  async boot({ game, state, threading, backend, extension, shaders }) {
    while (!runtimeReady) await new Promise((r) => setTimeout(r, 200));
    selectedGame = game;
    await refreshLibrary();
    if (selectedGame !== game) throw new Error(`${game} is not in the library.`);
    if (threading !== undefined) ui.threading.value = threading;
    if (extension !== undefined) ui.extension.value = extension;
    if (shaders !== undefined) ui.shaders.value = shaders;
    if (backend !== undefined) ui.backend.value = backend;
    boot(state ?? null);
    return 'started';
  },
  // Per-game settings that override Data/Sys/GameSettings, e.g. to try dual core in a game that
  // forces single core. Only User/GameSettings/<GAME ID>.ini can be written.
  async writeGameSettings({ id, text }) {
    if (!/^[A-Z0-9]{3,6}$/.test(id)) throw new Error(`Bad game ID ${id}`);
    const root = await navigator.storage.getDirectory();
    const dir = await (await root.getDirectoryHandle('User', { create: true }))
      .getDirectoryHandle('GameSettings', { create: true });
    const writable = await (await dir.getFileHandle(`${id}.ini`, { create: true })).createWritable();
    await writable.write(text);
    await writable.close();
    return 'written';
  },
  // Like the Stop button. Resolves when emulation has stopped, to the page's status line.
  async stop() {
    stop();
    for (let i = 0; running && i < 150; i++) await new Promise((r) => setTimeout(r, 200));
    if (running) throw new Error('Emulation did not stop.');
    return ui.status.textContent;
  },
  // Dolphin can only boot once per page load. The result is reported before reloading. `query`
  // replaces the URL's query string (it must keep "remote"), e.g. "remote&env=NAME=1".
  async reload({ query }) {
    if (query !== undefined && !new URLSearchParams(query).has('remote')) {
      throw new Error('The query must keep "remote".');
    }
    setTimeout(() => {
      if (query === undefined) location.reload();
      else location.search = query;
    }, 500);
    return 'reloading';
  },
  // The slowdown report (slowlog.js), as "Copy report" copies it.
  async slowReport() {
    return slowLog.report();
  },
  // Whether sound is playing: the audio context's state, how many frames the emulator has
  // written, the page has played and it played as silence for want of any, and the loudest sample of the last tenth of a second (0 to 1).
  async audio() {
    if (!audio) return { state: 'none' };
    return { state: audio.context.state, ...soundRing(), latency: audio.context.outputLatency };
  },
  // Sets "Limit to normal speed", like clicking it.
  async speedLimit({ on }) {
    ui.speedLimit.checked = !!on;
    ui.speedLimit.dispatchEvent(new Event('change'));
    return ui.speedLimit.checked;
  },
  async press({ key, ms = 150 }) {
    await window.dolphinPress(key, ms);
    return 'ok';
  },
  // Moves the pointer to x, y (-1 to 1 over the canvas) and, with `buttons` (0 left, 1 right,
  // 2 middle), holds them there for `ms`.
  async mouse({ x, y, buttons = [], ms = 150 }) {
    Module._dolphin_web_set_cursor(x, y);
    if (!buttons.length) return 'ok';
    await new Promise((resolve) => setTimeout(resolve, 100));
    for (const button of buttons) Module._dolphin_web_set_mouse_button(button, 1);
    await new Promise((resolve) => setTimeout(resolve, ms));
    for (const button of buttons) Module._dolphin_web_set_mouse_button(button, 0);
    return 'ok';
  },
  async screenshot({ name, canvas }) {
    return window.dolphinScreenshot(name, canvas);
  },
  async saveState({ name }) {
    return window.dolphinSaveState(name);
  },
  // Records a FIFO log of the next frames; fetch it with uploadDumps({ dir: 'Dump/Fifo' }).
  async recordFifo({ frames = 60, name = 'log' }) {
    Module.ccall('dolphin_web_record_fifo', null, ['string', 'number'], [`/opfs/User/Dump/Fifo/${name}.dff`, frames]);
    return 'ok';
  },
  // Uploads the frames Dolphin dumped to User/Dump/Frames (Movie.DumpFrames with
  // Graphics.Settings.DumpFramesAsImages) as captures/<prefix>-<file>, then deletes them, so the
  // next run starts with an empty folder. Resolves to the number of files.
  // `dir` is the folder under User, e.g. "Dump" for the shaders Dolphin failed to compile.
  async uploadDumps({ prefix = 'dump', dir: path = 'Dump/Frames' }) {
    let dir = await navigator.storage.getDirectory();
    try {
      for (const name of ['User', ...path.split('/')]) dir = await dir.getDirectoryHandle(name);
    } catch {
      return 0;
    }
    const names = [];
    for await (const [name, handle] of dir.entries()) if (handle.kind === 'file') names.push(name);
    names.sort();
    for (const name of names) {
      await uploadCapture(`${prefix}-${name}`, await (await dir.getFileHandle(name)).getFile());
      await dir.removeEntry(name);
    }
    return names.length;
  },
};

// ?remote=NAME listens on channel NAME only (commands posted with "channel": NAME), so several
// pages can be driven separately; plain ?remote is the default channel.
async function runRemoteControl() {
  const since = Date.now() / 1000;
  const channel = encodeURIComponent(new URLSearchParams(location.search).get('remote') ?? '');
  let after = -1;
  for (;;) {
    let commands = [];
    try {
      commands = await (await fetch(`control?after=${after}&since=${since}&channel=${channel}`)).json();
    } catch {
      // Server restarting; try again.
    }
    for (const { id, op, args } of commands) {
      after = id;
      let result;
      try {
        if (!Object.hasOwn(remoteCommands, op)) throw new Error(`Unknown command ${op}`);
        result = { ok: true, value: await remoteCommands[op](args ?? {}) };
      } catch (e) {
        result = { ok: false, error: String(e) };
      }
      await fetch(`control/result?id=${id}`, { method: 'POST', body: JSON.stringify(result) });
    }
    await new Promise((r) => setTimeout(r, 250));
  }
}

function checkSupport() {
  const missing = [];
  if (!crossOriginIsolated) missing.push('cross-origin isolation (serve the page with serve.py)');
  if (typeof SharedArrayBuffer === 'undefined') missing.push('SharedArrayBuffer');
  if (typeof OffscreenCanvas === 'undefined') missing.push('OffscreenCanvas');
  if (!navigator.storage?.getDirectory) missing.push('Origin Private File System');
  // The build uses JSPI (-sJSPI): the rendering thread suspends once per frame to show it.
  if (typeof WebAssembly.Suspending !== 'function')
    missing.push('WebAssembly JSPI (Chrome 137 or Firefox 153 or newer)');
  return missing;
}

(async () => {
  const missing = checkSupport();
  if (missing.length) {
    setStatus('Unsupported browser.');
    showNotice(`This page needs: ${missing.join(', ')}.`, true);
    return;
  }
  await navigator.storage.persist?.();
  await refreshLibrary();

  // Emulation threads are workers that load this script again when a game starts. Give them the copy
  // that this page has (and whose WebAssembly module it loads now): if the server got a new build
  // in the meantime, they would otherwise run the new script on the old module and crash.
  const source = await (await fetch('dolphin-emu-nogui.js')).blob();
  const script = document.createElement('script');
  script.src = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
  Module.mainScriptUrlOrBlob = script.src;
  Module.locateFile = (path) => new URL(path, location.href).href;
  script.onerror = () => showNotice('Could not load dolphin-emu-nogui.js.', true);
  document.body.append(script);

  if (new URLSearchParams(location.search).has('remote')) {
    log('Remote control on: polling the development server for commands.');
    runRemoteControl();
  }
})();
