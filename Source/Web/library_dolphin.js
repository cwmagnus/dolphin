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
  // Function pointers are indices in this thread's function table. Function tables aren't shared
  // between threads; blocks only ever run on the CPU thread, which is also the thread that
  // installs them.
  // `noWarmUp` is the global "w" = 0 that installed functions import. `modules` has what
  // dolphin_jit_wasm_warm_up needs for each installed function, by function pointer.
  $dolphinJit: { noWarmUp: undefined, modules: new Map() },

  // Returns a function pointer for a function that dolphin_jit_wasm_install provides later.
  dolphin_jit_wasm_reserve__deps: ['$getEmptyTableSlot'],
  dolphin_jit_wasm_reserve: () => getEmptyTableSlot(),

  // Compiles a module of JIT functions (built by WasmGen::ModuleBuilder) and makes its exports
  // b0, b1... the reserved function pointers at `funcs`. Returns 1, or 0 on failure. The module
  // imports the shared memory as e.m, the function table as e.t and the functions given by
  // function pointer at `imports` as e.f0, e.f1...
  // With a `module_number`, the page's Module.dolphinJitFirstCalls has a helper worker call the
  // functions once, which is when the browser compiles them, and then store the number at
  // `called` (see JitWasm::RunNewWasmBlock).
  dolphin_jit_wasm_install__deps: ['$setWasmTableEntry', '$getWasmTableEntry', '$dolphinJit',
                                   '$CMD_CALL_HANDLER'],
  dolphin_jit_wasm_install: (code, size, imports, num_imports, funcs, warm_up_calls, num_funcs,
                             module_number, called) => {
    try {
      // WebAssembly.Module doesn't accept views of shared memory, so copy the bytes.
      const bytes = HEAPU8.slice(code, code + size);
      const start = performance.now();
      const module = new WebAssembly.Module(bytes);
      const compiled = performance.now();
      // The table lets blocks tail-call each other (block linking).
      dolphinJit.noWarmUp ??= new WebAssembly.Global({ value: 'i32', mutable: false }, 0);
      const env = { m: wasmMemory, t: wasmTable, w: dolphinJit.noWarmUp };
      for (let i = 0; i < num_imports; i++) {
        env['f' + i] = getWasmTableEntry(HEAPU32[(imports >> 2) + i]);
      }
      const instance = new WebAssembly.Instance(module, { e: env });
      for (let i = 0; i < num_funcs; i++) {
        const func = HEAPU32[(funcs >> 2) + i];
        setWasmTableEntry(func, instance.exports['b' + i]);
        const calls = HEAPU32[(warm_up_calls >> 2) + i];
        if (calls) dolphinJit.modules.set(func, [module, num_imports, calls, i]);
      }
      if (module_number) {
        if (ENVIRONMENT_IS_PTHREAD) {
          postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinJitFirstCalls',
                        args: [module, num_imports, num_funcs, module_number, called, wasmMemory] });
        } else {
          Atomics.store(HEAPU32, called >> 2, module_number);
        }
      }
      // Installing takes about 0.1 ms; say so when the browser stalls (a pause in the game).
      const end = performance.now();
      if (end - start > 20) {
        err(`[jit] slow install: ${size} bytes, ${num_funcs} functions, module ` +
            `${(compiled - start).toFixed(1)} ms, instance and table ${(end - compiled).toFixed(1)} ms`);
      }
      return 1;
    } catch (e) {
      err(`JitWasm: failed to install a module: ${e}`);
      return 0;
    }
  },

  dolphin_jit_wasm_release__deps: ['$setWasmTableEntry', '$freeTableIndexes', '$dolphinJit'],
  dolphin_jit_wasm_release: (func) => {
    dolphinJit.modules.delete(func);
    setWasmTableEntry(func, null);
    freeTableIndexes.push(func);
  },

  // Gets V8 to optimize a hot function now (see WarmUpCalls in JitWasm.cpp): sends its module to
  // the page's Module.dolphinJitWarmUp(module, num_imports, calls, index, memory), which has a
  // helper worker run export b<index> with the imported global "w" set to 1.
  dolphin_jit_wasm_warm_up__deps: ['$dolphinJit', '$CMD_CALL_HANDLER'],
  dolphin_jit_wasm_warm_up: (func) => {
    const info = dolphinJit.modules.get(func);
    if (!info || !ENVIRONMENT_IS_PTHREAD) return;
    dolphinJit.modules.delete(func);
    postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinJitWarmUp', args: [...info, wasmMemory] });
  },

  // ---- WebGL ------------------------------------------------------------------------------------

  dolphin_webgl_create_canvas__deps: ['$GL'],
  dolphin_webgl_create_canvas: (id, width, height) => {
    id = UTF8ToString(id);
    GL.offscreenCanvases ??= {};
    // Registering it here lets emscripten_webgl_create_context('#' + id) find it.
    GL.offscreenCanvases[id] = { offscreenCanvas: new OffscreenCanvas(width, height), id };
  },

  // Direct presentation (builds with -sJSPI): the rendering thread draws each frame into the
  // page's own canvas, handed to its worker (a GPU copy, no readback), then lets its worker return
  // to the event loop once, which is when the browser shows a canvas drawn from another thread,
  // and when the thread's other tasks run. The thread's stack is suspended meanwhile.
  dolphin_webgl_direct_available: () => (typeof WebAssembly.Suspending === 'function' ? 1 : 0),

  // Runs on the page's main thread: asks the page for its canvas (Module.dolphinTakeCanvas, an
  // OffscreenCanvas made with transferControlToOffscreen) and sends it to `thread`'s worker.
  dolphin_web_take_canvas__proxy: 'sync',
  dolphin_web_take_canvas__deps: ['$PThread'],
  dolphin_web_take_canvas: (thread) => {
    const canvas = Module['dolphinTakeCanvas']?.();
    const worker = PThread.pthreads[thread];
    if (!canvas || !worker) return 0;
    worker.postMessage({ dolphinCanvas: canvas }, [canvas]);
    return 1;
  },

  // Draws the default framebuffer (width x height) into the page's canvas at the display's size,
  // then suspends until the event loop has run. Resolves to 1 if it was drawn, 0 while the canvas
  // is on its way, -1 if the page has none to give (use the readback then).
  dolphin_webgl_present_direct__async: true,
  dolphin_webgl_present_direct__deps: ['$GL', 'dolphin_web_take_canvas', 'pthread_self',
                                       '$dolphinCheckContextLost'],
  dolphin_webgl_present_direct: async (width, height, displayWidth, displayHeight) => {
    // Nothing to draw from a lost context; 1 keeps the readback path from being tried.
    if (dolphinCheckContextLost()) return 1;
    if (!GL.dolphinDirect) {
      const state = GL.dolphinDirect = { ctx: null, given: 0 };
      self.addEventListener('message', (e) => {
        const canvas = e.data?.dolphinCanvas;
        if (canvas) state.ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
      });
      state.given = _dolphin_web_take_canvas(_pthread_self());
    }
    const state = GL.dolphinDirect;
    if (!state.given) return -1;
    let shown = 0;
    if (state.ctx) {
      const canvas = state.ctx.canvas;
      if (canvas.width !== displayWidth || canvas.height !== displayHeight) {
        canvas.width = displayWidth;
        canvas.height = displayHeight;
      }
      state.ctx.drawImage(GL.currentContext.GLctx.canvas, 0, 0, width, height, 0, 0,
                          displayWidth, displayHeight);
      shown = 1;
    }
    await new Promise((resolve) => {
      const channel = new MessageChannel();
      channel.port1.onmessage = resolve;
      channel.port2.postMessage(0);
    });
    return shown;
  },

  // Sets the sampler uniforms samp[0..7] (or samp0..7) of `program`, which is current, to
  // texture units 0..7, with WebGL's own getUniformLocation: Emscripten's glGetUniformLocation
  // first lists every active uniform of the program to number the locations.
  dolphin_gl_bind_samplers__deps: ['$GL'],
  dolphin_gl_bind_samplers: (program) => {
    const p = GL.programs[program];
    if (!p) return;
    for (let a = 0; a < 8; a++) {
      const location = GLctx.getUniformLocation(p, `samp[${a}]`) ??
                       GLctx.getUniformLocation(p, `samp${a}`);
      if (location) GLctx.uniform1i(location, a);
    }
    // Vertices for line and point expansion (OGL::VertexManager, VertexShaderGen).
    const input = GLctx.getUniformLocation(p, 'dolphin_input_texture');
    if (input) GLctx.uniform1i(input, 11);
    // Palettes for EFB copies used as paletted textures (OGL::VertexManager::UploadTexelBuffer).
    const palette = GLctx.getUniformLocation(p, 'dolphin_palette_texture');
    if (palette) GLctx.uniform1i(palette, 12);
    // Copy of the EFB for logic ops in the shader (OGL::VertexManager::CopyFramebufferForFetch).
    const fb = GLctx.getUniformLocation(p, 'dolphin_fb_copy');
    if (fb) GLctx.uniform1i(fb, 13);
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

  // Profiling aid ($DOLPHIN_WEB_GL_PROFILE): wraps every method of the context to count calls and
  // the time spent in them, and logs the totals every 5 seconds. Synchronous calls (readPixels,
  // getError, getBufferSubData...) wait for the browser's GPU process and show up here.
  dolphin_webgl_instrument__deps: ['$GL'],
  dolphin_webgl_instrument: (handle, mode) => {
    const ctx = GL.getContext(handle)?.GLctx;
    if (!ctx) return;
    const stats = new Map();
    const proto = Object.getPrototypeOf(ctx);
    for (const name of Object.getOwnPropertyNames(proto)) {
      const desc = Object.getOwnPropertyDescriptor(proto, name);
      if (typeof desc.value !== 'function' || name === 'constructor') continue;
      const original = desc.value;
      const entry = { calls: 0, ms: 0, bytes: 0 };
      stats.set(name, entry);
      // Storage a call allocates in the GPU process (approximate for textures: 4 bytes a texel).
      const allocated =
          name === 'bufferData' ? (args) => (typeof args[1] === 'number' ? args[1] : args[1]?.byteLength ?? 0) :
          name === 'texStorage2D' || name === 'renderbufferStorage' ? (args) => 4 * args[args.length - 2] * args[args.length - 1] :
          name === 'texStorage3D' ? (args) => 4 * args[3] * args[4] * args[5] :
          name === 'texImage2D' ? (args) => (args.length >= 9 ? 4 * args[3] * args[4] : 0) :
          name === 'renderbufferStorageMultisample' ? (args) => 4 * args[1] * args[3] * args[4] :
          null;
      ctx[name] = function (...args) {
        const start = performance.now();
        try {
          return original.apply(ctx, args);
        } finally {
          entry.calls++;
          entry.ms += performance.now() - start;
          if (allocated) entry.bytes += allocated(args);
        }
      };
    }
    let last = performance.now();
    const report = () => {
      const now = performance.now();
      if (now - last < 5000) return;
      const elapsed = now - last;
      last = now;
      const sorted = [...stats].filter(([, e]) => e.calls).sort((x, y) => y[1].ms - x[1].ms);
      const total = sorted.reduce((sum, [, e]) => sum + e.ms, 0);
      err(`[gl] ${(100 * total / elapsed).toFixed(0)}% of ${(elapsed / 1000).toFixed(1)}s in WebGL calls; top: ` +
          sorted.slice(0, 12).map(([n, e]) => `${n} ${e.calls}x ${e.ms.toFixed(0)}ms`).join(', '));
      // What is created, deleted and allocated: a leak in the GPU process shows here.
      if (mode >= 2) { err(`[gl] ${failed} draws failed, ${stale} errors from other calls`); failed = 0; stale = 0; }
      err('[gl] objects: ' + [...stats]
          .filter(([n, e]) => e.calls && (/^(create|delete)/.test(n) || e.bytes))
          .map(([n, e]) => `${n} ${e.calls}x` + (e.bytes ? ` ${(e.bytes / 1048576).toFixed(1)} MiB` : ''))
          .join(', '));
      for (const [, e] of stats) { e.calls = 0; e.ms = 0; e.bytes = 0; }
    };
    // Report from a cheap, frequent call (the thread never returns to its event loop).
    const drawElements = ctx.drawElements;
    // $DOLPHIN_WEB_GL_PROFILE=2: checks every draw for an error (slow) and describes the first
    // few that fail, with the textures that are both sampled and attached to the framebuffer.
    const textures = new Map();
    let failed = 0, described = 0, stale = 0;
    if (mode >= 2) {
      const texStorage3D = ctx.texStorage3D;
      ctx.texStorage3D = function (...args) {
        textures.set(ctx.getParameter(ctx.TEXTURE_BINDING_2D_ARRAY),
                     `${args[3]}x${args[4]}x${args[5]} levels ${args[1]} format 0x${args[2].toString(16)}`);
        return texStorage3D.apply(ctx, args);
      };
    }
    // The last calls that change what is drawn to or sampled, with objects numbered as created.
    const history = [];
    const ids = new Map();
    const describe = (value) =>
        value && typeof value === 'object' ? `#${ids.get(value) ?? ids.set(value, ids.size).get(value)}` : value;
    if (mode >= 2) {
      for (const name of ['bindFramebuffer', 'framebufferTextureLayer', 'bindTexture', 'activeTexture',
                          'useProgram', 'blitFramebuffer', 'clear', 'invalidateFramebuffer',
                          'drawArrays', 'drawElements']) {
        const original = ctx[name];
        ctx[name] = function (...args) {
          history.push(`${name}(${args.map(describe).join(',')})`);
          if (history.length > 60) history.shift();
          return original.apply(ctx, args);
        };
      }
    }
    const checkDraw = (call) => {
      if (ctx.getError() === ctx.NO_ERROR) return;
      failed++;
      if (described >= 3) return;
      described++;
      err('[gl] before the failed draw: ' + history.join(' '));
      const framebuffer = ctx.getParameter(ctx.DRAW_FRAMEBUFFER_BINDING);
      const attached = new Map();
      if (framebuffer) {
        for (const [name, attachment] of [['color', ctx.COLOR_ATTACHMENT0], ['depth', ctx.DEPTH_ATTACHMENT]]) {
          const object = ctx.getFramebufferAttachmentParameter(
              ctx.DRAW_FRAMEBUFFER, attachment, ctx.FRAMEBUFFER_ATTACHMENT_OBJECT_NAME);
          if (object) attached.set(object, name);
        }
      }
      const active = ctx.getParameter(ctx.ACTIVE_TEXTURE);
      const program = ctx.getParameter(ctx.CURRENT_PROGRAM);
      const used = new Set();
      for (let i = 0; i < ctx.getProgramParameter(program, ctx.ACTIVE_UNIFORMS); i++) {
        const info = ctx.getActiveUniform(program, i);
        if (info.type === ctx.SAMPLER_2D_ARRAY || info.type === ctx.SAMPLER_2D)
          used.add(ctx.getUniform(program, ctx.getUniformLocation(program, info.name)));
      }
      const units = [];
      for (let unit = 0; unit < 16; unit++) {
        ctx.activeTexture(ctx.TEXTURE0 + unit);
        const texture = ctx.getParameter(ctx.TEXTURE_BINDING_2D_ARRAY);
        if (!texture) continue;
        units.push(`${unit}${used.has(unit) ? '*' : ''}: ${textures.get(texture) ?? '?'}` +
                   (attached.has(texture) ? ` ATTACHED AS ${attached.get(texture)}` : ''));
      }
      ctx.activeTexture(active);
      err(`[gl] ${call} failed; depth test ${ctx.getParameter(ctx.DEPTH_TEST)} write ${ctx.getParameter(ctx.DEPTH_WRITEMASK)} ` +
          `color mask ${ctx.getParameter(ctx.COLOR_WRITEMASK)}; units (* = sampled): ${units.join(' | ')}`);
    };
    ctx.drawElements = function (...args) {
      report();
      if (mode >= 2 && ctx.getError() !== ctx.NO_ERROR) stale++;
      const result = drawElements.apply(ctx, args);
      if (mode >= 2) checkDraw('drawElements');
      return result;
    };
    if (mode >= 2) {
      for (const name of ['drawArrays', 'drawRangeElements', 'drawArraysInstanced', 'drawElementsInstanced']) {
        const original = ctx[name];
        ctx[name] = function (...args) {
          if (ctx.getError() !== ctx.NO_ERROR) stale++;
          const result = original.apply(ctx, args);
          checkDraw(name);
          return result;
        };
      }
    }
    const present = ctx.flush;
    ctx.flush = function (...args) { report(); return present.apply(ctx, args); };
  },

  // Copies a frame read with glReadPixels (RGBA, bottom row first) to the page's
  // Module.dolphinCapture(buffer, width, height); see dolphin_web_request_capture.
  dolphin_webgl_capture__deps: ['$CMD_CALL_HANDLER'],
  dolphin_webgl_capture: (pixels, width, height) => {
    const buffer = HEAPU8.slice(pixels, pixels + width * height * 4).buffer;
    if (ENVIRONMENT_IS_PTHREAD) {
      postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinCapture', args: [buffer, width, height] },
                  [buffer]);
    } else {
      Module['dolphinCapture']?.(buffer, width, height);
    }
  },

  // Sends a finished frame to the page's Module.dolphinPresentFrame(memory, pixels, width, height):
  // RGBA pixels in linear memory, bottom row first, which stay valid until the page has called
  // dolphin_web_frame_presented for this frame.
  //
  // The pixels are read back (by the caller) because the alternatives need the rendering thread
  // to return to its event loop, which it never does: a canvas transferred from the page only
  // shows a frame at the end of a task, and the images made by transferToImageBitmap() (or
  // new VideoFrame(canvas)) are only freed in the browser's GPU process by a task on the thread
  // that made them. Those leaked a frame's worth of GPU memory per frame (about 300 MB a second
  // at full speed) until Chrome lost the context and the tab crashed.
  // A lost context (the browser's GPU process crashed or ran out of memory) is never restored
  // here, as the event for it needs the event loop. Returns whether the current one is lost. The
  // first time, tells the page (Module.dolphinContextLost), and makes every later WebGL call
  // harmless: a lost context's create* calls return null, which the next calls (shaderSource,
  // attachShader...) throw on, and that would end emulation. It keeps running, so a state can
  // still be saved.
  $dolphinCheckContextLost__deps: ['$GL', '$GLctx', '$CMD_CALL_HANDLER'],
  $dolphinCheckContextLost: () => {
    const ctx = GL.currentContext?.GLctx;
    if (!ctx?.isContextLost?.()) return false;
    if (!GL.dolphinContextLost) {
      GL.dolphinContextLost = true;
      const forgiving = new Proxy(ctx, {
        get(target, key) {
          const value = Reflect.get(target, key, target);
          if (typeof value !== 'function') return value;
          return (...args) => {
            try { return value.apply(target, args); } catch { return null; }
          };
        },
      });
      GL.currentContext.GLctx = forgiving;
      GLctx = forgiving;
      if (ENVIRONMENT_IS_PTHREAD)
        postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinContextLost', args: [] });
      else
        Module['dolphinContextLost']?.();
    }
    return true;
  },

  dolphin_webgl_present__deps: ['$GL', '$CMD_CALL_HANDLER', 'dolphin_web_frame_presented',
                                '$dolphinCheckContextLost'],
  dolphin_webgl_present: (pixels, width, height) => {
    if (dolphinCheckContextLost()) {
      _dolphin_web_frame_presented();
      return;
    }
    if (ENVIRONMENT_IS_PTHREAD) {
      // Runs the handler on the page's main thread. Memory is shared, not copied.
      postMessage({ cmd: CMD_CALL_HANDLER, handler: 'dolphinPresentFrame',
                    args: [wasmMemory, pixels, width, height] });
    } else if (Module['dolphinPresentFrame']) {
      Module['dolphinPresentFrame'](wasmMemory, pixels, width, height);
    } else {
      _dolphin_web_frame_presented();
    }
  },
});
