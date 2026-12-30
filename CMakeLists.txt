# Top-level CMakeLists.txt: project declaration; targets live in the
# subdirectories. When embedded via add_subdirectory, only the library
# target is exposed — warnings, sanitizers and tests stay top-level-only.
cmake_minimum_required(VERSION 3.16)
project(cmodbus LANGUAGES C VERSION 0.1.0)

# PROJECT_IS_TOP_LEVEL needs CMake 3.21; emulate for older versions
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(CMODBUS_TOP_LEVEL ON)
else()
  set(CMODBUS_TOP_LEVEL OFF)
endif()

if(CMODBUS_TOP_LEVEL)
  if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
  endif()
  set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
  add_compile_options(-Wall -Wextra -Wpedantic)
  if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
  endif()

  enable_testing()   # enables CTest (pairs with add_test in tests/)
endif()

# Library sources, shared with tests that compile the library with non-default
# mb_config.h settings (capacity-variant tests must not link the default lib)
set(CMODBUS_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/src/master.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/slave.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/timer.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/pool.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/crc.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/pack.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/proto_rtu.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/proto_tcp.c
  ${CMAKE_CURRENT_SOURCE_DIR}/src/internal/proto_ascii.c
)

add_subdirectory(src)
if(CMODBUS_TOP_LEVEL)
  add_subdirectory(tests)
endif()
