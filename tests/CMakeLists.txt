# The test program exercises the cmodbus library, so link against it
add_executable(test_smoke test_smoke.c)
target_link_libraries(test_smoke PRIVATE cmodbus)

# greatest framework include path (visible to test targets only)
target_include_directories(test_smoke PRIVATE ${PROJECT_SOURCE_DIR}/third_party/greatest)

# Register with CTest: `ctest` runs this program; a non-zero exit fails the test
add_test(NAME smoke COMMAND test_smoke)

# Phase 0 internal-module tests: they exercise src/internal/*.h directly, so
# they also see the src/ directory (internal headers are not installed)
add_executable(test_internal
  test_internal.c
  test_clock.c
  test_timer.c
  test_pool.c
  test_crc.c
  test_pack.c
  test_fp.c
  test_testkit.c
  test_proto_rtu.c
  test_proto_tcp.c
  test_proto_ascii.c
  test_master.c
  test_slave.c
)
target_link_libraries(test_internal PRIVATE cmodbus)
target_include_directories(test_internal PRIVATE
  ${PROJECT_SOURCE_DIR}/third_party/greatest
  ${PROJECT_SOURCE_DIR}/src
)
add_test(NAME internal COMMAND test_internal)
