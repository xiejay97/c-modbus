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

/* Master core tests (src/master.c), RTU protocol.
 *
 * Contract: include/cmodbus/master.h + include/cmodbus/base.h (the public
 * contract; each TEST cites its clause).
 */
#include <string.h>

#include "cmodbus/master.h"
#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "testkit.h"

#if MB_CONF_MASTER

/* ---- Shared fixture: fake clock + scripted transport + opts builder ---- */
typedef struct {
  tk_clock_t clock;
  tk_transport_t tp;
} mfix_t;

static void mfix_init(mfix_t* f) {
  tk_clock_init(&f->clock);
  tk_transport_init(&f->tp);
}

static void mfix_opts(mfix_t* f, mb_master_opts_t* o) {
  mb_master_opts_init(o);
  o->transport = f->tp.pub;
  o->proto = MB_PROTO_RTU;
  o->clock = tk_clock_now;
  o->clock_ctx = &f->clock;
}

/* contract: master.h mb_master_create — the minimal valid configuration
 * (transport + proto + clock) creates; destroy on an idle instance fires
 * no callbacks */
#if MB_CONF_PROTO_RTU
TEST master_create_minimal_ok(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);

  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  ASSERT(m != NULL);
  ASSERT(mb_master_next_delay(m) < 0); /* nothing pending */
  mb_master_destroy(m);
  ASSERT_EQ(0u, f.tp.writes);
  PASS();
}
#endif

/* contract: master.h — create validates required fields; on failure *out
 * is not written */
#if MB_CONF_PROTO_RTU
TEST master_create_rejects_missing_required_fields(void) {
  mfix_t f;
  mfix_init(&f);

  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.transport.write = NULL;
  mb_master_t* m = (mb_master_t*)&o; /* sentinel: must survive */
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&o, &m));
  ASSERT(m == (mb_master_t*)&o);

  mfix_opts(&f, &o);
  o.clock = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&o, &m));

  mfix_opts(&f, &o);
  o.struct_size = 1u; /* ABI guard (master.h:44) */
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&o, &m));

  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(NULL, &m));
  PASS();
}
#endif

/* contract: base.h:96-97 — frame_gap_us != 0 && frame_gap_us <
 * inter_char_timeout_us fails create with MB_ERR_INVALID (the njs "t3.5
 * cannot be less than t1.5" check) */
#if MB_CONF_PROTO_RTU
TEST master_create_validates_rtu_timing_relation(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;

  mfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 500u;
  o.u.rtu.inter_char_timeout_us = 1000u; /* gap < inter: invalid */
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&o, &m));

  mfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 1000u;
  o.u.rtu.inter_char_timeout_us = 1000u; /* equal: valid */
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_destroy(m);

  mfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 0u; /* timing off: inter ignored */
  o.u.rtu.inter_char_timeout_us = 1000u;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:119-121 — MB_QUEUE_CONCURRENT requires proto==TCP
 * (a deliberate C tightening over njs) */
#if MB_CONF_PROTO_RTU
TEST master_create_rejects_concurrent_on_rtu(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_ERR_INVALID, mb_master_create(&o, &m));
  PASS();
}
#endif

/* contract: master.h:57 — queue_len is always <=1 under DROP_STALE (the
 * library clamps, it does not reject) */
#if MB_CONF_PROTO_RTU
TEST master_create_drop_stale_clamps_queue_len(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o); /* DROP_STALE default */
  o.queue_len = 5u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:71-91 — mb_master_sizeof() reports the arena need;
 * create with exactly that block succeeds, one byte less fails with
 * MB_ERR_NO_MEMORY and leaves the caller's block untouched */
#if MB_CONF_PROTO_RTU
TEST master_sizeof_matches_arena_requirement(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);

  const size_t need = mb_master_sizeof(&o);
  ASSERT(need > 0u);

  /* arena sized with headroom for the configured custom-FC table */
  TK_ARENA_DEF(buf, 4096u + (64u * (size_t)MB_CONF_CUSTOM_FC_MAX));
  ASSERT(need <= sizeof buf);
  memset(buf, 0xaa, sizeof buf); /* poison: failure must not write */

  o.memory = buf;
  o.memory_len = need - 1u;
  mb_master_t* m = (mb_master_t*)&o;
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_master_create(&o, &m));
  ASSERT(m == (mb_master_t*)&o); /* *out untouched */
  for (size_t i = 0u; i < need - 1u; i++) {
    ASSERT_EQ(0xaa, buf[i]); /* arena untouched (master.h:90-91) */
  }

  o.memory_len = need; /* exact fit succeeds */
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  ASSERT(m != NULL);
  mb_master_destroy(m); /* does not free caller memory (no crash) */
  PASS();
}
#endif

/* ================= slices 1.6/1.7 — request lifecycle ================= */

typedef struct {
  mb_err_t err;
  int has_resp;
  uint8_t unit;
  uint8_t fc;
  uint8_t exception_code;
  uint8_t pdu[256];
  size_t pdu_len;
  unsigned calls;
} resp_rec_t;

static void resp_cb(mb_master_t* m, mb_master_req_t* req, mb_err_t err,
                    const mb_response_t* resp, void* user) {
  (void)m;
  (void)req;
  resp_rec_t* r = (resp_rec_t*)user;
  r->calls++;
  r->err = err;
  r->has_resp = resp != NULL;
  if (resp != NULL) {
    r->unit = resp->unit;
    r->fc = resp->fc;
    r->exception_code = resp->exception_code;
    r->pdu_len = resp->pdu_len;
    if (resp->pdu_len > 0u) {
      memcpy(r->pdu, resp->pdu, resp->pdu_len);
    }
  }
}

/* request frames (CRC-valid) */
#if MB_CONF_PROTO_RTU
static const uint8_t req_c[] = {0x03, 0x03, 0x00, 0x00, 0x00,
                                0x01, 0x85, 0xe8}; /* u3 rd holding 0..1 */
#endif
#if MB_CONF_PROTO_RTU
static const uint8_t resp_a[] = {0x01, 0x03, 0x02, 0x00, 0x2b, 0xf8, 0x5b};
#endif
#if MB_CONF_PROTO_RTU
static const uint8_t resp_b[] = {0x02, 0x03, 0x02, 0x00, 0x2b, 0xbc, 0x5b};
#endif
#if MB_CONF_PROTO_RTU
static const uint8_t resp_c[] = {0x03, 0x03, 0x02, 0x00, 0x2b, 0x81, 0x9b};
#endif

/* contract: master.h settlement — a matched, consistent response settles
 * the in-flight request exactly once with MB_OK and the raw PDU. Dispatch
 * happens at pump (transport->write is an entry-point effect), never at
 * the request call */
#if MB_CONF_PROTO_RTU
TEST master_request_happy_path(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  mb_master_req_t* r =
      mb_master_read_holding(m, 0x01, 0x006b, 3u, NULL, resp_cb, &rec);
  ASSERT(r != NULL);
  ASSERT_EQ(0u, f.tp.writes); /* nothing on the wire before pump */
  ASSERT_EQ(0u, rec.calls);

  mb_master_pump(m); /* dispatch */
  ASSERT_EQ(1u, f.tp.writes);
  static const uint8_t want_tx[] = {0x01, 0x03, 0x00, 0x6b,
                                    0x00, 0x03, 0x74, 0x17};
  ASSERT_EQ(8u, f.tp.log_len);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);
  ASSERT_EQ(1000000, mb_master_next_delay(m)); /* response timeout armed */

  static const uint8_t resp3[] = {0x01, 0x03, 0x06, 0x00, 0x2b, 0x00,
                                  0x36, 0x00, 0x41, 0x25, 0x4d};
  mb_master_input(m, resp3, sizeof resp3);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.err);
  ASSERT(rec.has_resp);
  ASSERT_EQ(0x01, rec.unit);
  ASSERT_EQ(0x03, rec.fc);
  static const uint8_t want_pdu[] = {0x06, 0x00, 0x2b, 0x00, 0x36, 0x00, 0x41};
  ASSERT_EQ(7u, rec.pdu_len);
  ASSERT_MEM_EQ(want_pdu, rec.pdu, sizeof want_pdu);
  ASSERT(mb_master_next_delay(m) < 0); /* settled: no timers left */
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:123-125 — DROP_STALE: a newer request supersedes the
 * QUEUED one (settled MB_ERR_DROPPED at the next pump); the in-flight
 * request is never pruned */
