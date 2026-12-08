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
  // ---- WebAssembly JIT (Source/Core/Core/PowerPC/JitWasm) ----------------------------------------
  //
  // Compiles one JIT block (a module built by JitWasm::ModuleBuilder) and returns a function
  // pointer to it, i.e. its index in this thread's function table, or 0 on failure. The module
  // imports the shared memory as e.m, the function table as e.t and the functions given by
  // function pointer as e.f0, e.f1...
  // Function tables aren't shared between threads; blocks only ever run on the CPU thread, which
  // is also the thread that installs them.
  dolphin_jit_wasm_install__deps: ['$addFunction', '$getWasmTableEntry'],
  dolphin_jit_wasm_install: (code, size, funcs, num_funcs) => {
    try {
      // WebAssembly.Module doesn't accept views of shared memory, so copy the bytes.
      const bytes = HEAPU8.slice(code, code + size);
      const module = new WebAssembly.Module(bytes);
      // The table lets blocks tail-call each other (block linking).
      const env = { m: wasmMemory, t: wasmTable };
      for (let i = 0; i < num_funcs; i++) {
        env['f' + i] = getWasmTableEntry(HEAPU32[(funcs >> 2) + i]);
      }
      const instance = new WebAssembly.Instance(module, { e: env });
      return addFunction(instance.exports.b);
    } catch (e) {
      err(`JitWasm: failed to install block: ${e}`);
      return 0;
    }
  },

  dolphin_jit_wasm_release__deps: ['$removeFunction'],
  dolphin_jit_wasm_release: (func) => removeFunction(func),

  // ---- WebGL ------------------------------------------------------------------------------------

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
