# Embedding the Dolphin player

The web build's page (`index.html`) is also a player another page can show in an iframe and drive
with `postMessage`: `index.html?embed` shows only the game's picture, filling the frame, and takes
commands from the page that frames it. `dolphin-embed.js` is that page's side, an ES module with no
dependencies; `embed-example.html` uses it (and with `?auto=GAME` tests the whole protocol against
the development server's library).

## What the host has to provide

- **The build's files**, served from one folder: `index.html`, `main.js`, `embed.js`, `slowlog.js`,
  `audio-worklet.js`, `jit-warmup-worker.js`, `dolphin-emu-nogui.js`, `.wasm` and `.data` (about
  14 MB in all; the `.wasm` and `.data` compress well).
- **Cross-origin isolation** on both pages: `Cross-Origin-Opener-Policy: same-origin` and
  `Cross-Origin-Embedder-Policy: require-corp` (the player's threads need SharedArrayBuffer). If
  the player is on another origin than the host, its responses also need
  `Cross-Origin-Resource-Policy: cross-origin`, and the iframe `allow="cross-origin-isolated"`.
- **A browser with WebAssembly JSPI**: Chrome 137 or newer, Firefox 153 or newer. Not Safari yet.
  `ready()` reports what a browser lacks in `unsupported`.
- The iframe's `allow="gamepad; autoplay; fullscreen"`: controllers, sound without a click in the
  frame first, and fullscreen.
- **Games over HTTP**: the player fetches the game file once and keeps it in its origin's private
  file system (OPFS), so later starts don't download it again (a different size fetches it again).
  Discs are GameCube and Wii images Dolphin reads (`.iso`, `.rvz`, `.gcz`, `.wbfs`, `.ciso`); the
  file isn't loaded into memory, so multi-GB images are fine. Requests are plain `fetch(url)` with
  the frame's cookies: a URL on the player's origin, or one that allows CORS.

One player runs one game: Dolphin can't start twice in one page, so the host loads the iframe again
for the next game (or after `stop`).

## Use

```js
import { DolphinPlayer } from './dolphin-embed.js';

const iframe = document.querySelector('iframe');   // src: '/dolphin/index.html?embed'
const player = new DolphinPlayer(iframe);
player.on('running', ({ gameId }) => console.log('playing', gameId));
player.on('error', ({ message }) => console.error(message));

const { unsupported } = await player.ready();
if (unsupported.length) throw new Error(`This browser lacks ${unsupported.join(', ')}`);
await player.start({
  game: { url: '/roms/smg.rvz' },
  saves: previous?.files,       // the game's own save, from getSaves() last time
  state: savedState,            // optional: an ArrayBuffer from saveState()
  settings: { speedLimit: true, volume: 80 },
});
// later
const state = await player.saveState();           // ArrayBuffer
const { gameId, files } = await player.getSaves();  // keep for the next start()
await player.stop();
```

`?host=ORIGIN` (repeatable) on the player's URL restricts which pages may drive it. Without it, the
first page that frames it and says hello does, which is fine when the player's origin serves one
site only.

## Messages

Under the module, each command is `{ target: 'dolphin', id, command, args }` sent to the iframe,
answered by `{ source: 'dolphin', reply: true, id, ok, value | error }`. Events are
`{ source: 'dolphin', event, ...detail }`. The first command must be `hello`; until it is answered
the player's script may not have run yet, so the module repeats it.

| Command | Arguments | Answer |
|---|---|---|
| `hello` | | `{ protocol, ready, running, finished, unsupported }` |
| `start` | `{ game: { url, name?, size? }, state?, saves?, settings? }` | `'starting'` (watch for `running` or `error`) |
| `pause`, `resume` | | `'paused'`, `'resumed'` |
| `stop` | | `'stopped'` once Dolphin has shut down. A Wii game is asked to first, as by its power button (a paused one runs on for that, silently), and ended after 4 s if it doesn't answer |
| `saveState` | | `{ data: ArrayBuffer }`, a Dolphin state of this build |
| `loadState` | `{ data: ArrayBuffer }` | `'loaded'`, or an error if Dolphin couldn't load it (damaged, or from another build). Paused, the picture stays the old one until the game goes on |
| `getSaves` | | `{ gameId, files: [{ path, data }] }` |
| `setVolume` | `{ volume }` (0 - 100) | the volume |
| `setSpeedLimit` | `{ on }` | whether it's on |
| `screenshot` | | `{ data: ArrayBuffer }`, a PNG of the next frame, or of the last one while paused |
| `setHostInput` | `{ keys, buttons }` | `'set'`: see Input |
| `listGames` | | `{ games: [{ name, size, stored }], usage, quota }`: the games kept in the player's storage (`stored`: when, in ms), and the bytes used and allowed for its origin |
| `removeGame` | `{ name }` | whether there was one; an error for the game being played |

`game.name` is the name the file is kept under (default: the URL's last part), `game.size` its
size in bytes, if known (otherwise a HEAD request asks).

`settings`: `speedLimit` (true: the game's own speed; false: as fast as the computer can),
`threading` (`''` the game's default, `'dual'`, `'deterministic'` or `'single'`), `wiimoteExtension`
(`'nunchuk'` or `'none'`), `shaders` (`'uber'`, `''` or `'skip'`; see the page's "New shaders"),
`lateReadbacks` (the page's "Read the picture a frame late"), `volume`, and `config`: more Dolphin
settings as `"System.Section.Key=Value"` strings, e.g. `"Graphics.Settings.InternalResolution=2"`
(Dolphin's `--config`).

| Event | Detail |
|---|---|
| `ready` | `{ protocol }`: the emulator has loaded |
| `progress` | `{ phase, loaded, total }` in bytes: phase `'player'` while the player's own files are fetched (before `ready`), `'download'` while the game is. `total` is 0 when it isn't known: for the player's files, when the server sends them compressed |
| `title` | `{ title }`: Dolphin's window title |
| `running` | `{ gameId }`: the game shows its first picture (e.g. `RMGE01`) |
| `stalled` | `{ seconds, log }`: 30 s after the start, still no picture. The game may be slow or stuck; it goes on, and `running` may still come |
| `stateLoaded` | `{ ok }`: whether the state given to `start` was loaded; if not, the game starts from the beginning |
| `input` | `{ key }` or `{ button }`: see Input |
| `stats` | `{ fps, vps, speed }`, every few seconds, not while paused |
| `paused`, `resumed` | |
| `stopped` | `{ code }` |
| `error` | `{ message, phase?, log? }`: the game is over; load the iframe again. Phase `'boot'`: it couldn't be started (`stopped` follows). Otherwise Dolphin crashed, or the graphics were lost. `log` has Dolphin's last messages |

### The game's own save

`getSaves()` returns the running game's own save, not its save states: on the Wii every file of its
title's data (`Wii/title/00010000/<title>/data/...`), on the GameCube its files on the memory card
in slot A (`GC/<region>/Card A/<maker>-<code>-<name>.gci`). Paths are relative to Dolphin's User
folder. Give the same list back to `start()` as `saves`, before the game boots, to continue on
another computer; the player only writes paths under `Wii/title/` and `GC/`. Within one browser
the player's storage also keeps them between starts.

Dolphin's own on-screen messages are off in the player; the `config` setting
`Dolphin.Interface.OnScreenDisplayMessages=True` brings them back. The protocol's version is in
`hello`'s and `ready`'s `protocol`: 2 since `setHostInput`, `listGames`, `removeGame`, `stalled`,
`stateLoaded` and `input`; before that, `loadState` answered at once and `running` came before the
first picture.

## Input

The keyboard and mouse work while the frame has the focus (`iframe.focus()`): see the page's
Controls list for the keys. The pointer is the Wii Remote's.

Game controllers work through the browser's Gamepad API (the iframe needs `allow="gamepad"`): the
first one with the standard layout (Xbox, PlayStation and most others) plays player 1, with analog
sticks (the triggers press fully, not part way). On GameCube games the buttons go by position (south
A, west B, east X, north Y), a shoulder is Z and the triggers L and R. On Wii games: south A, the
right trigger or east B, west 1, north 2, back and start minus and plus, the home button Home, the
left stick the Nunchuk's, the left shoulder C, the left trigger Z, a click of the right stick
shakes, and the right stick moves the pointer. Browsers only report a controller after one of its
buttons has been pressed with the page in front.

A key pressed while the frame has the focus never reaches the host page. `setHostInput` names the
ones the host wants, e.g. to open its menu: `keys` by `KeyboardEvent.code` (`'Escape'`), `buttons` by
index in the standard gamepad layout (16 is home), or as a list of indices held together (`[8, 9]`,
back and start). Each press is an `input` event, also while the game is paused. The game doesn't get
these keys and buttons; the buttons of a list it still gets one by one.
