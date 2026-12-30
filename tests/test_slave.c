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

/* Slave core tests (src/slave.c), RTU protocol unless noted.
 *
 * Contract: include/cmodbus/slave.h + include/cmodbus/base.h (the public
 * contract; each TEST cites its clause).
 */
#include <string.h>

#include "cmodbus/mb_config.h"
#include "cmodbus/slave.h"
#include "greatest.h"
#include "testkit.h"

#if MB_CONF_SLAVE

/* ---- Shared fixture: fake clock + scripted transport + opts builder ---- */
typedef struct {
  tk_clock_t clock;
  tk_transport_t tp;
} sfix_t;

static void sfix_init(sfix_t* f) {
  tk_clock_init(&f->clock);
  tk_transport_init(&f->tp);
}

static void sfix_opts(sfix_t* f, mb_slave_opts_t* o) {
  mb_slave_opts_init(o);
  o->transport = f->tp.pub;
  o->proto = MB_PROTO_RTU;
  o->clock = tk_clock_now;
  o->clock_ctx = &f->clock;
}

/* contract: slave.h mb_slave_create — the minimal valid configuration
 * (transport + proto + clock) creates; destroy on an idle instance fires
 * no callbacks */
#if MB_CONF_PROTO_RTU
TEST slave_create_minimal_ok(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);

  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));
  ASSERT(s != NULL);
  ASSERT(mb_slave_next_delay(s) < 0); /* slave owns no timers (slave.h:77) */
  mb_slave_destroy(s);
  ASSERT_EQ(0u, f.tp.writes);
  PASS();
}
#endif

/* contract: slave.h mb_slave_create — create validates required fields; on
 * failure *out is not written (slave.h:64-66) */
#if MB_CONF_PROTO_RTU
TEST slave_create_rejects_missing_required_fields(void) {
  sfix_t f;
  sfix_init(&f);

  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.transport.write = NULL;
  mb_slave_t* s = (mb_slave_t*)&o; /* sentinel: must survive */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&o, &s));
  ASSERT(s == (mb_slave_t*)&o);

  sfix_opts(&f, &o);
  o.clock = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&o, &s));

  sfix_opts(&f, &o);
  o.struct_size = 1u; /* ABI guard */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&o, &s));

  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(NULL, &s));
  PASS();
}
#endif

/* contract: base.h:96-97 — frame_gap_us != 0 && frame_gap_us <
 * inter_char_timeout_us fails create with MB_ERR_INVALID */
#if MB_CONF_PROTO_RTU
TEST slave_create_validates_rtu_timing_relation(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 100u;
  o.u.rtu.inter_char_timeout_us = 200u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&o, &s));
  PASS();
}
#endif

/* contract: base.h:119-121 + slave.h:39 — CONCURRENT requires TCP */
#if MB_CONF_PROTO_RTU
TEST slave_create_rejects_concurrent_on_rtu(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_create(&o, &s));
  PASS();
}
#endif

/* contract: slave.h:56-57,62-66 — a caller arena sized exactly
 * mb_slave_sizeof() creates; one byte short fails with MB_ERR_NO_MEMORY
 * and leaves the arena untouched (no side effects) */
#if MB_CONF_PROTO_RTU
TEST slave_create_arena_exact_fit_and_shortfall(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);

  const size_t need = mb_slave_sizeof(&o);
  ASSERT(need > 0u);

  TK_ARENA_DEF(block, 16384u + (128u * (size_t)MB_CONF_CUSTOM_FC_MAX));
  ASSERT(need <= sizeof block);

  o.memory = block;
  o.memory_len = need - 1u;
  mb_slave_t* s = (mb_slave_t*)&o; /* sentinel */
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_slave_create(&o, &s));
  ASSERT(s == (mb_slave_t*)&o); /* untouched */

  o.memory_len = need;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));
  ASSERT(s == (mb_slave_t*)block); /* arena-based: instance at block base */
  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:62 — mb_slave_sizeof is a pure function of opts */
#if MB_CONF_PROTO_RTU
TEST slave_sizeof_grows_with_queue_len(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 2u;
  const size_t small = mb_slave_sizeof(&o);
  o.queue_len = 8u;
  const size_t large = mb_slave_sizeof(&o);
  ASSERT(small > 0u);
  ASSERT(large > small);
  PASS();
}
#endif

/* ---- Store recording fixture: a unit store that logs every call ---- */
typedef struct {
  unsigned calls;
  mb_slave_req_t* last_req;
  uint16_t addr;
  uint16_t count;
  uint8_t unit; /* mb_slave_req_unit() seen inside the handler */
  uint8_t fc;   /* mb_slave_req_fc() */
  size_t pdu_len;
  uint8_t pdu[8];
  size_t resp_cap;     /* mb_slave_resp_buf() cap */
  mb_err_t reply_err;  /* mb_slave_reply() result */
  mb_err_t reply2_err; /* second reply (exactly-once probe) */
  int async;           /* 1 = stash the req, do not reply in the handler */
} store_rec_t;

static void store_read_holding(void* ctx, mb_slave_req_t* req, uint16_t addr,
                               uint16_t count) {
  store_rec_t* r = (store_rec_t*)ctx;
  r->calls++;
  r->last_req = req;
  r->addr = addr;
  r->count = count;
  r->unit = mb_slave_req_unit(req);
  r->fc = mb_slave_req_fc(req);
  const uint8_t* pdu = NULL;
  size_t pdu_len = 0u;
  mb_slave_req_pdu(req, &pdu, &pdu_len);
  r->pdu_len = pdu_len;
  if (pdu_len <= sizeof r->pdu) {
    memcpy(r->pdu, pdu, pdu_len);
  }
  if (r->async == 0) {
    /* echo-style response: byteCount + count big-endian registers */
    size_t cap = 0u;
    uint8_t* buf = mb_slave_resp_buf(req, &cap);
    r->resp_cap = cap;
    if (buf == NULL || cap < 1u + (2u * count)) {
      r->reply_err = MB_ERR_INVALID;
      return;
    }
    buf[0] = (uint8_t)(2u * count);
    for (uint16_t i = 0u; i < count; i++) {
      buf[1u + (2u * i)] = (uint8_t)(i + 1u);
      buf[2u + (2u * i)] = 0u;
    }
    r->reply_err = mb_slave_reply(req, 1u + (2u * count));
  }
}

/* contract: slave.h:87-106 — a registered unit's store receives a decoded
 * FC3 request; the reply is written to the wire as unit + FC + PDU + CRC.
 * Known wire vectors shared with the master-side tests. */
#if MB_CONF_PROTO_RTU
TEST slave_fc3_happy_path(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {
      .ctx = &rec,
      .read_holding = store_read_holding,
  };
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 0x01, &store));

  static const uint8_t req_frame[] = {0x01, 0x03, 0x00, 0x6b,
                                      0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, req_frame, sizeof req_frame);

  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0x006b, rec.addr);
  ASSERT_EQ(0x0003, rec.count);
  ASSERT_EQ(0x01, rec.unit);
  ASSERT_EQ(0x03, rec.fc);
  ASSERT_EQ(MB_OK, rec.reply_err);
  ASSERT_EQ(7u, rec.resp_cap); /* 1 + 2*count: the exact spec-legal cap */
  static const uint8_t want_pdu[] = {0x00, 0x6b, 0x00, 0x03};
  ASSERT_EQ(4u, rec.pdu_len);
  ASSERT_MEM_EQ(want_pdu, rec.pdu, sizeof want_pdu);

  /* response: byteCount 6 + regs 1/2/3 (little-endian per reg: hi=index) */
  ASSERT_EQ(1u, f.tp.writes);
  static const uint8_t want_tx[] = {0x01, 0x03, 0x06, 0x01, 0x00,
                                    0x02, 0x00, 0x03, 0x00};
  ASSERT_EQ(9u + 2u, f.tp.log_len);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);
  /* trailing CRC validates the whole frame (residue property) */
  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:103 — add_unit rejects unit 0 / >247 / NULL store;
 * re-adding replaces the store (slave.h:101-102) */
#if MB_CONF_PROTO_RTU
TEST slave_add_unit_validation_and_replace(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 0u, &store));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 248u, &store));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 1u, NULL));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store)); /* replace: OK */

  mb_slave_remove_unit(s, 1u);
  /* after removal the unit is unknown again: a unicast request is answered
   * with exception 0x0A (slave.h:87-92) */
  static const uint8_t req_frame[] = {0x01, 0x03, 0x00, 0x6b,
                                      0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, req_frame, sizeof req_frame);
  ASSERT_EQ(0u, rec.calls);
  ASSERT_EQ(1u, f.tp.writes);
  static const uint8_t want_tx[] = {0x01, 0x83, 0x0a, 0xc1, 0x37};
  ASSERT_EQ(sizeof want_tx, f.tp.log_len);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h — a slave holds up to MB_CONF_UNIT_MAX distinct units
 * (default 247, range 1..247) with ARBITRARY unit ids in 1..247 (sparse is
 * fine): a NEW unit id beyond the count cap fails with MB_ERR_NO_MEMORY and
 * no side effects, re-adding a registered unit id still replaces its store
 * (MB_OK), invalid args still return MB_ERR_INVALID, and remove_unit frees
 * a count slot for a new unit id */
static uint8_t ut_sparse_id(uint16_t j) {
  return (uint8_t)(((uint32_t)j * 73u) % 247u) + 1u;
}

TEST slave_unit_table_capacity_bounds(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
#if !MB_CONF_PROTO_RTU
#if MB_CONF_PROTO_TCP
  o.proto = MB_PROTO_TCP;
#else
  o.proto = MB_PROTO_ASCII;
#endif
#endif
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  const mb_slave_store_t store = {.ctx = NULL,
                                  .read_holding = store_read_holding};
  const uint16_t cap = (uint16_t)MB_CONF_UNIT_MAX;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 0u, &store));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 248u, &store));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 1u, NULL));

  for (uint16_t j = 0u; j < cap; j++) {
    ASSERT_EQ(MB_OK, mb_slave_add_unit(s, ut_sparse_id(j), &store));
  }
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, ut_sparse_id(0u), &store)); /* update */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_add_unit(s, 0u, &store)); /* bad arg */

#if MB_CONF_UNIT_MAX < 247
  const uint8_t extra = ut_sparse_id(cap);
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_slave_add_unit(s, extra, &store));
  mb_slave_remove_unit(s, ut_sparse_id((uint16_t)(cap / 2u)));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, extra, &store));
  ASSERT_EQ(MB_ERR_NO_MEMORY,
            mb_slave_add_unit(s, ut_sparse_id((uint16_t)(cap + 1u)), &store));
#endif

  mb_slave_remove_unit(s, 0u);
  mb_slave_remove_unit(s, 248u);
  mb_slave_remove_unit(s, 255u);
  mb_slave_destroy(s);
  PASS();
}

/* contract: slave.h:87-92 — a unicast request for an unknown unit is
 * answered with exception MB_EXC_GATEWAY_PATH_UNAVAILABLE (0x0A) and
 * reported via on_exception_reply (matching njs _processFrame) */
