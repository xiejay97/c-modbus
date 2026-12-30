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

/* Master core: queueing, settlement, timers, access gates — the
 * protocol-agnostic half of the master. Wire framing lives behind the
 * protocol-layer vtable (internal/proto.h); the layer is selected here at
 * create via a config-guarded switch (never a static table, so
 * --gc-sections can drop unreferenced protocols).
 *
 * Entry-point discipline (base.h core contract 1): user-visible effects —
 * settlement callbacks, diag callbacks, transport->write — happen only
 * from input/pump/tx_done/reset/destroy. Request APIs and cancel() are
 * pure state mutations: they run the pre-queue access gates (the base.h
 * downcalls), enqueue or mark, and return; dispatch and deferred
 * settlements (DROPPED/DENIED/CANCELLED) run at the next entry point. A
 * request submitted from inside a settlement callback (base.h contract 6)
 * therefore never recurses into another settlement.
 *
 * Memory layout: one block (caller arena or a single malloc) carved as
 *   [struct mb_master][proto state][timer arena][request pool][queue
 *   ring][deferred list][tx buffer]
 * each section aligned to MBI_MAX_ALIGN (max_align_t); mb_master_sizeof()
 * computes the same layout so callers can provision exactly.
 */
#include "cmodbus/master.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cmodbus/mb_config.h"
#include "internal.h"
#include "internal/proto_ascii.h"
#include "internal/proto_rtu.h"
#include "internal/proto_tcp.h"

/* ---- Request slot: one per in-flight or queued request ---- */
enum {
  REQ_QUEUED = 0,
  REQ_INFLIGHT = 1,
  REQ_DEFERRED = 2, /* condemned: settles at the next pump */
};

enum {
  MARK_NONE = 0,
  MARK_DROPPED = 1,   /* pruned by the queue policy (base.h:123-128) */
  MARK_DENIED = 2,    /* an access gate rejected it (base.h:132-149) */
  MARK_CANCELLED = 3, /* mb_master_cancel() */
};

struct mb_master_req {
  mbi_slot_hdr_t hdr; /* must be the first member (internal/pool.h) */
  mb_resp_cb cb;
  void* user;
  uint32_t fingerprint; /* MB_QUEUE_DEDUPLICATE key */
  uint32_t resp_ms;     /* resolved response (first-byte) timeout */
  uint32_t total_ms;    /* resolved total (full-cycle) timeout */
  uint16_t tid;         /* TCP only; phase 2 */
  uint16_t pdu_len;
  uint8_t unit;
  uint8_t fc;
  uint8_t broadcast; /* unit == 0: settles at tx_done (master.h) */
  uint8_t responded; /* first response byte observed */
  uint8_t mark;      /* MARK_* */
  uint8_t deny_code; /* exception code for MARK_DENIED */
  uint8_t state;     /* REQ_* */
  uint8_t pdu[MBI_PDU_MAX];
};

struct mb_master {
  mb_transport_t transport;
  mb_clock_fn clock;
  void* clock_ctx;
  mb_time_us now; /* last sampled, monotonicity-clamped */

  mb_proto_t proto;
  mb_queue_strategy_t strategy;
  uint32_t default_resp_ms;
  uint32_t default_total_ms;
  uint8_t arena_provided; /* memory lent by the caller: destroy must not free */
  uint16_t next_tid;      /* TCP: MBAP transaction id allocator */

  /* carved from the arena (sizes fixed at create) */
  mbi_proto_t* layer;
  mbi_timers_t timers;
  mbi_pool_t pool;
  mb_master_req_t** queue; /* ring buffer */
  uint16_t queue_cap;
  uint16_t queue_head;
  uint16_t queue_len;
  mb_master_req_t** deferred; /* condemned requests, settle at pump */
  uint16_t deferred_len;
  mb_master_req_t* inflight; /* non-concurrent: at most one */
  uint8_t* tx_buf;
  size_t tx_cap;

  const mb_master_diag_cbs_t* diag;
  mb_check_unit_fn check_unit;
  void* check_unit_ctx;
  mb_check_addr_fn check_addr;
  void* check_addr_ctx;
  mb_check_runtime_fn check_runtime;
  void* check_runtime_ctx;

  /* custom FC framing view, shared read-only with the protocol layer */
  mbi_fc_frames_t fc_frames;
  /* parallel to fc_frames.entries: dedup fingerprint hooks */
  struct {
    uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                            size_t pdu_len, void* user);
    void* user;
  } fc_fps[MB_CONF_CUSTOM_FC_MAX];
};

/* ---- Sizing: request pool / queue / timer counts from the queue
 * strategy (base.h:122-130, master.h:53-57) ---- */
typedef struct {
  uint16_t pool_n;    /* request slots: inflight + queued */
  uint16_t queue_cap; /* queue ring entries (0 for CONCURRENT) */
  uint16_t inflight_max;
} master_sizing_t;

static int master_size(const mb_master_opts_t* o, master_sizing_t* sz) {
  switch (o->queue_strategy) {
    case MB_QUEUE_DROP_STALE:
      sz->queue_cap = 1u; /* always <=1 under DROP_STALE (master.h:57) */
      sz->inflight_max = 1u;
      break;
    case MB_QUEUE_FIFO:
    case MB_QUEUE_DEDUPLICATE:
      sz->queue_cap = o->queue_len != 0u ? o->queue_len : 4u;
      sz->inflight_max = 1u;
      break;
    case MB_QUEUE_CONCURRENT:
      if (o->proto != MB_PROTO_TCP) {
        return -1; /* CONCURRENT is TCP-only (base.h:119-121) */
      }
      sz->queue_cap = 0u;
      sz->inflight_max = o->max_inflight != 0u ? o->max_inflight : 16u;
      break;
    default:
      return -1;
  }
  /* condemned (pruned/denied) requests keep their pool slot until the next
   * pump settles them — allow one full queue turnover of headroom; deeper
   * submission bursts are rejected (NULL) per the contract */
  sz->pool_n = (uint16_t)(sz->inflight_max + (2u * sz->queue_cap));
  return 0;
}

/* ---- Layout planning (shared by mb_master_sizeof and create) ---- */
typedef struct {
  master_sizing_t sz;
  size_t total;
  size_t proto_off;
  size_t timers_off;
  size_t pool_off;
  size_t queue_off;
  size_t deferred_off;
  size_t tx_off;
} master_layout_t;

static size_t align_up(size_t v) {
  const size_t a = MBI_MAX_ALIGN;
  return (v + (a - 1u)) & ~(a - 1u);
}

