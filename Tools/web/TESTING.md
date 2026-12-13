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
| Copying builds | `web-deploy.sh` | |
| Everything, every night | `dell/nightly.mjs` (scheduled task DolphinNightly, 03:00) | the Dell |

Node is for correctness only: Node 20 on the Dell ignores branch hints, so its speed doesn't
match Chrome's.

## Setup

`Tools/web/test.local.env` (not in git) names the test machine: `DOLPHIN_DELL=user@host` and
`DOLPHIN_DELL_KEY=path/to/key`; the other variables are in testlib.sh. On the test machine,
`C:\dev\web` holds `serve.mjs`, `page.cmd`, `run-node.ps1`, `nightly.mjs`, `nightly.cmd` and
`fifo_compare.mjs` from here, the sites `site`, `site2`, `site3`, the FIFO logs and game images
in `library`, deployed builds in `builds\NAME`, and the nightly reports in `nightly`. The
scheduled tasks DolphinWeb, DolphinWeb2 and DolphinWeb3 run `dellweb*.cmd`, which call
`page.cmd 1|2|3`. The Node build lives in `C:\dev\dolphin\build\wasm-node-release\Binaries`, and
the selftest programs, `selftest_expected.txt`, `mkwii-usa.rvz` and save states in
`C:\dev\dolphin\wasm-tests`.

## Examples

    Tools/web/web-deploy.sh --build --as new          # build, copy as builds/new
    Tools/web/web-speed.sh base new 'new:&env=DOLPHIN_JITWASM_NO_RAS=1'
    Tools/web/web-fifo.sh --deploy --baseline build/wasm-tests/fifo/runs/LAST/table.txt --all
    Tools/web/web-verify.sh --deploy --seconds 1800

The software renderer's frames (the FIFO references) are in `build/wasm-tests/fifo/sw`
(`web-fifo.sh --backend SW --all` refreshes them; the nightly run keeps its own copy in
`C:\dev\web\nightly\sw`).
