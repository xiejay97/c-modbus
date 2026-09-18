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

/* Test kit self-tests: the kit provides a steppable fake clock, a
 * scripted transport, and an arena that can inject allocation failure;
 * these self-tests pin the kit's behavior so master/slave tests can trust
 * the harness (a broken harness reads as broken library tests).
 */
#include "greatest.h"
#include "testkit.h"

/* mb_time_us comparisons, platform-independent (see test_clock.c). */
#define ASSERT_US_EQ(exp, got) \
  ASSERT_EQ_FMT((unsigned long long)(exp), (unsigned long long)(got), "%llu")

/* contract: the fake clock moves only when the test says so (timing
 * tests never sleep); it is mb_clock_fn-compatible (usable as opts.clock
 * directly) */
TEST kit_clock_steps_explicitly(void) {
  tk_clock_t c;
  tk_clock_init(&c);
  ASSERT_US_EQ(0u, tk_clock_now(&c));
  tk_clock_advance(&c, 1500u);
  ASSERT_US_EQ(1500u, tk_clock_now(&c));
  tk_clock_set(&c, 42u); /* backwards on purpose */
  ASSERT_US_EQ(42u, tk_clock_now(&c));

  /* usable through the mb_clock_fn signature, as opts.clock + clock_ctx */
  mb_clock_fn fn = tk_clock_now;
  ASSERT_US_EQ(42u, fn(&c));
  PASS();
}

/* contract: the transport records every frame verbatim and in order */
TEST kit_transport_records_frames(void) {
  tk_transport_t t;
  tk_transport_init(&t);
  static const uint8_t f1[] = {0x01, 0x03, 0x00};
  static const uint8_t f2[] = {0xaa, 0xbb};

  ASSERT_EQ(MB_OK, t.pub.write(t.pub.ctx, f1, sizeof f1));
  ASSERT_EQ(MB_OK, t.pub.write(t.pub.ctx, f2, sizeof f2));

  ASSERT_EQ(2u, t.n_frames);
  ASSERT_EQ(5u, t.log_len);
  ASSERT_EQ(0u, t.frame_off[0]);
  ASSERT_EQ(3u, t.frame_len[0]);
  ASSERT_EQ(3u, t.frame_off[1]);
  ASSERT_EQ(2u, t.frame_len[1]);
  ASSERT_MEM_EQ(f1, t.log + t.frame_off[0], sizeof f1);
  ASSERT_MEM_EQ(f2, t.log + t.frame_off[1], sizeof f2);
  PASS();
}

/* contract: write() replays the scripted return codes in order, then
 * falls back to MB_OK; close() is counted */
TEST kit_transport_replays_script_and_counts_close(void) {
  tk_transport_t t;
  tk_transport_init(&t);
  t.script[0] = MB_ERR_TRANSPORT;
  t.script_len = 1u;
  static const uint8_t b = 0x00;

  ASSERT_EQ(MB_ERR_TRANSPORT, t.pub.write(t.pub.ctx, &b, 1u));
  ASSERT_EQ(MB_OK, t.pub.write(t.pub.ctx, &b, 1u));
  ASSERT_EQ(2u, t.writes);

  t.pub.close(t.pub.ctx);
  t.pub.close(t.pub.ctx);
  ASSERT_EQ(2u, t.closes);
  PASS();
}

/* contract: master.h:71-75 — the arena hands out aligned blocks and a
 * failed alloc consumes nothing (create must fail with MB_ERR_NO_MEMORY
 * without side effects; the kit mirrors that probe) */
TEST kit_arena_aligns_and_fails_without_side_effects(void) {
  TK_ARENA_DEF(buf, 64);
  tk_arena_t a;
  tk_arena_init(&a, buf, sizeof buf);

  void* p = tk_arena_alloc(&a, 8u, _Alignof(max_align_t));
  ASSERT(p != NULL);
  ASSERT_EQ(0u, (uintptr_t)p % _Alignof(max_align_t));

  /* 64 - 8 = 56 left; a 60-byte block cannot fit */
  const size_t off_before = a.off;
  ASSERT(tk_arena_alloc(&a, 60u, 1u) == NULL);
  ASSERT_EQ_FMT(off_before, a.off, "%zu"); /* failed probe: untouched */

  /* a fitting block still succeeds afterwards */
  void* q = tk_arena_alloc(&a, 56u, 1u);
  ASSERT(q != NULL);
  ASSERT(tk_arena_alloc(&a, 1u, 1u) == NULL); /* exact exhaustion */
  PASS();
}

SUITE(testkit_suite) {
  RUN_TEST(kit_clock_steps_explicitly);
  RUN_TEST(kit_transport_records_frames);
  RUN_TEST(kit_transport_replays_script_and_counts_close);
  RUN_TEST(kit_arena_aligns_and_fails_without_side_effects);
}