/* 0 = not creatable (unknown/disabled proto or invalid strategy) */
static size_t master_plan(const mb_master_opts_t* o, master_layout_t* lay) {
  if (master_size(o, &lay->sz) != 0) {
    return 0u;
  }
  size_t proto_sz = 0u;
  size_t tx_sz = 0u;
  switch (o->proto) {
#if MB_CONF_PROTO_RTU
    case MB_PROTO_RTU:
      proto_sz = sizeof(mbi_proto_rtu_t);
      tx_sz = MBI_RTU_MAX_FRAME_LEN;
      break;
#endif
#if MB_CONF_PROTO_TCP
    case MB_PROTO_TCP:
      proto_sz = sizeof(mbi_proto_tcp_t);
      tx_sz = MBI_TCP_MAX_FRAME_LEN;
      break;
#endif
#if MB_CONF_PROTO_ASCII
    case MB_PROTO_ASCII:
      proto_sz = sizeof(mbi_proto_ascii_t);
      tx_sz = MBI_ASCII_MAX_FRAME_LEN;
      break;
#endif
    default:
      return 0u; /* disabled or not-yet-landed protocol */
  }
  size_t off = align_up(sizeof(mb_master_t));
  lay->proto_off = off;
  off += align_up(proto_sz);
  lay->timers_off = off;
  off +=
      align_up((size_t)(2u * lay->sz.inflight_max) * sizeof(mbi_timer_entry_t));
  lay->pool_off = off;
  off += align_up((size_t)lay->sz.pool_n * sizeof(struct mb_master_req));
  lay->queue_off = off;
  off += align_up((size_t)lay->sz.queue_cap * sizeof(mb_master_req_t*));
  lay->deferred_off = off;
  off += align_up((size_t)lay->sz.pool_n * sizeof(mb_master_req_t*));
  lay->tx_off = off;
  off += align_up(tx_sz);
  lay->total = off;
  return lay->total;
}

size_t mb_master_sizeof(const mb_master_opts_t* opts) {
  if (opts == NULL) {
    return 0u;
  }
  master_layout_t lay;
  return master_plan(opts, &lay); /* 0 when not creatable */
}

void mb_master_opts_init(mb_master_opts_t* opts) {
  memset(opts, 0, sizeof *opts);
  opts->struct_size = sizeof(*opts);
}

#if MB_CONF_MASTER

/* ---- Protocol-layer upcalls (the master is the layer's host) ---- */
static void master_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                            const uint8_t* pdu, size_t pdu_len);
static void master_on_frame_error(void* ctx, mb_frame_err_t err,
                                  const uint8_t* data, size_t len);
static void master_on_responded(void* ctx, uint16_t tid);

/* ---- Queue ring ---- */
static mb_master_req_t* queue_at(const mb_master_t* m, uint16_t i) {
  return m->queue[(uint16_t)(m->queue_head + i) % m->queue_cap];
}

static void queue_push(mb_master_t* m, mb_master_req_t* req) {
  m->queue[(uint16_t)(m->queue_head + m->queue_len) % m->queue_cap] = req;
  m->queue_len++;
  req->state = REQ_QUEUED;
}

/* Remove the i-th queued request (0-based from the head). */
static void queue_remove(mb_master_t* m, uint16_t i) {
  for (uint16_t j = i; j + 1u < m->queue_len; j++) {
    m->queue[(uint16_t)(m->queue_head + j) % m->queue_cap] =
        queue_at(m, (uint16_t)(j + 1u));
  }
  m->queue_len--;
}

static mb_master_req_t* queue_pop_head(mb_master_t* m) {
  mb_master_req_t* req = m->queue[m->queue_head];
  m->queue_head = (uint16_t)(m->queue_head + 1u) % m->queue_cap;
  m->queue_len--;
  return req;
}

/* ---- Settlement: cancel timers, unlink, free the slot, fire exactly once
 * (base.h core contracts 3 and 5: the handle dies at settlement, so the
 * slot is freed BEFORE the callback — a callback that submits a new
 * request may immediately reuse it) ---- */
static void settle(mb_master_t* m, mb_master_req_t* req, mb_err_t err,
                   const mb_response_t* resp) {
  if (req->state == REQ_INFLIGHT) {
    const uint16_t idx = mbi_pool_index(&m->pool, req);
    (void)mbi_timers_cancel(&m->timers, mbi_timer_id(idx, MBI_TIMER_SLOT_RESP));
    (void)mbi_timers_cancel(&m->timers,
                            mbi_timer_id(idx, MBI_TIMER_SLOT_TOTAL));
    m->inflight = NULL;
  }
  req->state = REQ_QUEUED; /* tombstone the state: any late mark is inert */
  const mb_resp_cb cb = req->cb;
  void* const user = req->user;
  mbi_pool_free(&m->pool, req); /* bumps the slot generation */
  cb(m, req, err, resp, user);
}

/* Settle a request with MB_ERR_DENIED: a coded denial carries the code in
 * resp->exception_code, a silent one (MB_CHECK_DENY_SILENT) settles with
 * resp == NULL (base.h:46-51) */
static void settle_denied(mb_master_t* m, mb_master_req_t* req,
                          uint8_t deny_code) {
  mb_response_t resp;
  mb_response_t* resp_p = NULL;
  if (deny_code != MB_CHECK_DENY_SILENT) {
    resp.unit = req->unit;
    resp.fc = req->fc;
    resp.exception_code = deny_code;
    resp.transaction = 0u;
    resp.pdu = NULL;
    resp.pdu_len = 0u;
    resp_p = &resp;
  }
  settle(m, req, MB_ERR_DENIED, resp_p);
}

/* Settle a condemned (marked) request with its settlement error. */
static void settle_marked(mb_master_t* m, mb_master_req_t* req) {
  switch (req->mark) {
    case MARK_DROPPED:
      settle(m, req, MB_ERR_DROPPED, NULL);
      break;
    case MARK_DENIED:
      settle_denied(m, req, req->deny_code);
      break;
    case MARK_CANCELLED:
      settle(m, req, MB_ERR_CANCELLED, NULL);
      break;
    default: /* MARK_NONE: a deferred request is marked by construction */
      break;
  }
}

static void defer_settle(mb_master_t* m, mb_master_req_t* req, uint8_t mark,
                         uint8_t deny_code) {
  req->mark = mark;
  req->deny_code = deny_code;
  req->state = REQ_DEFERRED;
  m->deferred[m->deferred_len++] = req;
}

/* ---- Access gates (base.h:132-149) ---- */

/* One touched range through the check_addr gate: [start, end] inclusive,
 * clamped to the 16-bit address space. Returns the hook verdict. */
static uint8_t check_addr_range(mb_master_t* m, uint8_t unit, mb_table_t table,
                                uint16_t start, uint32_t count) {
  const uint32_t end =
      start + count - 1u > 0xffffu ? 0xffffu : start + count - 1u;
  return m->check_addr(m->check_addr_ctx, unit, table, start, (uint16_t)end);
}

/* Address ranges a request touches, for check_addr. FC 23 touches two
 * (read range pdu[0..3], write range pdu[4..7]); FCs without a data-table
 * address bypass the gate. Returns the first non-zero verdict, 0 = allow. */