#if MB_CONF_PROTO_RTU
TEST slave_unknown_unit_gets_0x0a(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  static const uint8_t req_frame[] = {0x09, 0x03, 0x00, 0x6b,
                                      0x00, 0x03, 0x75, 0x5f};
  mb_slave_input(s, req_frame, sizeof req_frame);
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_EQ(5u, f.tp.log_len);
  ASSERT_EQ(0x09, f.tp.log[0]);
  ASSERT_EQ(0x83, f.tp.log[1]); /* fc | 0x80 */
  ASSERT_EQ(0x0a, f.tp.log[2]);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.1.4: PDU validation + exception-code ordering ---- */

/* contract: slave.h:176-182 — quantity/shape violations are answered with
 * MB_EXC_ILLEGAL_DATA_VALUE (0x03) before any handler runs (njs
 * _handleFC* ceilings: FC1/2 1..2000, FC3/4 1..125, FC5 value
 * 0xFF00/0x0000, FC8 sub-function 0x0000, FC15 <=1968 + byteCount match,
 * FC16 <=123, FC23 write <=121) */
#if MB_CONF_PROTO_RTU
TEST slave_pdu_validation_fires_0x03(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t cases[][19] = {
      {0x01, 0x01, 0x00, 0x13, 0x00, 0x00, 0xcd, 0xcf}, /* FC1 count 0 */
      {0x01, 0x03, 0x00, 0x6b, 0x00, 0x7e, 0xb4, 0x36}, /* FC3 count 126 */
      {0x01, 0x05, 0x00, 0xac, 0xff, 0x01, 0x8d, 0xdb}, /* FC5 bad value */
      {0x01, 0x08, 0x00, 0x01, 0xa5, 0x37, 0x8b, 0x4d}, /* FC8 sub 1 */
      /* FC15 count 9 but byteCount 1 (needs 2) */
      {0x01, 0x0f, 0x00, 0x13, 0x00, 0x09, 0x01, 0xcd, 0xeb, 0x03},
      /* FC16 count 124 (> 123) */
      {0x01, 0x10, 0x00, 0x01, 0x00, 0x7c, 0x02, 0x00, 0x0a, 0x3f, 0xea},
  };
  const uint8_t lens[] = {8u, 8u, 8u, 8u, 10u, 11u};
  const uint8_t want_fc[] = {0x81, 0x83, 0x85, 0x88, 0x8f, 0x90};

  for (size_t i = 0u; i < sizeof lens; i++) {
    const size_t before = f.tp.writes;
    mb_slave_input(s, cases[i], lens[i]);
    ASSERT_EQ(before + 1u, f.tp.writes);
    const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
    ASSERT_EQ(0x01, fr[0]);
    ASSERT_EQ(want_fc[i], fr[1]);
    ASSERT_EQ(0x03, fr[2]);
  }
  ASSERT_EQ(0u, rec.calls); /* no handler ever ran (slave.h:179-182) */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:172-174 — a NULL handler is answered with
 * MB_EXC_ILLEGAL_FUNCTION (0x01), AFTER the shape check (a malformed PDU
 * to a missing handler still yields 0x03; slave.h:180-182) */
#if MB_CONF_PROTO_RTU
TEST slave_null_handler_gets_0x01_after_shape(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  /* store implements only read_holding: FC2 has a NULL handler */
  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* well-formed FC2 request → 0x01 */
  static const uint8_t fc2_req[] = {0x01, 0x02, 0x00, 0x13,
                                    0x00, 0x13, 0xc8, 0x02};
  mb_slave_input(s, fc2_req, sizeof fc2_req);
  static const uint8_t want1[] = {0x01, 0x82, 0x01, 0x81, 0x60};
  ASSERT_EQ(sizeof want1, f.tp.log_len);
  ASSERT_MEM_EQ(want1, f.tp.log, sizeof want1);

  /* malformed FC2 (count 0) → 0x03 precedes the NULL-handler 0x01 */
  static const uint8_t fc2_bad[] = {0x01, 0x02, 0x00, 0x13,
                                    0x00, 0x00, 0x89, 0xcf};
  mb_slave_input(s, fc2_bad, sizeof fc2_bad);
  const uint8_t* fr = &f.tp.log[f.tp.frame_off[1]];
  ASSERT_EQ(0x82, fr[1]);
  ASSERT_EQ(0x03, fr[2]);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:176-182 + njs _processFrame — a frame with several
 * faults takes the FIRST verdict in the fixed order: unsupported FC
 * (0x01, at arrival) precedes routing (0x0A); routing precedes the shape
 * check (0x03). TCP frames so arbitrary FCs/lengths are framable. */
#if MB_CONF_PROTO_TCP
TEST slave_exception_ordering_multi_fault(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* unsupported FC 0x64 for an UNKNOWN unit: 0x01 wins over 0x0A */
  static const uint8_t f1[] = {0x00, 0x01, 0x00, 0x00, 0x00,
                               0x03, 0x09, 0x64, 0x00};
  mb_slave_input(s, f1, sizeof f1);
  ASSERT_EQ(1u, f.tp.writes);
  {
    const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
    ASSERT_EQ(0xe4, fr[7]); /* fc | 0x80 */
    ASSERT_EQ(0x01, fr[8]);
  }

  /* known FC, unknown unit, bad quantity: routing's 0x0A wins over 0x03 */
  static const uint8_t f2[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x06,
                               0x09, 0x03, 0x00, 0x6b, 0x00, 0x7e};
  mb_slave_input(s, f2, sizeof f2);
  {
    const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
    ASSERT_EQ(0x83, fr[7]);
    ASSERT_EQ(0x0a, fr[8]);
  }

  /* known unit, bad shape (FC3 len 2 != 4): 0x03 */
  static const uint8_t f3[] = {0x00, 0x03, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x03, 0x00, 0x6b};
  mb_slave_input(s, f3, sizeof f3);
  {
    const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
    ASSERT_EQ(0x83, fr[7]);
    ASSERT_EQ(0x03, fr[8]);
  }

  /* known unit, registered FC handler missing + bad shape: 0x03 first */
  static const uint8_t f4[] = {0x00, 0x04, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x02, 0x00, 0x13};
  mb_slave_input(s, f4, sizeof f4);
  {
    const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
    ASSERT_EQ(0x82, fr[7]);
    ASSERT_EQ(0x03, fr[2 + 6]); /* pdu after 6-byte MBAP + unit */
  }

  ASSERT_EQ(0u, rec.calls);
  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.1.5: every store handler receives parsed arguments ---- */
typedef struct {
  unsigned total;
  uint8_t fc;
  uint8_t unit;
  uint16_t addr;
  uint16_t count;
  uint16_t addr2; /* FC 23 write addr */
  uint16_t count2;
  uint16_t value;
  uint16_t and_mask;
  uint16_t or_mask;
  uint8_t on;
  uint8_t read_code;
  uint8_t object_id;
  uint16_t values[4];
  uint16_t nvalues;
  uint8_t bits[8];
  uint16_t nbits;
  mb_err_t reply_err;
} allfcxrec_t;

#if MB_CONF_PROTO_RTU
static void allfcxcommon(allfcxrec_t* r, mb_slave_req_t* req, uint8_t fc,
                         uint16_t addr) {
  r->total++;
  r->fc = fc;
  r->addr = addr;
  r->unit = mb_slave_req_unit(req);
}
#endif

#if MB_CONF_PROTO_RTU
static mb_err_t allfcxreply_echo(allfcxrec_t* r, mb_slave_req_t* req,
                                 size_t len) {
  /* echo the request PDU prefix (write-FC responses) */
  const uint8_t* pdu = NULL;
  size_t pdu_len = 0u;
  mb_slave_req_pdu(req, &pdu, &pdu_len);
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  memcpy(buf, pdu, len);
  r->reply_err = mb_slave_reply(req, len);
  return r->reply_err;
}
#endif

#if MB_CONF_PROTO_RTU
static void h_read_bits(void* ctx, mb_slave_req_t* req, uint16_t addr,
                        uint16_t count) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, mb_slave_req_fc(req), addr);
  r->count = count;
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  const uint16_t bc = (uint16_t)((count + 7u) / 8u);
  buf[0] = (uint8_t)bc;
  memset(buf + 1, 0, bc);
  r->reply_err = mb_slave_reply(req, 1u + bc);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_read_regs(void* ctx, mb_slave_req_t* req, uint16_t addr,
                        uint16_t count) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, mb_slave_req_fc(req), addr);
  r->count = count;
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = (uint8_t)(2u * count);
  for (uint16_t i = 0u; i < count; i++) {
    buf[1u + (2u * i)] = (uint8_t)(i + 1u);
    buf[2u + (2u * i)] = 0u;
  }
  r->reply_err = mb_slave_reply(req, 1u + (2u * count));
}
#endif

#if MB_CONF_PROTO_RTU
static void h_write_coil(void* ctx, mb_slave_req_t* req, uint16_t addr,
                         bool on) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x05, addr);
  r->on = (uint8_t)on;
  allfcxreply_echo(r, req, 4u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_write_reg(void* ctx, mb_slave_req_t* req, uint16_t addr,
                        uint16_t value) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x06, addr);
  r->value = value;
  allfcxreply_echo(r, req, 4u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_diag(void* ctx, mb_slave_req_t* req, uint16_t data) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x08, 0u);
  r->value = data;
  allfcxreply_echo(r, req, 4u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_write_multi_coils(void* ctx, mb_slave_req_t* req, uint16_t addr,
                                const uint8_t* bits, uint16_t count) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x0f, addr);
  r->count = count;
  const uint16_t bc = (uint16_t)((count + 7u) / 8u);
  memcpy(r->bits, bits, bc <= sizeof r->bits ? bc : sizeof r->bits);
  r->nbits = bc;
  allfcxreply_echo(r, req, 4u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_write_multi_regs(void* ctx, mb_slave_req_t* req, uint16_t addr,
                               const uint16_t* values, uint16_t count) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x10, addr);
  r->count = count;
  for (uint16_t i = 0u; i < count && i < 4u; i++) {
    r->values[i] = values[i];
  }
  r->nvalues = count;
  allfcxreply_echo(r, req, 4u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_report_server_id(void* ctx, mb_slave_req_t* req) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x11, 0u);
  /* njs default shape: byteCount = sidLen + 1 + extraLen, missing
   * serverId defaults to the unit id, missing run indicator is 0xFF */
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = 2u;
  buf[1] = mb_slave_req_unit(req);
  buf[2] = 0xffu;
  r->reply_err = mb_slave_reply(req, 3u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_mask_write(void* ctx, mb_slave_req_t* req, uint16_t addr,
                         uint16_t and_mask, uint16_t or_mask) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x16, addr);
  r->and_mask = and_mask;
  r->or_mask = or_mask;
  allfcxreply_echo(r, req, 6u);
}
#endif

#if MB_CONF_PROTO_RTU
static void h_readwrite(void* ctx, mb_slave_req_t* req, uint16_t read_addr,
                        uint16_t read_count, uint16_t write_addr,
                        const uint16_t* values, uint16_t write_count) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x17, read_addr);
  r->count = read_count;
  r->addr2 = write_addr;
  r->count2 = write_count;
  for (uint16_t i = 0u; i < write_count && i < 4u; i++) {
    r->values[i] = values[i];
  }
  r->nvalues = write_count;
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = (uint8_t)(2u * read_count);
  for (uint16_t i = 0u; i < read_count; i++) {
    buf[1u + (2u * i)] = (uint8_t)(i + 1u);
    buf[2u + (2u * i)] = 0u;
  }
  r->reply_err = mb_slave_reply(req, 1u + (2u * read_count));
}
#endif

#if MB_CONF_PROTO_RTU
static void h_read_device_id(void* ctx, mb_slave_req_t* req, uint8_t read_code,
                             uint8_t object_id) {
  allfcxrec_t* r = (allfcxrec_t*)ctx;
  allfcxcommon(r, req, 0x2b, 0u);
  r->read_code = read_code;
  r->object_id = object_id;
  /* minimal hand-built response: MEI 0x0E, code echo, conformity BASIC,
   * no more, next 0, zero objects */
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = 0x0eu;
  buf[1] = read_code;
  buf[2] = 0x01u;
  buf[3] = 0x00u;
  buf[4] = 0x00u;
  buf[5] = 0x00u;
  r->reply_err = mb_slave_reply(req, 6u);
}
#endif

/* contract: slave.h:183-233 — every store handler receives the parsed
 * request arguments (FC15 packed bits / FC16+23 parsed values borrowed
 * inside the callback); responses hit the wire byte-exactly. Frames are
 * the V1.1b3 examples shared with the master-side tests. */
