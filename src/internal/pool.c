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

/* Slot pool implementation — see internal/pool.h for the contract. */
#include "internal/pool.h"

static mbi_slot_hdr_t* slot_at(const mbi_pool_t* p, uint16_t idx) {
  return (mbi_slot_hdr_t*)(p->arena + ((size_t)idx * p->stride));
}

void mbi_pool_init(mbi_pool_t* p, void* arena, uint16_t stride,
                   uint16_t capacity) {
  p->arena = (uint8_t*)arena;
  p->stride = stride;
  p->capacity = capacity;
  p->live = 0u;
  p->free_head = capacity > 0u ? 0u : (uint16_t)MBI_POOL_NIL;
  for (uint16_t i = 0u; i < capacity; i++) {
    mbi_slot_hdr_t* hdr = slot_at(p, i);
    hdr->gen = 0u;
    hdr->used = 0u;
    hdr->next = (uint16_t)(i + 1u < capacity ? i + 1u : (uint16_t)MBI_POOL_NIL);
  }
}

void* mbi_pool_alloc(mbi_pool_t* p) {
  if (p->free_head == (uint16_t)MBI_POOL_NIL) {
    return NULL;
  }
  mbi_slot_hdr_t* hdr = slot_at(p, p->free_head);
  p->free_head = hdr->next;
  hdr->used = 1u;
  p->live++;
  return hdr; /* the header IS the slot start (first member by contract) */
}

void mbi_pool_free(mbi_pool_t* p, void* slot) {
  mbi_slot_hdr_t* hdr = (mbi_slot_hdr_t*)slot;
  hdr->used = 0u;
  hdr->gen++; /* contract 5: reuse bumps the generation */
  hdr->next = p->free_head;
  p->free_head = (uint16_t)((size_t)((uint8_t*)slot - p->arena) / p->stride);
  p->live--;
}

uint32_t mbi_pool_gen(const void* slot) {
  return ((const mbi_slot_hdr_t*)slot)->gen;
}

bool mbi_pool_alive(const mbi_pool_t* p, const void* slot, uint32_t gen) {
  /* Reject fabricated handles before dereferencing: the pointer must land
   * exactly on a slot boundary inside the arena. */
  const uintptr_t sp = (uintptr_t)slot;
  const uintptr_t base = (uintptr_t)p->arena;
  if (sp < base || sp - base >= (uintptr_t)p->capacity * p->stride) {
    return false;
  }
  if ((sp - base) % p->stride != 0u) {
    return false;
  }
  const mbi_slot_hdr_t* hdr = (const mbi_slot_hdr_t*)slot;
  return hdr->used != 0u && hdr->gen == gen;
}

uint16_t mbi_pool_index(const mbi_pool_t* p, const void* slot) {
  const uintptr_t sp = (uintptr_t)slot;
  const uintptr_t base = (uintptr_t)p->arena;
  if (sp < base || sp - base >= (uintptr_t)p->capacity * p->stride) {
    return p->capacity;
  }
  if ((sp - base) % p->stride != 0u) {
    return p->capacity;
  }
  return (uint16_t)((sp - base) / p->stride);
}

void* mbi_pool_at(const mbi_pool_t* p, uint16_t idx) {
  if (idx >= p->capacity) {
    return NULL;
  }
  mbi_slot_hdr_t* hdr = slot_at(p, idx);
  return hdr->used != 0u ? hdr : NULL;
}

uint16_t mbi_pool_live(const mbi_pool_t* p) { return p->live; }
