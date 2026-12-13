set(SRCS
  cpp-optparse/OptionParser.cpp
  cpp-optparse/OptionParser.h
)

add_library(cpp-optparse STATIC ${SRCS})
target_compile_features(cpp-optparse PUBLIC cxx_std_11)
if(EMSCRIPTEN)
  # Native WebAssembly exceptions: the default JS-based ones call through invoke_* trampolines
  # (JS frames), which JSPI can't suspend across.
  target_compile_options(cpp-optparse PRIVATE -fexceptions -fwasm-exceptions)
else()
  target_compile_options(cpp-optparse PRIVATE -fexceptions)
endif()

target_include_directories(cpp-optparse
PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/cpp-optparse
)
