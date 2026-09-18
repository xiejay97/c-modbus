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

/* Slice 0.3 — slot pool with generation counters.
 *
 * Contract: base.h core contract 5 (handles die at settlement; a reused
 * pool slot bumps its generation counter) + core contract 4 (no
 * allocation during a request's lifetime — the pool is a
 * caller-provisioned arena) + include/cmodbus/base.h:229-232 (request
 * handles become invalid at settlement; the generation is how stale
 * handle detection works internally, e.g. a timer that outlives its
 * request).
 */
#include <string.h>

#include "greatest.h"
#include "internal/pool.h"

/* A pooled slot struct: the header MUST be the first member (internal/pool.h
 * contract); the rest is user data. */
typedef struct {
  mbi_slot_hdr_t hdr;
  uint32_t value;
} test_slot_t;

#define CAP 3
typedef struct {
  test_slot_t slots[CAP];
  mbi_pool_t pool;
} fix_t;

static void fix_setup(fix_t* f) {
  memset(f, 0, sizeof *f);
  mbi_pool_init(&f->pool, f->slots, sizeof(test_slot_t), CAP);
}

/* contract: base.h core contract 4 — the pool hands out exactly capacity
 * distinct slots, then refuses (NULL) instead of allocating */
TEST alloc_returns_distinct_slots_until_exhausted(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t* a = (test_slot_t*)mbi_pool_alloc(&f.pool);
  test_slot_t* b = (test_slot_t*)mbi_pool_alloc(&f.pool);
  test_slot_t* c = (test_slot_t*)mbi_pool_alloc(&f.pool);
  ASSERT(a != NULL && b != NULL && c != NULL);
  ASSERT(a != b && b != c && a != c);
  ASSERT_EQ(3u, mbi_pool_live(&f.pool));
  ASSERT(mbi_pool_alloc(&f.pool) == NULL);
  ASSERT_EQ(3u, mbi_pool_live(&f.pool));
  PASS();
}

/* contract: base.h core contract 5 — freeing settles the slot: alive() with the
 * pre-free generation fails immediately, even before any reuse */
TEST free_kills_the_old_generation(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t* s = (test_slot_t*)mbi_pool_alloc(&f.pool);
  const uint32_t g0 = mbi_pool_gen(s);
  ASSERT(mbi_pool_alive(&f.pool, s, g0));

  mbi_pool_free(&f.pool, s);
  ASSERT_EQ(0u, mbi_pool_live(&f.pool));
  ASSERT_FALSE(mbi_pool_alive(&f.pool, s, g0));
  PASS();
}

/* contract: base.h core contract 5 — reusing a slot bumps its generation, so a
 * stale (slot, old gen) pair stays dead while the fresh pair is alive */
TEST reuse_bumps_generation(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t* s = (test_slot_t*)mbi_pool_alloc(&f.pool);
  s->value = 77u;
  const uint32_t g0 = mbi_pool_gen(s);

  mbi_pool_free(&f.pool, s);
  test_slot_t* s2 = (test_slot_t*)mbi_pool_alloc(&f.pool);
  ASSERT(s2 == s); /* LIFO reuse of the freed slot */
  const uint32_t g1 = mbi_pool_gen(s2);
  ASSERT(g1 != g0);
  ASSERT_FALSE(mbi_pool_alive(&f.pool, s, g0)); /* stale handle stays dead */
  ASSERT(mbi_pool_alive(&f.pool, s2, g1));
  ASSERT_EQ(1u, mbi_pool_live(&f.pool));
  PASS();
}

/* contract: base.h:229-232 — a generation that never belonged to the slot
 * is rejected (guard against fabricated/mismatched handles) */
TEST alive_rejects_foreign_generations(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t* s = (test_slot_t*)mbi_pool_alloc(&f.pool);
  const uint32_t g = mbi_pool_gen(s);
  ASSERT_FALSE(mbi_pool_alive(&f.pool, s, g + 1u));
  ASSERT_FALSE(mbi_pool_alive(&f.pool, s, g ^ 0xdeadbeefu));
  ASSERT(mbi_pool_alive(&f.pool, s, g));
  PASS();
}

/* contract: base.h:229-232 — handles pointing outside the arena or between
 * slot boundaries are rejected without being dereferenced */
TEST alive_rejects_pointers_outside_the_arena(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t foreign;
  memset(&foreign, 0, sizeof foreign);
  test_slot_t* s = (test_slot_t*)mbi_pool_alloc(&f.pool);
  const uint32_t g = mbi_pool_gen(s);

  ASSERT_FALSE(mbi_pool_alive(&f.pool, &foreign, g));
  /* one byte into a live slot: not a slot boundary */
  ASSERT_FALSE(mbi_pool_alive(&f.pool, (uint8_t*)s + 1, g));
  ASSERT(mbi_pool_alive(&f.pool, s, g));
  PASS();
}

/* contract: mbi_pool_index identifies the slot's position (for per-slot
 * timer ids); a non-slot pointer reports capacity */
TEST index_identifies_slot_position(void) {
  fix_t f;
  fix_setup(&f);
  test_slot_t* a = (test_slot_t*)mbi_pool_alloc(&f.pool);
  ASSERT_EQ(0u, mbi_pool_index(&f.pool, a)); /* first alloc: slot 0 */
  test_slot_t* b = (test_slot_t*)mbi_pool_alloc(&f.pool);
  ASSERT_EQ(1u, mbi_pool_index(&f.pool, b));
  test_slot_t foreign;
  ASSERT_EQ(CAP, mbi_pool_index(&f.pool, &foreign));
  ASSERT_EQ(CAP, mbi_pool_index(&f.pool, (uint8_t*)b + 1));
  PASS();
}

/* contract: base.h core contract 4 — free/alloc cycles keep the pool at full
 * capacity (no leak, no growth) */
TEST free_alloc_cycles_keep_capacity(void) {
  fix_t f;
  fix_setup(&f);
  for (int round = 0; round < 10; round++) {
    test_slot_t* s = (test_slot_t*)mbi_pool_alloc(&f.pool);
    ASSERT(s != NULL);
    ASSERT_EQ(1u, mbi_pool_live(&f.pool));
    mbi_pool_free(&f.pool, s);
    ASSERT_EQ(0u, mbi_pool_live(&f.pool));
  }
  /* and the pool can still be filled completely */
  ASSERT(mbi_pool_alloc(&f.pool) != NULL);
  ASSERT(mbi_pool_alloc(&f.pool) != NULL);
  ASSERT(mbi_pool_alloc(&f.pool) != NULL);
  ASSERT(mbi_pool_alloc(&f.pool) == NULL);
  PASS();
}

SUITE(pool_suite) {
  RUN_TEST(alloc_returns_distinct_slots_until_exhausted);
  RUN_TEST(free_kills_the_old_generation);
  RUN_TEST(reuse_bumps_generation);
  RUN_TEST(alive_rejects_foreign_generations);
  RUN_TEST(alive_rejects_pointers_outside_the_arena);
  RUN_TEST(index_identifies_slot_position);
  RUN_TEST(free_alloc_cycles_keep_capacity);
}
