add_executable(dolphin-nogui
  Platform.cpp
  Platform.h
  PlatformHeadless.cpp
  MainNoGUI.cpp
)

if(X11_FOUND)
  target_sources(dolphin-nogui PRIVATE PlatformX11.cpp)
  target_link_libraries(dolphin-nogui PRIVATE PkgConfig::XRANDR PkgConfig::X11)
endif()

if(WIN32)
  target_sources(dolphin-nogui PRIVATE PlatformWin32.cpp)
endif()

if(APPLE)
  target_sources(dolphin-nogui PRIVATE PlatformMacos.mm)
  target_compile_options(dolphin-nogui PRIVATE -fobjc-arc)
endif()

if(${CMAKE_SYSTEM_NAME} STREQUAL "Linux")
  target_sources(dolphin-nogui PRIVATE PlatformFBDev.cpp)
endif()

if (WIN32)
  target_sources(dolphin-nogui PRIVATE DolphinNoGUI.exe.manifest DolphinNoGUI.rc)

  set_target_properties(dolphin-nogui PROPERTIES
    DEBUG_POSTFIX    D
    OUTPUT_NAME      DolphinNoGUI
  )
else()
  set_target_properties(dolphin-nogui PROPERTIES OUTPUT_NAME dolphin-emu-nogui)
endif()

target_link_libraries(dolphin-nogui
PRIVATE
  core
  uicommon
  cpp-optparse
)

if(APPLE)
  target_link_libraries(dolphin-nogui
    PRIVATE
      ${APPKIT_LIBRARY}
      ${COREFOUNDATION_LIBRARY}
      ${IOK_LIBRARY}
  )
endif()

if(WIN32)
  # needed for adjusting window decorations with DwmSetWindowAttribute
  target_link_libraries(dolphin-nogui PRIVATE dwmapi.lib)
endif()

if(MSVC)
  # Add precompiled header
  target_link_libraries(dolphin-nogui PRIVATE use_pch)
endif()

if(USE_DISCORD_PRESENCE)
  target_compile_definitions(dolphin-nogui PRIVATE -DUSE_DISCORD_PRESENCE)
endif()

