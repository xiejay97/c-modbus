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

/* Slice 0.2 — timer heap.
 *
 * Contract: njs src/utils/timer-heap.ts (min-heap ordered by
 * (deadline, insertion seq) so equal deadlines fire in registration order —
 * required by FIFO timeout dispatch; cancellation is eager removal, the
 * fixed-arena adaptation of the njs lazy scheme) + njs
 * src/master/master.ts:282-305 (composite even/odd id demux) +
 * include/cmodbus/master.h:129-133 (next_delay: <0 when no timers,
 * saturates at INT_MAX).
 *
 * The heap owns no clock: callers pass the sampled now (see internal/clock.h),
 * so these tests drive time directly — no fake clock, no sleeping.
 */
#include <limits.h>
#include <string.h>

#include "greatest.h"
#include "internal/timer.h"

/* Records the ids expire() fires, in order. */
typedef struct {
  uint32_t ids[16];
  size_t len;
} fired_t;

static void record(uint32_t id, void* ctx) {
  fired_t* f = (fired_t*)ctx;
  f->ids[f->len++] = id;
}

#define CAP 8
typedef struct {
  mbi_timer_entry_t arena[CAP];
  mbi_timers_t timers;
  fired_t fired;
} fix_t;

static void fix_setup(fix_t* f) {
  memset(f, 0, sizeof *f);
  mbi_timers_init(&f->timers, f->arena, CAP);
}

/* contract: njs timer-heap.ts — earliest deadline first, independent of
 * insertion order ("should fire multiple timers in deadline order") */
TEST fires_in_deadline_order(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 20u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 5u));
  ASSERT(mbi_timers_add(&f.timers, 3u, 30u));

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(3u, f.fired.len);
  ASSERT_EQ(2u, f.fired.ids[0]);
  ASSERT_EQ(1u, f.fired.ids[1]);
  ASSERT_EQ(3u, f.fired.ids[2]);
  PASS();
}

/* contract: njs timer-heap.ts:32-35 — ties on deadline break by insertion
 * sequence so FIFO timeout dispatch stays FIFO */
TEST equal_deadlines_fire_in_insertion_order(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 3u, 10u));

  mbi_timers_expire(&f.timers, 10u, record, &f.fired);
  ASSERT_EQ(3u, f.fired.len);
  ASSERT_EQ(1u, f.fired.ids[0]);
  ASSERT_EQ(2u, f.fired.ids[1]);
  ASSERT_EQ(3u, f.fired.ids[2]);
  PASS();
}

/* contract: a timer fires only once now reaches its deadline; a partially
 * elapsed deadline stays pending */
TEST expire_fires_only_due_timers(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 50u));

  mbi_timers_expire(&f.timers, 30u, record, &f.fired);
  ASSERT_EQ(1u, f.fired.len);
  ASSERT_EQ(1u, f.fired.ids[0]);
  ASSERT_EQ(20, mbi_timers_next_delay(&f.timers, 30u));

  mbi_timers_expire(&f.timers, 50u, record, &f.fired);
  ASSERT_EQ(2u, f.fired.len);
  ASSERT_EQ(2u, f.fired.ids[1]);
  ASSERT_EQ(-1, mbi_timers_next_delay(&f.timers, 50u));
  PASS();
}

/* contract: njs timer-heap.ts remove() — a cancelled timer never fires and
 * frees its heap slot immediately (fixed-arena accounting) */
TEST cancelled_timer_never_fires(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 20u));
  ASSERT(mbi_timers_cancel(&f.timers, 2u));

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(1u, f.fired.len);
  ASSERT_EQ(1u, f.fired.ids[0]);
  ASSERT_EQ(-1, mbi_timers_next_delay(&f.timers, 100u));
  PASS();
}

/* contract: njs timer-heap.ts remove() — cancelling an id that is not
 * pending reports false; a cancelled id is no longer pending */
TEST cancel_unknown_or_dead_id_returns_false(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT_FALSE(mbi_timers_cancel(&f.timers, 99u));
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT_FALSE(mbi_timers_cancel(&f.timers, 99u));
  ASSERT(mbi_timers_cancel(&f.timers, 1u));
  ASSERT_FALSE(mbi_timers_cancel(&f.timers, 1u)); /* already removed */
  PASS();
}