static uint8_t check_addr_ranges(mb_master_t* m, uint8_t unit, uint8_t fc,
                                 const uint8_t* pdu) {
  if (pdu == NULL) {
    return 0u; /* a custom-FC request may carry no PDU at all */
  }
  switch (fc) {
    case MB_FC_READ_COILS:
    case MB_FC_WRITE_MULTI_COILS:
      return check_addr_range(m, unit, MB_TABLE_COILS, mbi_be16(pdu),
                              mbi_be16(pdu + 2));
    case MB_FC_READ_DISCRETE:
      return check_addr_range(m, unit, MB_TABLE_DISCRETE, mbi_be16(pdu),
                              mbi_be16(pdu + 2));
    case MB_FC_READ_HOLDING:
    case MB_FC_WRITE_MULTI_REGS:
      return check_addr_range(m, unit, MB_TABLE_HOLDING_REGS, mbi_be16(pdu),
                              mbi_be16(pdu + 2));
    case MB_FC_READ_INPUT:
      return check_addr_range(m, unit, MB_TABLE_INPUT_REGS, mbi_be16(pdu),
                              mbi_be16(pdu + 2));
    case MB_FC_WRITE_SINGLE_COIL:
      return check_addr_range(m, unit, MB_TABLE_COILS, mbi_be16(pdu), 1u);
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_MASK_WRITE_REG:
      return check_addr_range(m, unit, MB_TABLE_HOLDING_REGS, mbi_be16(pdu),
                              1u);
    case MB_FC_READWRITE_REGS: {
      const uint8_t verdict = check_addr_range(
          m, unit, MB_TABLE_HOLDING_REGS, mbi_be16(pdu), mbi_be16(pdu + 2));
      if (verdict != 0u) {
        return verdict;
      }
      return check_addr_range(m, unit, MB_TABLE_HOLDING_REGS, mbi_be16(pdu + 4),
                              mbi_be16(pdu + 6));
    }
    default:
      return 0u; /* FCs without a data-table address bypass check_addr */
  }
}

/* TCP tid allocator: increments per dispatch, wraps skipping 0 and tids
 * currently on the wire (njs master.ts:779-785) */
static bool tid_in_use(const mb_master_t* m, uint16_t tid) {
  for (uint16_t i = 0u; i < m->pool.capacity; i++) {
    const struct mb_master_req* r =
        (const struct mb_master_req*)mbi_pool_at(&m->pool, i);
    if (r != NULL && r->state == REQ_INFLIGHT && r->tid == tid) {
      return true;
    }
  }
  return false;
}

static uint16_t alloc_tid(mb_master_t* m) {
  for (;;) {
    const uint16_t tid = m->next_tid;
    m->next_tid = (uint16_t)((m->next_tid + 1u) & 0xffffu);
    if (m->next_tid == 0u) {
      m->next_tid = 1u;
    }
    if (tid != 0u && !tid_in_use(m, tid)) {
      return tid;
    }
  }
}

/* ---- Dispatch: pop the queue head and put it on the wire. Runs only
 * from entry points. ---- */
/* ---- Dispatch: put one pending request on the wire. Runs only from
 * entry points. ---- */
static void dispatch_one(mb_master_t* m, mb_master_req_t* req) {
  /* check_runtime runs right before wire I/O (base.h:146-147); a denial
   * settles immediately, like a failed write (dispatch is an entry
   * point — unlike the pre-queue gates, which defer to the next pump) */
  if (m->check_runtime != NULL) {
    const uint8_t verdict = m->check_runtime(m->check_runtime_ctx, req->unit,
                                             req->fc, req->pdu, req->pdu_len);
    if (verdict != 0u) {
      settle_denied(m, req, verdict);
      return;
    }
  }

  if (m->proto == MB_PROTO_TCP) {
    req->tid = alloc_tid(m); /* njs master.ts:779-785 */
  }
  const size_t n =
      m->layer->vt->encode(m->layer, m->tx_buf, m->tx_cap, req->unit, req->fc,
                           req->pdu, req->pdu_len, req->tid);
  if (n == 0u) {
    settle(m, req, MB_ERR_TRANSPORT, NULL); /* cannot happen: sized by vt */
    return;
  }
#if MB_CONF_DIAG
  if (m->diag != NULL && m->diag->on_tx != NULL) {
    m->diag->on_tx(m, m->tx_buf, n, m->diag->user);
  }
#endif
  if (m->transport.write(m->transport.ctx, m->tx_buf, n) != MB_OK) {
    /* a failed write settles with MB_ERR_TRANSPORT (master.h) */
    settle(m, req, MB_ERR_TRANSPORT, NULL);
    return;
  }

  req->state = REQ_INFLIGHT;
  if (m->strategy != MB_QUEUE_CONCURRENT) {
    m->inflight = req;
  }
  /* arm timers at dispatch (master.h:60-64); broadcasts arm none —
   * timeouts are response deadlines and broadcasts await tx_done
   * instead (master.h mb_master_tx_done) */
  const uint16_t idx = mbi_pool_index(&m->pool, req);
  if (req->broadcast == 0u) {
    if (req->resp_ms != MB_TIMEOUT_INFINITE) {
      (void)mbi_timers_add(&m->timers, mbi_timer_id(idx, MBI_TIMER_SLOT_RESP),
                           m->now + ((mb_time_us)req->resp_ms * 1000u));
    }
    if (req->total_ms != MB_TIMEOUT_INFINITE) {
      (void)mbi_timers_add(&m->timers, mbi_timer_id(idx, MBI_TIMER_SLOT_TOTAL),
                           m->now + ((mb_time_us)req->total_ms * 1000u));
    }
  }
}

static void drain(mb_master_t* m) {
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    /* bypass the queue (base.h:129-130): the pool is the pending set */
    for (uint16_t i = 0u; i < m->pool.capacity; i++) {
      mb_master_req_t* req = (mb_master_req_t*)mbi_pool_at(&m->pool, i);
      if (req != NULL && req->state == REQ_QUEUED) {
        dispatch_one(m, req);
      }
    }
    return;
  }
  while (m->inflight == NULL && m->queue_len > 0u) {
    dispatch_one(m, queue_pop_head(m));
  }
}

/* ---- Response validation (njs master.ts validateResponse /
 * validateByteCountResponse / validateEchoResponse; master.h settlement
 * semantics) ---- */