#if MB_CONF_PROTO_RTU
TEST master_drop_stale_prunes_queued(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o); /* DROP_STALE default */
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A dispatched */
  ASSERT_EQ(1u, f.tp.writes);

  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_read_holding(m, 0x03, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  ASSERT_EQ(0u, rb.calls); /* pruning is deferred to pump (entry points) */

  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DROPPED, rb.err);
  ASSERT_EQ(0u, rc.calls);

  mb_master_input(m, resp_a, sizeof resp_a); /* settle A */
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_OK, ra.err);
  ASSERT_EQ(2u, f.tp.writes); /* C dispatched inside input() */
  /* the second frame on the wire is C's */
  ASSERT_MEM_EQ(req_c, f.tp.log + f.tp.frame_off[1], sizeof req_c);

  mb_master_input(m, resp_c, sizeof resp_c);
  ASSERT_EQ(1u, rc.calls);
  ASSERT_EQ(MB_OK, rc.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:126 + master.h:57 — FIFO: a bounded queue; a request
 * arriving with a full queue is rejected outright (NULL, never settles) */
#if MB_CONF_PROTO_RTU
TEST master_fifo_full_rejects(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 2u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  resp_rec_t rd = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A dispatched */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_read_holding(m, 0x03, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  /* queue full (2): the fourth request is rejected, never settles */
  ASSERT(mb_master_read_holding(m, 0x04, 0u, 1u, NULL, resp_cb, &rd) == NULL);

  mb_master_input(m, resp_a, sizeof resp_a);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(2u, f.tp.writes); /* B dispatched */
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(3u, f.tp.writes); /* C dispatched */
  mb_master_input(m, resp_c, sizeof resp_c);
  ASSERT_EQ(1u, rc.calls);
  ASSERT_EQ(MB_OK, rc.err);
  ASSERT_EQ(0u, rd.calls); /* never existed */
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:127-128 — DEDUPLICATE: a queued request with the same
 * ADU fingerprint as a newer one settles MB_ERR_DROPPED; a differing one
 * stays queued */
#if MB_CONF_PROTO_RTU
TEST master_dedup_prunes_same_fingerprint(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  o.queue_len = 3u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  resp_rec_t rd = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m);
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rc) !=
         NULL); /* identical: prunes B */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 2u, NULL, resp_cb, &rd) !=
         NULL); /* different count: stays */

  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DROPPED, rb.err);
  ASSERT_EQ(0u, rc.calls);
  ASSERT_EQ(0u, rd.calls);

  mb_master_input(m, resp_a, sizeof resp_a);
  ASSERT_EQ(2u, f.tp.writes); /* C dispatched */
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(1u, rc.calls);
  ASSERT_EQ(MB_OK, rc.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h mb_master_cancel — a cancelled request settles
 * MB_ERR_CANCELLED; settlement is deferred to the next entry point (base.h
 * core contract 1). Works for queued and in-flight requests */
#if MB_CONF_PROTO_RTU
TEST master_cancel_queued_and_inflight(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rb2 = {0};
  mb_master_req_t* a =
      mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra);
  mb_master_pump(m); /* A dispatched, freeing the queue slot */
  mb_master_req_t* b =
      mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb);
  ASSERT(b != NULL);
  ASSERT_EQ(1u, f.tp.writes);

  mb_master_cancel(m, b);
  ASSERT_EQ(0u, rb.calls); /* deferred: cancel itself fires nothing */
  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_CANCELLED, rb.err);

  mb_master_cancel(m, a);
  mb_master_pump(m);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_CANCELLED, ra.err);
  ASSERT(mb_master_next_delay(m) < 0); /* timers disarmed on settlement */

  /* the pool slot is reusable after cancellation */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb2) != NULL);
  mb_master_destroy(m);
  PASS();
}
#endif

/* Chained-polling fixture: the callback submits the next request. */
typedef struct {
  resp_rec_t rec;
  resp_rec_t* next;
} chain_ctx_t;

#if MB_CONF_PROTO_RTU
static void chain_cb(mb_master_t* m, mb_master_req_t* req, mb_err_t err,
                     const mb_response_t* resp, void* user) {
  chain_ctx_t* c = (chain_ctx_t*)user;
  resp_cb(m, req, err, resp, &c->rec);
  if (err == MB_OK && c->next != NULL) {
    /* base.h core contract 6: request APIs may be called from callbacks */
    (void)mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, c->next);
    c->next = NULL;
  }
}
#endif

/* contract: base.h core contract 6 — a request submitted from inside a
 * settlement callback is accepted and dispatched normally */
#if MB_CONF_PROTO_RTU
TEST master_submit_from_callback(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rb = {0};
  chain_ctx_t chain = {{0}, &rb};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, chain_cb, &chain) !=
         NULL);
  mb_master_pump(m);
  mb_master_input(m, resp_a, sizeof resp_a); /* settles A; chains B */
  ASSERT_EQ(1u, chain.rec.calls);
  ASSERT_EQ(2u, f.tp.writes); /* B dispatched inside input() */
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_OK, rb.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h tx_done — a failed transport->write settles the
 * request with MB_ERR_TRANSPORT */
#if MB_CONF_PROTO_RTU
TEST master_write_failure_settles_transport(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  f.tp.script[0] = MB_ERR_TRANSPORT; /* first write fails */
  f.tp.script_len = 1u;

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.8 — three-tier timeouts ================= */

/* contract: master.h:59-64 — response_timeout is the first-byte deadline,
 * armed at dispatch; expiry settles MB_ERR_TIMEOUT exactly once */
#if MB_CONF_PROTO_RTU
TEST master_response_timeout_fires(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o); /* default response 1000 ms */
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1000000, mb_master_next_delay(m));

  tk_clock_advance(&f.clock, 999999u);
  mb_master_pump(m);
  ASSERT_EQ(0u, rec.calls); /* not yet */
  tk_clock_advance(&f.clock, 1u);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, rec.err);
  ASSERT(mb_master_next_delay(m) < 0);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:59-64 — once any response byte is observed the
 * first-byte deadline stops applying and total_timeout covers the
 * remainder */
#if MB_CONF_PROTO_RTU
TEST master_first_byte_stops_response_timer(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  const mb_req_opts_t ro = {0u, 1500u}; /* total 1500 ms */
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, &ro, resp_cb, &rec) != NULL);
  mb_master_pump(m);

  tk_clock_advance(&f.clock, 500000u);
  const uint8_t one_byte = 0x01; /* the response starts arriving */
  mb_master_input(m, &one_byte, 1u);

  tk_clock_advance(&f.clock, 600000u); /* 1100 ms: past response timeout */
  mb_master_pump(m);
  ASSERT_EQ(0u, rec.calls); /* first byte disarmed the response timer */

  tk_clock_advance(&f.clock, 400000u); /* 1500 ms: total cap */
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:114-123 — per-request overrides replace the master
 * defaults; MB_TIMEOUT_INFINITE disables that timer */
#if MB_CONF_PROTO_RTU
TEST master_per_request_timeout_override(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  const mb_req_opts_t ro = {100u, 0u}; /* response 100 ms, total default */
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, &ro, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(100000,
            mb_master_next_delay(m)); /* override, not the 1 s default */

  tk_clock_advance(&f.clock, 100000u);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:114-123 — MB_TIMEOUT_INFINITE on the response timer
 * leaves the total cap as the only bound */
#if MB_CONF_PROTO_RTU
TEST master_infinite_response_timeout(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  const mb_req_opts_t ro = {MB_TIMEOUT_INFINITE, 200u};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, &ro, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(200000, mb_master_next_delay(m)); /* only the total timer armed */

  tk_clock_advance(&f.clock, 150000u);
  mb_master_pump(m);
  ASSERT_EQ(0u, rec.calls);
  tk_clock_advance(&f.clock, 50000u);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:60-64 — both timeouts are armed at DISPATCH, not at
 * submission: a queued request's clock starts when it hits the wire */
#if MB_CONF_PROTO_RTU
TEST master_timeouts_armed_at_dispatch_not_submit(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  const mb_req_opts_t ro = {150u, 0u};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A dispatched at t=0 */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, &ro, resp_cb, &rb) != NULL);

  tk_clock_advance(&f.clock, 100000u); /* 100 ms: B still queued behind A */
  mb_master_input(m, resp_a, sizeof resp_a);  /* A settles; B dispatched now */
  ASSERT_EQ(150000, mb_master_next_delay(m)); /* B's clock started at t=100 */

  tk_clock_advance(&f.clock, 149999u); /* t=249.999 ms: 149.999 into B */
  mb_master_pump(m);
  ASSERT_EQ(0u, rb.calls);
  tk_clock_advance(&f.clock, 1u);
  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, rb.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.9 — broadcast semantics ================= */

/* contract: master.h:134-141 — a broadcast (unit 0) request never awaits a
 * frame: it settles MB_OK at mb_master_tx_done() */
#if MB_CONF_PROTO_RTU
TEST master_broadcast_settles_at_tx_done(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001, 0x0003, NULL, resp_cb,
                                    &rec) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = {0x00, 0x06, 0x00, 0x01,
                                    0x00, 0x03, 0x99, 0xda};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);
  ASSERT_EQ(0u, rec.calls); /* no settlement before tx_done */

  mb_master_tx_done(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.err);
  ASSERT(mb_master_next_delay(m) < 0);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h mb_master_tx_done — timeouts are response deadlines
 * and do not apply to transmission: a broadcast whose tx_done never comes
 * stays pending (no timer is armed); mb_master_reset() recovers it */