/* contract: base.h core contract 4 (bounded arena) — a cancelled timer's
 * slot is reusable immediately; the heap never accumulates stale entries */
TEST cancel_frees_capacity_immediately(void) {
  fix_t f;
  fix_setup(&f);
  for (uint32_t i = 0u; i < CAP; i++) {
    ASSERT(mbi_timers_add(&f.timers, i, 10u + i));
  }
  ASSERT_FALSE(mbi_timers_add(&f.timers, 99u, 5u)); /* full */
  ASSERT(mbi_timers_cancel(&f.timers, 3u));
  ASSERT(mbi_timers_add(&f.timers, 99u, 5u)); /* the freed slot, reused */

  mbi_timers_expire(&f.timers, 1000u, record, &f.fired);
  ASSERT_EQ(CAP, f.fired.len);
  for (size_t i = 0u; i < f.fired.len; i++) {
    ASSERT(f.fired.ids[i] != 3u); /* the cancelled timer never fired */
  }
  PASS();
}

/* contract: re-adding the same id after a cancel fires exactly once (the
 * njs lazy-deletion equivalence: no stale entry may shadow the new one) */
TEST readded_id_fires_exactly_once(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_cancel(&f.timers, 1u));
  ASSERT(mbi_timers_add(&f.timers, 1u, 20u));

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(1u, f.fired.len);
  ASSERT_EQ(1u, f.fired.ids[0]);
  PASS();
}

/* contract: base.h core contract 4 (no allocation after create; the heap
 * is a caller-provisioned arena) — a full heap refuses the add */
TEST add_fails_when_heap_is_full(void) {
  fix_t f;
  fix_setup(&f);
  for (uint32_t i = 0u; i < CAP; i++) {
    ASSERT(mbi_timers_add(&f.timers, i, 10u + i));
  }
  ASSERT_FALSE(mbi_timers_add(&f.timers, 99u, 5u));

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(CAP, f.fired.len);
  PASS();
}

/* contract: master.h:129-133 — <0 no timers; us to next expiry, saturating
 * at INT_MAX; an overdue timer reports 0 */
TEST next_delay_clamps_and_saturates(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT_EQ(-1, mbi_timers_next_delay(&f.timers, 0u));

  ASSERT(mbi_timers_add(&f.timers, 1u, 1000u));
  ASSERT_EQ(500, mbi_timers_next_delay(&f.timers, 500u));
  ASSERT_EQ(0, mbi_timers_next_delay(&f.timers, 1000u));
  ASSERT_EQ(0, mbi_timers_next_delay(&f.timers, 5000u));

  ASSERT(mbi_timers_add(&f.timers, 2u, (mb_time_us)1u << 40));
  mbi_timers_cancel(&f.timers, 1u); /* leave only the far-future timer */
  ASSERT_EQ(INT_MAX, mbi_timers_next_delay(&f.timers, 0u));
  PASS();
}

/* contract: njs master.ts:282-305 — composite ids: even = response (first
 * byte) timer, odd = total (full-cycle) timer of the same exchange; each is
 * armed and cancelled independently */
TEST composite_ids_demux_per_exchange(void) {
  fix_t f;
  fix_setup(&f);
  const uint32_t resp7 = mbi_timer_id(7u, MBI_TIMER_SLOT_RESP);
  const uint32_t total7 = mbi_timer_id(7u, MBI_TIMER_SLOT_TOTAL);
  ASSERT_EQ(0u, mbi_timer_slot(resp7));
  ASSERT_EQ(1u, mbi_timer_slot(total7));
  ASSERT_EQ(7u, mbi_timer_base(resp7));
  ASSERT_EQ(7u, mbi_timer_base(total7));

  ASSERT(mbi_timers_add(&f.timers, resp7, 10u));
  ASSERT(mbi_timers_add(&f.timers, total7, 50u));
  ASSERT(mbi_timers_cancel(&f.timers, resp7)); /* first byte arrived */

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(1u, f.fired.len);
  ASSERT_EQ(total7, f.fired.ids[0]);
  PASS();
}

