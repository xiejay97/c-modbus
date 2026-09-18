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

/* Internal slot pool: a fixed-capacity array of equal-size slots carved
 * out of a caller-provisioned arena at create — no allocation afterwards
 * (base.h core contract 4).
 *
 * Every pooled slot struct must embed mbi_slot_hdr_t as its FIRST member;
 * the public handle (e.g. mb_master_req_t*) is the slot pointer itself.
 * Each slot carries a generation counter, bumped on every free (base.h
 * core contract 5: handles die at settlement): internal users that
 * outlive a request's settlement (timers, deferred completions) hold the
 * (slot, generation) pair and validate it with mbi_pool_alive() before
 * touching the slot.
 *
 * Free list: intrusive LIFO through hdr.next — alloc/free are O(1).
 */
#ifndef CMODBUS_INTERNAL_POOL_H
#define CMODBUS_INTERNAL_POOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MBI_POOL_NIL 0xFFFFu /* free-list terminator; also the capacity cap */

typedef struct {
  uint32_t gen;  /* bumped on every free; stale generations are dead */
  uint16_t next; /* free-list link, valid while the slot is free */
  uint16_t used;
} mbi_slot_hdr_t;

typedef struct {
  uint8_t* arena;
  uint16_t stride; /* slot size; the header must be the first member */
  uint16_t capacity;
  uint16_t free_head;
  uint16_t live;
} mbi_pool_t;

/* arena must hold capacity * stride bytes, aligned for the slot struct. */
void mbi_pool_init(mbi_pool_t* p, void* arena, uint16_t stride,
                   uint16_t capacity);
/* NULL when the pool is exhausted (the caller fails the request). */
void* mbi_pool_alloc(mbi_pool_t* p);
/* Settles the slot: bumps its generation and returns it to the free list. */
void mbi_pool_free(mbi_pool_t* p, void* slot);
/* The slot's current generation; pair it with the slot at alloc time. */
uint32_t mbi_pool_gen(const void* slot);
/* true only while the slot is in use AND still at the recorded gen. */
bool mbi_pool_alive(const mbi_pool_t* p, const void* slot, uint32_t gen);
/* Index of a slot within the arena (0..capacity-1); capacity when the
 * pointer is not a live slot boundary. Used to derive per-slot timer ids. */
uint16_t mbi_pool_index(const mbi_pool_t* p, const void* slot);
/* Slot at idx when in use, NULL otherwise — pool iteration for tid
 * matching and pool-wide sweeps (TCP concurrent mode). */
void* mbi_pool_at(const mbi_pool_t* p, uint16_t idx);
uint16_t mbi_pool_live(const mbi_pool_t* p);

#endif /* CMODBUS_INTERNAL_POOL_H */
