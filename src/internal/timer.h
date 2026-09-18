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

/* Internal timer heap: a binary min-heap over (deadline, insertion seq) in
 * a caller-provisioned fixed arena — no allocation after init (base.h core
 * contract 4: pools and buffers are allocated once at create).
 *
 * Port of the njs-modbus src/utils/timer-heap.ts ordering semantics:
 * entries order by deadline, ties break by insertion sequence so equal
 * deadlines fire in registration order (FIFO timeout dispatch depends on
 * it). Cancellation is EAGER (find + sift, O(n) over a tiny heap): the njs
 * heap can leave stale entries in place because its arrays grow
 * unboundedly — a fixed arena cannot, so a cancelled entry frees its slot
 * immediately and capacity equals the maximum number of concurrently
 * pending timers (the master provisions 2 per request: response + total).
 * The njs lazy-deletion semantic ("fire, find nothing, skip") still holds
 * one level up: a fired timer id whose pool slot generation has moved on
 * is ignored by the caller.
 *
 * The heap owns no clock: callers pass the sampled now (see
 * internal/clock.h). An id may be pending at most once; cancel/add fire
 * callbacks may re-enter add/cancel safely (the drain loop re-examines the
 * heap between fires, as njs does).
 */
#ifndef CMODBUS_INTERNAL_TIMER_H
#define CMODBUS_INTERNAL_TIMER_H

#include <stdbool.h>
#include <stdint.h>

#include "cmodbus/base.h"

/* Composite timer id scheme (njs src/master/master.ts:282-305): two timers
 * per exchange — even = response (first-byte) deadline, odd = total
 * (full-cycle) cap. Composed arithmetically, so base must stay < 2^31 (in
 * practice base is a pool index or a small wrap-around counter). */
#define MBI_TIMER_SLOT_RESP 0u
#define MBI_TIMER_SLOT_TOTAL 1u

static inline uint32_t mbi_timer_id(uint32_t base, uint32_t slot) {
  return base * 2u + slot;
}
static inline uint32_t mbi_timer_base(uint32_t id) { return id / 2u; }
static inline uint32_t mbi_timer_slot(uint32_t id) { return id % 2u; }

typedef struct {
  mb_time_us deadline;
  uint32_t id;
  uint32_t seq; /* insertion sequence; FIFO tie-break on equal deadlines */
} mbi_timer_entry_t;

typedef struct {
  mbi_timer_entry_t* entries; /* arena of capacity entries */
  uint16_t capacity;
  uint16_t len; /* heap slots in use */
  uint32_t next_seq;
} mbi_timers_t;

typedef void (*mbi_timer_fire_fn)(uint32_t id, void* ctx);

void mbi_timers_init(mbi_timers_t* t, mbi_timer_entry_t* arena,
                     uint16_t capacity);
/* false = heap full (caller under-provisioned; nothing changes) */
bool mbi_timers_add(mbi_timers_t* t, uint32_t id, mb_time_us deadline);
/* Eager removal; false = id not pending (never added, already fired, or
 * already cancelled) */
bool mbi_timers_cancel(mbi_timers_t* t, uint32_t id);
/* Fires every pending timer with deadline <= now in (deadline, seq) order;
 * fire() may re-enter add/cancel. */
void mbi_timers_expire(mbi_timers_t* t, mb_time_us now, mbi_timer_fire_fn fire,
                       void* ctx);
/* <0 no live timers; else us to the next expiry (0 when overdue),
 * saturating at INT_MAX — mirrors mb_master_next_delay() (master.h) */
int mbi_timers_next_delay(mbi_timers_t* t, mb_time_us now);
void mbi_timers_clear(mbi_timers_t* t);

#endif /* CMODBUS_INTERNAL_TIMER_H */
