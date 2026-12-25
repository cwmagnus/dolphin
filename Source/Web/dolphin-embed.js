// A host page's side of the embedding protocol (EMBEDDING.md): the player in an iframe, driven
// with promises. An ES module with no dependencies:
//
//   import { DolphinPlayer } from './dolphin-embed.js';
//   const player = new DolphinPlayer(iframe);   // iframe.src = '.../index.html?embed'
//   player.on('running', () => ...);
//   await player.ready();
//   await player.start({ game: { url: '/games/smg.rvz' }, settings: { speedLimit: true } });

export class DolphinPlayer {
  #frame;
  #origin;
  #next = 1;
  #pending = new Map();
  #listeners = new Map();
  #ready;

  // `origin` is the player page's origin (default: that of the iframe's src).
  constructor(iframe, { origin } = {}) {
    this.#frame = iframe;
    this.#origin = origin ?? new URL(iframe.src, location.href).origin;
    window.addEventListener('message', this.#onMessage);
    this.#ready = new Promise((resolve) => {
      // The player answers once its script runs, which may be before or after this: ask until it
      // does (messages sent before then are lost, so their promises stay pending).
      let answered = false;
      const done = (hello) => {
        if (answered) return;
        answered = true;
        clearInterval(timer);
        if (hello.ready) resolve(hello);
        else this.once('ready', () => resolve({ ...hello, ready: true }));
      };
      const ask = () => this.#send('hello').then(done, () => {});
      const timer = setInterval(ask, 250);
      ask();
    });
  }

  // Resolves when the emulator has loaded and start() can be called: { protocol, unsupported, ... }.
  // `unsupported` lists what the browser lacks (if anything, start() will fail).
  ready() {
    return this.#ready;
  }

  // Events: ready, progress { phase, loaded, total }, title { title }, running { gameId },
  // stalled { seconds, log }, stateLoaded { ok }, stats { fps, vps, speed }, paused, resumed,
  // input { key } or { button }, stopped { code }, error { message, phase?, log? }.
  on(event, listener) {
    if (!this.#listeners.has(event)) this.#listeners.set(event, new Set());
    this.#listeners.get(event).add(listener);
    return () => this.#listeners.get(event).delete(listener);
  }
  once(event, listener) {
    const off = this.on(event, (detail) => {
      off();
      listener(detail);
    });
    return off;
  }

  // { game: { url, name?, size? }, state?: ArrayBuffer, saves?: [{ path, data }], settings? }.
  // A player runs one game: load the iframe again for the next.
  start(options) {
    const transfer = [options.state, ...(options.saves ?? []).map((s) => s.data)]
      .filter((d) => d instanceof ArrayBuffer);
    return this.#send('start', options, transfer);
  }
  pause() { return this.#send('pause'); }
  resume() { return this.#send('resume'); }
  stop() { return this.#send('stop'); }
  async saveState() { return (await this.#send('saveState')).data; }
  // Resolves once the state is loaded, and rejects if it couldn't be. `data` is transferred.
  loadState(data) { return this.#send('loadState', { data }, [data]); }
  // Keys (KeyboardEvent.code) and controller buttons that the page wants instead of the game while
  // the frame has the focus: each press is an `input` event.
  setHostInput({ keys = [], buttons = [] }) { return this.#send('setHostInput', { keys, buttons }); }
  // The games kept in the player's storage: { games: [{ name, size, stored }], usage, quota }.
  listGames() { return this.#send('listGames'); }
  removeGame(name) { return this.#send('removeGame', { name }); }
  getSaves() { return this.#send('getSaves'); }
  setVolume(volume) { return this.#send('setVolume', { volume }); }
  setSpeedLimit(on) { return this.#send('setSpeedLimit', { on }); }
  async screenshot() { return new Blob([(await this.#send('screenshot')).data], { type: 'image/png' }); }

  dispose() {
    window.removeEventListener('message', this.#onMessage);
    for (const { reject } of this.#pending.values()) reject(new Error('The player was disposed.'));
    this.#pending.clear();
  }

  #send(command, args = {}, transfer = []) {
    const id = this.#next++;
    return new Promise((resolve, reject) => {
      this.#pending.set(id, { resolve, reject });
      this.#frame.contentWindow.postMessage({ target: 'dolphin', id, command, args }, this.#origin,
                                            transfer);
    });
  }

  #onMessage = (event) => {
    if (event.source !== this.#frame.contentWindow || event.origin !== this.#origin) return;
    const message = event.data;
    if (message?.source !== 'dolphin') return;
    if (message.reply) {
      const pending = this.#pending.get(message.id);
      if (!pending) return;
      this.#pending.delete(message.id);
      if (message.ok) pending.resolve(message.value);
      else pending.reject(new Error(message.error));
      return;
    }
    const { event: name, source, ...detail } = message;
    for (const listener of this.#listeners.get(name) ?? []) listener(detail);
  };
}