#if MB_CONF_PROTO_RTU
TEST master_broadcast_waits_for_tx_done_no_timeout(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &rec) != NULL);
  mb_master_pump(m);
  ASSERT(mb_master_next_delay(m) < 0); /* no timer armed */

  tk_clock_advance(&f.clock, 10000000u); /* far past any response timeout */
  mb_master_pump(m);
  ASSERT_EQ(0u, rec.calls); /* still pending: only tx_done settles it */

  mb_master_reset(m); /* a wedged transport is recovered by reset */
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:134-141 — a failed transport->write settles the
 * broadcast with MB_ERR_TRANSPORT instead */
#if MB_CONF_PROTO_RTU
TEST master_broadcast_write_failure(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  f.tp.script[0] = MB_ERR_TRANSPORT;
  f.tp.script_len = 1u;

  resp_rec_t rec = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001, 0x0003, NULL, resp_cb,
                                    &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h — a broadcast never matches a response frame (stray
 * bytes after a broadcast are not its answer) */
#if MB_CONF_PROTO_RTU
TEST master_broadcast_ignores_stray_response(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001, 0x0003, NULL, resp_cb,
                                    &rec) != NULL);
  mb_master_pump(m);
  /* a CRC-valid frame addressed to unit 0 arrives: it must not settle the
   * broadcast (broadcasts are answered by silence + tx_done) */
  static const uint8_t stray[] = {0x00, 0x06, 0x00, 0x01,
                                  0x00, 0x03, 0x99, 0xda};
  mb_master_input(m, stray, sizeof stray);
  ASSERT_EQ(0u, rec.calls);

  mb_master_tx_done(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_OK, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.10 — frame error kills in-flight =================
 */

/* contract: master.h on_frame_error — a framing failure settles ALL
 * in-flight requests with MB_ERR_TRANSPORT; queued requests are unaffected
 * and keep draining */
#if MB_CONF_PROTO_RTU
TEST master_frame_error_kills_inflight_queue_continues(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 1000u; /* t3.5 on */
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A dispatched */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);

  /* garbage arrives and the t3.5 silence expires: framing failure */
  static const uint8_t garbage[] = {0xff, 0xfe, 0xfd};
  mb_master_input(m, garbage, sizeof garbage);
  tk_clock_advance(&f.clock, 1000u);
  mb_master_pump(m);

  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, ra.err); /* in-flight killed */
  ASSERT_EQ(0u, rb.calls);
  ASSERT_EQ(2u, f.tp.writes); /* B dispatched in the same pump */
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_OK, rb.err);
  mb_master_destroy(m);
  PASS();
}
#endif

#if MB_CONF_DIAG
/* Diag recording fixture. */
typedef struct {
  unsigned on_frame;
  unsigned on_frame_error;
  unsigned on_tx;
  unsigned on_rx;
  mb_frame_err_t last_err;
  size_t tx_len;
  size_t rx_len;
} diag_rec_t;

#if MB_CONF_PROTO_RTU
static void diag_on_frame(mb_master_t* m, const mb_response_t* resp,
                          void* user) {
  (void)m;
  (void)resp;
  ((diag_rec_t*)user)->on_frame++;
}
#endif
#if MB_CONF_PROTO_RTU
static void diag_on_frame_error(mb_master_t* m, mb_frame_err_t err,
                                const uint8_t* data, size_t len, void* user) {
  (void)m;
  (void)data;
  (void)len;
  diag_rec_t* d = (diag_rec_t*)user;
  d->on_frame_error++;
  d->last_err = err;
}
#endif
#if MB_CONF_PROTO_RTU
static void diag_on_tx(mb_master_t* m, const uint8_t* frame, size_t len,
                       void* user) {
  (void)m;
  (void)frame;
  diag_rec_t* d = (diag_rec_t*)user;
  d->on_tx++;
  d->tx_len = len;
}
#endif
#if MB_CONF_PROTO_RTU
static void diag_on_rx(mb_master_t* m, const uint8_t* data, size_t len,
                       void* user) {
  (void)m;
  (void)data;
  diag_rec_t* d = (diag_rec_t*)user;
  d->on_rx++;
  d->rx_len = len;
}
#endif

/* contract: master.h:23-39 — the diag callbacks observe the wire: on_tx,
 * on_rx, on_frame, on_frame_error */
#if MB_CONF_PROTO_RTU
TEST master_diag_callbacks_observe_the_wire(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.u.rtu.frame_gap_us = 1000u;
  diag_rec_t diag = {0};
  const mb_master_diag_cbs_t cbs = {
      .on_frame = diag_on_frame,
      .on_frame_error = diag_on_frame_error,
      .on_tx = diag_on_tx,
      .on_rx = diag_on_rx,
      .user = &diag,
  };
  o.diag = &cbs;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, diag.on_tx);
  ASSERT_EQ(8u, diag.tx_len);

  mb_master_input(m, resp_a, sizeof resp_a);
  ASSERT_EQ(1u, diag.on_rx);
  ASSERT_EQ(sizeof resp_a, diag.rx_len);
  ASSERT_EQ(1u, diag.on_frame);
  ASSERT_EQ(0u, diag.on_frame_error);

  /* now a framing failure */
  resp_rec_t rec2 = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec2) != NULL);
  mb_master_pump(m);
  static const uint8_t garbage[] = {0xde, 0xad};
  mb_master_input(m, garbage, sizeof garbage);
  tk_clock_advance(&f.clock, 1000u);
  mb_master_pump(m);
  ASSERT_EQ(1u, diag.on_frame_error);
  ASSERT_EQ(MB_FRAME_ERR_T35_TIMEOUT, diag.last_err);
  ASSERT_EQ(1u, rec2.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rec2.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h set_diag — NULL detaches; attaching/detaching at
 * runtime takes effect immediately */
#if MB_CONF_PROTO_RTU
TEST master_diag_detach_stops_events(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  diag_rec_t diag = {0};
  const mb_master_diag_cbs_t cbs = {
      .on_frame = diag_on_frame,
      .on_frame_error = diag_on_frame_error,
      .on_tx = diag_on_tx,
      .on_rx = diag_on_rx,
      .user = &diag,
  };
  mb_master_set_diag(m, &cbs);
  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, diag.on_tx);

  mb_master_set_diag(m, NULL); /* detach */
  resp_rec_t rec2 = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &rec2) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, diag.on_tx); /* unchanged */
  mb_master_destroy(m);
  PASS();
}
#endif

#endif /* MB_CONF_DIAG */

/* ================= slice 1.11 — access hooks ================= */

#if MB_CONF_PROTO_RTU
static uint8_t deny_unit_5(void* ctx, uint8_t unit) {
  (void)ctx;
  return unit == 5u ? 0x02u : 0u; /* coded denial for unit 5 */
}
#endif

#if MB_CONF_PROTO_RTU
static uint8_t deny_unit_5_silent(void* ctx, uint8_t unit) {
  (void)ctx;
  return unit == 5u ? MB_CHECK_DENY_SILENT : 0u;
}
#endif

/* contract: base.h:142-145 — a coded check_unit denial settles the request
 * with MB_ERR_DENIED at the next pump, carrying the code in
 * resp->exception_code; the request never hits the wire */
#if MB_CONF_PROTO_RTU
TEST master_check_unit_coded_denial(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_set_check_unit(m, deny_unit_5, NULL);

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 5u, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  ASSERT_EQ(0u, rec.calls); /* deferred to pump */
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_DENIED, rec.err);
  ASSERT(rec.has_resp); /* coded denial: resp with the code */
  ASSERT_EQ(0x02, rec.exception_code);
  ASSERT_EQ(0u, f.tp.writes); /* never on the wire */

  /* an allowed unit proceeds normally */
  resp_rec_t ok = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ok) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, f.tp.writes);
  mb_master_input(m, resp_a, sizeof resp_a);
  ASSERT_EQ(MB_OK, ok.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:48-51 — a silent denial (MB_CHECK_DENY_SILENT) settles
 * MB_ERR_DENIED with resp == NULL */
#if MB_CONF_PROTO_RTU
TEST master_check_unit_silent_denial(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_set_check_unit(m, deny_unit_5_silent, NULL);

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 5u, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_DENIED, rec.err);
  ASSERT(!rec.has_resp); /* silent: resp == NULL */
  mb_master_destroy(m);
  PASS();
}
#endif

/* check_addr recording + denying fixture */
typedef struct {
  unsigned calls;
  uint8_t unit;
  mb_table_t table;
  uint16_t start;
  uint16_t end;
  uint8_t verdict; /* returned for every call */
} addr_gate_t;

#if MB_CONF_PROTO_RTU
static uint8_t addr_gate(void* ctx, uint8_t unit, mb_table_t table,
                         uint16_t start, uint16_t end) {
  addr_gate_t* g = (addr_gate_t*)ctx;
  g->calls++;
  g->unit = unit;
  g->table = table;
  g->start = start;
  g->end = end;
  return g->verdict;
}
#endif

/* contract: base.h:165-168 — check_addr is invoked once per touched
 * address range, [start, end] inclusive */
