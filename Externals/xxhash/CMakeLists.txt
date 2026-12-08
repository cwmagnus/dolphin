project(xxhash C)

add_library(xxhash STATIC xxHash/xxhash.c)
target_include_directories(xxhash
PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/xxHash
)
add_library(xxhash::xxhash ALIAS xxhash)

if(EMSCRIPTEN)
  # xxhash.h includes Emscripten's arm_neon.h shim (C++ templates) inside an extern "C" block.
  # Force-include the C++ headers first in C++ users. See EmscriptenPrelude.h.
  target_compile_options(xxhash INTERFACE
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include ${CMAKE_SOURCE_DIR}/Source/Core/Common/EmscriptenPrelude.h>")
endif()