#if MB_CONF_PROTO_RTU
TEST slave_all_fcxdispatch(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  allfcxrec_t r;
  memset(&r, 0, sizeof r);
  const mb_slave_store_t store = {
      .ctx = &r,
      .read_coils = h_read_bits,
      .read_discrete = h_read_bits,
      .read_holding = h_read_regs,
      .read_input = h_read_regs,
      .write_coil = h_write_coil,
      .write_reg = h_write_reg,
      .write_multi_coils = h_write_multi_coils,
      .write_multi_regs = h_write_multi_regs,
      .mask_write_reg = h_mask_write,
      .readwrite_regs = h_readwrite,
      .diag_return_query_data = h_diag,
      .report_server_id = h_report_server_id,
      .read_device_id = h_read_device_id,
  };
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc1[] = {0x01, 0x01, 0x00, 0x13, 0x00, 0x13, 0x8c, 0x02};
  mb_slave_input(s, fc1, sizeof fc1);
  ASSERT_EQ(1u, r.total);
  ASSERT_EQ(0x01, r.fc);
  ASSERT_EQ(0x0013, r.addr);
  ASSERT_EQ(19u, r.count);
  static const uint8_t fc1_resp[] = {0x01, 0x01, 0x03, 0x00,
                                     0x00, 0x00, 0x3c, 0x4e};
  ASSERT_EQ(8u, f.tp.log_len);
  ASSERT_MEM_EQ(fc1_resp, f.tp.log, sizeof fc1_resp);

  static const uint8_t fc5[] = {0x01, 0x05, 0x00, 0xac, 0xff, 0x00, 0x4c, 0x1b};
  mb_slave_input(s, fc5, sizeof fc5);
  ASSERT_EQ(0x05, r.fc);
  ASSERT_EQ(0x00ac, r.addr);
  ASSERT_EQ(1u, r.on);
  /* echo == request frame */
  ASSERT_MEM_EQ(fc5, &f.tp.log[f.tp.frame_off[1]], sizeof fc5);

  static const uint8_t fc6[] = {0x01, 0x06, 0x00, 0x01, 0x00, 0x03, 0x98, 0x0b};
  mb_slave_input(s, fc6, sizeof fc6);
  ASSERT_EQ(0x06, r.fc);
  ASSERT_EQ(0x0003, r.value);
  ASSERT_MEM_EQ(fc6, &f.tp.log[f.tp.frame_off[2]], sizeof fc6);

  static const uint8_t fc8[] = {0x01, 0x08, 0x00, 0x00, 0xa5, 0x37, 0xda, 0x8d};
  mb_slave_input(s, fc8, sizeof fc8);
  ASSERT_EQ(0x08, r.fc);
  ASSERT_EQ(0xa537, r.value);
  ASSERT_MEM_EQ(fc8, &f.tp.log[f.tp.frame_off[3]], sizeof fc8);

  /* FC 15: V1.1b3 §6.11 example — packed bits borrowed in the callback */
  static const uint8_t fc15[] = {0x01, 0x0f, 0x00, 0x13, 0x00, 0x0a,
                                 0x02, 0xcd, 0x01, 0x72, 0xcb};
  mb_slave_input(s, fc15, sizeof fc15);
  ASSERT_EQ(0x0f, r.fc);
  ASSERT_EQ(0x0013, r.addr);
  ASSERT_EQ(10u, r.count);
  ASSERT_EQ(2u, r.nbits);
  ASSERT_EQ(0xcdu, r.bits[0]);
  ASSERT_EQ(0x01u, r.bits[1]);
  static const uint8_t fc15_resp[] = {0x01, 0x0f, 0x00, 0x13,
                                      0x00, 0x0a, 0x24, 0x09};
  ASSERT_MEM_EQ(fc15_resp, &f.tp.log[f.tp.frame_off[4]], sizeof fc15_resp);

  /* FC 16: V1.1b3 §6.12 example — values parsed big-endian */
  static const uint8_t fc16[] = {0x01, 0x10, 0x00, 0x01, 0x00, 0x02, 0x04,
                                 0x00, 0x0a, 0x01, 0x02, 0x92, 0x30};
  mb_slave_input(s, fc16, sizeof fc16);
  ASSERT_EQ(0x10, r.fc);
  ASSERT_EQ(2u, r.nvalues);
  ASSERT_EQ(0x000a, r.values[0]);
  ASSERT_EQ(0x0102, r.values[1]);
  static const uint8_t fc16_resp[] = {0x01, 0x10, 0x00, 0x01,
                                      0x00, 0x02, 0x10, 0x08};
  ASSERT_MEM_EQ(fc16_resp, &f.tp.log[f.tp.frame_off[5]], sizeof fc16_resp);

  static const uint8_t fc17[] = {0x01, 0x11, 0xc0, 0x2c};
  mb_slave_input(s, fc17, sizeof fc17);
  ASSERT_EQ(0x11, r.fc);
  static const uint8_t fc17_resp[] = {0x01, 0x11, 0x02, 0x01, 0xff, 0xfc, 0xec};
  ASSERT_MEM_EQ(fc17_resp, &f.tp.log[f.tp.frame_off[6]], sizeof fc17_resp);

  static const uint8_t fc22[] = {0x01, 0x16, 0x00, 0x04, 0x00,
                                 0xf2, 0x00, 0x25, 0x67, 0xee};
  mb_slave_input(s, fc22, sizeof fc22);
  ASSERT_EQ(0x16, r.fc);
  ASSERT_EQ(0x00f2, r.and_mask);
  ASSERT_EQ(0x0025, r.or_mask);
  ASSERT_MEM_EQ(fc22, &f.tp.log[f.tp.frame_off[7]], sizeof fc22);

  /* FC 23: V1.1b3 §6.17 example — write parsed, read shaped by handler */
  static const uint8_t fc23[] = {0x01, 0x17, 0x00, 0x03, 0x00, 0x02, 0x00, 0x0e,
                                 0x00, 0x01, 0x02, 0x00, 0xff, 0xa5, 0xda};
  mb_slave_input(s, fc23, sizeof fc23);
  ASSERT_EQ(0x17, r.fc);
  ASSERT_EQ(0x0003, r.addr);
  ASSERT_EQ(2u, r.count);
  ASSERT_EQ(0x000e, r.addr2);
  ASSERT_EQ(1u, r.count2);
  ASSERT_EQ(0x00ff, r.values[0]);
  static const uint8_t fc23_resp[] = {0x01, 0x17, 0x04, 0x01, 0x00,
                                      0x02, 0x00, 0xf9, 0xbb};
  ASSERT_MEM_EQ(fc23_resp, &f.tp.log[f.tp.frame_off[8]], sizeof fc23_resp);

  static const uint8_t fc43[] = {0x01, 0x2b, 0x0e, 0x01, 0x00, 0x70, 0x77};
  mb_slave_input(s, fc43, sizeof fc43);
  ASSERT_EQ(0x2b, r.fc);
  ASSERT_EQ(1u, r.read_code);
  ASSERT_EQ(0u, r.object_id);
  static const uint8_t fc43_resp[] = {0x01, 0x2b, 0x0e, 0x01, 0x01,
                                      0x00, 0x00, 0x00, 0x27, 0xd7};
  ASSERT_MEM_EQ(fc43_resp, &f.tp.log[f.tp.frame_off[9]], sizeof fc43_resp);

  ASSERT_EQ(10u, r.total);
  ASSERT_EQ(MB_OK, r.reply_err);
  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.2: response pool + exactly-once ---- */

/* contract: slave.h:160-166 — mb_slave_resp_buf hands the handler a
 * zero-copy slot whose cap is EXACTLY the largest spec-legal response to
 * this req; bytes written there are the bytes on the wire */
#if MB_CONF_PROTO_RTU
TEST slave_resp_buf_exact_caps(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* FC3 count 3 → cap 1 + 2*3 = 7 */
  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(7u, rec.resp_cap);
  /* zero-copy proof: the TX payload IS the buffer content */
  static const uint8_t want[] = {0x01, 0x03, 0x06, 0x01, 0x00, 0x02,
                                 0x00, 0x03, 0x00, 0x21, 0xec};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_EQ(sizeof want, f.tp.log_len);
  ASSERT_MEM_EQ(want, f.tp.log, sizeof want);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:157-169 — every req settles exactly once: after a
 * reply, any further reply/reply_exception is MB_ERR_INVALID; an
 * over-cap length is rejected WITHOUT settling (the handler still owns
 * the req) */
#if MB_CONF_PROTO_RTU
TEST slave_reply_exactly_once(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1; /* stash the req */
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0u, f.tp.writes); /* async: no reply yet */

  mb_slave_req_t* req = rec.last_req;
  /* over the cap (7): rejected, req still live */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_reply(req, 8u));
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  ASSERT(buf != NULL); /* still owned */
  buf[0] = 0x06u;
  memset(buf + 1, 0, 6u);
  ASSERT_EQ(MB_OK, mb_slave_reply(req, 7u));
  ASSERT_EQ(1u, f.tp.writes);

  /* settled: every further completion attempt is INVALID */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_reply(req, 7u));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_reply_exception(req, 0x02u));
  ASSERT(mb_slave_resp_buf(req, NULL) == NULL);
  ASSERT_EQ(1u, f.tp.writes); /* exactly one frame on the wire */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:149-169 — a handler may hold the req and complete it
 * later; the accessors stay valid until settlement */
#if MB_CONF_PROTO_RTU
TEST slave_async_completion(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0u, f.tp.writes);

  /* time passes; nothing happens without a reply (no slave timers) */
  tk_clock_advance(&f.clock, (mb_time_us)60u * 1000u * 1000u);
  mb_slave_pump(s);
  ASSERT_EQ(0u, f.tp.writes);

  mb_slave_req_t* req = rec.last_req;
  ASSERT_EQ(0x01, mb_slave_req_unit(req)); /* accessors still valid */
  ASSERT_EQ(0x03, mb_slave_req_fc(req));
  const uint8_t* pdu = NULL;
  size_t pdu_len = 0u;
  mb_slave_req_pdu(req, &pdu, &pdu_len);
  ASSERT_EQ(4u, pdu_len);
  ASSERT_EQ(0x6b, pdu[1]);

  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = 0x02u;
  buf[1] = 0x00u;
  buf[2] = 0x2bu;
  ASSERT_EQ(MB_OK, mb_slave_reply(req, 3u));
  static const uint8_t want[] = {0x01, 0x03, 0x02, 0x00, 0x2b, 0xf8, 0x5b};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want, f.tp.log, sizeof want);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:90-97 + base.h core contract 5 — reset kills every
 * pending req without notification (the caller knows; the library never
 * kills reqs on its own); a reply afterwards is MB_ERR_INVALID; the slot
 * is then reusable (a fresh request dispatches and completes normally).
 * Queued frames are dropped silently. */
#if MB_CONF_PROTO_RTU
TEST slave_abort_on_reset_and_slot_reuse(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 2u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1; /* stash the req */
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* one in-flight (async) + one queued */
  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls); /* the second is queued, not dispatched */

  mb_slave_reset(s);
  /* the observable abort consequence: any reply on the stashed handle is
   * INVALID (slave.h:157-159), and nothing hit the wire */
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_reply(rec.last_req, 3u));
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_reply_exception(rec.last_req, 0x04u));
  ASSERT_EQ(0u, f.tp.writes);

  /* slot reuse: a fresh request dispatches and completes normally */
  rec.async = 0;
  rec.calls = 0u;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.reply_err);
  ASSERT_EQ(1u, f.tp.writes);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- audit recorder ---- */
typedef struct {
  unsigned exc_calls;
  uint8_t exc_unit;
  uint8_t exc_fc;
  uint8_t exc_code;
  unsigned denied_calls;
  mb_audit_denial_t denied_kind;
  uint8_t denied_unit;
  unsigned write_failed_calls;
  mb_err_t write_failed_err;
} audit_rec_t;

#if MB_CONF_PROTO_RTU
static void audit_on_exception(mb_slave_t* s, uint8_t unit, uint8_t fc,
                               uint8_t exc_code, const uint8_t* pdu,
                               size_t pdu_len, uint16_t transaction,
                               void* user) {
  (void)s;
  (void)pdu;
  (void)pdu_len;
  (void)transaction;
  audit_rec_t* r = (audit_rec_t*)user;
  r->exc_calls++;
  r->exc_unit = unit;
  r->exc_fc = fc;
  r->exc_code = exc_code;
}
#endif

#if MB_CONF_PROTO_RTU
static void audit_on_denied(mb_slave_t* s, mb_audit_denial_t kind, uint8_t unit,
                            uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                            uint16_t transaction, void* user) {
  (void)s;
  (void)fc;
  (void)pdu;
  (void)pdu_len;
  (void)transaction;
  audit_rec_t* r = (audit_rec_t*)user;
  r->denied_calls++;
  r->denied_kind = kind;
  r->denied_unit = unit;
}
#endif

#if MB_CONF_PROTO_RTU
static void audit_on_write_failed(mb_slave_t* s, uint8_t unit, uint8_t fc,
                                  const uint8_t* frame, size_t len,
                                  mb_err_t err, uint16_t transaction,
                                  void* user) {
  (void)s;
  (void)unit;
  (void)fc;
  (void)frame;
  (void)len;
  (void)transaction;
  audit_rec_t* r = (audit_rec_t*)user;
  r->write_failed_calls++;
  r->write_failed_err = err;
}
#endif

/* ---- broadcast write recorder (per-unit ctx distinguishes the unit) ---- */
typedef struct {
  unsigned calls;
  uint16_t addr;
  uint16_t value;
  uint8_t req_unit; /* mb_slave_req_unit(): 0 on a broadcast req */
  uint8_t my_unit;  /* the unit this store is registered as */
} bc_rec_t;

#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 2
static void bc_write_reg(void* ctx, mb_slave_req_t* req, uint16_t addr,
                         uint16_t value) {
  bc_rec_t* r = (bc_rec_t*)ctx;
  r->calls++;
  r->addr = addr;
  r->value = value;
  r->req_unit = mb_slave_req_unit(req);
  (void)mb_slave_reply(req, 4u); /* settle cheaply inside the handler */
}
#endif
#endif

/* ---- 4.3.1: queue strategies ---- */

/* contract: slave.h:97-100 + base.h:122-124 — DROP_STALE: a new arrival
 * supersedes every queued frame; the pruning is SILENT (no TX, no
 * callback — the frame was never dispatched) */
#if MB_CONF_PROTO_RTU
TEST slave_drop_stale_prunes_silently(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o); /* DROP_STALE is the zero default */
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc3_a[] = {0x01, 0x03, 0x00, 0x6b,
                                  0x00, 0x03, 0x74, 0x17};
  static const uint8_t fc3_b[] = {0x01, 0x03, 0x00, 0x00,
                                  0x00, 0x01, 0x84, 0x0a};
  mb_slave_input(s, fc3_a, sizeof fc3_a); /* dispatches (async) */
  mb_slave_input(s, fc3_b, sizeof fc3_b); /* queued */
  mb_slave_input(s, fc3_a, sizeof fc3_a); /* supersedes the queued one */
  ASSERT_EQ(1u, rec.calls);

  /* settle the in-flight one: the LAST arrival dispatches next */
  rec.async = 0;
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.last_req, 3u));
  ASSERT_EQ(2u, rec.calls);
  ASSERT_EQ(0x006b, rec.addr); /* fc3_a again, never fc3_b */
  ASSERT_EQ(2u, f.tp.writes);  /* replies only; nothing for the pruned */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: base.h:126 — FIFO: queued frames dispatch in arrival order */