static bool resp_consistent(const mb_master_req_t* req, const uint8_t* pdu,
                            size_t len) {
  switch (req->fc) {
    case MB_FC_READ_COILS:
    case MB_FC_READ_DISCRETE: {
      const uint32_t bc = mbi_bits_bytes(mbi_be16(req->pdu + 2));
      return len == 1u + bc && (bc <= 0xffu ? (uint32_t)pdu[0] : 0u) == bc;
    }
    case MB_FC_READ_HOLDING:
    case MB_FC_READ_INPUT:
    case MB_FC_READWRITE_REGS: {
      /* FC1-4 count at pdu[2..3]; FC 23 read count likewise (its write
       * side is validated at encode time) */
      const uint32_t bc = 2u * mbi_be16(req->pdu + 2);
      return len == 1u + bc && (bc <= 0xffu ? (uint32_t)pdu[0] : 0u) == bc;
    }
    case MB_FC_WRITE_SINGLE_COIL:
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_DIAGNOSTICS:
    case MB_FC_WRITE_MULTI_COILS:
    case MB_FC_WRITE_MULTI_REGS:
      /* addr+value echo (5/6/8) or addr+count echo (15/16), 4 bytes */
      return len == 4u && memcmp(pdu, req->pdu, 4u) == 0;
    case MB_FC_MASK_WRITE_REG:
      return len == 6u && memcmp(pdu, req->pdu, 6u) == 0;
    case MB_FC_REPORT_SERVER_ID:
      return len >= 1u && len == 1u + pdu[0]; /* byteCount wraps the rest */
    case MB_FC_READ_DEVICE_ID:
      /* MEI type + read code echo (njs readDeviceIdentification) */
      return len >= 6u && pdu[0] == 0x0eu && pdu[1] == req->pdu[1];
    default:
      return true; /* custom FCs are checked for unit/fc only (master.h) */
  }
}

/* TCP responses are matched by the MBAP transaction id — a frame with an
 * unmatched id is silently discarded (master.h); RTU/ASCII match the
 * single in-flight request. */
static mb_master_req_t* find_by_frame(mb_master_t* m, uint16_t tid) {
  if (m->proto != MB_PROTO_TCP) {
    return m->inflight; /* RTU/ASCII: the single in-flight request */
  }
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    /* match any in-flight request by tid (master.h settlement) */
    for (uint16_t i = 0u; i < m->pool.capacity; i++) {
      mb_master_req_t* r = (mb_master_req_t*)mbi_pool_at(&m->pool, i);
      if (r != NULL && r->state == REQ_INFLIGHT && r->tid == tid) {
        return r;
      }
    }
    return NULL; /* unmatched tid: silently discarded */
  }
  return m->inflight != NULL && m->inflight->tid == tid ? m->inflight : NULL;
}

static void master_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                            const uint8_t* pdu, size_t pdu_len) {
  mb_master_t* m = (mb_master_t*)ctx;
  mb_master_req_t* req = find_by_frame(m, tid);

  mb_response_t resp;
  resp.unit = unit;
  resp.fc = fc;
  resp.exception_code = 0u;
  resp.transaction = tid;
  resp.pdu = pdu;
  resp.pdu_len = pdu_len;

#if MB_CONF_DIAG
  if (m->diag != NULL && m->diag->on_frame != NULL) {
    m->diag->on_frame(m, &resp, m->diag->user);
  }
#endif

  if (req == NULL || req->broadcast != 0u) {
    /* unmatched/unsolicited frame: silently discarded; broadcasts never
     * await a frame, so a response cannot settle one either (master.h) */
    return;
  }
  if (fc == (req->fc | 0x80u)) {
    if (unit == req->unit && pdu_len == 1u) {
      resp.exception_code = pdu[0];
      settle(m, req, MB_ERR_EXCEPTION, &resp);
    } else {
      settle(m, req, MB_ERR_TRANSPORT, NULL); /* malformed exception frame */
    }
  } else if (unit != req->unit || fc != req->fc ||
             !resp_consistent(req, pdu, pdu_len)) {
    settle(m, req, MB_ERR_TRANSPORT, NULL);
  } else {
    settle(m, req, MB_OK, &resp);
  }
  drain(m); /* the freed in-flight slot releases the next queued request */
}

static void master_on_frame_error(void* ctx, mb_frame_err_t err,
                                  const uint8_t* data, size_t len) {
  mb_master_t* m = (mb_master_t*)ctx;
  /* A framing failure settles ALL in-flight requests with MB_ERR_TRANSPORT;
   * queued requests keep draining (master.h on_frame_error). In TCP
   * CONCURRENT mode this clears the whole pool — the stream's frame
   * boundaries can no longer be trusted. */
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    for (uint16_t i = 0u; i < m->pool.capacity; i++) {
      mb_master_req_t* r = (mb_master_req_t*)mbi_pool_at(&m->pool, i);
      if (r != NULL && r->state == REQ_INFLIGHT) {
        settle(m, r, MB_ERR_TRANSPORT, NULL);
      }
    }
  } else if (m->inflight != NULL) {
    settle(m, m->inflight, MB_ERR_TRANSPORT, NULL);
  }
  drain(m); /* the queue keeps flowing past the casualty */
#if MB_CONF_DIAG
  if (m->diag != NULL && m->diag->on_frame_error != NULL) {
    m->diag->on_frame_error(m, err, data, len, m->diag->user);
  }
#else
  (void)err;
  (void)data;
  (void)len;
#endif
}

static void master_on_responded(void* ctx, uint16_t tid) {
  mb_master_t* m = (mb_master_t*)ctx;
  /* TCP: the MBAP header arrived, PDU pending — the first-byte deadline
   * stops applying to the matching request (master.h:59-64) */
  mb_master_req_t* req = find_by_frame(m, tid);
  if (req != NULL && req->responded == 0u) {
    req->responded = 1u;
    const uint16_t idx = mbi_pool_index(&m->pool, req);
    (void)mbi_timers_cancel(&m->timers, mbi_timer_id(idx, MBI_TIMER_SLOT_RESP));
  }
}

static void master_on_timer(uint32_t id, void* ctx) {
  mb_master_t* m = (mb_master_t*)ctx;
  mb_master_req_t* req;
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    /* the timer id encodes the pool slot (composite id, timer.h) */
    req = (mb_master_req_t*)mbi_pool_at(&m->pool, (uint16_t)mbi_timer_base(id));
    if (req != NULL && req->state != REQ_INFLIGHT) {
      req = NULL; /* settled meanwhile: stale entry */
    }
  } else {
    req = m->inflight;
  }
  if (req == NULL) {
    return; /* stale entry (timers are cancelled at settlement; defensive) */
  }
  if (mbi_timer_slot(id) == MBI_TIMER_SLOT_RESP && req->responded != 0u) {
    return; /* first byte already seen: the response timer is disarmed */
  }
  settle(m, req, MB_ERR_TIMEOUT, NULL);
}

/* The standard FC set (base.h wire constants) — everything else is
 * "custom" and needs registration to frame on RTU */
static bool is_standard_fc(uint8_t fc) {
  switch (fc) {
    case MB_FC_READ_COILS:
    case MB_FC_READ_DISCRETE:
    case MB_FC_READ_HOLDING:
    case MB_FC_READ_INPUT:
    case MB_FC_WRITE_SINGLE_COIL:
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_DIAGNOSTICS:
    case MB_FC_WRITE_MULTI_COILS:
    case MB_FC_WRITE_MULTI_REGS:
    case MB_FC_REPORT_SERVER_ID:
    case MB_FC_MASK_WRITE_REG:
    case MB_FC_READWRITE_REGS:
    case MB_FC_READ_DEVICE_ID:
      return true;
    default:
      return false;
  }
}

