// Pre-js for the Node.js test build of dolphin-emu-nogui.
// Mounts the host's current working directory at /host so files can be passed on the command line,
// e.g. `node dolphin-emu-nogui.js -p headless -v Null -e /host/game.dol`.
Module['preRun'] = Module['preRun'] || [];
Module['preRun'].push(function () {
  FS.mkdir('/host');
  FS.mount(NODEFS, { root: process.cwd() }, '/host');
});