#if MB_CONF_PROTO_RTU
TEST slave_fifo_order(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 3u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t a[] = {0x01, 0x03, 0x00, 0x01, 0x00, 0x01, 0xd5, 0xca};
  static const uint8_t b[] = {0x01, 0x03, 0x00, 0x02, 0x00, 0x01, 0x25, 0xca};
  static const uint8_t c[] = {0x01, 0x03, 0x00, 0x03, 0x00, 0x01, 0x74, 0x0a};
  mb_slave_input(s, a, sizeof a); /* in-flight */
  mb_slave_input(s, b, sizeof b); /* queued */
  mb_slave_input(s, c, sizeof c); /* queued */
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0x0001, rec.addr);

  static uint16_t order[3];
  unsigned n = 0u;
  order[n++] = rec.addr;
  /* every settle releases exactly the next queued frame */
  mb_slave_req_t* req_a = rec.last_req;
  ASSERT_EQ(MB_OK, mb_slave_reply(req_a, 3u));
  ASSERT_EQ(2u, rec.calls);
  order[n++] = rec.addr;
  mb_slave_req_t* req_b = rec.last_req;
  ASSERT_EQ(MB_OK, mb_slave_reply(req_b, 3u));
  ASSERT_EQ(3u, rec.calls);
  order[n++] = rec.addr;
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.last_req, 3u));
  ASSERT_EQ(0x0001, order[0]);
  ASSERT_EQ(0x0002, order[1]);
  ASSERT_EQ(0x0003, order[2]);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: base.h:127-128 — DEDUPLICATE: a queued frame with the same
 * ADU fingerprint as a new arrival is pruned (silently); distinct frames
 * stay queued */
#if MB_CONF_PROTO_RTU
TEST slave_dedup_prunes_same_fingerprint(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  o.queue_len = 4u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t a[] = {0x01, 0x03, 0x00, 0x01, 0x00, 0x01, 0xd5, 0xca};
  static const uint8_t b[] = {0x01, 0x03, 0x00, 0x02, 0x00, 0x01, 0x25, 0xca};
  mb_slave_input(s, a, sizeof a); /* in-flight (async) */
  mb_slave_input(s, b, sizeof b); /* queued: b */
  mb_slave_input(s, a, sizeof a); /* queued: b, a */
  mb_slave_input(s, a, sizeof a); /* dedup prunes the first a: b, a */
  ASSERT_EQ(1u, rec.calls);

  static uint16_t order[3];
  unsigned n = 0u;
  order[n++] = rec.addr;
  mb_slave_req_t* req_a = rec.last_req;
  ASSERT_EQ(MB_OK, mb_slave_reply(req_a, 3u)); /* a settles, b runs */
  ASSERT_EQ(2u, rec.calls);
  order[n++] = rec.addr;
  mb_slave_req_t* req_b = rec.last_req;
  ASSERT_EQ(MB_OK, mb_slave_reply(req_b, 3u)); /* b settles, a runs */
  ASSERT_EQ(3u, rec.calls);
  order[n++] = rec.addr;
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.last_req, 3u));
  ASSERT_EQ(3u, n);
  ASSERT_EQ(0x0001, order[0]);
  ASSERT_EQ(0x0002, order[1]);
  ASSERT_EQ(0x0001, order[2]); /* a ran exactly twice despite 3 arrivals */
  ASSERT_EQ(3u, rec.calls);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:97-100 — dispatch-queue overflow answers a unicast
 * request with exception MB_EXC_SERVER_DEVICE_BUSY (0x06) and reports it
 * via on_exception_reply */
#if MB_CONF_PROTO_RTU
TEST slave_queue_overflow_gets_0x06(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_exception_reply = audit_on_exception,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t a[] = {0x01, 0x03, 0x00, 0x01, 0x00, 0x01, 0xd5, 0xca};
  static const uint8_t b[] = {0x01, 0x03, 0x00, 0x02, 0x00, 0x01, 0x25, 0xca};
  static const uint8_t c[] = {0x01, 0x03, 0x00, 0x03, 0x00, 0x01, 0x74, 0x0a};
  mb_slave_input(s, a, sizeof a); /* in-flight */
  mb_slave_input(s, b, sizeof b); /* queued (cap 1) */
  mb_slave_input(s, c, sizeof c); /* overflow → 0x06 */
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(1u, f.tp.writes);
  static const uint8_t want[] = {0x01, 0x83, 0x06, 0xc1, 0x32};
  ASSERT_MEM_EQ(want, f.tp.log, sizeof want);
  ASSERT_EQ(1u, audit.exc_calls);
  ASSERT_EQ(0x03, audit.exc_fc);
  ASSERT_EQ(0x06, audit.exc_code);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.3.3/4.3.4: broadcast fan-out ---- */

/* contract: slave.h:87-100 — a broadcast (unit 0) is dispatched to the
 * handlers of ALL registered units, every FC included; mb_slave_req_unit()
 * returns 0; nothing is ever answered. With no registered units it is a
 * no-op. */
#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 3
TEST slave_broadcast_fans_out_to_all_units(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  /* no units registered: a broadcast is a no-op */
  static const uint8_t bc6[] = {0x00, 0x06, 0x00, 0x01, 0x00, 0x03, 0x99, 0xda};
  mb_slave_input(s, bc6, sizeof bc6);
  ASSERT_EQ(0u, f.tp.writes);

  bc_rec_t r1;
  bc_rec_t r2;
  bc_rec_t r3;
  memset(&r1, 0, sizeof r1);
  memset(&r2, 0, sizeof r2);
  memset(&r3, 0, sizeof r3);
  r1.my_unit = 1u;
  r2.my_unit = 2u;
  r3.my_unit = 9u;
  const mb_slave_store_t st1 = {.ctx = &r1, .write_reg = bc_write_reg};
  const mb_slave_store_t st2 = {.ctx = &r2, .write_reg = bc_write_reg};
  const mb_slave_store_t st3 = {.ctx = &r3, .write_reg = bc_write_reg};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &st1));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 2u, &st2));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 9u, &st3));

  mb_slave_input(s, bc6, sizeof bc6);
  ASSERT_EQ(1u, r1.calls);
  ASSERT_EQ(1u, r2.calls);
  ASSERT_EQ(1u, r3.calls);
  ASSERT_EQ(0u, r1.req_unit); /* broadcast-dispatched (slave.h:149-154) */
  ASSERT_EQ(0u, r2.req_unit);
  ASSERT_EQ(0u, r3.req_unit);
  ASSERT_EQ(0x0001, r2.addr);
  ASSERT_EQ(0x0003, r3.value);
  ASSERT_EQ(0u, f.tp.writes); /* a broadcast is never answered */

  mb_slave_destroy(s);
  PASS();
}
#endif
#endif

/* contract: slave.h:165-169 — reply/reply_exception on a broadcast req
 * frees the slot without TX and without on_exception_reply */
#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 2
TEST slave_broadcast_reply_produces_nothing(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_exception_reply = audit_on_exception,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  /* unit 1 replies normally, unit 2 replies with an exception: neither
   * may produce a frame or an audit event */
  bc_rec_t r1;
  bc_rec_t r2;
  memset(&r1, 0, sizeof r1);
  memset(&r2, 0, sizeof r2);
  const mb_slave_store_t st1 = {.ctx = &r1, .write_reg = bc_write_reg};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &st1));
  /* unit 2's handler settles via reply_exception */
  store_rec_t rec2;
  memset(&rec2, 0, sizeof rec2);
  rec2.async = 0;
  const mb_slave_store_t st2 = {.ctx = &rec2,
                                .write_reg = NULL}; /* NULL → 0x01 per unit */
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 2u, &st2));

  static const uint8_t bc6[] = {0x00, 0x06, 0x00, 0x01, 0x00, 0x03, 0x99, 0xda};
  mb_slave_input(s, bc6, sizeof bc6);
  ASSERT_EQ(1u, r1.calls);
  ASSERT_EQ(0u, f.tp.writes);
  /* unit 2 lacks write_reg: the per-unit 0x01 classification is reported
   * (njs emits protocolException per unit on broadcast too) but never TXd */
  ASSERT_EQ(1u, audit.exc_calls);
  ASSERT_EQ(0x01, audit.exc_code);
  ASSERT_EQ(0u, audit.exc_unit); /* the frame's unit */

  mb_slave_destroy(s);
  PASS();
}
#endif
#endif

/* ---- 4.4: access hooks + audit ---- */

typedef struct {
  unsigned calls;
  uint8_t unit;
  mb_table_t table;
  uint16_t start;
  uint16_t end; /* inclusive (base.h:165-166) */
  uint8_t fc;
  uint8_t verdict; /* scripted return */
} check_rec_t;

#if MB_CONF_PROTO_RTU
static uint8_t ck_unit(void* ctx, uint8_t unit) {
  check_rec_t* r = (check_rec_t*)ctx;
  r->calls++;
  r->unit = unit;
  return r->verdict;
}
#endif

#if MB_CONF_PROTO_TCP || MB_CONF_PROTO_RTU
static uint8_t ck_addr(void* ctx, uint8_t unit, mb_table_t table,
                       uint16_t start, uint16_t end) {
  check_rec_t* r = (check_rec_t*)ctx;
  r->calls++;
  r->unit = unit;
  r->table = table;
  r->start = start;
  r->end = end;
  return r->verdict;
}
#endif

#if MB_CONF_PROTO_RTU
static uint8_t ck_runtime(void* ctx, uint8_t unit, uint8_t fc,
                          const uint8_t* pdu, size_t len) {
  check_rec_t* r = (check_rec_t*)ctx;
  (void)pdu;
  (void)len;
  r->calls++;
  r->unit = unit;
  r->fc = fc;
  return r->verdict;
}
#endif

/* contract: slave.h:107-115 + base.h:132-153 — check_unit runs at
 * dispatch; a coded denial replies that exception and is reported via
 * on_access_denied(MB_AUDIT_UNIT_DENIED); a silent denial sends nothing
 * but is still reported */
#if MB_CONF_PROTO_RTU
TEST slave_check_unit_coded_and_silent(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_access_denied = audit_on_denied,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  check_rec_t ck;
  memset(&ck, 0, sizeof ck);
  mb_slave_set_check_unit(s, ck_unit, &ck);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};

  ck.verdict = 0x04u; /* coded denial */
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, ck.calls);
  ASSERT_EQ(0x01, ck.unit);
  ASSERT_EQ(0u, rec.calls);
  ASSERT_EQ(1u, f.tp.writes);
  static const uint8_t want[] = {0x01, 0x83, 0x04, 0x40, 0xf3};
  ASSERT_MEM_EQ(want, f.tp.log, sizeof want);
  ASSERT_EQ(1u, audit.denied_calls);
  ASSERT_EQ(MB_AUDIT_UNIT_DENIED, audit.denied_kind);

  ck.verdict = MB_CHECK_DENY_SILENT;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, f.tp.writes);        /* nothing more on the wire */
  ASSERT_EQ(2u, audit.denied_calls); /* ...but still audited */

  ck.verdict = 0u;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(2u, f.tp.writes);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:107-115 — check_addr runs once per touched range
 * with [start, end] INCLUSIVE (base.h:165-166); a coded denial replies
 * the exception; the handler never runs */
#if MB_CONF_PROTO_RTU
TEST slave_check_addr_range_and_denial(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_access_denied = audit_on_denied,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  check_rec_t ck;
  memset(&ck, 0, sizeof ck);
  mb_slave_set_check_addr(s, ck_addr, &ck);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* allow: verify the range mapping (holding regs 0x6B..0x6D inclusive) */
  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, ck.calls);
  ASSERT_EQ(0x01, ck.unit);
  ASSERT_EQ(MB_TABLE_HOLDING_REGS, ck.table);
  ASSERT_EQ(0x006b, ck.start);
  ASSERT_EQ(0x006d, ck.end);
  ASSERT_EQ(1u, rec.calls);

  /* coded denial: exception 0x02 on the wire, handler untouched */
  ck.verdict = 0x02u;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
  ASSERT_EQ(0x83, fr[1]);
  ASSERT_EQ(0x02, fr[2]);
  ASSERT_EQ(MB_AUDIT_ADDR_DENIED, audit.denied_kind);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:107-112 — broadcast gating: check_unit/check_addr
 * are called ONCE with unit 0; a denial is not answered but reported;
 * after passing, each unit's reply path runs check_runtime with the REAL
 * unit */
#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 2
TEST slave_broadcast_gates_once_with_unit0(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_access_denied = audit_on_denied,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  check_rec_t cu;
  check_rec_t cr;
  memset(&cu, 0, sizeof cu);
  memset(&cr, 0, sizeof cr);
  mb_slave_set_check_unit(s, ck_unit, &cu);
  mb_slave_set_check_runtime(s, ck_runtime, &cr);

  bc_rec_t r1;
  bc_rec_t r2;
  memset(&r1, 0, sizeof r1);
  memset(&r2, 0, sizeof r2);
  const mb_slave_store_t st1 = {.ctx = &r1, .write_reg = bc_write_reg};
  const mb_slave_store_t st2 = {.ctx = &r2, .write_reg = bc_write_reg};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &st1));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 2u, &st2));

  static const uint8_t bc6[] = {0x00, 0x06, 0x00, 0x01, 0x00, 0x03, 0x99, 0xda};

  /* denied at the unit gate: one call with unit 0, no fan-out, no TX */
  cu.verdict = 0x05u;
  mb_slave_input(s, bc6, sizeof bc6);
  ASSERT_EQ(1u, cu.calls);
  ASSERT_EQ(0u, cu.unit);
  ASSERT_EQ(0u, r1.calls);
  ASSERT_EQ(0u, r2.calls);
  ASSERT_EQ(0u, f.tp.writes); /* a broadcast denial is never answered */
  ASSERT_EQ(1u, audit.denied_calls);
  ASSERT_EQ(MB_AUDIT_UNIT_DENIED, audit.denied_kind);
  ASSERT_EQ(0u, audit.denied_unit);

  /* allowed: both units dispatch; check_runtime runs per real unit */
  cu.verdict = 0u;
  mb_slave_input(s, bc6, sizeof bc6);
  ASSERT_EQ(1u, r1.calls);
  ASSERT_EQ(1u, r2.calls);
  ASSERT_EQ(2u, cr.calls); /* once per real unit (1 and 2, either order) */
  ASSERT_EQ(0u, f.tp.writes);

  mb_slave_destroy(s);
  PASS();
}
#endif
#endif