#if MB_CONF_PROTO_RTU
TEST master_check_addr_receives_touched_range(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  addr_gate_t gate = {0};
  mb_master_set_check_addr(m, addr_gate, &gate);

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 7u, 0x006b, 3u, NULL, resp_cb, &rec) !=
         NULL);
  ASSERT_EQ(1u, gate.calls);
  ASSERT_EQ(7u, gate.unit);
  ASSERT_EQ(MB_TABLE_HOLDING_REGS, gate.table);
  ASSERT_EQ(0x006b, gate.start);
  ASSERT_EQ(0x006b + 2u, gate.end); /* inclusive end */

  mb_master_pump(m);
  static const uint8_t resp7[] = {0x07, 0x03, 0x06, 0x00, 0x2b, 0x00,
                                  0x36, 0x00, 0x41, 0x0e, 0xed};
  mb_master_input(m, resp7, sizeof resp7);
  ASSERT_EQ(MB_OK, rec.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:142-145 — check_addr denial behaves like check_unit:
 * MB_ERR_DENIED at the next pump, nothing on the wire */
#if MB_CONF_PROTO_RTU
TEST master_check_addr_denial(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  addr_gate_t gate = {0};
  gate.verdict = 0x03u;
  mb_master_set_check_addr(m, addr_gate, &gate);

  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rec.calls);
  ASSERT_EQ(MB_ERR_DENIED, rec.err);
  ASSERT_EQ(0x03, rec.exception_code);
  ASSERT_EQ(0u, f.tp.writes);
  mb_master_destroy(m);
  PASS();
}
#endif

/* check_runtime recording fixture */
typedef struct {
  unsigned calls;
  uint8_t unit;
  uint8_t fc;
  uint8_t verdict;
} runtime_gate_t;

#if MB_CONF_PROTO_RTU
static uint8_t runtime_gate(void* ctx, uint8_t unit, uint8_t fc,
                            const uint8_t* pdu, size_t len) {
  (void)pdu;
  (void)len;
  runtime_gate_t* g = (runtime_gate_t*)ctx;
  g->calls++;
  g->unit = unit;
  g->fc = fc;
  return g->verdict;
}
#endif

/* contract: base.h:146-147 — check_runtime runs after the queue drains,
 * right before wire I/O (NOT at submit); a denial settles MB_ERR_DENIED */
#if MB_CONF_PROTO_RTU
TEST master_check_runtime_runs_at_dispatch(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  runtime_gate_t gate = {0};
  mb_master_set_check_runtime(m, runtime_gate, &gate);

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  ASSERT_EQ(0u, gate.calls); /* not at submit */
  mb_master_pump(m);         /* A dispatched (verdict 0) */
  ASSERT_EQ(1u, gate.calls);
  ASSERT_EQ(1u, f.tp.writes);

  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  gate.verdict = 0x02u;                      /* deny at dispatch */
  mb_master_input(m, resp_a, sizeof resp_a); /* A settles; B reaches the gate */
  ASSERT_EQ(2u, gate.calls);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_OK, ra.err);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DENIED, rb.err);
  ASSERT_EQ(0x02, rb.exception_code);
  ASSERT_EQ(1u, f.tp.writes); /* B never hit the wire */

  /* drain continues past the denial: the next request dispatches */
  gate.verdict = 0u;
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(3u, gate.calls);
  ASSERT_EQ(2u, f.tp.writes);
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(MB_OK, rc.err);

  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h set_check_* — NULL detaches the gate */
#if MB_CONF_PROTO_RTU
TEST master_hooks_detach_with_null(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  mb_master_set_check_unit(m, deny_unit_5, NULL);
  mb_master_set_check_unit(m, NULL, NULL); /* detach */
  resp_rec_t rec = {0};
  ASSERT(mb_master_read_holding(m, 5u, 0u, 1u, NULL, resp_cb, &rec) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, f.tp.writes); /* no longer gated */
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.12 — destroy / reset ================= */

/* contract: master.h destroy — synchronously settles every queued and
 * in-flight request with MB_ERR_CANCELLED; those are the last callbacks
 * the instance fires */
#if MB_CONF_PROTO_RTU
TEST master_destroy_settles_all_cancelled(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 2u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A dispatched */
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_read_holding(m, 0x03, 0u, 1u, NULL, resp_cb, &rc) != NULL);

  mb_master_destroy(m);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_CANCELLED, ra.err);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_CANCELLED, rb.err);
  ASSERT_EQ(1u, rc.calls);
  ASSERT_EQ(MB_ERR_CANCELLED, rc.err);
  PASS();
}
#endif

/* contract: master.h reset — flushes framing state and settles every
 * pending request (queued and in-flight) with MB_ERR_TRANSPORT; hooks,
 * diag and registrations are retained, and the instance keeps working */
