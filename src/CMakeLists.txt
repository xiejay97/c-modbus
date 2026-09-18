# Library target: public entry points (master.c / slave.c) plus the internal
# building blocks (internal/*.c; umbrella header internal.h)
add_library(cmodbus STATIC
  master.c
  slave.c
  internal/timer.c
  internal/pool.c
  internal/crc.c
  internal/pack.c
  internal/proto_rtu.c
  internal/proto_tcp.c
  internal/proto_ascii.c
)

# C11 is a property of the library itself — never a global, so embedding via
# add_subdirectory does not leak our flags into the consumer's targets
set_target_properties(cmodbus PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)

include(GNUInstallDirs)

# BUILD_INTERFACE: this source tree; INSTALL_INTERFACE: the installed
# include dir. PRIVATE: internal sources include sibling headers as
# "internal/xxx.h"; the src/ root is never exposed to consumers
target_include_directories(cmodbus
  PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
  PRIVATE
    ${PROJECT_SOURCE_DIR}/src
)

# ---- Install + CMake package export (consumers: find_package(cmodbus)) ----
include(CMakePackageConfigHelpers)

install(TARGETS cmodbus EXPORT cmodbusTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

install(DIRECTORY ${PROJECT_SOURCE_DIR}/include/cmodbus
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT cmodbusTargets
        FILE cmodbusTargets.cmake
        NAMESPACE cmodbus::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodbus)

configure_package_config_file(
  ${PROJECT_SOURCE_DIR}/cmake/cmodbusConfig.cmake.in
  ${CMAKE_CURRENT_BINARY_DIR}/cmodbusConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodbus
)
write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/cmodbusConfigVersion.cmake
  VERSION ${PROJECT_VERSION}
  COMPATIBILITY SameMajorVersion
)
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/cmodbusConfig.cmake
  ${CMAKE_CURRENT_BINARY_DIR}/cmodbusConfigVersion.cmake
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/cmodbus)