/* contract: base.h:147-149 + slave.h:107-115 — check_runtime runs after
 * the handler produced a successful response; a coded denial replaces the
 * response with the exception, a silent one suppresses it; both audit */
#if MB_CONF_PROTO_RTU
TEST slave_check_runtime_gates_response(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_access_denied = audit_on_denied,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  check_rec_t cr;
  memset(&cr, 0, sizeof cr);
  mb_slave_set_check_runtime(s, ck_runtime, &cr);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};

  cr.verdict = 0x02u;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls); /* the handler produced a response... */
  ASSERT_EQ(1u, cr.calls);  /* ...gated before the wire */
  ASSERT_EQ(1u, cr.unit);
  ASSERT_EQ(0x03, cr.fc);
  const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
  ASSERT_EQ(0x83, fr[1]); /* the response is the denial exception */
  ASSERT_EQ(0x02, fr[2]);
  ASSERT_EQ(MB_AUDIT_RUNTIME_DENIED, audit.denied_kind);

  cr.verdict = MB_CHECK_DENY_SILENT;
  const size_t before = f.tp.writes;
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(before, f.tp.writes); /* silent: nothing sent */
  ASSERT_EQ(2u, audit.denied_calls);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:139-142 — transport->write rejecting an encoded
 * response frame fires on_write_failed with the error */
#if MB_CONF_PROTO_RTU
TEST slave_write_failure_audited(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  audit_rec_t audit;
  memset(&audit, 0, sizeof audit);
  const mb_slave_audit_cbs_t acbs = {.on_write_failed = audit_on_write_failed,
                                     .user = &audit};
  mb_slave_set_audit(s, &acbs);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  f.tp.script[0] = MB_ERR_TRANSPORT;
  f.tp.script_len = 1u;

  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.reply_err);         /* settlement itself succeeded... */
  ASSERT_EQ(1u, audit.write_failed_calls); /* ...the wire rejected it */
  ASSERT_EQ(MB_ERR_TRANSPORT, audit.write_failed_err);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.5: write-range lock (concurrent TCP only) ---- */
#if MB_CONF_PROTO_TCP

/* async FC16 recorder: each call stashes its req */
typedef struct {
  unsigned calls;
  mb_slave_req_t* reqs[8];
  uint16_t addr[8];
  uint16_t count[8];
  uint8_t unit[8];
} lock_rec_t;

static void lock_write_multi(void* ctx, mb_slave_req_t* req, uint16_t addr,
                             const uint16_t* values, uint16_t count) {
  (void)values;
  lock_rec_t* r = (lock_rec_t*)ctx;
  r->reqs[r->calls] = req;
  r->addr[r->calls] = addr;
  r->count[r->calls] = count;
  r->unit[r->calls] = mb_slave_req_unit(req);
  r->calls++;
  /* async: settle later, from the test body */
}

static void lock_readwrite(void* ctx, mb_slave_req_t* req, uint16_t read_addr,
                           uint16_t read_count, uint16_t write_addr,
                           const uint16_t* values, uint16_t write_count) {
  (void)values;
  (void)read_addr;
  (void)read_count;
  lock_write_multi(ctx, req, write_addr, values, write_count);
}

/* Build a TCP FC16 request frame (tid, unit, addr, count, zero values) */
static size_t tcp_fc16(uint8_t* out, uint16_t tid, uint8_t unit, uint16_t addr,
                       uint16_t count) {
  const uint16_t bc = (uint16_t)(2u * count);
  const uint16_t len = (uint16_t)(1u + 1u + 5u + bc);
  out[0] = (uint8_t)(tid >> 8);
  out[1] = (uint8_t)tid;
  out[2] = 0u;
  out[3] = 0u;
  out[4] = (uint8_t)(len >> 8);
  out[5] = (uint8_t)len;
  out[6] = unit;
  out[7] = 0x10u;
  out[8] = (uint8_t)(addr >> 8);
  out[9] = (uint8_t)addr;
  out[10] = (uint8_t)(count >> 8);
  out[11] = (uint8_t)count;
  out[12] = (uint8_t)bc;
  memset(out + 13, 0, bc);
  return (size_t)(13u + bc);
}

static mb_slave_t* make_concurrent_slave(sfix_t* f, mb_slave_opts_t* o,
                                         uint16_t max_inflight) {
  sfix_opts(f, o);
  o->proto = MB_PROTO_TCP;
  o->queue_strategy = MB_QUEUE_CONCURRENT;
  o->max_inflight = max_inflight;
  mb_slave_t* s = NULL;
  if (mb_slave_create(o, &s) != MB_OK) {
    return NULL;
  }
  return s;
}

/* contract: slave.h:46-51 — under CONCURRENT with the write-range lock on
 * (the default), overlapping writes to the same unit serialize: the later
 * request's handler runs only after the earlier settles */
TEST slave_write_lock_serializes_overlap(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  mb_slave_t* s = make_concurrent_slave(&f, &o, 8u);
  ASSERT(s != NULL);

  lock_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .write_multi_regs = lock_write_multi};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  uint8_t fr[32];
  /* write [0,5) then overlapping [3,8): the second must wait */
  mb_slave_input(s, fr, tcp_fc16(fr, 1u, 1u, 0u, 5u));
  mb_slave_input(s, fr, tcp_fc16(fr, 2u, 1u, 3u, 5u));
  ASSERT_EQ(1u, rec.calls); /* second is locked, handler not yet called */
  ASSERT_EQ(0u, rec.addr[0]);

  /* settle the first: the locked one is released */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.reqs[0], 4u));
  ASSERT_EQ(2u, rec.calls);
  ASSERT_EQ(3u, rec.addr[1]);

  ASSERT_EQ(MB_OK, mb_slave_reply(rec.reqs[1], 4u));
  mb_slave_destroy(s);
  PASS();
}

/* contract: slave.h:46-51 — non-overlapping writes run in parallel; a
 * different unit is independent; disabling the lock (write_range_lock!=0)
 * runs overlaps in parallel too */
#if MB_CONF_UNIT_MAX >= 2
TEST slave_write_lock_allows_disjoint(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  mb_slave_t* s = make_concurrent_slave(&f, &o, 8u);
  ASSERT(s != NULL);

  lock_rec_t r1;
  lock_rec_t r2;
  memset(&r1, 0, sizeof r1);
  memset(&r2, 0, sizeof r2);
  const mb_slave_store_t st1 = {.ctx = &r1,
                                .write_multi_regs = lock_write_multi};
  const mb_slave_store_t st2 = {.ctx = &r2,
                                .write_multi_regs = lock_write_multi};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &st1));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 2u, &st2));

  uint8_t fr[32];
  mb_slave_input(s, fr, tcp_fc16(fr, 1u, 1u, 0u, 5u));  /* unit 1 [0,5) */
  mb_slave_input(s, fr, tcp_fc16(fr, 2u, 1u, 10u, 5u)); /* unit 1 [10,15) */
  mb_slave_input(s, fr, tcp_fc16(fr, 3u, 2u, 2u, 5u));  /* unit 2 [2,7) */
  ASSERT_EQ(2u, r1.calls); /* disjoint ranges: both dispatched */
  ASSERT_EQ(1u, r2.calls); /* other unit: independent of unit 1's lock */
  mb_slave_destroy(s);

  /* lock disabled: overlaps dispatch immediately */
  sfix_init(&f);
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  o.max_inflight = 8u;
  o.write_range_lock = 1u; /* nonzero: disabled (slave.h:46-51) */
  mb_slave_t* s2 = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s2));
  memset(&r1, 0, sizeof r1);
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s2, 1u, &st1));
  mb_slave_input(s2, fr, tcp_fc16(fr, 1u, 1u, 0u, 5u));
  mb_slave_input(s2, fr, tcp_fc16(fr, 2u, 1u, 3u, 5u));
  ASSERT_EQ(2u, r1.calls);
  mb_slave_destroy(s2);
  PASS();
}
#endif

/* contract: slave.h:50-51 — FC 23 locks its WRITE range only */
TEST slave_write_lock_fc23_write_range_only(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  mb_slave_t* s = make_concurrent_slave(&f, &o, 8u);
  ASSERT(s != NULL);

  lock_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .write_multi_regs = lock_write_multi,
                                  .readwrite_regs = lock_readwrite};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* FC16 write [10,12) in flight; FC23 reads [10,12) but writes [0,2):
   * no overlap with the WRITE range → parallel */
  uint8_t fr[40];
  mb_slave_input(s, fr, tcp_fc16(fr, 1u, 1u, 10u, 2u));
  ASSERT_EQ(1u, rec.calls);

  /* FC23 frame by hand: read 0x000A..+2, write 0x0000..+2 */
  static const uint8_t fc23[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x0f, 0x01,
                                 0x17, 0x00, 0x0a, 0x00, 0x02, 0x00, 0x00,
                                 0x00, 0x02, 0x04, 0x00, 0x01, 0x00, 0x02};
  mb_slave_input(s, fc23, sizeof fc23);
  ASSERT_EQ(2u, rec.calls); /* read range overlap does not lock */

  /* FC23 writing [1,3) overlaps... nothing in flight now except the two
   * above (both unsettled). FC16 [10,12) doesn't overlap [1,3); the FC23
   * above wrote [0,2) which DOES overlap [1,3) → serialized */
  static const uint8_t fc23b[] = {0x00, 0x03, 0x00, 0x00, 0x00, 0x0f, 0x01,
                                  0x17, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01,
                                  0x00, 0x02, 0x04, 0x00, 0x03, 0x00, 0x04};
  mb_slave_input(s, fc23b, sizeof fc23b);
  ASSERT_EQ(2u, rec.calls); /* locked behind the first FC23's write [0,2) */

  ASSERT_EQ(MB_OK, mb_slave_reply(rec.reqs[1], 4u)); /* settle first FC23 */
  ASSERT_EQ(3u, rec.calls);                          /* released */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:53-62 — lock_ranges_max sizes the per-req write-lock
 * range storage under CONCURRENT (0 = default 1); reflected in
 * mb_slave_sizeof() */
#if MB_CONF_PROTO_TCP
TEST slave_sizeof_grows_with_lock_ranges_max(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  const size_t base = mb_slave_sizeof(&o);
  o.lock_ranges_max = 4u;
  const size_t bigger = mb_slave_sizeof(&o);
  ASSERT(base > 0u);
  ASSERT(bigger > base);

  /* non-concurrent modes never lock: the knob has no sizing effect */
  sfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  const size_t a = mb_slave_sizeof(&o);
  o.lock_ranges_max = 4u;
  ASSERT_EQ(a, mb_slave_sizeof(&o));
  PASS();
}
#endif

/* ---- 4.6: FC43 stateless encoder ---- */

/* contract: slave.h:235-253 — mb_slave_fc43_encode validation failures
 * return -1 with *exc set for mb_slave_reply_exception: read_code outside
 * 1..4 → 0x03 (njs _handleFC43_14) */
TEST slave_fc43_rejects_bad_read_code(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;
  const uint8_t ids[] = {0u};
  const char* const vals[] = {"v"};
  ASSERT_EQ(-1,
            mb_slave_fc43_encode(buf, sizeof buf, 0u, 0u, ids, vals, 1u, &exc));
  ASSERT_EQ(0x03, exc);
  ASSERT_EQ(-1,
            mb_slave_fc43_encode(buf, sizeof buf, 5u, 0u, ids, vals, 1u, &exc));
  ASSERT_EQ(0x03, exc);
  PASS();
}

/* contract: slave.h:238-240 — object ids in the reserved band 0x07..0x7F
 * are rejected with 0x04 (njs _handleFC43_14 server_device_failure) */
TEST slave_fc43_rejects_reserved_object_ids(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;
  const uint8_t ids[] = {0u, 0x10u}; /* 0x10 is inside 0x07..0x7F */
  const char* const vals[] = {"a", "b"};
  ASSERT_EQ(-1,
            mb_slave_fc43_encode(buf, sizeof buf, 1u, 0u, ids, vals, 2u, &exc));
  ASSERT_EQ(0x04, exc);
  PASS();
}

/* contract: slave.h:238-242 — missing mandatory ids 0x00..0x02 default to
 * "null"; conformity derives from the highest present id */
