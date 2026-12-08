set(SRC_NETWORK
  SFML/src/SFML/Network/Http.cpp
  SFML/src/SFML/Network/IpAddress.cpp
  SFML/src/SFML/Network/Packet.cpp
  SFML/src/SFML/Network/Socket.cpp
  SFML/src/SFML/Network/SocketSelector.cpp
  SFML/src/SFML/Network/TcpListener.cpp
  SFML/src/SFML/Network/TcpSocket.cpp
  SFML/src/SFML/Network/UdpSocket.cpp
)

if(WIN32)
  list(APPEND SRC_NETWORK SFML/src/SFML/Network/Win32/SocketImpl.cpp)
else()
  list(APPEND SRC_NETWORK SFML/src/SFML/Network/Unix/SocketImpl.cpp)
endif()

set(SRC_SYSTEM
  SFML/src/SFML/System/Err.cpp
  SFML/include/SFML/System/String.hpp
  SFML/src/SFML/System/String.cpp
  SFML/src/SFML/System/Utils.cpp
)

add_library(sfml-network STATIC ${SRC_NETWORK})
add_library(sfml-system STATIC ${SRC_SYSTEM})
target_compile_features(sfml-network PUBLIC cxx_std_20)
target_compile_features(sfml-system PUBLIC cxx_std_20)
target_compile_definitions(sfml-system PUBLIC SFML_STATIC)
target_include_directories(sfml-system PUBLIC SFML/include PRIVATE SFML/src)
target_include_directories(sfml-network PUBLIC SFML/include PRIVATE SFML/src)
target_link_libraries(sfml-network PUBLIC sfml-system)

if(EMSCRIPTEN)
  # SFML's Config.hpp rejects unknown UNIX systems. Emscripten provides a Linux-like POSIX layer,
  # so generate a patched copy of the header that treats it as Linux, and put it first on the
  # include path (this avoids modifying the submodule).
  set(SFML_PATCHED_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/patched-include")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/SFML/include/SFML/Config.hpp" SFML_CONFIG_HPP)
  string(REPLACE "#elif defined(__linux__)" "#elif defined(__linux__) || defined(__EMSCRIPTEN__)"
    SFML_CONFIG_HPP "${SFML_CONFIG_HPP}")
  file(WRITE "${SFML_PATCHED_INCLUDE}/SFML/Config.hpp" "${SFML_CONFIG_HPP}")
  target_include_directories(sfml-system BEFORE PUBLIC "${SFML_PATCHED_INCLUDE}")
  target_include_directories(sfml-network BEFORE PUBLIC "${SFML_PATCHED_INCLUDE}")
endif()