/* Fingerprint resolution: a registered custom FC's hook overrides;
 * everything else (standard FCs, hook-less custom FCs) dedups on byte
 * identity of unit+fc+PDU (matching njs generateRequestFingerprint).
 * Returns false when the FC is neither standard nor registered. */
static bool resolve_fingerprint(mb_master_t* m, uint8_t unit, uint8_t fc,
                                const uint8_t* pdu, uint16_t pdu_len,
                                uint32_t* out) {
  for (uint16_t i = 0u; i < m->fc_frames.len; i++) {
    if (m->fc_frames.entries[i].fc == fc) {
      if (m->fc_fps[i].fingerprint != NULL) {
        *out =
            m->fc_fps[i].fingerprint(unit, fc, pdu, pdu_len, m->fc_fps[i].user);
      } else {
        *out = mbi_fp32(unit, fc, pdu, pdu_len);
      }
      return true;
    }
  }
  if (is_standard_fc(fc)) {
    *out = mbi_fp32(unit, fc, pdu, pdu_len);
    return true;
  }
  return false;
}

/* Queue pruning per strategy (base.h:122-130): DROP_STALE condemns every
 * queued request; DEDUPLICATE condemns queued requests with the same
 * fingerprint. FIFO never prunes. */
static void prune_queue(mb_master_t* m, uint32_t fingerprint) {
  if (m->strategy == MB_QUEUE_DROP_STALE) {
    while (m->queue_len > 0u) {
      defer_settle(m, queue_pop_head(m), MARK_DROPPED, 0u);
    }
  } else if (m->strategy == MB_QUEUE_DEDUPLICATE) {
    for (uint16_t i = 0u; i < m->queue_len; i++) {
      if (queue_at(m, i)->fingerprint == fingerprint) {
        mb_master_req_t* stale = queue_at(m, i);
        queue_remove(m, i);
        defer_settle(m, stale, MARK_DROPPED, 0u);
        i--; /* the shift filled position i */
      }
    }
  }
}

/* ---- Submit: shared request-API path. Never fires callbacks — pruning
 * and denials are settled at the next entry point. ---- */
static mb_master_req_t* submit(mb_master_t* m, uint8_t unit, uint8_t fc,
                               const uint8_t* pdu, uint16_t pdu_len,
                               const mb_req_opts_t* ro, mb_resp_cb cb,
                               void* user) {
  if (cb == NULL) {
    return NULL;
  }
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);

  /* check_unit/check_addr run inside the request API (base.h:142-144).
   * Gate order matches njs (checkUnit -> unsupported-FC -> checkAddress):
   * a denial short-circuits everything below — the fingerprint hook is
   * user code and must not run for a request already condemned, and queue
   * pruning is meaningless for a request that never queues. */
  uint8_t deny = 0u;
  uint32_t fingerprint = 0u;
  if (m->check_unit != NULL) {
    deny = m->check_unit(m->check_unit_ctx, unit);
  }
  if (deny == 0u) {
    if (!resolve_fingerprint(m, unit, fc, pdu, pdu_len, &fingerprint)) {
      /* neither standard nor registered: rejected outright (the njs
       * 'Unsupported function code' path) — nothing is queued, nothing
       * settles */
      return NULL;
    }
    if (m->check_addr != NULL) {
      deny = check_addr_ranges(m, unit, fc, pdu);
    }
  }

  /* queue strategies prune BEFORE allocation, so a superseding request is
   * never rejected for lack of the slot it is about to free (base.h:123) */
  if (deny == 0u) {
    prune_queue(m, fingerprint);
  }

  mb_master_req_t* req = (mb_master_req_t*)mbi_pool_alloc(&m->pool);
  if (req == NULL) {
    return NULL; /* pool full: rejected, never settles (master.h) */
  }
  req->cb = cb;
  req->user = user;
  req->fingerprint = fingerprint;
  req->resp_ms = ro != NULL && ro->response_timeout_ms != 0u
                     ? ro->response_timeout_ms
                     : m->default_resp_ms;
  req->total_ms = ro != NULL && ro->total_timeout_ms != 0u
                      ? ro->total_timeout_ms
                      : m->default_total_ms;
  req->tid = 0u;
  req->unit = unit;
  req->fc = fc;
  req->broadcast = (uint8_t)(unit == 0u);
  req->responded = 0u;
  req->mark = MARK_NONE;
  req->deny_code = 0u;
  req->pdu_len = pdu_len;
  if (pdu_len > 0u) {
    memcpy(req->pdu, pdu, pdu_len);
  }

  if (deny != 0u) {
    /* a denied request settles MB_ERR_DENIED at the next pump (base.h) */
    defer_settle(m, req, MARK_DENIED, deny);
    return req;
  }

  if (m->strategy == MB_QUEUE_CONCURRENT) {
    /* bypass the queue (base.h:129-130): the request joins the pool as
     * pending-dispatch; the next entry point puts it on the wire */
    req->state = REQ_QUEUED;
    return req;
  }
  if (m->queue_len >= m->queue_cap) {
    mbi_pool_free(&m->pool, req);
    return NULL; /* queue full: rejected (master.h) */
  }
  queue_push(m, req);
  return req;
}

#endif /* MB_CONF_MASTER */