TEST slave_fc43_defaults_and_conformity(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;

  /* empty table: 0x00..0x02 default to "null", conformity BASIC */
  int n = mb_slave_fc43_encode(buf, sizeof buf, 1u, 0u, NULL, NULL, 0u, &exc);
  ASSERT_EQ(0u, exc);
  static const uint8_t want[] = {0x0e, 0x01, 0x01, 0x00, 0x00, 0x03, 0x00, 0x04,
                                 'n',  'u',  'l',  'l',  0x01, 0x04, 'n',  'u',
                                 'l',  'l',  0x02, 0x04, 'n',  'u',  'l',  'l'};
  ASSERT_EQ(sizeof want, (size_t)n);
  ASSERT_MEM_EQ(want, buf, sizeof want);

  /* a REGULAR-range top id (0x05) derives conformity REGULAR (2) */
  const uint8_t ids[] = {0u, 5u};
  const char* const vals[] = {"x", "y"};
  n = mb_slave_fc43_encode(buf, sizeof buf, 1u, 0u, ids, vals, 2u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(0x02, buf[2]);         /* conformity */
  ASSERT_EQ(0x03, buf[5]);         /* BASIC stream: ids 0,1,2 only */
  ASSERT_EQ(0x01, buf[6 + 2 + 1]); /* id 1 defaulted... */
  /* objects: [0 "x"], [1 "null"], [2 "null"]; id 5 outside BASIC */
  static const uint8_t want2[] = {0x0e, 0x01, 0x02, 0x00, 0x00, 0x03, 0x00,
                                  0x01, 'x',  0x01, 0x04, 'n',  'u',  'l',
                                  'l',  0x02, 0x04, 'n',  'u',  'l',  'l'};
  ASSERT_EQ(sizeof want2, (size_t)n);
  ASSERT_MEM_EQ(want2, buf, sizeof want2);

  /* an extended-range top id (0x80) derives conformity EXTENDED (3) */
  const uint8_t ids2[] = {0u, 0x80u};
  const char* const vals2[] = {"x", "e"};
  n = mb_slave_fc43_encode(buf, sizeof buf, 3u, 0u, ids2, vals2, 2u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(0x03, buf[2]);
  ASSERT_EQ(0x04, buf[5]); /* ids 0,1,2,0x80 */
  ASSERT_EQ(0x80, buf[n - 3]);
  PASS();
}

/* contract: slave.h:241-244 — stream boundaries: BASIC packs only
 * 0x00..0x02, REGULAR only 0x00..0x06, EXTENDED skips the reserved band;
 * an out-of-stream start object id normalizes to 0x00 (njs) */
TEST slave_fc43_stream_boundaries(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;
  const uint8_t ids[] = {0u, 3u, 5u, 0x81u};
  const char* const vals[] = {"a", "b", "c", "d"};

  /* BASIC from oid 5 (out of stream): normalizes to 0, packs 0..2 */
  int n = mb_slave_fc43_encode(buf, sizeof buf, 1u, 5u, ids, vals, 4u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT(n > 0);
  ASSERT_EQ(0x01, buf[1]);
  ASSERT_EQ(3u, buf[5]); /* ids 0,1,2 (1,2 defaulted) */

  /* REGULAR: packs 0..6 → 0,3,5 plus defaulted 1,2; never 0x81 */
  n = mb_slave_fc43_encode(buf, sizeof buf, 2u, 0u, ids, vals, 4u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT(n > 0);
  ASSERT_EQ(0x02, buf[1]);
  ASSERT_EQ(5u, buf[5]); /* 0,1,2,3,5 */
  PASS();
}

/* contract: slave.h:244-246 — SPECIFIC access: a reserved-band or absent
 * object id fails with 0x02 (njs data_address_illegal); a present one
 * packs exactly that object */
TEST slave_fc43_specific_access(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;
  const uint8_t ids[] = {0u, 0x80u};
  const char* const vals[] = {"a", "e"};

  /* reserved band → 0x02 */
  ASSERT_EQ(-1, mb_slave_fc43_encode(buf, sizeof buf, 4u, 0x10u, ids, vals, 2u,
                                     &exc));
  ASSERT_EQ(0x02, exc);

  /* absent (and not a defaulted mandatory) → 0x02 */
  ASSERT_EQ(-1, mb_slave_fc43_encode(buf, sizeof buf, 4u, 0x81u, ids, vals, 2u,
                                     &exc));
  ASSERT_EQ(0x02, exc);

  /* present */
  int n = mb_slave_fc43_encode(buf, sizeof buf, 4u, 0x80u, ids, vals, 2u, &exc);
  ASSERT_EQ(0u, exc);
  static const uint8_t want[] = {0x0e, 0x04, 0x03, 0x00, 0x00,
                                 0x01, 0x80, 0x01, 'e'};
  ASSERT_EQ(sizeof want, (size_t)n);
  ASSERT_MEM_EQ(want, buf, sizeof want);

  /* absent but mandatory-defaulted (id 0 not in the table → "null") */
  n = mb_slave_fc43_encode(buf, sizeof buf, 4u, 0u, ids, vals, 2u, &exc);
  ASSERT(-1 != n);
  ASSERT_EQ(1u, buf[5]);
  ASSERT_EQ(0x00, buf[6]);
  PASS();
}

/* contract: slave.h:242-243 — the 244-byte per-value cap: overlong values
 * fail with 0x04 (njs) */
TEST slave_fc43_value_length_cap(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;
  static char big[246];
  memset(big, 'v', 245u);
  big[245] = '\0'; /* strlen 245: over the 244 cap */
  const uint8_t ids[] = {0x80u};
  const char* const vals[] = {big};

  /* 245 > 244 → 0x04 */
  ASSERT_EQ(-1, mb_slave_fc43_encode(buf, sizeof buf, 4u, 0x80u, ids, vals, 1u,
                                     &exc));
  ASSERT_EQ(0x04, exc);

  /* exactly 244 fits (header 6 + 2 + 244 = 252 = the PDU budget) */
  big[244] = '\0';
  const int n =
      mb_slave_fc43_encode(buf, sizeof buf, 4u, 0x80u, ids, vals, 1u, &exc);
  ASSERT_EQ(252, n);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(0x00, buf[3]); /* moreFollows: none */
  PASS();
}

/* contract: slave.h:244-250 — PDU budget packing: what does not fit sets
 * moreFollows=0xFF and nextObjectId to the first unpacked id; the next
 * window continues there (master-driven fragmentation) */
TEST slave_fc43_fragmentation(void) {
  uint8_t buf[256];
  uint8_t exc = 0u;

  /* 80 objects of 1-byte values: 6 + 80*3 = 246 fits; add more to force a
   * fragment boundary */
  uint8_t ids[90];
  static char store_vals[90][2];
  const char* vals[90];
  for (size_t i = 0u; i < 90u; i++) {
    ids[i] = (uint8_t)(0x80u + i);
    store_vals[i][0] = 'a';
    store_vals[i][1] = '\0';
    vals[i] = store_vals[i];
  }
  /* budget 252: header 6, then 82 objects (6 + (82 * 3)=252) exactly */
  int n =
      mb_slave_fc43_encode(buf, sizeof buf, 3u, 0x80u, ids, vals, 90u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(252, n);
  ASSERT_EQ(0xff, buf[3]);      /* moreFollows */
  ASSERT_EQ(0x80 + 82, buf[4]); /* nextObjectId: the first unpacked */
  ASSERT_EQ(82u, buf[5]);

  /* continuation from nextObjectId packs the rest */
  n = mb_slave_fc43_encode(buf, sizeof buf, 3u, buf[4], ids, vals, 90u, &exc);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(30, n);        /* header 6 + 8 objects of 3 bytes */
  ASSERT_EQ(0x00, buf[3]); /* complete */
  ASSERT_EQ(8u, buf[5]);   /* 90 - 82 */
  PASS();
}

/* contract: slave.h:250-253 — cap below even the header returns -1 with
 * *exc == 0 (cap too small, NOT a validation failure) */
TEST slave_fc43_cap_too_small(void) {
  uint8_t buf[8];
  uint8_t exc = 0u;
  ASSERT_EQ(-1, mb_slave_fc43_encode(buf, 5u, 1u, 0u, NULL, NULL, 0u, &exc));
  ASSERT_EQ(0u, exc);
  /* exactly the header fits: a valid empty first window */
  const int n = mb_slave_fc43_encode(buf, 6u, 1u, 0u, NULL, NULL, 0u, &exc);
  ASSERT_EQ(6, n);
  ASSERT_EQ(0u, exc);
  ASSERT_EQ(0xff, buf[3]); /* more: objects 0..2 await the next window */
  ASSERT_EQ(0x00, buf[4]);
  PASS();
}

/* ---- 4.7: custom FC, slave side ---- */

typedef struct {
  unsigned calls;
  mb_slave_req_t* req;
  uint8_t unit;
  uint8_t fc;
  size_t pdu_len;
  uint8_t pdu[8];
  int async;
} cfcxrec_t;

#if MB_CONF_PROTO_TCP || MB_CONF_PROTO_RTU
static void cfcxhandler(void* ctx, mb_slave_req_t* req) {
  cfcxrec_t* r = (cfcxrec_t*)ctx;
  r->calls++;
  r->req = req;
  r->unit = mb_slave_req_unit(req);
  r->fc = mb_slave_req_fc(req);
  const uint8_t* pdu = NULL;
  size_t len = 0u;
  mb_slave_req_pdu(req, &pdu, &len);
  r->pdu_len = len;
  if (len <= sizeof r->pdu) {
    memcpy(r->pdu, pdu, len);
  }
  if (r->async == 0) {
    uint8_t* buf = mb_slave_resp_buf(req, NULL);
    buf[0] = 0xa5u;
    buf[1] = 0x5au;
    (void)mb_slave_reply(req, 2u);
  }
}
#endif

/* custom-FC hooks (file scope): addr_ranges visits one holding-regs
 * range parsed from pdu[0..3]; fingerprint keys on pdu[0] */
#if MB_CONF_PROTO_TCP
static void cfcxranges(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                       size_t pdu_len, mb_addr_range_visit_fn visit,
                       void* user) {
  (void)unit;
  (void)fc;
  (void)user;
  if (pdu_len >= 4u && visit != NULL) {
    visit(MB_TABLE_HOLDING_REGS, (uint16_t)((pdu[0] << 8) | pdu[1]),
          (uint16_t)((pdu[2] << 8) | pdu[3]), user);
  }
}

/* two byte-valued ranges: [pdu[0], pdu[1]] and [pdu[2], pdu[3]] — over the
 * default lock_ranges_max of 1 */
static void cfcxranges2(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                        size_t pdu_len, mb_addr_range_visit_fn visit,
                        void* user) {
  (void)unit;
  (void)fc;
  (void)user;
  if (pdu_len >= 4u && visit != NULL) {
    visit(MB_TABLE_HOLDING_REGS, pdu[0], pdu[1], user);
    visit(MB_TABLE_HOLDING_REGS, pdu[2], pdu[3], user);
  }
}

static uint32_t cfcxfp(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                       size_t pdu_len, void* user) {
  (void)unit;
  (void)fc;
  (void)user;
  return pdu_len > 0u ? pdu[0] : 0u;
}
#endif /* MB_CONF_PROTO_TCP */

#if MB_CONF_PROTO_TCP
/* contract: slave.h:53-62 — a custom FC declaring more ranges than
 * lock_ranges_max (default 1) locks the WHOLE unit: even a disjoint
 * second request serializes */
TEST slave_write_lock_over_limit_ranges_locks_unit(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  mb_slave_t* s = make_concurrent_slave(&f, &o, 8u);
  ASSERT(s != NULL);

  /* custom FC 0x50 declares two ranges: [pdu0..pdu1] and [pdu2..pdu3] */
  cfcxrec_t crec;
  memset(&crec, 0, sizeof crec);
  crec.async = 1;
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 4,
      .resp_len = 2,
      .addr_ranges = cfcxranges2,
      .user = &crec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x50, &cfc));
  const mb_slave_store_t route_store = {.ctx = NULL};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &route_store));

  /* first request touches [0,10] + [20,30] — over the default limit of 1
   * range, so the whole unit locks */
  static const uint8_t f1[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x06,
                               0x01, 0x50, 0x00, 0x0a, 0x00, 0x1e};
  /* second touches [100, 200]: disjoint from both declared ranges, yet
   * must wait (conservative whole-unit lock) */
  static const uint8_t f2[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x06,
                               0x01, 0x50, 0x00, 0x64, 0x00, 0xc8};
  mb_slave_input(s, f1, sizeof f1);
  mb_slave_input(s, f2, sizeof f2);
  ASSERT_EQ(1u, crec.calls);

  crec.async = 0;
  ASSERT_EQ(MB_OK, mb_slave_reply(crec.req, 2u));
  ASSERT_EQ(2u, crec.calls); /* released after the first settled */

  mb_slave_destroy(s);
  PASS();
}

#endif /* MB_CONF_PROTO_TCP */

/* contract: njs runCheckAddress (access-authorizer.ts:97-98) — the custom
 * FC registry takes precedence over the built-in standard-FC ranges: a
 * standard FC registered as custom WITHOUT addr_ranges bypasses check_addr
 * entirely; with addr_ranges the hook rules */
#if MB_CONF_PROTO_TCP
TEST slave_check_addr_registry_precedence(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  check_rec_t ck;
  memset(&ck, 0, sizeof ck);
  ck.verdict = 0x02u; /* deny everything */
  mb_slave_set_check_addr(s, ck_addr, &ck);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* unregistered FC3: the built-in range gate denies */
  static const uint8_t fc3[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x06,
                                0x01, 0x03, 0x00, 0x6b, 0x00, 0x03};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, ck.calls);
  ASSERT_EQ(0u, rec.calls);

  /* register FC3 as custom without addr_ranges: gate bypassed (njs) */
  cfcxrec_t crec;
  memset(&crec, 0, sizeof crec);
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler, /* unused: dispatch stays standard */
      .req_len = 4,
      .resp_len = -1,
      .user = &crec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x03, &cfc));
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, ck.calls);  /* the hook was NOT consulted */
  ASSERT_EQ(1u, rec.calls); /* the standard handler ran */

  /* re-register with addr_ranges: the hook rules even for a standard FC */
  mb_slave_custom_fc_t cfc2 = cfc;
  cfc2.addr_ranges = cfcxranges;
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x03, &cfc2));
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(2u, ck.calls);  /* the hook was consulted */
  ASSERT_EQ(1u, rec.calls); /* and denied (verdict 0x02) */

  mb_slave_destroy(s);
  PASS();
}
#endif

