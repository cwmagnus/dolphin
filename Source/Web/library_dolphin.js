// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Emscripten JS library for the browser build (linked with --js-library).
//
// The WebGL context (Common/GL/GLInterface/WebGL.cpp) lives on Dolphin's rendering thread, which
// is a Web Worker that never returns to its event loop. So instead of rendering to a canvas that
// the browser presents on its own, it renders into an OffscreenCanvas created on that worker, and
// each Swap() turns the frame into an ImageBitmap that is posted to the page. The page draws it
// into the visible canvas with Module.dolphinPresentFrame (see Source/Web/main.js).

addToLibrary({
  dolphin_webgl_create_canvas__deps: ['$GL'],
  dolphin_webgl_create_canvas: (id, width, height) => {
    id = UTF8ToString(id);
    GL.offscreenCanvases ??= {};
    // Registering it here lets emscripten_webgl_create_context('#' + id) find it.
    GL.offscreenCanvases[id] = { offscreenCanvas: new OffscreenCanvas(width, height), id };
  },

  dolphin_webgl_destroy_canvas__deps: ['$GL'],
  dolphin_webgl_destroy_canvas: (id) => {
    if (GL.offscreenCanvases) delete GL.offscreenCanvases[UTF8ToString(id)];
  },

  dolphin_webgl_resize_canvas__deps: ['$GL'],
  dolphin_webgl_resize_canvas: (id, width, height) => {
    const info = GL.offscreenCanvases?.[UTF8ToString(id)];
    if (!info) return;
    info.offscreenCanvas.width = width;
    info.offscreenCanvas.height = height;
  },

  dolphin_webgl_present__deps: ['$GL', '$CMD_CALL_HANDLER', 'dolphin_web_frame_presented'],
  dolphin_webgl_present: (id) => {
    const info = GL.offscreenCanvases?.[UTF8ToString(id)];
    if (!info) {
      _dolphin_web_frame_presented();
      return;
    }
    // Takes the drawing buffer (like a swap); the next frame starts from a cleared buffer.
    const bitmap = info.offscreenCanvas.transferToImageBitmap();
    if (ENVIRONMENT_IS_PTHREAD) {
      // Runs Module.dolphinPresentFrame(bitmap) on the page's main thread.
      postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinPresentFrame', args: [bitmap] },
                  [bitmap]);
    } else if (Module['dolphinPresentFrame']) {
      Module['dolphinPresentFrame'](bitmap);
    } else {
      bitmap.close();
      _dolphin_web_frame_presented();
    }
  },
});