mb_err_t mb_master_create(const mb_master_opts_t* opts, mb_master_t** out) {
#if MB_CONF_MASTER
  if (opts == NULL || out == NULL) {
    return MB_ERR_INVALID;
  }
  if (opts->struct_size != sizeof(mb_master_opts_t)) {
    return MB_ERR_INVALID; /* ABI guard */
  }
  if (opts->transport.write == NULL || opts->clock == NULL) {
    return MB_ERR_INVALID;
  }
  if (opts->proto == MB_PROTO_RTU && opts->u.rtu.frame_gap_us != 0u &&
      opts->u.rtu.frame_gap_us < opts->u.rtu.inter_char_timeout_us) {
    return MB_ERR_INVALID; /* base.h:96-97: t3.5 must not be below t1.5 */
  }

  master_layout_t lay;
  if (master_plan(opts, &lay) == 0u) {
    return MB_ERR_INVALID; /* unknown/disabled proto or bad strategy */
  }

  uint8_t* block = (uint8_t*)opts->memory;
  if (block != NULL) {
    if (opts->memory_len < lay.total) {
      return MB_ERR_NO_MEMORY; /* no side effects (master.h:90-91) */
    }
  } else {
    block = (uint8_t*)malloc(lay.total);
    if (block == NULL) {
      return MB_ERR_NO_MEMORY;
    }
  }

  memset(block, 0, lay.total);
  mb_master_t* m = (mb_master_t*)block;
  m->transport = opts->transport;
  m->clock = opts->clock;
  m->clock_ctx = opts->clock_ctx;
  m->now = 0u;
  m->proto = opts->proto;
  m->strategy = opts->queue_strategy;
  /* njs three-tier defaults: 1000 ms response / no total cap */
  m->default_resp_ms = opts->default_response_timeout_ms != 0u
                           ? opts->default_response_timeout_ms
                           : 1000u;
  m->default_total_ms = opts->default_total_timeout_ms != 0u
                            ? opts->default_total_timeout_ms
                            : UINT32_MAX;
  m->arena_provided = (uint8_t)(opts->memory != NULL);
  /* TCP: MBAP tid seed; 0 = library default 1 (base.h:91-94) */
  m->next_tid = opts->proto == MB_PROTO_TCP && opts->u.tcp.transaction_id != 0u
                    ? opts->u.tcp.transaction_id
                    : 1u;
  m->diag = opts->diag;

  /* carve the arena sections */
  m->layer = (mbi_proto_t*)(block + lay.proto_off);
  mbi_timers_init(&m->timers, (mbi_timer_entry_t*)(block + lay.timers_off),
                  (uint16_t)(2u * lay.sz.inflight_max));
  mbi_pool_init(&m->pool, block + lay.pool_off, sizeof(struct mb_master_req),
                lay.sz.pool_n);
  m->queue = (mb_master_req_t**)(block + lay.queue_off);
  m->queue_cap = lay.sz.queue_cap;
  m->deferred = (mb_master_req_t**)(block + lay.deferred_off);
  m->tx_buf = block + lay.tx_off;
  m->tx_cap = lay.total - lay.tx_off;

  /* init the protocol layer (master is the layer's host) */
  const mbi_proto_host_t host = {
      .ctx = m,
      .on_frame = master_on_frame,
      .on_frame_error = master_on_frame_error,
      .on_responded = master_on_responded,
  };
  switch (opts->proto) {
#if MB_CONF_PROTO_RTU
    case MB_PROTO_RTU:
      mbi_rtu_init((mbi_proto_rtu_t*)m->layer, &host, MBI_ROLE_MASTER,
                   &opts->u.rtu, &m->fc_frames);
      break;
#endif
#if MB_CONF_PROTO_TCP
    case MB_PROTO_TCP:
      mbi_tcp_init((mbi_proto_tcp_t*)m->layer, &host);
      break;
#endif
#if MB_CONF_PROTO_ASCII
    case MB_PROTO_ASCII:
      mbi_ascii_init((mbi_proto_ascii_t*)m->layer, &host, &opts->u.ascii);
      break;
#endif
    default:
      break; /* unreachable: master_plan already rejected */
  }

  *out = m;
  return MB_OK;
#else
  (void)opts;
  if (out != NULL) {
    *out = NULL;
  }
  return MB_ERR_INVALID;
#endif
}

/* Settle every pending request (destroy: CANCELLED; reset: TRANSPORT). */
#if MB_CONF_MASTER
static void settle_all(mb_master_t* m, mb_err_t err) {
  while (m->deferred_len > 0u) {
    mb_master_req_t* req = m->deferred[0];
    memmove((void*)m->deferred, (const void*)(m->deferred + 1),
            (size_t)(m->deferred_len - 1u) * sizeof *m->deferred);
    m->deferred_len--;
    settle(m, req, err, NULL);
  }
  while (m->queue_len > 0u) {
    settle(m, queue_pop_head(m), err, NULL);
  }
  if (m->inflight != NULL) {
    settle(m, m->inflight, err, NULL);
  }
  mbi_timers_clear(&m->timers);
}
#endif

void mb_master_destroy(mb_master_t* m) {
#if MB_CONF_MASTER
  if (m == NULL) {
    return;
  }
  /* synchronously settles every queued and in-flight request with
   * MB_ERR_CANCELLED — the last callbacks the instance fires (master.h) */
  settle_all(m, MB_ERR_CANCELLED);
  if (m->arena_provided == 0u) {
    free(m);
  }
#else
  (void)m;
#endif
}

void mb_master_set_diag(mb_master_t* m, const mb_master_diag_cbs_t* diag) {
#if MB_CONF_MASTER && MB_CONF_DIAG
  m->diag = diag;
#else
  (void)m;
  (void)diag;
#endif
}

void mb_master_set_check_unit(mb_master_t* m, mb_check_unit_fn fn, void* ctx) {
#if MB_CONF_MASTER
  m->check_unit = fn;
  m->check_unit_ctx = ctx;
#else
  (void)m;
  (void)fn;
  (void)ctx;
#endif
}

void mb_master_set_check_addr(mb_master_t* m, mb_check_addr_fn fn, void* ctx) {
#if MB_CONF_MASTER
  m->check_addr = fn;
  m->check_addr_ctx = ctx;
#else
  (void)m;
  (void)fn;
  (void)ctx;
#endif
}

void mb_master_set_check_runtime(mb_master_t* m, mb_check_runtime_fn fn,
                                 void* ctx) {
#if MB_CONF_MASTER
  m->check_runtime = fn;
  m->check_runtime_ctx = ctx;
#else
  (void)m;
  (void)fn;
  (void)ctx;
#endif
}

void mb_master_input(mb_master_t* m, const uint8_t* data, size_t len) {
#if MB_CONF_MASTER
  if (data == NULL || len == 0u) {
    return;
  }
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);
#if MB_CONF_DIAG
  if (m->diag != NULL && m->diag->on_rx != NULL) {
    m->diag->on_rx(m, data, len, m->diag->user);
  }
#endif
  /* RTU/ASCII: any RX byte marks the single in-flight request responded
   * (the first-byte deadline stops applying, master.h:60-64) */
  if (m->proto != MB_PROTO_TCP && m->inflight != NULL &&
      m->inflight->responded == 0u) {
    m->inflight->responded = 1u;
    const uint16_t idx = mbi_pool_index(&m->pool, m->inflight);
    (void)mbi_timers_cancel(&m->timers, mbi_timer_id(idx, MBI_TIMER_SLOT_RESP));
  }
  m->layer->vt->decode(m->layer, data, len, m->now);
#else
  (void)m;
  (void)data;
  (void)len;
#endif
}

void mb_master_pump(mb_master_t* m) {
#if MB_CONF_MASTER
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);
  /* deferred settlements: denied / pruned / cancelled-queued */
  while (m->deferred_len > 0u) {
    mb_master_req_t* req = m->deferred[0];
    memmove((void*)m->deferred, (const void*)(m->deferred + 1),
            (size_t)(m->deferred_len - 1u) * sizeof *m->deferred);
    m->deferred_len--;
    settle_marked(m, req);
  }
  /* cancelled in-flight */
  if (m->inflight != NULL && m->inflight->mark == MARK_CANCELLED) {
    settle(m, m->inflight, MB_ERR_CANCELLED, NULL);
  }
  /* request timeouts */
  mbi_timers_expire(&m->timers, m->now, master_on_timer, m);
  /* protocol timing (RTU silence): may settle in-flight via frame error */
  if (m->layer->vt->expire != NULL) {
    m->layer->vt->expire(m->layer, m->now);
  }
  /* deferred settlements produced by this pump's expirations (a response
   * callback may have cancelled a queued request, etc.) */
  while (m->deferred_len > 0u) {
    mb_master_req_t* req = m->deferred[0];
    memmove((void*)m->deferred, (const void*)(m->deferred + 1),
            (size_t)(m->deferred_len - 1u) * sizeof *m->deferred);
    m->deferred_len--;
    settle_marked(m, req);
  }
  drain(m);