/* contract: reset/destroy semantics (master.h reset) — clear() drops every
 * pending timer and the heap is reusable afterwards */
TEST clear_drops_everything(void) {
  fix_t f;
  fix_setup(&f);
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 20u));
  mbi_timers_clear(&f.timers);
  ASSERT_EQ(-1, mbi_timers_next_delay(&f.timers, 0u));

  mbi_timers_expire(&f.timers, 100u, record, &f.fired);
  ASSERT_EQ(0u, f.fired.len);

  ASSERT(mbi_timers_add(&f.timers, 3u, 5u));
  mbi_timers_expire(&f.timers, 5u, record, &f.fired);
  ASSERT_EQ(1u, f.fired.len);
  ASSERT_EQ(3u, f.fired.ids[0]);
  PASS();
}

/* Reentrancy fixture: when id 1 fires, cancel id 2 from inside the
 * callback. */
typedef struct {
  fired_t fired;
  mbi_timers_t* timers;
} cancel_in_cb_t;

static void record_and_cancel(uint32_t id, void* ctx) {
  cancel_in_cb_t* c = (cancel_in_cb_t*)ctx;
  c->fired.ids[c->fired.len++] = id;
  if (id == 1u) {
    (void)mbi_timers_cancel(c->timers, 2u);
  }
}

/* contract: njs timer-heap.ts:118-121 ("safe to call from inside an onFire
 * callback") — the drain loop re-examines the heap between fires */
TEST callback_may_cancel_a_pending_timer(void) {
  fix_t f;
  fix_setup(&f);
  cancel_in_cb_t c = {0};
  c.timers = &f.timers;
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));
  ASSERT(mbi_timers_add(&f.timers, 2u, 20u));

  mbi_timers_expire(&f.timers, 100u, record_and_cancel, &c);
  ASSERT_EQ(1u, c.fired.len);
  ASSERT_EQ(1u, c.fired.ids[0]);
  PASS();
}

/* Reentrancy fixture: when id 1 fires, arm a new already-due timer. */
typedef struct {
  fired_t fired;
  mbi_timers_t* timers;
} add_in_cb_t;

static void record_and_add(uint32_t id, void* ctx) {
  add_in_cb_t* a = (add_in_cb_t*)ctx;
  a->fired.ids[a->fired.len++] = id;
  if (id == 1u) {
    (void)mbi_timers_add(a->timers, 9u, 0u); /* already due */
  }
}

/* contract: njs timer-heap.ts _onTick drains while root <= now — a timer
 * armed (already due) from inside a callback fires in the same expire() */
TEST callback_may_add_an_already_due_timer(void) {
  fix_t f;
  fix_setup(&f);
  add_in_cb_t a = {0};
  a.timers = &f.timers;
  ASSERT(mbi_timers_add(&f.timers, 1u, 10u));

  mbi_timers_expire(&f.timers, 10u, record_and_add, &a);
  ASSERT_EQ(2u, a.fired.len);
  ASSERT_EQ(1u, a.fired.ids[0]);
  ASSERT_EQ(9u, a.fired.ids[1]);
  PASS();
}

SUITE(timer_suite) {
  RUN_TEST(fires_in_deadline_order);
  RUN_TEST(equal_deadlines_fire_in_insertion_order);
  RUN_TEST(expire_fires_only_due_timers);
  RUN_TEST(cancelled_timer_never_fires);
  RUN_TEST(cancel_unknown_or_dead_id_returns_false);
  RUN_TEST(cancel_frees_capacity_immediately);
  RUN_TEST(readded_id_fires_exactly_once);
  RUN_TEST(add_fails_when_heap_is_full);
  RUN_TEST(next_delay_clamps_and_saturates);
  RUN_TEST(composite_ids_demux_per_exchange);
  RUN_TEST(clear_drops_everything);
  RUN_TEST(callback_may_cancel_a_pending_timer);
  RUN_TEST(callback_may_add_an_already_due_timer);
}
