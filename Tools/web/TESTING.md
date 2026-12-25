# Testing the web build

All benchmarks and tests run on the test machine (the Dell), not on the build machine. One entry
point per kind of test; each deploys, runs, compares and reports. Experimental changes sit behind
switches (SWITCHES.md), so one build covers both sides of an A/B.

| What | Script | Where it runs |
|---|---|---|
| CPU core agreement | `run_tests.sh --selftest` (with `DOLPHIN_REMOTE=...`) | Node on the Dell |
| JIT against the Interpreter | `web-verify.sh` | Node on the Dell |
| Rendering (FIFO-CI logs) | `web-fifo.sh` | Chrome pages 2 and 3 |
| Speed | `web-speed.sh` | Chrome page 1, pages 2 and 3 closed |
| Where two variants first differ | `web-bisect.sh` | Node on the Dell, deterministic |
| Where memory goes | `web-memory.sh` (Node), `web-page-memory.sh` (Chrome's renderer) | the Dell |
| Copying builds | `web-deploy.sh` | |
| Everything, before a push | `web-full.sh` (runs `dell/nightly.mjs`) | the Dell |

Node is for correctness only: its speed doesn't match Chrome's. The Dell has Node 24 (since
2026-12-13). Node 20 never freed a WebAssembly module that imported a function table
(`dell/wasm-release-test.mjs` shows it in 20 s), so its memory numbers for this build meant
nothing.

Memory tests: a small JIT cache (`DOLPHIN_JITWASM_CACHE_MB=32` or 64) makes the JIT discard code
all the time, so whether discarded code is given back shows within a minute. Both scripts stop a
variant that passes their `--limit`: a few leaking runs at once use up the machine's memory, and
everything on it then takes ten times as long.

## While iterating: the quick checks

Use these after every change. Before pushing a change to the JIT or to rendering, run
`web-full.sh` (about an hour, nothing else on the Dell meanwhile). It used to run every night at
03:00, whether anything had changed or not, and closed the page of whatever test was going.

| Question | Command | Time |
|---|---|---|
| Does the game still do exactly the same? | `web-quick.sh` (Node build) | 80 s |
| Is it faster or slower by 3% or more? | `web-speed.sh --quick old new` (web build) | 40 s a variant |
| Do the pictures of one feature still match? | `web-fifo.sh --feature NAME` | 1 - 10 min |

`web-quick.sh` runs the selftest (56 runs) and three deterministic 5-second pieces of a Mario
Kart Wii race at the same time, and compares every timeslice of those with the traces kept by the
last `web-quick.sh --bless`. A change that isn't meant to change what the game does must leave
them the same; where one differs, `web-bisect.sh` shows the registers. `--env 'NAME=1'` checks a
switch without a rebuild. A JIT change only needs the Node build for this (`build.ps1 -Node`).

`web-speed.sh --quick` measures while the game is still warming up, so its numbers are lower than
the full run's (about 150% where that says 174%): compare variants with each other, not with
earlier results. It showed the return-address stack's 3.5% in one run.

## Setup

`Tools/web/test.local.env` (not in git) names the test machine: `DOLPHIN_DELL=user@host` and
`DOLPHIN_DELL_KEY=path/to/key`; the other variables are in testlib.sh. On the test machine,
`C:\dev\web` holds `serve.mjs`, `page.cmd`, `run-node.ps1`, `nightly.mjs`, `nightly.cmd` and
`fifo_compare.mjs` from here, the sites `site`, `site2`, `site3`, the FIFO logs and game images
in `library`, deployed builds in `builds\NAME`, and the full runs' reports in `nightly`. The
scheduled tasks DolphinWeb, DolphinWeb2 and DolphinWeb3 run `dellweb*.cmd`, which call
`page.cmd 1|2|3`. The Node build lives in `C:\dev\dolphin\build\wasm-node-release\Binaries`, and
the selftest programs, `selftest_expected.txt`, `mkwii-usa.rvz` and save states in
`C:\dev\dolphin\wasm-tests`.

## Save states

Mario Kart Wii states for quick checks, in the Dell's `C:\dev\web\library` (pages) and
`C:\dev\dolphin\wasm-tests` (Node): `mkw_menu` (the Single Player menu), `mkw_vehicles` (the
vehicle screen, where the kart previews are missing), `mkw_race_start` (Luigi Circuit at the
start line, all twelve karts on screen), `mkw_race_mid` (45 s into that race) and `mkw_race`
(a race state made earlier in Node). The ones made on a page were saved with remote-control
`saveState` and are in that page's `captures` folder too. States don't keep EFB copies made to
textures (the minimap outline is missing until the game makes it again).

Gameplay states of other games, for speed in more than one game (`web-speed.sh --game G --state
S`), all saved on page 1 and in the library: `simpsons_play` (simpsons.rvz; a game that waits a
lot, see FOLLOWUPS section 22), `ws_tennis` (wiisports.rvz), `smg_play` (smg.rvz, the castle
courtyard of a new file), `nsmbw_play` (nsmbw.rvz, World 1-1), `brawl_fight` (brawl.rvz, Link
against a CPU on Battlefield, 1:50 left), `xeno_field` (xeno.rvz, the first battlefield),
`strikers_match` (strikers.rvz) and `mp9_minigame` (mp9.rvz; ends after about a minute). The
library also has these games without states yet: wsr, accf, goldeneye and otherm.
DKCR needs more than the page's keys to start its first level. Wii states can be over 64 MiB,
which is why serve.mjs takes uploads up to 256 MiB.

## Choosing FIFO logs

`fifo_features.txt` maps features to the FIFO logs that use them (efb-copy, efb-copy-to-ram,
efb-format-change, line-point-expand, logic-op-copy, palette-conversion, vertex-depth-range,
zcomploc-two-pass), recorded by `web-fifo.sh --all --record-features` with
$DOLPHIN_WEB_FEATURE_LOG. A change to one of them only needs `web-fifo.sh --feature NAME`. Each
log always plays on the same page, so its shaders are in that page's caches next time.

## Deterministic runs

`web-bisect.sh` runs two variants in Node with single core, a fixed real-time clock, no emulated
Wii Remote, `$DOLPHIN_JITWASM_DETERMINISTIC` (blocks compile at the same points every run) and
input on emulated time (`$DOLPHIN_INPUT_EMULATED`), and compares traces of every timeslice
(`$DOLPHIN_TRACE`). Two runs of the same variant agree; so do runs with and without a JIT feature
that mustn't change behaviour (e.g. `--b DOLPHIN_JITWASM_NO_RAS=1`). Where they differ, it shows
the timeslice and both sides' registers there.

## Examples

    Tools/web/web-deploy.sh --build --as new          # build, copy as builds/new
    Tools/web/web-speed.sh base new 'new:&env=DOLPHIN_JITWASM_NO_RAS=1'
    Tools/web/web-fifo.sh --deploy --baseline build/wasm-tests/fifo/runs/LAST/table.txt --all
    Tools/web/web-verify.sh --deploy --seconds 1800 --state mkw_race_start.sav
    Tools/web/web-fifo.sh --deploy --feature logic-op-copy --baseline .../table.txt
    Tools/web/web-bisect.sh --deploy --emulated 20 --a '' --b 'DOLPHIN_JITWASM_NO_LINK=1'

To make a FIFO log of a game on a page: `page_ctl N recordFifo '{"frames":240,"name":"x"}'`, play, then
`page_ctl N uploadDumps '{"prefix":"rec","dir":"Dump/Fifo"}'` puts `rec-x.dff` in the site's
captures; copy it to the library for `web-fifo.sh`. A log replays drawing only, in single core: it
can't show faults that come from the timing between the CPU and GPU threads.

The software renderer's frames (the FIFO references) are in `build/wasm-tests/fifo/sw`
(`web-fifo.sh --backend SW --all` refreshes them; the full run keeps its own copy in
`C:\dev\web\nightly\sw`).