if(EMSCRIPTEN)
  # "web": browser build (Source/Web). "node": headless build that runs under Node.js with the
  # host's working directory mounted at /host, for testing the core.
  set(DOLPHIN_WASM_ENVIRONMENT "web" CACHE STRING "Emscripten target environment: web or node")
  set_property(CACHE DOLPHIN_WASM_ENVIRONMENT PROPERTY STRINGS web node)
  # Linear memory starts at INITIAL_MEMORY and grows on demand to MAXIMUM_MEMORY; it never
  # shrinks. The start is counted against the process whether used or not, so it is below what
  # any game needs and growth does the rest, in steps of 16 MB: the default adds a fifth each
  # time, which would overshoot by up to 90 MB. A Wii game (Mario Kart Wii, with a state loaded
  # and saved) ends at about 450 MB; GameCube games have 64 MB less emulated memory.
  set(DOLPHIN_WASM_INITIAL_MEMORY "256MB" CACHE STRING "Initial wasm linear memory size")
  set(DOLPHIN_WASM_MAX_MEMORY "4GB" CACHE STRING "Maximum wasm linear memory size")

  target_link_options(dolphin-nogui PRIVATE
    # main() runs on a pthread so the JS main thread stays free to service the event loop,
    # worker creation and proxied calls.
    -sPROXY_TO_PTHREAD
    -sPTHREAD_POOL_SIZE=8
    -sINITIAL_MEMORY=${DOLPHIN_WASM_INITIAL_MEMORY}
    -sALLOW_MEMORY_GROWTH
    -sMEMORY_GROWTH_LINEAR_STEP=16MB
    -sMAXIMUM_MEMORY=${DOLPHIN_WASM_MAX_MEMORY}
    # cpp-optparse uses native WebAssembly exceptions (Externals/cpp-optparse/CMakeLists.txt).
    -fwasm-exceptions
    -sSTACK_SIZE=4MB
    -sDEFAULT_PTHREAD_STACK_SIZE=2MB
    # The WebAssembly JIT adds compiled blocks to the function table.
    -sALLOW_TABLE_GROWTH
    -sMIN_WEBGL_VERSION=2
    -sMAX_WEBGL_VERSION=2
    # Emulates the GLES 3 buffer-mapping functions WebGL 2 lacks (glMapBufferRange for writing,
    # glUnmapBuffer, ...). Dolphin's GL loader requires them to exist.
    -sFULL_ES3
    -sEXPORTED_RUNTIME_METHODS=callMain,ccall,ENV,HEAPU8
    -sEXPORTED_FUNCTIONS=_main,_malloc,_free,_dolphin_web_set_key,_dolphin_web_set_cursor,_dolphin_web_set_mouse_button,_dolphin_web_set_wiimote_extension,_dolphin_web_audio_ring,_dolphin_web_save_state
    "SHELL:--js-library ${CMAKE_SOURCE_DIR}/Source/Web/library_dolphin.js"
    # Package Data/Sys at /Sys, minus Qt-only content.
    "SHELL:--preload-file ${CMAKE_SOURCE_DIR}/Data/Sys@/Sys"
    "SHELL:--exclude-file *Themes*"
    "SHELL:--exclude-file *totaldb.dsy"
  )
  if(DOLPHIN_WASM_ENVIRONMENT STREQUAL "node")
    # Mounts the host's current directory at /host (Tools/web/node-pre.js).
    target_link_options(dolphin-nogui PRIVATE
      -sENVIRONMENT=node
      -sEXIT_RUNTIME
      -lnodefs.js
      "SHELL:--pre-js ${CMAKE_SOURCE_DIR}/Tools/web/node-pre.js"
    )
  else()
    target_sources(dolphin-nogui PRIVATE PlatformWeb.cpp)
    target_compile_definitions(dolphin-nogui PRIVATE DOLPHIN_WEB)
    target_link_options(dolphin-nogui PRIVATE
      -sENVIRONMENT=web,worker
      # JSPI: the rendering thread suspends once per frame, which lets the browser show the
      # frame it drew into the page's canvas (see dolphin_webgl_present_direct). Thread entry
      # points become promising; nothing may call through JS frames (no invoke_* trampolines:
      # see the exception and setjmp settings of cpp-optparse and curl).
      -sJSPI
      # The page calls callMain() once a game has been chosen, and these (Source/Web/main.js).
      -sINVOKE_RUN=0
      -sEXPORTED_FUNCTIONS=_main,_malloc,_free,_dolphin_web_set_display_size,_dolphin_web_frame_presented,_dolphin_web_request_shutdown,_dolphin_web_set_key,_dolphin_web_set_cursor,_dolphin_web_set_mouse_button,_dolphin_web_set_wiimote_extension,_dolphin_web_audio_ring,_dolphin_web_request_capture,_dolphin_web_save_state,_dolphin_web_set_speed_limit,_dolphin_web_perf
      # WasmFS, for its OPFS backend (persistent games and user data, usable from pthreads).
      -sWASMFS
      # Lets emscripten_webgl_create_context find the OffscreenCanvas created on the render
      # thread. Nothing is transferred from the page, so don't transfer #canvas to main().
      -sOFFSCREENCANVAS_SUPPORT
      "-sOFFSCREENCANVASES_TO_PTHREAD=''"
    )

    # Copy the page next to the build output.
    foreach(web_file index.html main.js slowlog.js embed.js dolphin-embed.js embed-example.html jit-warmup-worker.js audio-worklet.js serve.py)
      add_custom_command(TARGET dolphin-nogui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/Source/Web/${web_file}" "$<TARGET_FILE_DIR:dolphin-nogui>/${web_file}"
      )
    endforeach()
  endif()
  target_link_options(dolphin-nogui PRIVATE $<$<CONFIG:Debug>:-sASSERTIONS=2>)
  # Keeps function names in the .wasm so browser/Node CPU profiles are readable.
  option(DOLPHIN_WASM_PROFILING "Keep function names in the WebAssembly binary for profiling" OFF)
  if(DOLPHIN_WASM_PROFILING)
    target_link_options(dolphin-nogui PRIVATE --profiling-funcs)
  endif()
  set_property(TARGET dolphin-nogui APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_SOURCE_DIR}/Source/Web/library_dolphin.js"
    "${CMAKE_SOURCE_DIR}/Tools/web/node-pre.js")

  # The same program linked again with function names kept (for CPU profiles), into
  # Binaries/profiling: building target dolphin-nogui-profiling only relinks the objects the
  # normal build compiled, and leaves the normal build alone (Tools/web/build.ps1 -Profiling).
  get_target_property(nogui_sources dolphin-nogui SOURCES)
  add_executable(dolphin-nogui-profiling ${nogui_sources})
  foreach(property LINK_OPTIONS LINK_LIBRARIES COMPILE_DEFINITIONS LINK_DEPENDS)
    get_target_property(value dolphin-nogui ${property})
    if(value)
      set_target_properties(dolphin-nogui-profiling PROPERTIES ${property} "${value}")
    endif()
  endforeach()
  set_target_properties(dolphin-nogui-profiling PROPERTIES
    OUTPUT_NAME dolphin-emu-nogui
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/profiling")
  target_link_options(dolphin-nogui-profiling PRIVATE --profiling-funcs)
  if(NOT DOLPHIN_WASM_ENVIRONMENT STREQUAL "node")
    foreach(web_file index.html main.js slowlog.js embed.js dolphin-embed.js embed-example.html jit-warmup-worker.js audio-worklet.js serve.py)
      add_custom_command(TARGET dolphin-nogui-profiling POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          "${CMAKE_SOURCE_DIR}/Source/Web/${web_file}" "$<TARGET_FILE_DIR:dolphin-nogui-profiling>/${web_file}"
      )
    endforeach()
  endif()
endif()

set(CPACK_PACKAGE_EXECUTABLES ${CPACK_PACKAGE_EXECUTABLES} dolphin-nogui)
if (NOT WIN32)
  install(TARGETS dolphin-nogui RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