#else
  (void)m;
#endif
}

int mb_master_next_delay(mb_master_t* m) {
#if MB_CONF_MASTER
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);
  if (m->deferred_len > 0u ||
      (m->inflight != NULL && m->inflight->mark != MARK_NONE)) {
    return 0; /* condemned requests settle at the next pump */
  }
  if (m->inflight == NULL && m->queue_len > 0u) {
    return 0; /* dispatchable work waits on the next entry point */
  }
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    for (uint16_t i = 0u; i < m->pool.capacity; i++) {
      const mb_master_req_t* r =
          (const mb_master_req_t*)mbi_pool_at(&m->pool, i);
      if (r != NULL && r->state == REQ_QUEUED) {
        return 0; /* pending dispatch */
      }
    }
  }
  int d = mbi_timers_next_delay(&m->timers, m->now);
  if (m->layer->vt->next_deadline != NULL) {
    const mb_time_us deadline = m->layer->vt->next_deadline(m->layer);
    if (deadline != MBI_DEADLINE_NONE) {
      const mb_time_us diff = deadline > m->now ? deadline - m->now : 0u;
      const int layer_d = diff > (mb_time_us)INT_MAX ? INT_MAX : (int)diff;
      if (d < 0 || layer_d < d) {
        d = layer_d;
      }
    }
  }
  return d;
#else
  (void)m;
  return -1;
#endif
}

void mb_master_tx_done(mb_master_t* m) {
#if MB_CONF_MASTER
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);
  /* broadcasts never await a frame; they settle MB_OK here (master.h). On
   * a stream transport, tx_done reports all previously accepted writes
   * complete — so in concurrent mode every pending broadcast settles. */
  if (m->strategy == MB_QUEUE_CONCURRENT) {
    for (uint16_t i = 0u; i < m->pool.capacity; i++) {
      mb_master_req_t* r = (mb_master_req_t*)mbi_pool_at(&m->pool, i);
      if (r != NULL && r->state == REQ_INFLIGHT && r->broadcast != 0u) {
        settle(m, r, MB_OK, NULL);
      }
    }
  } else if (m->inflight != NULL && m->inflight->broadcast != 0u) {
    settle(m, m->inflight, MB_OK, NULL);
  }
  drain(m);
#else
  (void)m;
#endif
}

void mb_master_reset(mb_master_t* m) {
#if MB_CONF_MASTER
  m->now = mbi_clock_sample(m->clock, m->clock_ctx, m->now);
  m->layer->vt->flush(m->layer);
  /* flush framing state and settle every pending request with
   * MB_ERR_TRANSPORT; hooks, diag and registrations retained (master.h) */
  settle_all(m, MB_ERR_TRANSPORT);
#else
  (void)m;
#endif
}

/* ---- Request APIs ---- */

#if !MB_CONF_MASTER
/* Master disabled (mb_config.h): request entry points stay complete and
 * linkable, failing synchronously with NULL (no request is queued). */
static mb_master_req_t* submit(mb_master_t* m, uint8_t unit, uint8_t fc,
                               const uint8_t* pdu, uint16_t pdu_len,
                               const mb_req_opts_t* ro, mb_resp_cb cb,
                               void* user) {
  (void)m;
  (void)unit;
  (void)fc;
  (void)pdu;
  (void)pdu_len;
  (void)ro;
  (void)cb;
  (void)user;
  return NULL;
}
#endif

mb_master_req_t* mb_master_read_coils(mb_master_t* m, uint8_t unit,
                                      uint16_t addr, uint16_t count,
                                      const mb_req_opts_t* req_opts,
                                      mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  return submit(m, unit, MB_FC_READ_COILS, pdu, sizeof pdu, req_opts, cb, user);
}

