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

# Custom-FC capacity-knob variants: compile the library sources directly with
# non-default MB_CONF_CUSTOM_FC_MAX instead of linking libcmodbus (which was
# built with the default capacity). Exercises the min/max limits, len = 256
# and slot indices past 255 that the default 8-entry build cannot reach.
function(add_custom_fc_capacity_test name cap)
  add_executable(${name} test_custom_fc_capacity.c ${CMODBUS_SOURCES})
  set_target_properties(${name} PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
  target_compile_definitions(${name} PRIVATE
    MB_CONF_CUSTOM_FC_MAX=${cap}
    CAP_TEST_EXPECT_MAX=${cap}
  )
  target_include_directories(${name} PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party/greatest
  )
  add_test(NAME ${name} COMMAND ${name})
endfunction()

add_custom_fc_capacity_test(test_custom_fc_cap_min 1)
add_custom_fc_capacity_test(test_custom_fc_cap_max 256)

# Unit registry capacity variants: non-default MB_CONF_UNIT_MAX (max
# simultaneously registered unit count, arbitrary unit ids in 1..247).
# 1 = minimum (a single unit, e.g. id 200); 16 = small multi-unit table.
function(add_unit_capacity_test name cap)
  add_executable(${name} test_unit_capacity.c ${CMODBUS_SOURCES})
  set_target_properties(${name} PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
  target_compile_definitions(${name} PRIVATE
    MB_CONF_UNIT_MAX=${cap}
    UNIT_CAP_EXPECT=${cap}
  )
  target_include_directories(${name} PRIVATE
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/third_party/greatest
  )
  add_test(NAME ${name} COMMAND ${name})
endfunction()

add_unit_capacity_test(test_unit_cap_min 1)
add_unit_capacity_test(test_unit_cap_mid 16)