#if MB_CONF_PROTO_RTU
TEST master_reset_settles_transport_and_recovers(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m);
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rb) != NULL);

  /* a partial frame sits in the RTU layer when the transport drops */
  mb_master_input(m, resp_b, 3u);
  mb_master_reset(m);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, ra.err);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rb.err);
  ASSERT(mb_master_next_delay(m) < 0); /* timers cleared */

  /* the instance keeps working; framing state was flushed (the leftover 3
   * bytes must not complete into a phantom frame) */
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x02, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(2u, f.tp.writes);
  mb_master_input(m, resp_b + 3, sizeof resp_b - 3u);
  ASSERT_EQ(0u, rc.calls); /* no phantom frame from the stale bytes */
  mb_master_input(m, resp_b, sizeof resp_b);
  ASSERT_EQ(1u, rc.calls);
  ASSERT_EQ(MB_OK, rc.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h reset — hooks are retained across reset */
#if MB_CONF_PROTO_RTU
TEST master_reset_retains_hooks(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_set_check_unit(m, deny_unit_5, NULL);

  resp_rec_t ra = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_reset(m);
  ASSERT_EQ(MB_ERR_TRANSPORT, ra.err);

  /* the gate still denies unit 5 after reset */
  resp_rec_t rb = {0};
  ASSERT(mb_master_read_holding(m, 5u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DENIED, rb.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.13 — response validation ================= */

/* Assert the idx-th TX frame equals the expected bytes exactly. A macro:
 * greatest assertions only expand inside a TEST body. */
#define ASSERT_TX_FRAME(f, idx, frame, len)                              \
  do {                                                                   \
    ASSERT_EQ_FMT((size_t)(idx) + 1u, (f)->tp.n_frames, "%zu");          \
    ASSERT_EQ_FMT((size_t)(len), (f)->tp.frame_len[idx], "%zu");         \
    ASSERT_MEM_EQ((frame), (f)->tp.log + (f)->tp.frame_off[idx], (len)); \
  } while (0)

/* contract: master.h request APIs — each request API encodes its PDU per
 * V1.1b3 (the vectors below are the spec's own examples where they exist:
 * §6.11 FC15, §6.12 FC16, §6.16 FC22, §6.17 FC23, §6.8 FC8) and a matching
 * response settles MB_OK */
#if MB_CONF_PROTO_RTU
TEST master_request_wire_formats(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  resp_rec_t r = {0};

  /* FC 1 read coils */
  static const uint8_t fc1_req[] = {0x01, 0x01, 0x00, 0x13,
                                    0x00, 0x13, 0x8c, 0x02};
  static const uint8_t fc1_resp[] = {0x01, 0x01, 0x03, 0xcd,
                                     0x6b, 0x02, 0x03, 0x40};
  ASSERT(mb_master_read_coils(m, 1u, 0x0013u, 19u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 0u, fc1_req, sizeof fc1_req);
  mb_master_input(m, fc1_resp, sizeof fc1_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 2 read discrete inputs */
  static const uint8_t fc2_req[] = {0x01, 0x02, 0x00, 0x13,
                                    0x00, 0x13, 0xc8, 0x02};
  static const uint8_t fc2_resp[] = {0x01, 0x02, 0x03, 0xcd,
                                     0x6b, 0x02, 0x47, 0x40};
  ASSERT(mb_master_read_discrete(m, 1u, 0x0013u, 19u, NULL, resp_cb, &r) !=
         NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 1u, fc2_req, sizeof fc2_req);
  mb_master_input(m, fc2_resp, sizeof fc2_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 4 read input registers */
  static const uint8_t fc4_req[] = {0x01, 0x04, 0x00, 0x13,
                                    0x00, 0x02, 0x80, 0x0e};
  static const uint8_t fc4_resp[] = {0x01, 0x04, 0x04, 0x00, 0x2b,
                                     0x00, 0x36, 0x0b, 0x9a};
  ASSERT(mb_master_read_input(m, 1u, 0x0013u, 2u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 2u, fc4_req, sizeof fc4_req);
  mb_master_input(m, fc4_resp, sizeof fc4_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 5 write single coil (ON = 0xFF00, V1.1b3 §6.5) */
  static const uint8_t fc5[] = {0x01, 0x05, 0x00, 0xac, 0xff, 0x00, 0x4c, 0x1b};
  ASSERT(mb_master_write_single_coil(m, 1u, 0x00acu, true, NULL, resp_cb, &r) !=
         NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 3u, fc5, sizeof fc5);
  mb_master_input(m, fc5, sizeof fc5);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 6 write single register */
  static const uint8_t fc6[] = {0x01, 0x06, 0x00, 0x01, 0x00, 0x03, 0x98, 0x0b};
  ASSERT(mb_master_write_single_reg(m, 1u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 4u, fc6, sizeof fc6);
  mb_master_input(m, fc6, sizeof fc6);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 15 write multiple coils — the V1.1b3 §6.11 example */
  static const uint8_t bits[] = {0xcd, 0x01};
  static const uint8_t fc15_req[] = {0x01, 0x0f, 0x00, 0x13, 0x00, 0x0a,
                                     0x02, 0xcd, 0x01, 0x72, 0xcb};
  static const uint8_t fc15_resp[] = {0x01, 0x0f, 0x00, 0x13,
                                      0x00, 0x0a, 0x24, 0x09};
  ASSERT(mb_master_write_multi_coils(m, 1u, 0x0013u, bits, 10u, NULL, resp_cb,
                                     &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 5u, fc15_req, sizeof fc15_req);
  mb_master_input(m, fc15_resp, sizeof fc15_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 16 write multiple registers — the V1.1b3 §6.12 example */
  static const uint16_t vals2[] = {0x000a, 0x0102};
  static const uint8_t fc16_req[] = {0x01, 0x10, 0x00, 0x01, 0x00, 0x02, 0x04,
                                     0x00, 0x0a, 0x01, 0x02, 0x92, 0x30};
  static const uint8_t fc16_resp[] = {0x01, 0x10, 0x00, 0x01,
                                      0x00, 0x02, 0x10, 0x08};
  ASSERT(mb_master_write_multi_regs(m, 1u, 0x0001u, vals2, 2u, NULL, resp_cb,
                                    &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 6u, fc16_req, sizeof fc16_req);
  mb_master_input(m, fc16_resp, sizeof fc16_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 22 mask write — the V1.1b3 §6.16 example */
  static const uint8_t fc22[] = {0x01, 0x16, 0x00, 0x04, 0x00,
                                 0xf2, 0x00, 0x25, 0x67, 0xee};
  ASSERT(mb_master_mask_write_reg(m, 1u, 0x0004u, 0x00f2u, 0x0025u, NULL,
                                  resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 7u, fc22, sizeof fc22);
  mb_master_input(m, fc22, sizeof fc22);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 23 read/write multiple registers — the V1.1b3 §6.17 example */
  static const uint16_t w1[] = {0x00ff};
  static const uint8_t fc23_req[] = {0x01, 0x17, 0x00, 0x03, 0x00,
                                     0x02, 0x00, 0x0e, 0x00, 0x01,
                                     0x02, 0x00, 0xff, 0xa5, 0xda};
  static const uint8_t fc23_resp[] = {0x01, 0x17, 0x04, 0x00, 0x2b,
                                      0x00, 0x36, 0x09, 0x39};
  ASSERT(mb_master_readwrite_regs(m, 1u, 0x0003u, 2u, 0x000eu, w1, 1u, NULL,
                                  resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 8u, fc23_req, sizeof fc23_req);
  mb_master_input(m, fc23_resp, sizeof fc23_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 8 return query data — the V1.1b3 §6.8 example (echo) */
  static const uint8_t fc8[] = {0x01, 0x08, 0x00, 0x00, 0xa5, 0x37, 0xda, 0x8d};
  ASSERT(mb_master_diag_return_query_data(m, 1u, 0xa537u, NULL, resp_cb, &r) !=
         NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 9u, fc8, sizeof fc8);
  mb_master_input(m, fc8, sizeof fc8);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 17 report server id (empty request PDU) */
  static const uint8_t fc17_req[] = {0x01, 0x11, 0xc0, 0x2c};
  static const uint8_t fc17_resp[] = {0x01, 0x11, 0x02, 0x11, 0xff, 0xf1, 0x2c};
  ASSERT(mb_master_report_server_id(m, 1u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 10u, fc17_req, sizeof fc17_req);
  mb_master_input(m, fc17_resp, sizeof fc17_resp);
  ASSERT_EQ(MB_OK, r.err);

  /* FC 43 read device identification */
  static const uint8_t fc43_req[] = {0x01, 0x2b, 0x0e, 0x01, 0x00, 0x70, 0x77};
  static const uint8_t fc43_resp[] = {0x01, 0x2b, 0x0e, 0x01, 0x01,
                                      0x00, 0x00, 0x00, 0x27, 0xd7};
  ASSERT(mb_master_read_device_id(m, 1u, 1u, 0u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  ASSERT_TX_FRAME(&f, 11u, fc43_req, sizeof fc43_req);
  mb_master_input(m, fc43_resp, sizeof fc43_resp);
  ASSERT_EQ(MB_OK, r.err);

  mb_master_destroy(m);
  PASS();
}
#endif

/* One create + request + pump per case; the caller feeds the response.
 * A macro: greatest assertions only expand inside a TEST body. */
typedef struct {
  mfix_t f;
  mb_master_t* m;
  resp_rec_t r;
} vcase_t;

#define VCASE_OPEN(v)                                                     \
  do {                                                                    \
    mfix_init(&(v)->f);                                                   \
    mb_master_opts_t o;                                                   \
    mfix_opts(&(v)->f, &o);                                               \
    ASSERT_EQ(MB_OK, mb_master_create(&o, &(v)->m));                      \
    ASSERT(mb_master_read_holding((v)->m, 1u, 0x006bu, 3u, NULL, resp_cb, \
                                  &(v)->r) != NULL);                      \
    mb_master_pump((v)->m);                                               \
  } while (0)

/* contract: master.h settlement semantics — an exception frame (fc|0x80)
 * settles MB_ERR_EXCEPTION with resp->exception_code */
#if MB_CONF_PROTO_RTU
TEST master_exception_response_settles_exception(void) {
  vcase_t v = {0};
  VCASE_OPEN(&v);
  static const uint8_t exc[] = {0x01, 0x83, 0x02, 0xc0, 0xf1};
  mb_master_input(v.m, exc, sizeof exc);
  ASSERT_EQ(1u, v.r.calls);
  ASSERT_EQ(MB_ERR_EXCEPTION, v.r.err);
  ASSERT(v.r.has_resp);
  ASSERT_EQ(0x02, v.r.exception_code);
  mb_master_destroy(v.m);
  PASS();
}
#endif

/* contract: master.h settlement — a unit mismatch settles MB_ERR_TRANSPORT */
#if MB_CONF_PROTO_RTU
TEST master_unit_mismatch_settles_transport(void) {
  vcase_t v = {0};
  VCASE_OPEN(&v);
  static const uint8_t bad[] = {0x02, 0x03, 0x06, 0x00, 0x2b, 0x00,
                                0x36, 0x00, 0x41, 0x31, 0xbd};
  mb_master_input(v.m, bad, sizeof bad);
  ASSERT_EQ(1u, v.r.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, v.r.err);
  mb_master_destroy(v.m);
  PASS();
}
#endif

/* contract: master.h settlement — an fc mismatch settles MB_ERR_TRANSPORT */
#if MB_CONF_PROTO_RTU
TEST master_fc_mismatch_settles_transport(void) {
  vcase_t v = {0};
  VCASE_OPEN(&v);
  static const uint8_t bad[] = {0x01, 0x04, 0x06, 0x00, 0x2b, 0x00,
                                0x36, 0x00, 0x41, 0x64, 0xab};
  mb_master_input(v.m, bad, sizeof bad);
  ASSERT_EQ(1u, v.r.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, v.r.err);
  mb_master_destroy(v.m);
  PASS();
}
#endif

/* contract: master.h settlement — a byte-count/length failure on a read
 * response settles MB_ERR_TRANSPORT (njs validateByteCountResponse) */
#if MB_CONF_PROTO_RTU
TEST master_bytecount_mismatch_settles_transport(void) {
  vcase_t v = {0};
  VCASE_OPEN(&v);
  /* bc says 4 but the request asked for 3 registers (6 bytes): the frame
   * decodes fine (framing keys on the bc byte), the count check rejects */
  static const uint8_t bad[] = {0x01, 0x03, 0x04, 0x00, 0x2b,
                                0x00, 0x36, 0x0a, 0x2d};
  mb_master_input(v.m, bad, sizeof bad);
  ASSERT_EQ(1u, v.r.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, v.r.err);
  mb_master_destroy(v.m);
  PASS();
}
#endif

/* contract: master.h settlement — a bad echo on FC 6 settles
 * MB_ERR_TRANSPORT (njs validateEchoResponse) */
#if MB_CONF_PROTO_RTU
TEST master_echo_mismatch_settles_transport(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  resp_rec_t r = {0};
  ASSERT(mb_master_write_single_reg(m, 1u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &r) != NULL);
  mb_master_pump(m);
  static const uint8_t bad[] = {0x01, 0x06, 0x00, 0x01,
                                0x00, 0x04, 0xd9, 0xc9}; /* value 4 != 3 */
  mb_master_input(m, bad, sizeof bad);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, r.err);
  mb_master_destroy(m);
  PASS();
}
#endif

/* FC 17/FC 43 negative consistency checks (length wrap, MEI echo) are
 * undeliverable on RTU: the frame-length prediction keys on exactly those
 * bytes, so a bad frame never decodes. Those defensive branches are
 * exercised on TCP (MBAP length is content-independent) — phase 2. */

/* contract: master.h settlement — a frame with no in-flight request is
 * silently discarded (no crash, no callback, no state change) */
#if MB_CONF_PROTO_RTU
TEST master_unsolicited_frame_silently_discarded(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  mb_master_input(m, resp_a, sizeof resp_a);
  mb_master_input(m, resp_c, sizeof resp_c);
  ASSERT(mb_master_next_delay(m) < 0);
  mb_master_destroy(m);
  PASS();
}
#endif

/* ================= slice 1.14 — custom function codes ================= */

/* Variable-length custom FC: total frame length 6 once >= 4 bytes are in
 * (the njs determineFrameLength shape) */
#if MB_CONF_PROTO_RTU
static int custom_66_frame_len(uint8_t fc, const uint8_t* buf, size_t len,
                               void* user) {
  (void)fc;
  (void)buf;
  (void)user;
  return len >= 6u ? 6 : 0;
}
#endif

/* Fingerprint hook that ignores the payload: same (unit, fc) dedups */
#if MB_CONF_PROTO_RTU
static uint32_t custom_65_fp(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                             size_t pdu_len, void* user) {
  (void)pdu;
  (void)pdu_len;
  (void)user;
  return (uint32_t)((unit << 8) | fc);
}
#endif

/* contract: master.h:237-257 — a registered custom FC frames its responses
 * (RTU prediction) and settles like a standard FC */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_fixed_length_roundtrip(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 2, /* request PDU after the FC byte */
      .resp_len = 2,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x65u, &reg));

  resp_rec_t r = {0};
  static const uint8_t pdu[] = {0xaa, 0xbb};
  ASSERT(mb_master_custom_fc(m, 7u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = {0x07, 0x65, 0xaa, 0xbb, 0x2f, 0x9c};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);

  /* the response frames only because the registration drives prediction */
  mb_master_input(m, want_tx, sizeof want_tx);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  ASSERT_EQ(0x65u, r.fc);
  ASSERT_EQ(2u, r.pdu_len);
  ASSERT_MEM_EQ(pdu, r.pdu, sizeof pdu);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:244-249 — variable-length custom FC (resp_len -1)
 * frames via the frame_len hook */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_variable_length_uses_hook(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = -1,
      .frame_len = custom_66_frame_len,
      .fingerprint = NULL,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x66u, &reg));

  resp_rec_t r = {0};
  static const uint8_t pdu[] = {0x09};
  ASSERT(mb_master_custom_fc(m, 7u, 0x66u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = {0x07, 0x66, 0x09, 0x2b, 0xa7};
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);

  static const uint8_t resp[] = {0x07, 0x66, 0x01, 0x02, 0x61, 0x1e};
  mb_master_input(m, resp, 4u); /* hook says need-more below 6 */
  ASSERT_EQ(0u, r.calls);
  mb_master_input(m, resp + 4, sizeof resp - 4u);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  ASSERT_EQ(2u, r.pdu_len);
  static const uint8_t want_pdu[] = {0x01, 0x02};
  ASSERT_MEM_EQ(want_pdu, r.pdu, sizeof want_pdu);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:244-249 — on RTU a variable-length FC without a
 * frame_len hook fails registration with MB_ERR_INVALID */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_rtu_variable_requires_frame_len(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = -1,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  ASSERT_EQ(MB_ERR_INVALID, mb_master_register_fc(m, 0x66u, &reg));
  ASSERT_EQ(MB_ERR_INVALID, mb_master_register_fc(m, 0x66u, NULL));
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:239-241 — the fingerprint hook lets a custom FC
 * participate in MB_QUEUE_DEDUPLICATE; NULL = never deduplicated */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_fingerprint_drives_dedup(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  o.queue_len = 3u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = 1,
      .frame_len = NULL,
      .fingerprint = custom_65_fp,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x65u, &reg));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m); /* A occupies the wire */

  static const uint8_t p1[] = {0x01};
  static const uint8_t p2[] = {0x02};
  /* the hook ignores the payload: B and C share a fingerprint */
  ASSERT(mb_master_custom_fc(m, 2u, 0x65u, p1, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_custom_fc(m, 2u, 0x65u, p2, 1u, NULL, resp_cb, &rc) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DROPPED, rb.err); /* pruned by the identical fingerprint */
  ASSERT_EQ(0u, rc.calls);
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h:240-244 — a custom FC without a fingerprint hook
 * dedups on byte identity (matching njs): two byte-identical queued
 * requests collapse, the older one settles MB_ERR_DROPPED */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_without_hook_dedups_identical(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  o.queue_strategy = MB_QUEUE_DEDUPLICATE;
  o.queue_len = 3u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = 1,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x65u, &reg));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 0x01, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m);

  static const uint8_t p1[] = {0x01};
  ASSERT(mb_master_custom_fc(m, 2u, 0x65u, p1, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_custom_fc(m, 2u, 0x65u, p1, 1u, NULL, resp_cb, &rc) !=
         NULL); /* byte-identical to B */
  mb_master_pump(m);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_DROPPED, rb.err); /* pruned by C's identical fingerprint */
  ASSERT_EQ(0u, rc.calls);           /* C still queued behind A */
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h register/unregister + the njs 'Unsupported function
 * code' rejection — an unregistered custom FC is rejected (NULL); after
 * unregister the FC reverts to rejected; re-registering restores it */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_unregister_reverts_framing(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  static const uint8_t pdu[] = {0xaa, 0xbb};

  /* never registered: rejected outright, nothing settles, nothing wires */
  ASSERT(mb_master_custom_fc(m, 7u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) == NULL);
  mb_master_pump(m);
  ASSERT_EQ(0u, r.calls);
  ASSERT_EQ(0u, f.tp.writes);

  const mb_master_custom_fc_t reg = {
      .req_len = 2,
      .resp_len = 2,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x65u, &reg));
  ASSERT(mb_master_custom_fc(m, 7u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, f.tp.writes);
  mb_master_input(m, (const uint8_t[]){0x07, 0x65, 0xaa, 0xbb, 0x2f, 0x9c}, 6u);
  ASSERT_EQ(MB_OK, r.err);

  mb_master_unregister_fc(m, 0x65u);
  ASSERT(mb_master_custom_fc(m, 7u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) == NULL); /* rejected again */
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: master.h — the custom-FC registry holds MB_CONF_CUSTOM_FC_MAX
 * distinct FCs (default 8, mb_config.h); once full, registering a NEW FC
 * fails with MB_ERR_NO_MEMORY without side effects, while updating an
 * already-registered FC still returns MB_OK; unregistering frees a slot */
#if MB_CONF_PROTO_RTU
TEST master_custom_fc_registry_full(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = 1,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  /* fc values 0..CAP-1 are pairwise distinct for any CAP in 1..256 */
  for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX; k++) {
    ASSERT_EQ(MB_OK, mb_master_register_fc(m, (uint8_t)k, &reg));
  }
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0u, &reg)); /* update when full */
#if MB_CONF_CUSTOM_FC_MAX < 256
  const uint8_t extra_fc = (uint8_t)MB_CONF_CUSTOM_FC_MAX; /* not registered */
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_master_register_fc(m, extra_fc, &reg));

  /* free one slot: the new FC takes it, and the old FC becomes new again */
  mb_master_unregister_fc(m, 0u);
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, extra_fc, &reg));
  ASSERT_EQ(MB_ERR_NO_MEMORY, mb_master_register_fc(m, 0u, &reg));

  mb_master_unregister_fc(m, extra_fc);
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0u, &reg));
#endif
  mb_master_unregister_all_fc(m);
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0u, &reg)); /* room again */
  mb_master_destroy(m);
  PASS();
}
#endif

/* contract: base.h:142-144 + njs gate order (checkUnit -> unsupported-FC ->
 * checkAddress) — a denied request short-circuits everything downstream:
 * the fingerprint hook (user code) never runs for it, and a denied +
 * unregistered request still settles DENIED (the gate wins over the
 * rejection) */
#if MB_CONF_PROTO_RTU
static unsigned fp_hook_calls;
#endif
#if MB_CONF_PROTO_RTU
static uint32_t counting_fp(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                            size_t pdu_len, void* user) {
  (void)pdu;
  (void)pdu_len;
  (void)user;
  fp_hook_calls++;
  return (uint32_t)((unit << 8) | fc);
}
#endif

#if MB_CONF_PROTO_RTU
TEST master_denied_request_skips_fingerprint_hook(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = 1,
      .frame_len = NULL,
      .fingerprint = counting_fp,
      .user = NULL,
  };
  ASSERT_EQ(MB_OK, mb_master_register_fc(m, 0x65u, &reg));
  mb_master_set_check_unit(m, deny_unit_5, NULL);

  static const uint8_t pdu[] = {0x01};
  fp_hook_calls = 0u;
  resp_rec_t r = {0};

  /* denied by the unit gate: hook must not run, settles DENIED */
  ASSERT(mb_master_custom_fc(m, 5u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) != NULL);
  ASSERT_EQ(0u, fp_hook_calls);
  mb_master_pump(m);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_ERR_DENIED, r.err);

  /* allowed: hook runs */
  resp_rec_t ok = {0};
  ASSERT(mb_master_custom_fc(m, 6u, 0x65u, pdu, sizeof pdu, NULL, resp_cb,
                             &ok) != NULL);
  ASSERT_EQ(1u, fp_hook_calls);
  mb_master_destroy(m);
  PASS();
}
#endif

#if MB_CONF_PROTO_RTU
TEST master_denied_beats_unregistered_fc(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));
  mb_master_set_check_unit(m, deny_unit_5, NULL);

  static const uint8_t pdu[] = {0x01};
  resp_rec_t r = {0};
  /* unit 5 denied AND fc 0x66 unregistered: the gate wins — a valid handle
   * that settles DENIED, not a NULL rejection */
  ASSERT(mb_master_custom_fc(m, 5u, 0x66u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_ERR_DENIED, r.err);

  /* same FC without the denial: rejected outright */
  ASSERT(mb_master_custom_fc(m, 6u, 0x66u, pdu, sizeof pdu, NULL, resp_cb,
                             &r) == NULL);
  mb_master_destroy(m);
  PASS();
}
#endif

#if MB_CONF_PROTO_TCP
/* ================= slice 2.2 — TCP master (non-concurrent) =================
 */

static void mfix_opts_tcp(mfix_t* f, mb_master_opts_t* o) {
  mfix_opts(f, o);
  o->proto = MB_PROTO_TCP;
}

/* contract: master.h settlement — TCP responses are matched by the MBAP
 * transaction id (V1.1b3 §4.3.2); resp->transaction carries it */
TEST master_tcp_happy_path(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x06,
                                    0x01, 0x03, 0x00, 0x00, 0x00, 0x01};
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx);

  static const uint8_t resp[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x05,
                                 0x01, 0x03, 0x02, 0x00, 0x2b};
  mb_master_input(m, resp, sizeof resp);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  ASSERT_EQ(0x01, r.unit);
  ASSERT_EQ(0x03, r.fc);
  static const uint8_t want_pdu[] = {0x02, 0x00, 0x2b};
  ASSERT_EQ(3u, r.pdu_len);
  ASSERT_MEM_EQ(want_pdu, r.pdu, sizeof want_pdu);
  mb_master_destroy(m);
  PASS();
}

/* contract: base.h:91-94 — the tid seeds from opts.u.tcp.transaction_id
 * (0 = library default 1) and increments per request */
TEST master_tcp_tid_seeds_and_increments(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.u.tcp.transaction_id = 100u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(0x00, f.tp.log[0]);
  ASSERT_EQ(100, f.tp.log[1]); /* first frame carries tid 100 */
  static const uint8_t resp1[] = {0x00, 100u, 0x00, 0x00, 0x00, 0x05,
                                  0x01, 0x03, 0x02, 0x00, 0x2b};
  mb_master_input(m, resp1, sizeof resp1);
  ASSERT_EQ(MB_OK, ra.err);

  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(101, f.tp.log[f.tp.frame_off[1] + 1]); /* next tid */
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h settlement — a frame with an unmatched tid is
 * silently discarded and the request runs into its timeouts */
TEST master_tcp_unmatched_tid_silently_discarded(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  const mb_req_opts_t ro = {100u, 0u};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, &ro, resp_cb, &r) != NULL);
  mb_master_pump(m);

  static const uint8_t stray[] = {0x00, 99u,  0x00, 0x00, 0x00, 0x05,
                                  0x01, 0x03, 0x02, 0x00, 0x2b};
  mb_master_input(m, stray, sizeof stray);
  ASSERT_EQ(0u, r.calls); /* unmatched: silently discarded */

  static const uint8_t good[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x05,
                                 0x01, 0x03, 0x02, 0x00, 0x2b};
  mb_master_input(m, good, sizeof good);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h on_frame_error — a framing failure on TCP also
 * settles in-flight with MB_ERR_TRANSPORT; queued requests keep draining */
TEST master_tcp_frame_error_kills_inflight(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.queue_strategy = MB_QUEUE_FIFO;
  o.queue_len = 1u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  mb_master_pump(m);
  ASSERT(mb_master_read_holding(m, 2u, 0u, 1u, NULL, resp_cb, &rb) != NULL);

  static const uint8_t bad[] = {0x00, 0x01, 0xab, 0xcd, 0x00, 0x04, 0x01, 0x03};
  mb_master_input(m, bad, sizeof bad); /* protocol id != 0 */
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, ra.err);
  ASSERT_EQ(2u, f.tp.writes); /* B dispatched in the same input() */

  static const uint8_t resp2[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x05,
                                  0x02, 0x03, 0x02, 0x00, 0x2b};
  mb_master_input(m, resp2, sizeof resp2);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_OK, rb.err);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h mb_master_tx_done — broadcast on TCP also settles
 * only at tx_done; no timers are armed */
TEST master_tcp_broadcast_settles_at_tx_done(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &r) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT(mb_master_next_delay(m) < 0); /* no timers */
  ASSERT_EQ(0u, r.calls);

  mb_master_tx_done(m);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h:59-64 — on TCP "any response byte" means the MBAP
 * header: the layer reports it via on_responded and the first-byte timer
 * stops; the total cap covers the remainder */
TEST master_tcp_mbap_header_disarms_first_byte_timer(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  const mb_req_opts_t ro = {100u, 300u};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, &ro, resp_cb, &r) != NULL);
  mb_master_pump(m);

  tk_clock_advance(&f.clock, 50000u);
  /* the MBAP header of the response (tid 1) arrives — nothing more */
  static const uint8_t header_only[] = {0x00, 0x01, 0x00, 0x00,
                                        0x00, 0x05, 0x01};
  mb_master_input(m, header_only, sizeof header_only);

  tk_clock_advance(&f.clock, 100000u); /* 150 ms: past the response timeout */
  mb_master_pump(m);
  ASSERT_EQ(0u, r.calls);

  tk_clock_advance(&f.clock, 150000u); /* 300 ms: total cap */
  mb_master_pump(m);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_ERR_TIMEOUT, r.err);
  mb_master_destroy(m);
  PASS();
}
#endif /* MB_CONF_PROTO_TCP */