mb_master_req_t* mb_master_read_discrete(mb_master_t* m, uint8_t unit,
                                         uint16_t addr, uint16_t count,
                                         const mb_req_opts_t* req_opts,
                                         mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  return submit(m, unit, MB_FC_READ_DISCRETE, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_read_holding(mb_master_t* m, uint8_t unit,
                                        uint16_t addr, uint16_t count,
                                        const mb_req_opts_t* req_opts,
                                        mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  return submit(m, unit, MB_FC_READ_HOLDING, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_read_input(mb_master_t* m, uint8_t unit,
                                      uint16_t addr, uint16_t count,
                                      const mb_req_opts_t* req_opts,
                                      mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  return submit(m, unit, MB_FC_READ_INPUT, pdu, sizeof pdu, req_opts, cb, user);
}

mb_master_req_t* mb_master_write_single_coil(mb_master_t* m, uint8_t unit,
                                             uint16_t addr, bool on,
                                             const mb_req_opts_t* req_opts,
                                             mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, on ? 0xff00u : 0x0000u); /* V1.1b3 §6.5 */
  return submit(m, unit, MB_FC_WRITE_SINGLE_COIL, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_write_single_reg(mb_master_t* m, uint8_t unit,
                                            uint16_t addr, uint16_t value,
                                            const mb_req_opts_t* req_opts,
                                            mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, value);
  return submit(m, unit, MB_FC_WRITE_SINGLE_REG, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_write_multi_coils(mb_master_t* m, uint8_t unit,
                                             uint16_t addr, const uint8_t* bits,
                                             uint16_t count,
                                             const mb_req_opts_t* req_opts,
                                             mb_resp_cb cb, void* user) {
  const uint16_t bc = mbi_bits_bytes(count);
  if (bits == NULL || 5u + bc > MBI_PDU_MAX) {
    return NULL;
  }
  uint8_t pdu[MBI_PDU_MAX];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  pdu[4] = (uint8_t)bc;
  memcpy(pdu + 5, bits, bc);
  return submit(m, unit, MB_FC_WRITE_MULTI_COILS, pdu, (uint16_t)(5u + bc),
                req_opts, cb, user);
}

mb_master_req_t* mb_master_write_multi_regs(
    mb_master_t* m, uint8_t unit, uint16_t addr, const uint16_t* values,
    uint16_t count, const mb_req_opts_t* req_opts, mb_resp_cb cb, void* user) {
  const uint32_t bc = 2u * count;
  if (values == NULL || 5u + bc > MBI_PDU_MAX) {
    return NULL;
  }
  uint8_t pdu[MBI_PDU_MAX];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, count);
  pdu[4] = (uint8_t)bc;
  for (uint16_t i = 0u; i < count; i++) {
    mbi_put_be16(pdu + 5 + ((size_t)i * 2u), values[i]);
  }
  return submit(m, unit, MB_FC_WRITE_MULTI_REGS, pdu, (uint16_t)(5u + bc),
                req_opts, cb, user);
}

mb_master_req_t* mb_master_mask_write_reg(mb_master_t* m, uint8_t unit,
                                          uint16_t addr, uint16_t and_mask,
                                          uint16_t or_mask,
                                          const mb_req_opts_t* req_opts,
                                          mb_resp_cb cb, void* user) {
  uint8_t pdu[6];
  mbi_put_be16(pdu, addr);
  mbi_put_be16(pdu + 2, and_mask);
  mbi_put_be16(pdu + 4, or_mask);
  return submit(m, unit, MB_FC_MASK_WRITE_REG, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_readwrite_regs(
    mb_master_t* m, uint8_t unit, uint16_t read_addr, uint16_t read_count,
    uint16_t write_addr, const uint16_t* values, uint16_t write_count,
    const mb_req_opts_t* req_opts, mb_resp_cb cb, void* user) {
  const uint32_t bc = 2u * write_count;
  if (values == NULL || 9u + bc > MBI_PDU_MAX) {
    return NULL;
  }
  uint8_t pdu[MBI_PDU_MAX];
  mbi_put_be16(pdu, read_addr);
  mbi_put_be16(pdu + 2, read_count);
  mbi_put_be16(pdu + 4, write_addr);
  mbi_put_be16(pdu + 6, write_count);
  pdu[8] = (uint8_t)bc;
  for (uint16_t i = 0u; i < write_count; i++) {
    mbi_put_be16(pdu + 9 + ((size_t)i * 2u), values[i]);
  }
  return submit(m, unit, MB_FC_READWRITE_REGS, pdu, (uint16_t)(9u + bc),
                req_opts, cb, user);
}

mb_master_req_t* mb_master_diag_return_query_data(mb_master_t* m, uint8_t unit,
                                                  uint16_t data,
                                                  const mb_req_opts_t* req_opts,
                                                  mb_resp_cb cb, void* user) {
  uint8_t pdu[4];
  mbi_put_be16(pdu, 0u); /* sub-function 0x0000: return query data */
  mbi_put_be16(pdu + 2, data);
  return submit(m, unit, MB_FC_DIAGNOSTICS, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_report_server_id(mb_master_t* m, uint8_t unit,
                                            const mb_req_opts_t* req_opts,
                                            mb_resp_cb cb, void* user) {
  return submit(m, unit, MB_FC_REPORT_SERVER_ID, NULL, 0u, req_opts, cb, user);
}

mb_master_req_t* mb_master_read_device_id(mb_master_t* m, uint8_t unit,
                                          uint8_t read_code, uint8_t object_id,
                                          const mb_req_opts_t* req_opts,
                                          mb_resp_cb cb, void* user) {
  uint8_t pdu[3];
  pdu[0] = 0x0eu; /* MEI 0x0E (V1.1b3 §6.21) */
  pdu[1] = read_code;
  pdu[2] = object_id;
  return submit(m, unit, MB_FC_READ_DEVICE_ID, pdu, sizeof pdu, req_opts, cb,
                user);
}

mb_master_req_t* mb_master_custom_fc(mb_master_t* m, uint8_t unit, uint8_t fc,
                                     const uint8_t* pdu, size_t pdu_len,
                                     const mb_req_opts_t* req_opts,
                                     mb_resp_cb cb, void* user) {
  if (pdu_len > MBI_PDU_MAX || (pdu == NULL && pdu_len > 0u)) {
    return NULL;
  }
  return submit(m, unit, fc, pdu, (uint16_t)pdu_len, req_opts, cb, user);
}

void mb_master_cancel(mb_master_t* m, mb_master_req_t* req) {
#if MB_CONF_MASTER
  if (req == NULL) {
    return;
  }
  /* pure state mutation: the settlement fires at the next entry point */
  if (req->state == REQ_QUEUED) {
    if (m->strategy == MB_QUEUE_CONCURRENT) {
      /* concurrent: pending in the pool, not in the ring */
      defer_settle(m, req, MARK_CANCELLED, 0u);
      return;
    }
    for (uint16_t i = 0u; i < m->queue_len; i++) {
      if (queue_at(m, i) == req) {
        queue_remove(m, i);
        defer_settle(m, req, MARK_CANCELLED, 0u);
        return;
      }
    }
  } else {
    req->mark = MARK_CANCELLED; /* INFLIGHT / DEFERRED: settle at pump */
  }
#else
  (void)m;
  (void)req;
#endif
}

mb_err_t mb_master_register_fc(mb_master_t* m, uint8_t fc,
                               const mb_master_custom_fc_t* custom) {
#if MB_CONF_MASTER
  if (custom == NULL) {
    return MB_ERR_INVALID;
  }
  /* RTU only: a variable-length response without a frame_len hook cannot
   * be framed (master.h:244-249) */
  if (m->proto == MB_PROTO_RTU && custom->resp_len < 0 &&
      custom->frame_len == NULL) {
    return MB_ERR_INVALID;
  }
  uint16_t i = 0u;
  while (i < m->fc_frames.len && m->fc_frames.entries[i].fc != fc) {
    i++;
  }
  if (i == m->fc_frames.len) {
    if (m->fc_frames.len >= MB_CONF_CUSTOM_FC_MAX) {
      return MB_ERR_NO_MEMORY;
    }
    m->fc_frames.len++;
  }
  /* the master decodes responses: the framing view uses resp_len */
  m->fc_frames.entries[i].fc = fc;
  m->fc_frames.entries[i].fixed_pdu_len = custom->resp_len;
  m->fc_frames.entries[i].frame_len = custom->frame_len;
  m->fc_frames.entries[i].user = custom->user;
  m->fc_fps[i].fingerprint = custom->fingerprint;
  m->fc_fps[i].user = custom->user;
  return MB_OK;
#else
  (void)m;
  (void)fc;
  (void)custom;
  return MB_ERR_INVALID;
#endif
}

void mb_master_unregister_fc(mb_master_t* m, uint8_t fc) {
#if MB_CONF_MASTER
  for (uint16_t i = 0u; i < m->fc_frames.len; i++) {
    if (m->fc_frames.entries[i].fc == fc) {
      /* swap with the last entry; keep the parallel arrays in sync */
      m->fc_frames.entries[i] = m->fc_frames.entries[m->fc_frames.len - 1u];
      m->fc_fps[i] = m->fc_fps[m->fc_frames.len - 1u];
      m->fc_frames.len--;
      return;
    }
  }
#else
  (void)m;
  (void)fc;
#endif
}

void mb_master_unregister_all_fc(mb_master_t* m) {
#if MB_CONF_MASTER
  m->fc_frames.len = 0u;
#else
  (void)m;
#endif
}
