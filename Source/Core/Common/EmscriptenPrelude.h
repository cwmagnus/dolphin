// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Force-included into every C++ translation unit of the Emscripten build (see CMakeLists.txt).
//
// xxHash's WebAssembly SIMD path includes <arm_neon.h> (Emscripten's SIMDe-based NEON shim) from
// inside xxhash.h's extern "C" block. That shim includes emscripten.h and libc++ headers, which
// contain templates and fail to compile with C linkage. Including them here first, with C++
// linkage, turns the later nested includes into no-ops thanks to their include guards.

#pragma once

#ifdef __cplusplus
#include <cmath>
#include <cstdint>
#include <type_traits>

#include <emscripten.h>
#ifdef __wasm_simd128__
#include <arm_neon.h>
#endif
#endif