#if MB_CONF_PROTO_TCP
/* ================= slice 2.3 — TCP concurrent pool ================= */

/* MBAP response frame for (tid, unit): read holding 1 reg -> 0x002B */
#define TCP_RESP(tid, unit) \
  {0x00, (tid), 0x00, 0x00, 0x00, 0x05, (unit), 0x03, 0x02, 0x00, 0x2b}

/* contract: base.h:129-130 + master.h:55-56 — CONCURRENT bypasses the
 * queue: every request dispatches at the next pump, each with its own tid */
TEST master_tcp_concurrent_dispatches_all(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  ASSERT(mb_master_read_holding(m, 2u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  ASSERT(mb_master_read_holding(m, 3u, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  ASSERT_EQ(0u, f.tp.writes); /* still entry-point discipline */
  mb_master_pump(m);
  ASSERT_EQ(3u, f.tp.writes); /* all three on the wire */
  ASSERT_EQ(1, f.tp.log[f.tp.frame_off[0] + 1]);
  ASSERT_EQ(2, f.tp.log[f.tp.frame_off[1] + 1]);
  ASSERT_EQ(3, f.tp.log[f.tp.frame_off[2] + 1]);

  /* out-of-order responses matched by tid */
  static const uint8_t resp2[] = TCP_RESP(2u, 2u);
  mb_master_input(m, resp2, sizeof resp2);
  ASSERT_EQ(0u, ra.calls);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_OK, rb.err);
  ASSERT_EQ(0u, rc.calls);
  static const uint8_t resp3[] = TCP_RESP(3u, 3u);
  mb_master_input(m, resp3, sizeof resp3);
  ASSERT_EQ(1u, rc.calls);
  static const uint8_t resp1[] = TCP_RESP(1u, 1u);
  mb_master_input(m, resp1, sizeof resp1);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_OK, ra.err);
  ASSERT(mb_master_next_delay(m) < 0);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h:151-154 — the concurrency pool is bounded:
 * max_inflight full -> rejected (NULL), never settles */
TEST master_tcp_concurrent_pool_full_rejects(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  o.max_inflight = 2u;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  ASSERT(mb_master_read_holding(m, 2u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  mb_master_pump(m); /* both dispatched */
  ASSERT_EQ(2u, f.tp.writes);

  /* pool exhausted: the third is rejected outright */
  ASSERT(mb_master_read_holding(m, 3u, 0u, 1u, NULL, resp_cb, &rc) == NULL);
  mb_master_pump(m);
  ASSERT_EQ(0u, rc.calls);

  /* a settlement frees a slot: the retry is accepted */
  static const uint8_t resp1[] = TCP_RESP(1u, 1u);
  mb_master_input(m, resp1, sizeof resp1);
  ASSERT_EQ(MB_OK, ra.err);
  ASSERT(mb_master_read_holding(m, 3u, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h:29-33 — in TCP CONCURRENT mode a framing failure
 * clears the whole pool: every in-flight request settles MB_ERR_TRANSPORT
 * (stream frame boundaries can no longer be trusted) */
TEST master_tcp_concurrent_frame_error_clears_pool(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  resp_rec_t rc = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &ra) != NULL);
  ASSERT(mb_master_read_holding(m, 2u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(2u, f.tp.writes);

  static const uint8_t bad[] = {0x00, 0x01, 0xab, 0xcd, 0x00, 0x04, 0x01, 0x03};
  mb_master_input(m, bad, sizeof bad); /* protocol id != 0 */
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, ra.err);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, rb.err);

  /* the pool is usable again immediately */
  ASSERT(mb_master_read_holding(m, 3u, 0u, 1u, NULL, resp_cb, &rc) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(3u, f.tp.writes);
  static const uint8_t resp3[] = TCP_RESP(3u, 3u);
  mb_master_input(m, resp3, sizeof resp3);
  ASSERT_EQ(MB_OK, rc.err);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h tx_done — in concurrent mode a broadcast among
 * in-flight requests settles at tx_done; the others keep waiting */
TEST master_tcp_concurrent_broadcast_tx_done(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_tcp(&f, &o);
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t ra = {0};
  resp_rec_t rb = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &ra) != NULL); /* broadcast */
  ASSERT(mb_master_read_holding(m, 2u, 0u, 1u, NULL, resp_cb, &rb) != NULL);
  mb_master_pump(m);
  ASSERT_EQ(2u, f.tp.writes);

  mb_master_tx_done(m);
  ASSERT_EQ(1u, ra.calls);
  ASSERT_EQ(MB_OK, ra.err);
  ASSERT_EQ(0u, rb.calls); /* unicast unaffected */

  static const uint8_t resp2[] = TCP_RESP(2u, 2u);
  mb_master_input(m, resp2, sizeof resp2);
  ASSERT_EQ(1u, rb.calls);
  ASSERT_EQ(MB_OK, rb.err);
  mb_master_destroy(m);
  PASS();
}
#endif /* MB_CONF_PROTO_TCP */

#if MB_CONF_PROTO_ASCII
/* ================= slice 3.2 — ASCII master ================= */

static void mfix_opts_ascii(mfix_t* f, mb_master_opts_t* o) {
  mfix_opts(f, o);
  o->proto = MB_PROTO_ASCII;
}

/* contract: master.h settlement + V1.1b3 §2.5.2 — the ASCII master encodes
 * ':' + hex + LRC + CRLF and settles a matched response MB_OK */
TEST master_ascii_happy_path(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_ascii(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = ":010300000001FB\r\n";
  ASSERT_EQ(1u, f.tp.writes);
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx - 1u);

  static const uint8_t resp[] = ":010302002BCF\r\n";
  mb_master_input(m, resp, sizeof resp - 1u);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  ASSERT_EQ(0x03, r.fc);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h on_frame_error — an LRC failure is a framing failure:
 * in-flight settles MB_ERR_TRANSPORT */
TEST master_ascii_lrc_error_kills_inflight(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_ascii(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  ASSERT(mb_master_read_holding(m, 1u, 0u, 1u, NULL, resp_cb, &r) != NULL);
  mb_master_pump(m);
  static const uint8_t bad[] = ":010302002BCE\r\n"; /* LRC CF -> CE */
  mb_master_input(m, bad, sizeof bad - 1u);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_ERR_TRANSPORT, r.err);
  mb_master_destroy(m);
  PASS();
}

/* contract: master.h tx_done — ASCII broadcast settles at tx_done with no
 * timers armed */
TEST master_ascii_broadcast_settles_at_tx_done(void) {
  mfix_t f;
  mfix_init(&f);
  mb_master_opts_t o;
  mfix_opts_ascii(&f, &o);
  mb_master_t* m = NULL;
  ASSERT_EQ(MB_OK, mb_master_create(&o, &m));

  resp_rec_t r = {0};
  ASSERT(mb_master_write_single_reg(m, 0u, 0x0001u, 0x0003u, NULL, resp_cb,
                                    &r) != NULL);
  mb_master_pump(m);
  static const uint8_t want_tx[] = ":000600010003F6\r\n";
  ASSERT_MEM_EQ(want_tx, f.tp.log, sizeof want_tx - 1u);
  ASSERT(mb_master_next_delay(m) < 0);
  mb_master_tx_done(m);
  ASSERT_EQ(1u, r.calls);
  ASSERT_EQ(MB_OK, r.err);
  mb_master_destroy(m);
  PASS();
}
#endif /* MB_CONF_PROTO_ASCII */

SUITE(master_suite) {
#if MB_CONF_PROTO_RTU
  RUN_TEST(master_create_minimal_ok);
  RUN_TEST(master_create_rejects_missing_required_fields);
  RUN_TEST(master_create_validates_rtu_timing_relation);
  RUN_TEST(master_create_rejects_concurrent_on_rtu);
  RUN_TEST(master_create_drop_stale_clamps_queue_len);
  RUN_TEST(master_sizeof_matches_arena_requirement);
  RUN_TEST(master_request_happy_path);
  RUN_TEST(master_drop_stale_prunes_queued);
  RUN_TEST(master_fifo_full_rejects);
  RUN_TEST(master_dedup_prunes_same_fingerprint);
  RUN_TEST(master_cancel_queued_and_inflight);
  RUN_TEST(master_submit_from_callback);
  RUN_TEST(master_write_failure_settles_transport);
  RUN_TEST(master_response_timeout_fires);
  RUN_TEST(master_first_byte_stops_response_timer);
  RUN_TEST(master_per_request_timeout_override);
  RUN_TEST(master_infinite_response_timeout);
  RUN_TEST(master_timeouts_armed_at_dispatch_not_submit);
  RUN_TEST(master_broadcast_settles_at_tx_done);
  RUN_TEST(master_broadcast_waits_for_tx_done_no_timeout);
  RUN_TEST(master_broadcast_write_failure);
  RUN_TEST(master_broadcast_ignores_stray_response);
  RUN_TEST(master_frame_error_kills_inflight_queue_continues);
#endif
#if MB_CONF_PROTO_RTU && MB_CONF_DIAG
  RUN_TEST(master_diag_callbacks_observe_the_wire);
  RUN_TEST(master_diag_detach_stops_events);
#endif
#if MB_CONF_PROTO_RTU
  RUN_TEST(master_check_unit_coded_denial);
  RUN_TEST(master_check_unit_silent_denial);
  RUN_TEST(master_check_addr_receives_touched_range);
  RUN_TEST(master_check_addr_denial);
  RUN_TEST(master_check_runtime_runs_at_dispatch);
  RUN_TEST(master_hooks_detach_with_null);
  RUN_TEST(master_destroy_settles_all_cancelled);
  RUN_TEST(master_reset_settles_transport_and_recovers);
  RUN_TEST(master_reset_retains_hooks);
  RUN_TEST(master_request_wire_formats);
  RUN_TEST(master_exception_response_settles_exception);
  RUN_TEST(master_unit_mismatch_settles_transport);
  RUN_TEST(master_fc_mismatch_settles_transport);
  RUN_TEST(master_bytecount_mismatch_settles_transport);
  RUN_TEST(master_echo_mismatch_settles_transport);
  RUN_TEST(master_unsolicited_frame_silently_discarded);
  RUN_TEST(master_custom_fc_fixed_length_roundtrip);
  RUN_TEST(master_custom_fc_variable_length_uses_hook);
  RUN_TEST(master_custom_fc_rtu_variable_requires_frame_len);
  RUN_TEST(master_custom_fc_fingerprint_drives_dedup);
  RUN_TEST(master_custom_fc_without_hook_dedups_identical);
  RUN_TEST(master_custom_fc_unregister_reverts_framing);
  RUN_TEST(master_custom_fc_registry_full);
  RUN_TEST(master_denied_request_skips_fingerprint_hook);
  RUN_TEST(master_denied_beats_unregistered_fc);
#endif
#if MB_CONF_PROTO_TCP
  RUN_TEST(master_tcp_happy_path);
  RUN_TEST(master_tcp_tid_seeds_and_increments);
  RUN_TEST(master_tcp_unmatched_tid_silently_discarded);
  RUN_TEST(master_tcp_frame_error_kills_inflight);
  RUN_TEST(master_tcp_broadcast_settles_at_tx_done);
  RUN_TEST(master_tcp_mbap_header_disarms_first_byte_timer);
  RUN_TEST(master_tcp_concurrent_dispatches_all);
  RUN_TEST(master_tcp_concurrent_pool_full_rejects);
  RUN_TEST(master_tcp_concurrent_frame_error_clears_pool);
  RUN_TEST(master_tcp_concurrent_broadcast_tx_done);
#endif
#if MB_CONF_PROTO_ASCII
  RUN_TEST(master_ascii_happy_path);
  RUN_TEST(master_ascii_lrc_error_kills_inflight);
  RUN_TEST(master_ascii_broadcast_settles_at_tx_done);
#endif
}

#else
SUITE(master_suite) {}
#endif /* MB_CONF_MASTER */
