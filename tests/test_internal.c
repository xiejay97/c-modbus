/*
 * Copyright (c) 2026 xiejay97
 *
 * Licensed under the Business Source License 1.1 (the "License");
 * you may not use this file except in compliance with the License.
 *
 * Change Date: 2029-06-24
 *
 * On the date above, in accordance with the Change Date, the Licensed Work
 * will be made available under the Apache License, Version 2.0.
 *
 * You may obtain a copy of the License at
 *     https://mariadb.com/bsl11/
 */

/* Internal-module tests: one suite per internal module, every TEST
 * cites its contract source. Suites live in their own
 * translation units; this file only wires them into main. Including the
 * umbrella here also proves it is self-contained. */
#include "greatest.h"
#include "internal.h"

SUITE_EXTERN(clock_suite);
SUITE_EXTERN(timer_suite);
SUITE_EXTERN(pool_suite);
SUITE_EXTERN(crc_suite);
SUITE_EXTERN(pack_suite);
SUITE_EXTERN(fp_suite);
SUITE_EXTERN(testkit_suite);
SUITE_EXTERN(proto_rtu_suite);
SUITE_EXTERN(proto_tcp_suite);
SUITE_EXTERN(proto_ascii_suite);
SUITE_EXTERN(master_suite);
SUITE_EXTERN(slave_suite);

GREATEST_MAIN_DEFS();  // NOLINT

int main(int argc, char** argv) {
  GREATEST_MAIN_BEGIN();
  RUN_SUITE(clock_suite);
  RUN_SUITE(timer_suite);
  RUN_SUITE(pool_suite);
  RUN_SUITE(crc_suite);
  RUN_SUITE(pack_suite);
  RUN_SUITE(fp_suite);
  RUN_SUITE(testkit_suite);
  RUN_SUITE(proto_rtu_suite);
  RUN_SUITE(proto_tcp_suite);
  RUN_SUITE(proto_ascii_suite);
  RUN_SUITE(master_suite);
  RUN_SUITE(slave_suite);
  GREATEST_MAIN_END();
}
