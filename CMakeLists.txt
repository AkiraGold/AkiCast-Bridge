cmake_minimum_required(VERSION 3.19)
project(akicast_bridge VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(AKICAST_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../AkiCast lib" CACHE PATH "Path to AkiCast-lib source")

list(APPEND CMAKE_PREFIX_PATH
  /opt/homebrew/opt/openssl@3
  /usr/local/opt/openssl@3
)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

set(AKICAST_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(AKICAST_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(AKICAST_BUILD_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory("${AKICAST_LIB_DIR}" "${CMAKE_BINARY_DIR}/akicast-lib")

add_executable(akicast_bridge
  src/main.cpp
  src/bridge.cpp
  src/pairing.cpp
  src/input_mixer.cpp
  src/http_api.cpp
  src/alsa_capture.cpp
  src/mdns_advertise.cpp
)

target_include_directories(akicast_bridge PRIVATE
  src
  third_party
  "${AKICAST_LIB_DIR}/include"
)

target_link_libraries(akicast_bridge PRIVATE
  akicast::akicast
  OpenSSL::SSL
  OpenSSL::Crypto
  Threads::Threads
)

if(UNIX AND NOT APPLE)
  find_package(ALSA REQUIRED)
  target_link_libraries(akicast_bridge PRIVATE ALSA::ALSA m)
  target_compile_definitions(akicast_bridge PRIVATE AKICAST_BRIDGE_HAS_ALSA=1)
endif()

if(MSVC)
  target_compile_options(akicast_bridge PRIVATE /W4)
else()
  target_compile_options(akicast_bridge PRIVATE -Wall -Wextra -Wpedantic)
endif()

enable_testing()
add_executable(akicast_bridge_pairing_test EXCLUDE_FROM_ALL tests/pairing_test.cpp src/pairing.cpp)
target_include_directories(akicast_bridge_pairing_test PRIVATE src)
target_link_libraries(akicast_bridge_pairing_test PRIVATE OpenSSL::Crypto Threads::Threads)
add_test(NAME pairing COMMAND akicast_bridge_pairing_test)
add_executable(akicast_bridge_input_mixer_test EXCLUDE_FROM_ALL tests/input_mixer_test.cpp src/input_mixer.cpp)
target_include_directories(akicast_bridge_input_mixer_test PRIVATE src "${AKICAST_LIB_DIR}/include")
target_link_libraries(akicast_bridge_input_mixer_test PRIVATE akicast::akicast OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
add_test(NAME input_mixer COMMAND akicast_bridge_input_mixer_test)

install(TARGETS akicast_bridge RUNTIME DESTINATION bin)
