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

/* Slice 0.1 — clock clamp.
 *
 * Contract: base.h core contract 2 (time enters only via the mb_clock_fn,
 * sampled once at each entry point's top, always with a monotonicity
 * clamp) + include/cmodbus/base.h:29-37 (the clock callback "must be
 * monotonic" — the library must nevertheless survive a clock that is not,
 * e.g. a 32-bit hardware tick extended in software with a race, or an RTC
 * slew). The clamp is max(prev, now): sampled time never decreases.
 */
#include "greatest.h"
#include "internal/clock.h"

/* mb_time_us is uint64_t; route comparisons through unsigned long long so
 * the assertion format is platform-independent. */
#define ASSERT_US_EQ(exp, got) \
  ASSERT_EQ_FMT((unsigned long long)(exp), (unsigned long long)(got), "%llu")

/* Scripted clock: replays a fixed sequence, then holds the last value. */
typedef struct {
  const mb_time_us* seq;
  size_t len;
  size_t pos;
} seq_clock_t;

static mb_time_us seq_clock_now(void* ctx) {
  seq_clock_t* c = (seq_clock_t*)ctx;
  if (c->pos < c->len) {
    return c->seq[c->pos++];
  }
  return c->seq[c->len - 1];
}

/* contract: base.h core contract 2 — a regressing clock must not move sampled
 * time backwards */
TEST sample_clamps_regressing_clock(void) {
  static const mb_time_us seq[] = {100u, 90u, 80u, 120u, 110u};
  seq_clock_t clock = {seq, 5u, 0u};
  mb_time_us now = 0u;

  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(100u, now);
  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(100u, now); /* 90 clamped up to prev */
  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(100u, now); /* 80 clamped up to prev */
  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(120u, now); /* forward progress passes through */
  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(120u, now); /* 110 clamped up to prev */
  PASS();
}

/* contract: base.h core contract 2 — an equal reading is not a regression;
 * sampled time stays put (deadline arithmetic relies on this being stable) */
TEST sample_keeps_equal_reading(void) {
  static const mb_time_us seq[] = {42u, 42u};
  seq_clock_t clock = {seq, 2u, 0u};
  mb_time_us now = 0u;

  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(42u, now);
  now = mbi_clock_sample(seq_clock_now, &clock, now);
  ASSERT_US_EQ(42u, now);
  PASS();
}

/* contract: base.h:29-37 — the first sample starts from whatever the clock
 * says; the clamp compares against the caller's previous sample only */
TEST first_sample_is_not_clamped_to_zero(void) {
  static const mb_time_us seq[] = {7u};
  seq_clock_t clock = {seq, 1u, 0u};

  ASSERT_US_EQ(7u, mbi_clock_sample(seq_clock_now, &clock, 0u));
  PASS();
}

SUITE(clock_suite) {
  RUN_TEST(sample_clamps_regressing_clock);
  RUN_TEST(sample_keeps_equal_reading);
  RUN_TEST(first_sample_is_not_clamped_to_zero);
}
