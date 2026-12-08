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
  progress: $('progress'), backend: $('backend'), dualCore: $('dual-core'), log: $('log'), boot: $('boot'), stop: $('stop'),
  title: $('title'), stats: $('stats'), screen: $('screen'), notice: $('notice'),
};

const GAMES_DIR = 'Games';
const LOG_TYPES = ['BOOT', 'COMMON', 'CORE', 'DIO', 'MI', 'OSREPORT', 'OSREPORT_HLE', 'Video', 'VI'];
let runtimeReady = false;
let running = false;
let finished = false;
let selectedGame = null;

// ---- Logging --------------------------------------------------------------------------------

const MAX_LOG_LINES = 400;
function log(text, isError = false) {
  const line = document.createElement('div');
  // Dolphin's console logger may add ANSI color codes.
  line.textContent = text.replace(/\x1b\[[0-9;]*m/g, '');
  if (isError) line.className = 'err';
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

async function importGame(file) {
  ui.importButton.disabled = true;
  ui.progress.hidden = false;
  ui.progress.value = 0;
  ui.progress.max = file.size;
  setStatus(`Importing ${file.name}…`);
  try {
    const dir = await gamesDirectory();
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
  } catch (e) {
    setStatus('Import failed.');
    log(`Import failed: ${e}`, true);
  } finally {
    ui.progress.hidden = true;
    await refreshLibrary();
  }
}

// ---- Display ---------------------------------------------------------------------------------

const screenContext = ui.screen.getContext('bitmaprenderer');

function updateDisplaySize() {
  const rect = ui.screen.getBoundingClientRect();
  const width = Math.max(1, Math.round(rect.width * devicePixelRatio));
  const height = Math.max(1, Math.round(rect.height * devicePixelRatio));
  ui.screen.width = width;
  ui.screen.height = height;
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
  ui.dualCore.disabled = running || finished;
}

function boot() {
  if (!selectedGame || running) return;
  running = true;
  updateButtons();

  ui.notice.hidden = true;
  ui.screen.hidden = false;
  updateDisplaySize();

  const args = [
    '--platform', 'web',
    '--user', '/opfs/User',
    '--video_backend', ui.backend.value,
    // Dual core runs GPU emulation on its own thread, which also owns the WebGL context.
    '--config', `Dolphin.Core.CPUThread=${ui.dualCore.checked ? 'True' : 'False'}`,
    // Show Dolphin's log for the main subsystems in the page's log panel.
    ...LOG_TYPES.flatMap((type) => ['--config', `Logger.Logs.${type}=True`]),
    // Extra settings for testing, e.g. ?config=Graphics.Hacks.XFBToTextureEnable=False
    ...new URLSearchParams(location.search).getAll('config').flatMap((c) => ['--config', c]),
    '--exec', `/opfs/${GAMES_DIR}/${selectedGame}`,
  ];
  log(`Starting ${selectedGame} (${ui.backend.value})`);
  setStatus('Running');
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
  ui.title.textContent = '';
  ui.stats.textContent = '';
  setStatus(`Stopped (exit code ${code}).`);
  showNotice('Emulation stopped. Reload the page to start another game.');
  updateButtons();
}

var Module = {
  print: (text) => log(text),
  printErr: (text) => log(text, true),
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
  dolphinPresentFrame: (bitmap) => {
    if (ui.screen.hidden) bitmap.close();
    else screenContext.transferFromImageBitmap(bitmap);
    Module._dolphin_web_frame_presented();
  },
  dolphinSetTitle: (title) => {
    ui.title.textContent = title;
    document.title = `${title} — Dolphin`;
  },
  dolphinSetStats: (vps, fps, speed) => {
    ui.stats.textContent = `${fps.toFixed(0)} FPS · ${vps.toFixed(0)} VPS · ${(speed * 100).toFixed(0)}%`;
  },
};

// ---- Startup ---------------------------------------------------------------------------------

ui.importButton.addEventListener('click', () => ui.file.click());
ui.file.addEventListener('change', () => {
  const file = ui.file.files[0];
  ui.file.value = '';
  if (file) importGame(file);
});
ui.boot.addEventListener('click', boot);
ui.stop.addEventListener('click', stop);

function checkSupport() {
  const missing = [];
  if (!crossOriginIsolated) missing.push('cross-origin isolation (serve the page with serve.py)');
  if (typeof SharedArrayBuffer === 'undefined') missing.push('SharedArrayBuffer');
  if (typeof OffscreenCanvas === 'undefined') missing.push('OffscreenCanvas');
  if (!navigator.storage?.getDirectory) missing.push('Origin Private File System');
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

  const script = document.createElement('script');
  script.src = 'dolphin-emu-nogui.js';
  script.onerror = () => showNotice('Could not load dolphin-emu-nogui.js.', true);
  document.body.append(script);
})();
