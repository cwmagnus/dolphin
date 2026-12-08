// Pre-js for the Node.js test build of dolphin-emu-nogui.
// Mounts a host directory at /host so files can be passed on the command line, e.g.
// `node dolphin-emu-nogui.js -p headless -v Null -e /host/game.dol`. The directory is
// $DOLPHIN_HOST_DIR if set, otherwise the current working directory.
Module['preRun'] = Module['preRun'] || [];
Module['preRun'].push(function () {
  FS.mkdir('/host');
  FS.mount(NODEFS, { root: process.env.DOLPHIN_HOST_DIR || process.cwd() }, '/host');
});