#if MB_CONF_PROTO_TCP
/* contract: slave.h:286-291 — a custom FC registered WITHOUT a fingerprint
 * hook dedups on byte identity (unit+fc+PDU default hash, matching njs and
 * the master side): identical queued frames prune, different payloads stay */
TEST slave_custom_fcxdedup_byte_identity_default(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 2,
      .resp_len = 2,
      /* .fingerprint = NULL: byte-identity default */
      .user = &rec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x44, &cfc));
  const mb_slave_store_t route_store = {.ctx = NULL};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &route_store));

  static const uint8_t fa[] = {0x00, 0x01, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x44, 0xaa, 0xbb};
  static const uint8_t fb[] = {0x00, 0x02, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x44, 0xaa, 0xbb};
  static const uint8_t fcx[] = {0x00, 0x03, 0x00, 0x00, 0x00,
                                0x04, 0x01, 0x44, 0xcc, 0xdd};
  mb_slave_input(s, fa, sizeof fa);   /* dispatches (async) */
  mb_slave_input(s, fb, sizeof fb);   /* queued: fb */
  mb_slave_input(s, fb, sizeof fb);   /* same identity → prunes the queued fb */
  mb_slave_input(s, fcx, sizeof fcx); /* different payload → stays */
  ASSERT_EQ(1u, rec.calls);

  ASSERT_EQ(MB_OK, mb_slave_reply(rec.req, 2u));
  ASSERT_EQ(2u, rec.calls);
  ASSERT_EQ(0xaa, rec.pdu[0]); /* the fb re-send survived dedup */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.req, 2u));
  ASSERT_EQ(3u, rec.calls);
  ASSERT_EQ(0xcc, rec.pdu[0]); /* the distinct payload ran too */
  ASSERT_EQ(3u, rec.calls);

  mb_slave_destroy(s);
  PASS();
}
#endif /* MB_CONF_PROTO_TCP */

/* contract: slave.h:265-280 — registration requires a handler; on RTU a
 * variable-length request without frame_len fails with MB_ERR_INVALID */
#if MB_CONF_PROTO_RTU
TEST slave_custom_fcxregistration_validation(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 2,
      .resp_len = 2,
      .user = &rec,
  };
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_on_custom_fc(s, 0x41, NULL));
  mb_slave_custom_fc_t noh = cfc;
  noh.handler = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_on_custom_fc(s, 0x41, &noh));
  /* RTU: variable-length request without frame_len → INVALID
   * (slave.h:270-274) */
  mb_slave_custom_fc_t varl = cfc;
  varl.req_len = -1;
  ASSERT_EQ(MB_ERR_INVALID, mb_slave_on_custom_fc(s, 0x41, &varl));
  /* fixed length registers fine */
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x41, &cfc));

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:265-280 — a registered custom FC frames on RTU via
 * req_len and dispatches to its handler, which owns the req */
#if MB_CONF_PROTO_RTU
TEST slave_custom_fcxdispatch_rtu(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 2,
      .resp_len = 2,
      .user = &rec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x41, &cfc));

  /* custom-FC handlers are slave-global, but unit routing still applies:
   * the unit must be registered (njs _processFrame routes first) */
  const mb_slave_store_t route_store = {.ctx = NULL};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &route_store));

  static const uint8_t frame[] = {0x01, 0x41, 0xaa, 0xbb, 0x6f, 0x1f};
  mb_slave_input(s, frame, sizeof frame);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0x01, rec.unit);
  ASSERT_EQ(0x41, rec.fc);
  ASSERT_EQ(2u, rec.pdu_len);
  ASSERT_EQ(0xaa, rec.pdu[0]);
  ASSERT_EQ(0xbb, rec.pdu[1]);
  static const uint8_t want[] = {0x01, 0x41, 0xa5, 0x5a, 0xaa, 0xa7};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want, f.tp.log, sizeof want);

  /* unregistered again: the frame can no longer be framed → silence */
  mb_slave_off_custom_fc(s, 0x41u);
  mb_slave_input(s, frame, sizeof frame);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(1u, f.tp.writes);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h — the custom FC registry holds MB_CONF_CUSTOM_FC_MAX
 * distinct FCs (default 8, mb_config.h); once full, a NEW FC fails with
 * MB_ERR_NO_MEMORY without side effects, updating an existing FC still
 * returns MB_OK, and off_custom_fc / off_all_custom_fc free slots */
#if MB_CONF_PROTO_RTU
TEST slave_custom_fc_registry_full(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 2,
      .resp_len = 2,
      .user = &rec,
  };
  for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX; k++) {
    ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, (uint8_t)k, &cfc));
  }
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0u, &cfc)); /* update when full */
#if MB_CONF_CUSTOM_FC_MAX < 256
  const uint8_t extra_fc = (uint8_t)MB_CONF_CUSTOM_FC_MAX; /* not registered */
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_slave_on_custom_fc(s, extra_fc, &cfc));

  mb_slave_off_custom_fc(s, 0u);
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, extra_fc, &cfc));
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_slave_on_custom_fc(s, 0u, &cfc));

  mb_slave_off_custom_fc(s, extra_fc);
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0u, &cfc));
#endif
  mb_slave_off_all_custom_fc(s);
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0u, &cfc)); /* room again */
  mb_slave_destroy(s);
  PASS();
}
#endif
#if MB_CONF_PROTO_TCP
TEST slave_custom_fcxaddr_ranges_gate(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  check_rec_t ck;
  memset(&ck, 0, sizeof ck);
  mb_slave_set_check_addr(s, ck_addr, &ck);

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 4,
      .resp_len = 2,
      .addr_ranges = cfcxranges,
      .user = &rec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x42, &cfc));

  /* custom-FC handlers are slave-global, but unit routing still applies:
   * the unit must be registered (njs _processFrame routes first) */
  const mb_slave_store_t route_store = {.ctx = NULL};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &route_store));

  /* tid 1, unit 1, fc 0x42, pdu [00 10 00 20] → range 0x10..0x20 */
  static const uint8_t f1[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x06,
                               0x01, 0x42, 0x00, 0x10, 0x00, 0x20};
  mb_slave_input(s, f1, sizeof f1);
  ASSERT_EQ(1u, ck.calls);
  ASSERT_EQ(MB_TABLE_HOLDING_REGS, ck.table);
  ASSERT_EQ(0x10, ck.start);
  ASSERT_EQ(0x20, ck.end);
  ASSERT_EQ(1u, rec.calls);

  /* denied: handler untouched, exception on the wire */
  ck.verdict = 0x02u;
  mb_slave_input(s, f1, sizeof f1);
  ASSERT_EQ(1u, rec.calls);
  const uint8_t* fr = &f.tp.log[f.tp.frame_off[f.tp.n_frames - 1u]];
  ASSERT_EQ(0xc2, fr[7]);
  ASSERT_EQ(0x02, fr[8]);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h:286-291 — the fingerprint hook drives DEDUPLICATE with
 * custom identity logic (a hook-less FC falls back to byte identity) */
#if MB_CONF_PROTO_TCP
TEST slave_custom_fcxfingerprint_dedup(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  cfcxrec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  mb_slave_custom_fc_t cfc = {
      .handler = cfcxhandler,
      .req_len = 2,
      .resp_len = 2,
      .fingerprint = cfcxfp,
      .user = &rec,
  };
  ASSERT_EQ(MB_OK, mb_slave_on_custom_fc(s, 0x43, &cfc));

  /* custom-FC handlers are slave-global, but unit routing still applies:
   * the unit must be registered (njs _processFrame routes first) */
  const mb_slave_store_t route_store = {.ctx = NULL};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &route_store));

  /* three frames, fingerprint hook maps the first two equal */
  static const uint8_t f1[] = {0x00, 0x01, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x43, 0x00, 0x00};
  static const uint8_t f2[] = {0x00, 0x02, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x43, 0x00, 0x01};
  static const uint8_t f3[] = {0x00, 0x03, 0x00, 0x00, 0x00,
                               0x04, 0x01, 0x43, 0xff, 0x00};
  mb_slave_input(s, f1, sizeof f1); /* dispatches (async) */
  mb_slave_input(s, f2, sizeof f2); /* queued */
  mb_slave_input(s, f3, sizeof f3); /* queued */
  mb_slave_input(s, f2, sizeof f2); /* same fp as queued f2 → prunes it */
  ASSERT_EQ(1u, rec.calls);

  /* settle → next queued runs; then the re-sent f2 (still queued) */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.req, 2u));
  ASSERT_EQ(2u, rec.calls);
  ASSERT_EQ(0xff, rec.pdu[0]); /* f3 ran second... */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.req, 2u));
  ASSERT_EQ(3u, rec.calls);
  ASSERT_EQ(0x00, rec.pdu[0]); /* ...then the f2 re-send */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.req, 2u));
  ASSERT_EQ(3u, f.tp.writes); /* nothing for the pruned frame */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* ---- 4.8: three-protocol matrix + reset/destroy ---- */

/* contract: slave.h — the slave core is protocol-agnostic: the same FC3
 * roundtrip works on RTU, TCP and ASCII framings (frame-layer coverage
 * lives in the proto_* tests) */
TEST slave_three_protocol_matrix(void) {
  sfix_t f;
  mb_slave_opts_t o;
  mb_slave_t* s;
  store_rec_t rec;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};

#if MB_CONF_PROTO_RTU
  /* RTU */
  sfix_init(&f);
  sfix_opts(&f, &o);
  s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));
  memset(&rec, 0, sizeof rec);
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));
  static const uint8_t rtu_req[] = {0x01, 0x03, 0x00, 0x6b,
                                    0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, rtu_req, sizeof rtu_req);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.reply_err);
  static const uint8_t rtu_resp[] = {0x01, 0x03, 0x06, 0x01, 0x00, 0x02,
                                     0x00, 0x03, 0x00, 0x21, 0xec};
  ASSERT_EQ(sizeof rtu_resp, f.tp.log_len);
  ASSERT_MEM_EQ(rtu_resp, f.tp.log, sizeof rtu_resp);
  mb_slave_destroy(s);
#endif

#if MB_CONF_PROTO_TCP
  /* TCP: the MBAP tid is echoed and readable via req_transaction */
  sfix_init(&f);
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_TCP;
  s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));
  memset(&rec, 0, sizeof rec);
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));
  static const uint8_t tcp_req[] = {0x12, 0x34, 0x00, 0x00, 0x00, 0x06,
                                    0x01, 0x03, 0x00, 0x6b, 0x00, 0x03};
  mb_slave_input(s, tcp_req, sizeof tcp_req);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(0x1234, mb_slave_req_transaction(rec.last_req));
  static const uint8_t tcp_resp[] = {0x12, 0x34, 0x00, 0x00, 0x00,
                                     0x09, 0x01, 0x03, 0x06, 0x01,
                                     0x00, 0x02, 0x00, 0x03, 0x00};
  ASSERT_EQ(sizeof tcp_resp, f.tp.log_len);
  ASSERT_MEM_EQ(tcp_resp, f.tp.log, sizeof tcp_resp);
  mb_slave_destroy(s);
#endif

#if MB_CONF_PROTO_ASCII
  /* ASCII */
  sfix_init(&f);
  sfix_opts(&f, &o);
  o.proto = MB_PROTO_ASCII;
  s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));
  memset(&rec, 0, sizeof rec);
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));
  static const char ascii_req[] = ":0103006B00038E\r\n";
  mb_slave_input(s, (const uint8_t*)ascii_req, sizeof ascii_req - 1u);
  ASSERT_EQ(1u, rec.calls);
  static const char ascii_resp[] = ":010306010002000300F0\r\n";
  ASSERT_EQ(sizeof ascii_resp - 1u, f.tp.log_len);
  ASSERT_MEM_EQ(ascii_resp, f.tp.log, sizeof ascii_resp - 1u);
  mb_slave_destroy(s);
#endif
  PASS();
}

/* contract: slave.h:40-43 — CONCURRENT: a full response pool answers a
 * unicast request with exception 0x06 */
