// Embedding: with ?embed, the page is a player another page shows in a frame and drives with
// postMessage. The protocol is described in EMBEDDING.md. This script only adds to main.js (whose
// functions and state it uses) and does nothing without ?embed.

(() => {
  const params = new URLSearchParams(location.search);
  if (!params.has('embed')) return;
  document.documentElement.classList.add('embed');

  const PROTOCOL = 2;
  // ?host=ORIGIN (repeatable) lists the pages that may drive the player. Without it, the first
  // page that frames it and says hello does: fine when this page is served for one site only.
  const allowedHosts = params.getAll('host');
  let hostOrigin = null;
  let started = false;
  let announcedRunning = false;
  let stopping = false;
  let paused = false;

  function post(message, transfer = []) {
    if (hostOrigin === null || window.parent === window) return;
    window.parent.postMessage({ source: 'dolphin', ...message }, hostOrigin, transfer);
  }
  function emit(event, detail = {}) {
    post({ event, ...detail });
  }

  // ---- Events from main.js ----------------------------------------------------------------------

  const wrap = (name, after) => {
    const original = Module[name];
    Module[name] = (...args) => {
      const result = original?.(...args);
      after(...args);
      return result;
    };
  };
  wrap('onRuntimeInitialized', () => emit('ready', { protocol: PROTOCOL }));
  wrap('dolphinSetTitle', (title) => emit('title', { title }));
  // The game's first picture: only then has the game really started.
  wrap('dolphinFirstFrame', () => {
    announcedRunning = true;
    emit('running', { gameId: saveInfo()[0] });
  });
  // Dolphin's last complaints, for the host's log when a game doesn't start.
  const complaints = [];
  wrap('printErr', (text) => {
    complaints.push(String(text));
    if (complaints.length > 10) complaints.shift();
  });
  // A boot that neither shows a picture nor ends. Only told: the game may still be loading.
  const STALLED_AFTER = 30;
  function watchBoot() {
    let waited = 0;
    const timer = setInterval(() => {
      if (announcedRunning || !running) {
        clearInterval(timer);
      } else if (!document.hidden && ++waited === STALLED_AFTER) {  // Hidden, nothing is drawn.
        clearInterval(timer);
        emit('stalled', { seconds: waited, log: [...complaints] });
      }
    }, 1000);
  }
  let pendingLoad = null;
  wrap('dolphinStateLoaded', (ok) => {
    if (pendingLoad) pendingLoad(ok);
    else emit('stateLoaded', { ok });  // The one the game started from.
  });
  let lastStats = 0;
  wrap('dolphinSetStats', (vps, fps, speed) => {
    // At most twice a second, and not the old numbers while paused.
    if (paused) return;
    const now = performance.now();
    if (now - lastStats < 500) return;
    lastStats = now;
    emit('stats', { fps, vps, speed });
  });
  wrap('dolphinStopped', (code) => {
    if (!announcedRunning && !stopping) {
      emit('error', { phase: 'boot', message: 'The game could not be started: the file may be damaged, or not a game Dolphin can run.',
                      log: [...complaints] });
    }
    emit('stopped', { code });
  });
  wrap('onAbort', (what) =>
    emit('error', { phase: announcedRunning ? 'running' : 'boot', message: `Dolphin crashed: ${what}`,
                    log: [...complaints] }));
  wrap('dolphinContextLost', () =>
    emit('error', { message: 'The browser stopped the graphics for this page (WebGL context lost).' }));

  // The player's own files as they download (the page's fetches of them, made by Emscripten's
  // script). A copy of the response is counted: the original goes on to the browser's compiler,
  // which needs it to compile while it downloads and to keep the compiled code.
  const parts = new Map();
  const originalFetch = window.fetch;
  window.fetch = async (...args) => {
    const response = await originalFetch(...args);
    const file = /dolphin-emu-nogui\.(?:wasm|data)$/.exec(response.url)?.[0];
    if (file && response.ok && response.body && !runtimeReady) countDownload(file, response.clone());
    return response;
  };
  async function countDownload(file, response) {
    // Compressed, the length is that of the compressed file and says nothing about these bytes.
    const total = response.headers.has('Content-Encoding') ? 0 :
        Number(response.headers.get('Content-Length')) || 0;
    const part = { loaded: 0, total };
    parts.set(file, part);
    let last = 0;
    try {
      for (const reader = response.body.getReader();;) {
        const { done, value } = await reader.read();
        if (value) part.loaded += value.byteLength;
        const now = performance.now();
        if (!done && now - last < 100) continue;
        last = now;
        const all = [...parts.values()];
        emit('progress', { phase: 'player', loaded: all.reduce((n, p) => n + p.loaded, 0),
                           total: all.every((p) => p.total) ? all.reduce((n, p) => n + p.total, 0) : 0 });
        if (done) break;
      }
    } catch {
      // The download itself reports its failure.
    }
  }

  // ---- The host's keys and buttons ----------------------------------------------------------------

  // Keys (KeyboardEvent.code) and controller buttons the host wants while the frame has the focus,
  // e.g. to open its menu: it is told of each press, and the game doesn't get them.
  let hostKeys = new Set();
  const onHostKey = (event) => {
    if (!hostKeys.has(event.code)) return;
    event.preventDefault();
    event.stopImmediatePropagation();
    if (event.type === 'keydown' && !event.repeat) emit('input', { key: event.code });
  };
  window.addEventListener('keydown', onHostKey, true);
  window.addEventListener('keyup', onHostKey, true);
  hostPad.press = (button) => emit('input', { button });

  // ---- Storage helpers --------------------------------------------------------------------------

  // A directory under the OPFS root, e.g. ['User', 'StateSaves'].
  async function directory(names, create = false) {
    let dir = await navigator.storage.getDirectory();
    for (const name of names) dir = await dir.getDirectoryHandle(name, { create });
    return dir;
  }
  async function writeFile(names, fileName, data) {
    const dir = await directory(names, true);
    const writable = await (await dir.getFileHandle(fileName, { create: true })).createWritable();
    await writable.write(data);
    await writable.close();
  }
  // Paths the host may write game saves to, relative to Dolphin's User folder: a Wii title's data
  // or a GameCube memory card folder, never anything else.
  function checkSavePath(path) {
    const parts = path.split('/');
    const ok = parts.length >= 2 && parts.every((p) => p && p !== '.' && p !== '..') &&
        ((parts[0] === 'Wii' && parts[1] === 'title') || parts[0] === 'GC');
    if (!ok) throw new Error(`Not a save path: ${path}`);
    return parts;
  }

  // The running game's ID and the folder of its own save (dolphin_web_game_save_info).
  function saveInfo() {
    return Module.ccall('dolphin_web_game_save_info', 'string', [], []).split('\n');
  }

  // The game's own save (not save states): every file of its Wii title data, or its files on the
  // GameCube memory card in slot A. Paths are relative to the User folder.
  async function gameSaveFiles() {
    if (!running) throw new Error('Nothing is running.');
    const [gameId, folder] = saveInfo();
    const prefix = '/opfs/User/';
    if (!folder?.startsWith(prefix)) throw new Error(`Unexpected save folder ${folder}`);
    const base = folder.slice(prefix.length).split('/').filter(Boolean);
    let dir;
    try {
      dir = await directory(['User', ...base]);
    } catch {
      return { gameId, files: [] };  // Nothing saved yet.
    }
    const isWii = base[0] === 'Wii';
    const files = [];
    const walk = async (handle, path) => {
      for await (const [name, entry] of handle.entries()) {
        if (entry.kind === 'directory') {
          if (isWii) await walk(entry, [...path, name]);
          continue;
        }
        // On a GameCube card folder, only this game's files: <maker>-<game code>-<name>.gci.
        if (!isWii && !name.includes(`-${gameId.slice(0, 4)}-`)) continue;
        const data = await (await entry.getFile()).arrayBuffer();
        files.push({ path: [...base, ...path, name].join('/'), data });
      }
    };
    await walk(dir, []);
    return { gameId, files };
  }

  async function putSaveFiles(files) {
    for (const { path, data } of files) {
      const parts = checkSavePath(path);
      await writeFile(['User', ...parts.slice(0, -1)], parts.at(-1), data);
    }
  }

  // The game file in the player's storage: kept between starts under `name`, and fetched again
  // when its size changed (or isn't known and the server says another).
  async function ensureGame({ url, name, size }) {
    if (typeof url !== 'string') throw new Error('start: game.url is missing');
    name ??= decodeURIComponent(new URL(url, location.href).pathname.split('/').pop());
    if (!/^[^/\\]{1,200}$/.test(name)) throw new Error(`Bad game name ${name}`);
    const dir = await gamesDirectory();
    const existing = await dir.getFileHandle(name).then((h) => h.getFile(), () => null);
    if (existing && size === undefined) {
      const head = await fetch(url, { method: 'HEAD' }).catch(() => null);
      const length = Number(head?.headers.get('Content-Length'));
      if (head?.ok && length) size = length;
    }
    if (!existing || (size !== undefined && existing.size !== size)) {
      emit('progress', { phase: 'download', loaded: 0, total: size ?? 0 });
      const watch = setInterval(() => {
        emit('progress', { phase: 'download', loaded: ui.progress.value, total: ui.progress.max });
      }, 250);
      try {
        await importFromUrl(url, name);
      } finally {
        clearInterval(watch);
      }
    }
    return name;
  }

  const SETTINGS = {
    speedLimit: (v) => { ui.speedLimit.checked = !!v; },
    threading: (v) => { ui.threading.value = v ?? ''; },
    wiimoteExtension: (v) => { ui.extension.value = v === 'none' ? 'none' : ''; },
    shaders: (v) => { ui.shaders.value = v ?? 'uber'; },
    lateReadbacks: (v) => { ui.latePeeks.checked = !!v; },
    volume: (v) => { ui.volume.value = String(Math.max(0, Math.min(100, Number(v)))); },
    config: (v) => {
      if (!Array.isArray(v) || !v.every((c) => typeof c === 'string' && /^[\w.]+=.*$/.test(c)))
        throw new Error('settings.config must be strings like "Section.Key=Value"');
      extraBootConfig = v;
    },
  };

  async function waitFor(condition, ms, what) {
    for (const end = Date.now() + ms; !condition(); ) {
      if (Date.now() > end) throw new Error(`Timed out waiting for ${what}.`);
      await new Promise((r) => setTimeout(r, 100));
    }
  }

  // ---- Commands -----------------------------------------------------------------------------------

  const commands = {
    hello() {
      return { protocol: PROTOCOL, ready: runtimeReady, running, finished,
               unsupported: checkSupport() };
    },
    // { game: { url, name?, size? }, state?: ArrayBuffer, saves?: [{ path, data }],
    //   settings?: { speedLimit, threading, wiimoteExtension, shaders, lateReadbacks, volume, config } }
    async start({ game, state, saves, settings = {} }) {
      if (started) throw new Error('This player has run a game already: load the page again.');
      await waitFor(() => runtimeReady, 60000, 'the emulator to load');
      for (const key of Object.keys(settings))
        if (!Object.hasOwn(SETTINGS, key)) throw new Error(`Unknown setting ${key}`);
      const name = await ensureGame(game ?? {});
      // After the download, which ends with the page's library showing this game's own remembered
      // choices (threading, what is plugged into the Wii Remote).
      for (const [key, value] of Object.entries(settings)) SETTINGS[key](value);
      if (saves) await putSaveFiles(saves);
      let stateName = null;
      if (state) {
        stateName = 'embed-start';
        await writeFile(['User', 'StateSaves'], `${stateName}.sav`, state);
      }
      started = true;
      selectedGame = name;
      // The host has its own messages, and Dolphin's would be in screenshots.
      extraBootConfig = ['Dolphin.Interface.OnScreenDisplayMessages=False', ...extraBootConfig];
      boot(stateName);
      watchBoot();
      return 'starting';
    },
    pause() {
      if (!running) throw new Error('Nothing is running.');
      paused = true;
      Module._dolphin_web_set_paused(1);
      audio?.context.suspend();
      emit('paused');
      return 'paused';
    },
    resume() {
      if (!running) throw new Error('Nothing is running.');
      paused = false;
      Module._dolphin_web_set_paused(0);
      audio?.context.resume();
      emit('resumed');
      return 'resumed';
    },
    async stop() {
      if (!running) return 'stopped';
      stopping = true;
      // The first request asks a Wii game to shut down, as its power button does, so that it can
      // finish what it is saving: it has to run for that (without sound, if it was paused). A game
      // that doesn't answer is ended by the second.
      if (paused) Module._dolphin_web_set_paused(0);
      stop();
      await waitFor(() => !running, 4000, '').catch(() => Module._dolphin_web_request_shutdown());
      await waitFor(() => !running, 20000, 'the game to stop');
      return 'stopped';
    },
    // Resolves to { data: ArrayBuffer } (transferred).
    async saveState() {
      const file = await saveStateFile('embed');
      return { data: await file.arrayBuffer() };
    },
    // Resolves once the state is loaded; fails if Dolphin couldn't load it.
    async loadState({ data }) {
      if (!running || !announcedRunning) throw new Error('Nothing is running.');
      if (!(data instanceof ArrayBuffer)) throw new Error('loadState: data must be an ArrayBuffer');
      if (pendingLoad) throw new Error('Another state is being loaded.');
      let result = null;
      pendingLoad = (ok) => { result = ok; };
      try {
        await writeFile(['User', 'StateSaves'], 'embed-load.sav', data);
        Module.ccall('dolphin_web_load_state', null, ['string'], ['/opfs/User/StateSaves/embed-load.sav']);
        await waitFor(() => result !== null, 30000, 'the state to load');
      } finally {
        pendingLoad = null;
      }
      if (!result) throw new Error('The state could not be loaded: it may be damaged, or from another build of Dolphin.');
      return 'loaded';
    },
    // keys: KeyboardEvent.code names. buttons: indices of the standard gamepad layout, or lists of
    // indices held together. Replaces what was set before.
    setHostInput({ keys = [], buttons = [] }) {
      if (!Array.isArray(keys) || !keys.every((k) => typeof k === 'string'))
        throw new Error('setHostInput: keys must be KeyboardEvent.code names');
      if (!Array.isArray(buttons) || !buttons.every((b) => [b].flat().length &&
          [b].flat().every((i) => Number.isInteger(i) && i >= 0)))
        throw new Error('setHostInput: buttons must be button indices, or lists of them');
      hostKeys = new Set(keys);
      hostPad.buttons = buttons;
      hostPad.held.clear();
      return 'set';
    },
    // The games kept in the player's storage, and how much of what the browser allows is used.
    async listGames() {
      const games = [];
      for await (const [name, entry] of (await gamesDirectory()).entries()) {
        if (entry.kind !== 'file') continue;
        const { size, lastModified } = await entry.getFile();
        games.push({ name, size, stored: lastModified });
      }
      const { usage = 0, quota = 0 } = await navigator.storage.estimate();
      return { games, usage, quota };
    },
    async removeGame({ name }) {
      if (running && name === selectedGame) throw new Error(`${name} is being played.`);
      const dir = await gamesDirectory();
      if (!await dir.getFileHandle(name).catch(() => null)) return false;
      await dir.removeEntry(name);
      return true;
    },
    // Resolves to { gameId, files: [{ path, data }] }; give `files` back to start() as `saves`.
    getSaves() {
      return gameSaveFiles();
    },
    setVolume({ volume }) {
      SETTINGS.volume(volume);
      ui.volume.dispatchEvent(new Event('input'));
      return Number(ui.volume.value);
    },
    setSpeedLimit({ on }) {
      ui.speedLimit.checked = !!on;
      ui.speedLimit.dispatchEvent(new Event('change'));
      return ui.speedLimit.checked;
    },
    // Resolves to { data: ArrayBuffer } of a PNG of the next frame.
    async screenshot() {
      return { data: await (await capturePng()).arrayBuffer() };
    },
  };

  window.addEventListener('message', async (event) => {
    const message = event.data;
    if (event.source !== window.parent || message?.target !== 'dolphin') return;
    if (hostOrigin === null) {
      if (allowedHosts.length && !allowedHosts.includes(event.origin)) return;
      if (message.command !== 'hello') return;
      hostOrigin = event.origin;
    } else if (event.origin !== hostOrigin) {
      return;
    }
    const { id, command, args } = message;
    let reply;
    try {
      if (!Object.hasOwn(commands, command)) throw new Error(`Unknown command ${command}`);
      reply = { id, ok: true, value: await commands[command](args ?? {}) };
    } catch (e) {
      reply = { id, ok: false, error: String(e?.message ?? e) };
    }
    const data = reply.value?.data;
    const transfer = data instanceof ArrayBuffer ? [data] :
        (reply.value?.files ?? []).map((f) => f.data).filter((d) => d instanceof ArrayBuffer);
    post({ reply: true, ...reply }, transfer);
  });
})();
