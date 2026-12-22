// Embedding: with ?embed, the page is a player another page shows in a frame and drives with
// postMessage. The protocol is described in EMBEDDING.md. This script only adds to main.js (whose
// functions and state it uses) and does nothing without ?embed.

(() => {
  const params = new URLSearchParams(location.search);
  if (!params.has('embed')) return;
  document.documentElement.classList.add('embed');

  const PROTOCOL = 1;
  // ?host=ORIGIN (repeatable) lists the pages that may drive the player. Without it, the first
  // page that frames it and says hello does: fine when this page is served for one site only.
  const allowedHosts = params.getAll('host');
  let hostOrigin = null;
  let started = false;
  let announcedRunning = false;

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
  wrap('dolphinSetTitle', (title) => {
    emit('title', { title });
    if (!announcedRunning) {
      announcedRunning = true;
      emit('running', { gameId: saveInfo()[0] });
    }
  });
  let lastStats = 0;
  wrap('dolphinSetStats', (vps, fps, speed) => {
    // At most twice a second.
    const now = performance.now();
    if (now - lastStats < 500) return;
    lastStats = now;
    emit('stats', { fps, vps, speed });
  });
  wrap('dolphinStopped', (code) => emit('stopped', { code }));
  wrap('onAbort', (what) => emit('error', { message: `Dolphin crashed: ${what}` }));
  wrap('dolphinContextLost', () =>
    emit('error', { message: 'The browser stopped the graphics for this page (WebGL context lost).' }));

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
      for (const [key, value] of Object.entries(settings)) {
        if (!Object.hasOwn(SETTINGS, key)) throw new Error(`Unknown setting ${key}`);
        SETTINGS[key](value);
      }
      const name = await ensureGame(game ?? {});
      if (saves) await putSaveFiles(saves);
      let stateName = null;
      if (state) {
        stateName = 'embed-start';
        await writeFile(['User', 'StateSaves'], `${stateName}.sav`, state);
      }
      started = true;
      selectedGame = name;
      boot(stateName);
      return 'starting';
    },
    pause() {
      if (!running) throw new Error('Nothing is running.');
      Module._dolphin_web_set_paused(1);
      audio?.context.suspend();
      emit('paused');
      return 'paused';
    },
    resume() {
      if (!running) throw new Error('Nothing is running.');
      Module._dolphin_web_set_paused(0);
      audio?.context.resume();
      emit('resumed');
      return 'resumed';
    },
    async stop() {
      if (!running) return 'stopped';
      stop();
      await waitFor(() => !running, 30000, 'the game to stop');
      return 'stopped';
    },
    // Resolves to { data: ArrayBuffer } (transferred).
    async saveState() {
      const file = await saveStateFile('embed');
      return { data: await file.arrayBuffer() };
    },
    async loadState({ data }) {
      if (!running) throw new Error('Nothing is running.');
      if (!(data instanceof ArrayBuffer)) throw new Error('loadState: data must be an ArrayBuffer');
      await writeFile(['User', 'StateSaves'], 'embed-load.sav', data);
      Module.ccall('dolphin_web_load_state', null, ['string'], ['/opfs/User/StateSaves/embed-load.sav']);
      return 'loading';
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
