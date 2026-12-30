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

/* Test kit: the shared harness every master/slave test builds on.
 *
 *   tk_clock_t     — fake clock, mb_clock_fn-compatible, advanced
 *                    explicitly (timing tests never sleep)
 *   tk_transport_t — scripted transport: records TX frames, replays a
 *                    scripted write() return-code sequence, counts close()
 *   tk_arena_t     — bump allocator over a caller-provided aligned block;
 *                    under-provisioning it is how tests inject
 *                    MB_ERR_NO_MEMORY at create
 *
 * Header-only, test-only: not part of the library. */
#ifndef CMODBUS_TESTKIT_H
#define CMODBUS_TESTKIT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "cmodbus/base.h"

/* ---- Fake clock -------------------------------------------------------- */
typedef struct {
  mb_time_us now;
} tk_clock_t;

static inline void tk_clock_init(tk_clock_t* c) { c->now = 0u; }
static inline void tk_clock_set(tk_clock_t* c, mb_time_us t) {
  c->now = t; /* may move backwards on purpose — the library clamps */
}
static inline void tk_clock_advance(tk_clock_t* c, mb_time_us dt) {
  c->now += dt;
}
/* Pass as opts.clock with opts.clock_ctx = &clock. */
static inline mb_time_us tk_clock_now(void* ctx) {
  return ((tk_clock_t*)ctx)->now;
}

/* ---- Scripted transport ------------------------------------------------ */
#define TK_TRANSPORT_LOG_CAP 4096u
#define TK_TRANSPORT_FRAMES_CAP 64u
#define TK_TRANSPORT_SCRIPT_CAP 16u

typedef struct {
  mb_transport_t pub; /* hand &t.pub to opts.transport */
  uint8_t log[TK_TRANSPORT_LOG_CAP];
  size_t log_len; /* concatenated TX bytes (truncated at cap) */
  size_t frame_off[TK_TRANSPORT_FRAMES_CAP];
  size_t frame_len[TK_TRANSPORT_FRAMES_CAP];
  size_t n_frames;
  size_t writes; /* write() call count (script index) */
  size_t closes; /* close() call count */
  mb_err_t script[TK_TRANSPORT_SCRIPT_CAP];
  size_t script_len; /* write() i returns script[i], then MB_OK */
} tk_transport_t;

static inline mb_err_t tk_transport_write(void* ctx, const uint8_t* frame,
                                          size_t len) {
  tk_transport_t* t = (tk_transport_t*)ctx;
  if (t->n_frames < TK_TRANSPORT_FRAMES_CAP) {
    t->frame_off[t->n_frames] = t->log_len;
    t->frame_len[t->n_frames] = len;
    t->n_frames++;
  }
  const size_t room = TK_TRANSPORT_LOG_CAP - t->log_len;
  const size_t n = len < room ? len : room;
  if (n > 0u) {
    memcpy(t->log + t->log_len, frame, n);
    t->log_len += n;
  }
  const size_t call = t->writes++;
  return call < t->script_len ? t->script[call] : MB_OK;
}

static inline void tk_transport_close(void* ctx) {
  ((tk_transport_t*)ctx)->closes++;
}

static inline void tk_transport_init(tk_transport_t* t) {
  memset(t, 0, sizeof *t);
  t->pub.ctx = t;
  t->pub.write = tk_transport_write;
  t->pub.close = tk_transport_close;
}

/* ---- Arena (bump allocator over a caller block) ------------------------ */
/* Alignment helpers matching max_align_t, usable in C99/gnu99 builds too
 * (max_align_t and _Alignas are C11-only). */
typedef union {
  long long ll;
  long double ld;
  void* ptr;
} tk_max_align_u;

typedef struct {
  char c;
  tk_max_align_u u;
} tk_align_probe_t;

#define TK_MAX_ALIGN offsetof(tk_align_probe_t, u)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define TK_ALIGNAS(a) _Alignas(a)
#elif defined(_MSC_VER)
#define TK_ALIGNAS(a) __declspec(align(a))
#else
#define TK_ALIGNAS(a) __attribute__((aligned(a)))
#endif

/* Defines an arena backing block with the alignment the library promises
 * to plan against (master.h: max_align_t). */
#define TK_ARENA_DEF(name, bytes) TK_ALIGNAS(TK_MAX_ALIGN) uint8_t name[(bytes)]

typedef struct {
  uint8_t* base;
  size_t cap;
  size_t off;
} tk_arena_t;

static inline void tk_arena_init(tk_arena_t* a, void* buf, size_t cap) {
  a->base = (uint8_t*)buf;
  a->cap = cap;
  a->off = 0u;
}

/* NULL when the block cannot fit size at align — and then the arena is
 * untouched (a failed probe consumes nothing, so tests can bisect the
 * exact MB_ERR_NO_MEMORY boundary). */
static inline void* tk_arena_alloc(tk_arena_t* a, size_t size, size_t align) {
  const size_t mask = align - 1u;
  const size_t aligned = (a->off + mask) & ~mask;
  if (aligned + size > a->cap || aligned + size < aligned) {
    return NULL;
  }
  a->off = aligned + size;
  return a->base + aligned;
}

#endif /* CMODBUS_TESTKIT_H */
