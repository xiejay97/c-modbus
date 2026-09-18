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

/* Timer heap implementation — see internal/timer.h for the contract. The
 * sift loops mirror the njs timer-heap.ts comparisons: (deadline, seq)
 * lexicographic, so equal deadlines fire in registration order. */
#include "internal/timer.h"

#include <limits.h>

/* Strict total order: earlier deadline first; ties by insertion seq (seq is
 * unique per entry, so distinct entries never compare equal). */
static bool comes_before(const mbi_timer_entry_t* a,
                         const mbi_timer_entry_t* b) {
  return a->deadline < b->deadline ||
         (a->deadline == b->deadline && a->seq < b->seq);
}

static void sift_up(mbi_timers_t* t, uint16_t i) {
  const mbi_timer_entry_t e = t->entries[i];
  while (i > 0u) {
    const uint16_t parent = (uint16_t)((i - 1u) / 2u);
    if (comes_before(&t->entries[parent], &e)) {
      break;
    }
    t->entries[i] = t->entries[parent];
    i = parent;
  }
  t->entries[i] = e;
}

static void sift_down(mbi_timers_t* t, uint16_t i) {
  const mbi_timer_entry_t e = t->entries[i];
  const uint16_t n = t->len;
  for (;;) {
    const uint16_t left = (uint16_t)((2u * i) + 1u);
    if (left >= n) {
      break;
    }
    const uint16_t right = (uint16_t)(left + 1u);
    const uint16_t child =
        (right < n && comes_before(&t->entries[right], &t->entries[left]))
            ? right
            : left;
    if (comes_before(&e, &t->entries[child])) {
      break;
    }
    t->entries[i] = t->entries[child];
    i = child;
  }
  t->entries[i] = e;
}

/* Restore the invariant after entries[i] was overwritten: sift up when it
 * precedes its parent, else down (njs _sift). */
static void sift(mbi_timers_t* t, uint16_t i) {
  if (i > 0u) {
    const uint16_t parent = (uint16_t)((i - 1u) / 2u);
    if (comes_before(&t->entries[i], &t->entries[parent])) {
      sift_up(t, i);
      return;
    }
  }
  sift_down(t, i);
}

static void pop_root(mbi_timers_t* t) {
  t->len--;
  if (t->len > 0u) {
    t->entries[0] = t->entries[t->len];
    sift_down(t, 0u);
  }
}

void mbi_timers_init(mbi_timers_t* t, mbi_timer_entry_t* arena,
                     uint16_t capacity) {
  t->entries = arena;
  t->capacity = capacity;
  t->len = 0u;
  t->next_seq = 0u;
}

bool mbi_timers_add(mbi_timers_t* t, uint32_t id, mb_time_us deadline) {
  if (t->len >= t->capacity) {
    return false;
  }
  mbi_timer_entry_t* e = &t->entries[t->len];
  e->deadline = deadline;
  e->id = id;
  e->seq = t->next_seq++;
  t->len++;
  sift_up(t, (uint16_t)(t->len - 1u));
  return true;
}

bool mbi_timers_cancel(mbi_timers_t* t, uint32_t id) {
  for (uint16_t i = 0u; i < t->len; i++) {
    if (t->entries[i].id == id) {
      /* move the last entry into the gap and restore the invariant */
      t->len--;
      if (i < t->len) {
        t->entries[i] = t->entries[t->len];
        sift(t, i);
      }
      return true;
    }
  }
  return false;
}

void mbi_timers_expire(mbi_timers_t* t, mb_time_us now, mbi_timer_fire_fn fire,
                       void* ctx) {
  while (t->len > 0u && t->entries[0].deadline <= now) {
    const uint32_t id = t->entries[0].id;
    pop_root(t);
    fire(id, ctx); /* may re-enter add/cancel; the loop re-examines the heap */
  }
}

int mbi_timers_next_delay(mbi_timers_t* t, mb_time_us now) {
  if (t->len == 0u) {
    return -1;
  }
  const mb_time_us deadline = t->entries[0].deadline;
  if (deadline <= now) {
    return 0;
  }
  const mb_time_us diff = deadline - now;
  return diff > (mb_time_us)INT_MAX ? INT_MAX : (int)diff;
}

void mbi_timers_clear(mbi_timers_t* t) {
  t->len = 0u;
  t->next_seq = 0u;
}