#if MB_CONF_PROTO_TCP
TEST slave_concurrent_pool_full_gets_0x06(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  mb_slave_t* s = make_concurrent_slave(&f, &o, 2u);
  ASSERT(s != NULL);

  lock_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .write_multi_regs = lock_write_multi};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  uint8_t fr[32];
  mb_slave_input(s, fr, tcp_fc16(fr, 1u, 1u, 100u, 1u)); /* in-flight 1 */
  mb_slave_input(s, fr, tcp_fc16(fr, 2u, 1u, 200u, 1u)); /* in-flight 2 */
  ASSERT_EQ(2u, rec.calls);
  mb_slave_input(s, fr, tcp_fc16(fr, 3u, 1u, 300u, 1u)); /* pool full */
  ASSERT_EQ(2u, rec.calls);
  ASSERT_EQ(1u, f.tp.writes);
  const uint8_t* resp = &f.tp.log[f.tp.frame_off[0]];
  ASSERT_EQ(0x90, resp[7]); /* fc | 0x80 */
  ASSERT_EQ(0x06, resp[8]);

  /* freeing a slot restores service */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.reqs[0], 4u));
  mb_slave_input(s, fr, tcp_fc16(fr, 4u, 1u, 400u, 1u));
  ASSERT_EQ(3u, rec.calls);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* async broadcast write recorder: stashes the req per unit */
typedef struct {
  unsigned calls;
  mb_slave_req_t* req;
  uint8_t req_unit;
} bca_rec_t;

#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 3
static void bca_write_reg(void* ctx, mb_slave_req_t* req, uint16_t addr,
                          uint16_t value) {
  (void)addr;
  (void)value;
  bca_rec_t* r = (bca_rec_t*)ctx;
  r->calls++;
  r->req_unit = mb_slave_req_unit(req);
  r->req = req; /* async: settled by the test body */
}
#endif
#endif

/* contract: slave.h:87-100 — a broadcast fan-out survives pool pressure:
 * with asynchronous handlers the fan-out continues as slots free up until
 * every registered unit has been served (non-concurrent pool = 1 req +
 * 1 fanout bookkeeping slot) */
#if MB_CONF_PROTO_RTU
#if MB_CONF_UNIT_MAX >= 3
TEST slave_broadcast_fanout_outlives_pool_pressure(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o); /* non-concurrent: pool = 1 req + 1 fanout */
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  bca_rec_t r1;
  bca_rec_t r2;
  bca_rec_t r3;
  memset(&r1, 0, sizeof r1);
  memset(&r2, 0, sizeof r2);
  memset(&r3, 0, sizeof r3);
  const mb_slave_store_t st1 = {.ctx = &r1, .write_reg = bca_write_reg};
  const mb_slave_store_t st2 = {.ctx = &r2, .write_reg = bca_write_reg};
  const mb_slave_store_t st3 = {.ctx = &r3, .write_reg = bca_write_reg};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &st1));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 2u, &st2));
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 3u, &st3));

  static const uint8_t bc6[] = {0x00, 0x06, 0x00, 0x01, 0x00, 0x03, 0x99, 0xda};
  mb_slave_input(s, bc6, sizeof bc6);
  /* pool holds the fanout + one unit req: only unit 1 dispatched so far */
  ASSERT_EQ(1u, r1.calls);
  ASSERT_EQ(0u, r2.calls);
  ASSERT_EQ(0u, r3.calls);
  ASSERT_EQ(0u, r1.req_unit);

  /* each settlement frees the slot that lets the fan-out continue */
  ASSERT_EQ(MB_OK, mb_slave_reply(r1.req, 4u));
  ASSERT_EQ(1u, r2.calls);
  ASSERT_EQ(0u, r3.calls);
  ASSERT_EQ(MB_OK, mb_slave_reply(r2.req, 4u));
  ASSERT_EQ(1u, r3.calls);
  ASSERT_EQ(MB_OK, mb_slave_reply(r3.req, 4u));

  ASSERT_EQ(0u, f.tp.writes); /* broadcasts never produce frames */
  mb_slave_destroy(s);
  PASS();
}
#endif
#endif

/* contract: slave.h:81-85 — reset flushes the framing state: a partial
 * frame buffered before reset does not corrupt the next frame */
#if MB_CONF_PROTO_RTU
TEST slave_reset_flushes_framing(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* a partial frame, then reset, then a complete frame */
  static const uint8_t partial[] = {0x01, 0x03, 0x00};
  mb_slave_input(s, partial, sizeof partial);
  mb_slave_reset(s);
  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls); /* decoded cleanly, no residue confusion */

  mb_slave_destroy(s);
  PASS();
}
#endif

/* frame-error recorder (diag) */
#if MB_CONF_PROTO_RTU
static unsigned g_frame_errs;
#endif
#if MB_CONF_PROTO_RTU
static mb_frame_err_t g_last_frame_err;
#endif
#if MB_CONF_PROTO_RTU
static void rec_frame_error(mb_slave_t* s, mb_frame_err_t err,
                            const uint8_t* data, size_t len, void* user) {
  (void)s;
  (void)data;
  (void)len;
  (void)user;
  g_frame_errs++;
  g_last_frame_err = err;
}
#endif

/* contract: slave.h:77-80 — next_delay forwards the RTU layer's silence
 * deadline; pump drives the t3.5 expiry, whose frame error is a pure
 * notification (dispatched reqs are unaffected, slave.h:19-21) */
#if MB_CONF_PROTO_RTU
TEST slave_rtu_silence_deadline_and_frame_error(void) {
  sfix_t f;
  sfix_init(&f);
  mb_slave_opts_t o;
  sfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 1750u;
  o.u.rtu.inter_char_timeout_us = 750u;
  mb_slave_t* s = NULL;
  ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

  g_frame_errs = 0u;
  const mb_slave_diag_cbs_t diag = {.on_frame_error = rec_frame_error};
  mb_slave_set_diag(s, &diag);

  store_rec_t rec;
  memset(&rec, 0, sizeof rec);
  rec.async = 1;
  const mb_slave_store_t store = {.ctx = &rec,
                                  .read_holding = store_read_holding};
  ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

  /* a complete frame dispatches; then a partial frame arrives */
  static const uint8_t fc3[] = {0x01, 0x03, 0x00, 0x6b, 0x00, 0x03, 0x74, 0x17};
  mb_slave_input(s, fc3, sizeof fc3);
  ASSERT_EQ(1u, rec.calls);

  static const uint8_t partial[] = {0x02, 0x03, 0x00};
  mb_slave_input(s, partial, sizeof partial);
  ASSERT(mb_slave_next_delay(s) > 0); /* the layer's t3.5 deadline */

  tk_clock_advance(&f.clock, 2000u);
  mb_slave_pump(s); /* t3.5 expiry: partial frame dropped with an error */
#if MB_CONF_DIAG
  ASSERT_EQ(1u, g_frame_errs);
  ASSERT_EQ(MB_FRAME_ERR_T35_TIMEOUT, g_last_frame_err);
#endif

  /* the in-flight req is unaffected: it still completes normally */
  ASSERT_EQ(MB_OK, mb_slave_reply(rec.last_req, 3u));
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT(mb_slave_next_delay(s) < 0);

  mb_slave_destroy(s);
  PASS();
}
#endif

/* contract: slave.h / TCP layer — a TCP slave reassembles split MBAP
 * frames delivered through mb_slave_input in multiple chunks (the partial
 * header/PDU branch never touches master-only on_responded, which is NULL
 * on a slave) */
#if MB_CONF_PROTO_TCP
TEST slave_tcp_split_frame_reassembly(void) {
  static const uint8_t req[] = {0x12, 0x34, 0x00, 0x00, 0x00, 0x06,
                                0x01, 0x03, 0x00, 0x6b, 0x00, 0x03};
  /* chunk plans: split after the MBAP header (PDU missing), and byte-by-byte */
  const size_t plan1[] = {7u, 5u};
  const size_t plan2[] = {3u, 4u, 1u, 4u};

  for (uint8_t conc = 0u; conc < 2u; conc++) {
    for (uint8_t pi = 0u; pi < 2u; pi++) {
      sfix_t f;
      sfix_init(&f);
      mb_slave_opts_t o;
      sfix_opts(&f, &o);
      o.proto = MB_PROTO_TCP;
      if (conc != 0u) {
        o.queue_strategy = MB_QUEUE_CONCURRENT;
      }
      mb_slave_t* s = NULL;
      ASSERT_EQ(MB_OK, mb_slave_create(&o, &s));

      store_rec_t rec;
      memset(&rec, 0, sizeof rec);
      const mb_slave_store_t store = {.ctx = &rec,
                                      .read_holding = store_read_holding};
      ASSERT_EQ(MB_OK, mb_slave_add_unit(s, 1u, &store));

      const size_t* chunks = pi == 0u ? plan1 : plan2;
      const size_t n_chunks = pi == 0u ? 2u : 4u;
      size_t off = 0u;
      for (size_t c = 0u; c + 1u < n_chunks; c++) {
        mb_slave_input(s, req + off, chunks[c]);
        off += chunks[c];
        ASSERT_EQ(0u, rec.calls); /* incomplete: no dispatch yet */
        ASSERT_EQ(0u, f.tp.writes);
      }
      mb_slave_input(s, req + off, sizeof req - off);
      ASSERT_EQ(1u, rec.calls);
      ASSERT_EQ(1u, f.tp.writes); /* normal response once complete */
      mb_slave_destroy(s);
    }
  }
  PASS();
}
#endif

SUITE(slave_suite) {
#if (MB_CONF_SLAVE)
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(slave_create_minimal_ok);
  RUN_TEST(slave_create_rejects_missing_required_fields);
  RUN_TEST(slave_create_validates_rtu_timing_relation);
  RUN_TEST(slave_create_rejects_concurrent_on_rtu);
  RUN_TEST(slave_create_arena_exact_fit_and_shortfall);
  RUN_TEST(slave_sizeof_grows_with_queue_len);
  RUN_TEST(slave_fc3_happy_path);
  RUN_TEST(slave_add_unit_validation_and_replace);
#endif
  RUN_TEST(slave_unit_table_capacity_bounds);
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(slave_unknown_unit_gets_0x0a);
  RUN_TEST(slave_pdu_validation_fires_0x03);
  RUN_TEST(slave_null_handler_gets_0x01_after_shape);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_exception_ordering_multi_fault);
#endif
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(slave_all_fcxdispatch);
  RUN_TEST(slave_resp_buf_exact_caps);
  RUN_TEST(slave_reply_exactly_once);
  RUN_TEST(slave_async_completion);
  RUN_TEST(slave_abort_on_reset_and_slot_reuse);
  RUN_TEST(slave_drop_stale_prunes_silently);
  RUN_TEST(slave_fifo_order);
  RUN_TEST(slave_dedup_prunes_same_fingerprint);
  RUN_TEST(slave_queue_overflow_gets_0x06);
#if MB_CONF_UNIT_MAX >= 3
  RUN_TEST(slave_broadcast_fans_out_to_all_units);
#endif
#if MB_CONF_UNIT_MAX >= 2
  RUN_TEST(slave_broadcast_reply_produces_nothing);
#endif
  RUN_TEST(slave_check_unit_coded_and_silent);
  RUN_TEST(slave_check_addr_range_and_denial);
#if MB_CONF_UNIT_MAX >= 2
  RUN_TEST(slave_broadcast_gates_once_with_unit0);
#endif
  RUN_TEST(slave_check_runtime_gates_response);
  RUN_TEST(slave_write_failure_audited);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_write_lock_serializes_overlap);
#if MB_CONF_UNIT_MAX >= 2
  RUN_TEST(slave_write_lock_allows_disjoint);
#endif
  RUN_TEST(slave_write_lock_fc23_write_range_only);
  RUN_TEST(slave_sizeof_grows_with_lock_ranges_max);
  RUN_TEST(slave_write_lock_over_limit_ranges_locks_unit);
#endif
  RUN_TEST(slave_fc43_rejects_bad_read_code);
  RUN_TEST(slave_fc43_rejects_reserved_object_ids);
  RUN_TEST(slave_fc43_defaults_and_conformity);
  RUN_TEST(slave_fc43_stream_boundaries);
  RUN_TEST(slave_fc43_specific_access);
  RUN_TEST(slave_fc43_value_length_cap);
  RUN_TEST(slave_fc43_fragmentation);
  RUN_TEST(slave_fc43_cap_too_small);
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(slave_custom_fcxregistration_validation);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_check_addr_registry_precedence);
  RUN_TEST(slave_custom_fcxdedup_byte_identity_default);
#endif
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(slave_custom_fcxdispatch_rtu);
  RUN_TEST(slave_custom_fc_registry_full);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_custom_fcxaddr_ranges_gate);
  RUN_TEST(slave_custom_fcxfingerprint_dedup);
#endif
  RUN_TEST(slave_three_protocol_matrix);
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_concurrent_pool_full_gets_0x06);
#endif
#if (MB_CONF_PROTO_RTU)
#if MB_CONF_UNIT_MAX >= 3
  RUN_TEST(slave_broadcast_fanout_outlives_pool_pressure);
#endif
  RUN_TEST(slave_reset_flushes_framing);
  RUN_TEST(slave_rtu_silence_deadline_and_frame_error);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(slave_tcp_split_frame_reassembly);
#endif
#endif
}

#else
SUITE(slave_suite) {}
#endif /* MB_CONF_SLAVE */
