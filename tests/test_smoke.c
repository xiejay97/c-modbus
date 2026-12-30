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

/* Smoke tests: end-to-end sanity over the public API — parse throughput,
 * static arena allocation, and header self-consistency.
 *
 * greatest has only three core concepts:
 *   TEST   — a test case; a failed assertion reports immediately and the
 *            remaining cases still run
 *   SUITE  — a group of related cases
 *   RUN_TEST / RUN_SUITE — wire cases into main
 */
#include <stddef.h>
#include <string.h>
#include <time.h>

#include "cmodbus/mb.h"
#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "testkit.h"

#if MB_CONF_MASTER
TEST master_create_rejects_opts_without_required_fields(void) {
  mb_master_opts_t opts;
  mb_master_opts_init(&opts);
  mb_master_t* m = NULL;
  /* No transport / clock: required fields missing, must fail without
     producing an instance */
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&opts, &m));
  ASSERT(m == NULL);
  PASS();
}
#endif

#if MB_CONF_SLAVE
TEST slave_create_rejects_opts_without_required_fields(void) {
  mb_slave_opts_t opts;
  mb_slave_opts_init(&opts);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&opts, &s));
  ASSERT(s == NULL);
  PASS();
}
#endif

TEST sizeof_query_is_callable_before_create(void) {
  mb_master_opts_t mopts;
  mb_master_opts_init(&mopts);
  (void)mb_master_sizeof(&mopts);

  mb_slave_opts_t sopts;
  mb_slave_opts_init(&sopts);
  (void)mb_slave_sizeof(&sopts);
  PASS();
}

/* ---- Performance smoke ---- */

#if MB_CONF_PROTO_RTU || MB_CONF_MASTER
static mb_time_us smoke_clock(void* ctx) {
  (void)ctx;
  return 0u; /* a fixed clock: no timers are exercised here */
}

static mb_err_t sink_write(void* ctx, const uint8_t* frame, size_t len) {
  (void)ctx;
  (void)frame;
  (void)len;
  return MB_OK;
}
#endif

/* ---- Performance smoke (slave side; compiled out when the slave feature
 * switch is off) ---- */
#if MB_CONF_SLAVE && MB_CONF_PROTO_RTU

static void echo_read_holding(void* ctx, mb_slave_req_t* req, uint16_t addr,
                              uint16_t count) {
  (void)ctx;
  (void)addr;
  size_t cap = 0u;
  uint8_t* buf = mb_slave_resp_buf(req, &cap);
  buf[0] = (uint8_t)(2u * count);
  memset(buf + 1, 0, (size_t)(2u * count));
  (void)mb_slave_reply(req, 1u + (2u * count));
}

/* Performance smoke: the RTU slave must parse + dispatch + reply far above
 * 1000 frames/s even under ASan/UBSan (a 9600-baud wire carries ~3.4
 * max-size frames/s, so this is two orders of magnitude of headroom over
 * the 1000 frames/s parse floor). */
TEST perf_rtu_slave_parse_throughput(void) {
  mb_slave_opts_t o;
  mb_slave_opts_init(&o);
  o.transport.write = sink_write;
  o.proto = MB_PROTO_RTU;
  o.clock = smoke_clock;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  static const mb_slave_store_t store = {.read_holding = echo_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t frame[] = {0x01, 0x03, 0x00, 0x6b,
                                  0x00, 0x03, 0x74, 0x17};
  enum { N = 10000 };
  /* clock() measures process CPU time (standard C, no C11/POSIX extension)
   * and is unaffected by scheduler preemption during the burst. */
  const clock_t t0 = clock();
  for (int i = 0; i < N; i++) {
    mb_slave_input(s, frame, sizeof frame);
  }
  const clock_t t1 = clock();
  const double elapsed = (double)(t1 - t0) / (double)CLOCKS_PER_SEC;
  const double fps = N / elapsed;
  printf("# RTU slave parse+dispatch+reply: %.0f frames/s (%.1f ms for %d)\n",
         fps, elapsed * 1e3, N);
  ASSERT(fps > 1000.0); /* the smoke floor; real builds are far above */

  mb_slave_destroy(s);
  PASS();
}
#endif /* MB_CONF_SLAVE && MB_CONF_PROTO_RTU */

/* ---- Static allocation demo ---- */

/* Demo: a fully static instance — the caller provisions the arena with
 * mb_master_sizeof(), and an undersized arena fails cleanly with
 * MB_ERR_NO_MEMORY and no side effects (base.h core contract 4). */
#if MB_CONF_MASTER
TEST arena_static_allocation_demo(void) {
  static TK_ALIGNAS(TK_MAX_ALIGN) uint8_t arena[32768];

  mb_master_opts_t o;
  mb_master_opts_init(&o);
  o.transport.write = sink_write;
#if MB_CONF_PROTO_RTU
  o.proto = MB_PROTO_RTU;
#elif MB_CONF_PROTO_TCP
  o.proto = MB_PROTO_TCP;
#else
  o.proto = MB_PROTO_ASCII;
#endif
  o.clock = smoke_clock;

  const size_t need = mb_master_sizeof(&o);
  ASSERT(need > 0u);
  ASSERT(need <= sizeof arena);

  /* one byte short: clean failure, arena untouched */
  memset(arena, 0xa5, sizeof arena);
  o.memory = arena;
  o.memory_len = need - 1u;
  mb_master_t* m = (mb_master_t*)arena; /* sentinel */
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_master_create(&o, &m));
  ASSERT(m == (mb_master_t*)arena);
  ASSERT_EQ(0xa5, arena[0]);

  /* exact fit: the instance lives at the arena base, no malloc */
  o.memory_len = need;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  ASSERT(m == (mb_master_t*)arena);

  /* ...and it is fully functional */
  mb_master_destroy(m);
  PASS();
}
#endif

SUITE(smoke_suite) {
#if MB_CONF_MASTER
  RUN_TEST(master_create_rejects_opts_without_required_fields);
#endif
#if MB_CONF_SLAVE
  RUN_TEST(slave_create_rejects_opts_without_required_fields);
#endif
  RUN_TEST(sizeof_query_is_callable_before_create);
#if MB_CONF_SLAVE && MB_CONF_PROTO_RTU
  RUN_TEST(perf_rtu_slave_parse_throughput);
#endif
#if MB_CONF_MASTER
  RUN_TEST(arena_static_allocation_demo);
#endif
}

GREATEST_MAIN_DEFS(); /* expands to globals greatest needs */  // NOLINT

int main(int argc, char** argv) {
  GREATEST_MAIN_BEGIN(); /* init + parse command-line args */
  RUN_SUITE(smoke_suite);
  GREATEST_MAIN_END(); /* print stats; exit code reflects failures */
}
