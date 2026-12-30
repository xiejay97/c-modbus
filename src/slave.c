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

/* Slave core: unit routing, dispatch, response pool, access gates — the
 * protocol-agnostic half of the slave. Wire framing lives behind the
 * protocol-layer vtable (internal/proto.h); the layer is selected at
 * create via a config-guarded switch (never a static table, so
 * --gc-sections can drop unreferenced protocols).
 *
 * Entry-point discipline (base.h core contract 1): user-visible effects —
 * store handlers, diag/audit callbacks, transport->write — happen only
 * from input/pump/reset/destroy plus the user-driven completion channels
 * reply/reply_exception (slave.h: handlers own the req and settle it).
 *
 * Slave vs. master (design sources):
 * - settlement is user-driven: a dispatched req completes exactly once via
 *   mb_slave_reply / mb_slave_reply_exception, or dies at reset/destroy;
 *   the slave owns no request timers (slave.h:77-80)
 * - the dispatch queue holds frame copies, not reqs: a req slot is created
 *   only at dispatch, so queue pruning (drop-stale/deduplicate) is silent
 *   (slave.h:97-100)
 * - a broadcast frame fans out to every registered unit, one req per unit
 *   (slave.h:87-100); the fanout is a bookkeeping pool slot so it survives
 *   asynchronous handlers and pool pressure
 *
 * Settlement hardening (slave.h:157-159): a slot's state is zeroed at
 * settlement and abort marks REQ_ABORTED without freeing, so a reply on a
 * settled/aborted handle fails the state+generation check and returns
 * MB_ERR_INVALID. Tombstoned slots are reclaimed only when the pool is
 * otherwise exhausted, keeping stale handles distinguishable for as long
 * as memory pressure allows.
 *
 * Memory layout: one block (caller arena or a single malloc) carved as
 *   [struct mb_slave][proto state][response pool][queue ring][tx buffer]
 * each section aligned to MBI_MAX_ALIGN (max_align_t); mb_slave_sizeof()
 * computes the same layout so callers can provision exactly.
 */
#include "cmodbus/slave.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "cmodbus/mb_config.h"
#include "internal.h"
#include "internal/proto_ascii.h"
#include "internal/proto_rtu.h"
#include "internal/proto_tcp.h"

/* ---- req slot states ---- */
enum {
  REQ_NONE = 0,       /* free or settled (a freed slot keeps state 0) */
  REQ_DISPATCHED = 1, /* a handler owns the req */
  REQ_LOCKED = 2,     /* write-range pended (concurrent mode, slave.h:46) */
  REQ_FANOUT = 3,     /* broadcast bookkeeping slot (no handler) */
  REQ_ABORTED = 4,    /* tombstone: killed by reset/destroy, await reuse */
};

/* Write-lock ranges live in a per-slot tail after struct mb_slave_req
 * (slave.h:53-62: lock_ranges_max per instance; 0 = default 1, which
 * covers every standard FC — njs _processUnitWrite). A custom FC
 * declaring more ranges than the configured limit locks the whole unit
 * instead — conservative, never under-locked. */
typedef struct {
  /* Ranges are INCLUSIVE (the base.h:165-166 visitor convention); the top
   * of the address space needs no sentinel — locking the whole unit is
   * simply [0, 0xFFFF]. */
  uint16_t start;
  uint16_t end;
} slave_lock_range_t;

struct mb_slave_req {
  mbi_slot_hdr_t hdr; /* must be the first member (internal/pool.h) */
  mb_slave_t* owner;
  const mb_slave_store_t* store; /* NULL on a fanout slot */
  struct mb_slave_req* fan;      /* owning fanout slot (broadcast reqs) */
  uint32_t gen;                  /* dispatch-time copy of hdr.gen */
  uint16_t tid;
  uint16_t pdu_len;
  uint16_t fan_next;    /* FANOUT: next entry index in unit_stores */
  uint16_t fan_pending; /* FANOUT: dispatched-but-unsettled unit reqs */
  uint16_t resp_cap;    /* largest spec-legal response PDU (slave.h:160) */
  uint8_t unit;         /* wire unit; 0 when broadcast-dispatched */
  uint8_t real_unit;    /* the store's unit (== unit for unicast) */
  uint8_t fc;
  uint8_t state; /* REQ_* */
  uint8_t n_ranges;
  uint8_t pad;
  /* Parsed write values for FC 16/23 (borrowed by the handler inside the
   * callback only — slave.h:196-200); kept separate from resp so taking
   * resp_buf inside the callback cannot clobber them. */
  uint16_t values[123];
  uint8_t pdu[MBI_PDU_MAX];
  uint8_t resp[MBI_PDU_MAX];
};

/* Dispatch-queue entry: a frame copy (slave.h:97-100 — not a req, so
 * pruning it is silent). */
typedef struct {
  uint32_t fingerprint; /* dedup key (every queued frame has one) */
  uint16_t tid;
  uint16_t pdu_len;
  uint8_t unit;
  uint8_t fc;
  uint8_t pdu[MBI_PDU_MAX];
} slave_qent_t;

struct mb_slave {
  mb_transport_t transport;
  mb_clock_fn clock;
  void* clock_ctx;
  mb_time_us now; /* last sampled, monotonicity-clamped */

  mb_proto_t proto;
  mb_queue_strategy_t strategy;
  uint8_t arena_provided; /* memory lent by the caller: destroy must not free */
  uint8_t write_lock;     /* write-range lock enabled (slave.h:46-51) */
  uint8_t draining;       /* dispatch-loop reentry guard */
  uint8_t active;         /* non-concurrent: a frame is being processed */

  /* carved from the arena (sizes fixed at create) */
  mbi_proto_t* layer;
  mbi_pool_t pool;
  uint16_t ranges_max; /* write-lock ranges per req slot (slave.h:53-62) */
  uint16_t aborted;    /* tombstoned slots awaiting reclaim */
  slave_qent_t* queue;
  uint16_t queue_cap;
  uint16_t queue_head;
  uint16_t queue_len;
  uint16_t unit_count; /* live entries in unit_ids / unit_stores */
  uint8_t* tx_buf;
  size_t tx_cap;

  /* Compact unit routing table: the first unit_count entries hold the
   * registered unit ids and their stores (any unit ids in 1..247 up to
   * MB_CONF_UNIT_MAX distinct entries). */
  const mb_slave_store_t* unit_stores[MB_CONF_UNIT_MAX];
  uint8_t unit_ids[MB_CONF_UNIT_MAX];

  const mb_slave_diag_cbs_t* diag;
  const mb_slave_audit_cbs_t* audit;
  mb_check_unit_fn check_unit;
  void* check_unit_ctx;
  mb_check_addr_fn check_addr;
  void* check_addr_ctx;
  mb_check_runtime_fn check_runtime;
  void* check_runtime_ctx;

  /* custom FC registry: the framing view is shared read-only with the
   * protocol layer; the parallel array holds the slave-side handlers */
  mbi_fc_frames_t fc_frames;
  struct {
    void (*handler)(void* ctx, mb_slave_req_t* req);
    mb_addr_ranges_fn addr_ranges;
    uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                            size_t pdu_len, void* user);
    int resp_len;
    void* user;
  } fc_handlers[MB_CONF_CUSTOM_FC_MAX];
};

/* ---- Sizing: response pool / queue counts from the queue strategy
 * (slave.h:38-51, base.h:119-130) ---- */
typedef struct {
  uint16_t pool_n;     /* response pool slots */
  uint16_t queue_cap;  /* dispatch queue ring entries (0 for CONCURRENT) */
  uint16_t ranges_max; /* write-lock ranges per req slot */
} slave_sizing_t;

/* Pool slot stride: the fixed req struct plus the write-lock range tail,
 * keeping max_align_t alignment between slots. */
static uint16_t slave_req_stride(uint16_t ranges_max) {
  const size_t a = MBI_MAX_ALIGN;
  const size_t v = sizeof(struct mb_slave_req) +
                   ((size_t)ranges_max * sizeof(slave_lock_range_t));
  return (uint16_t)((v + (a - 1u)) & ~(a - 1u));
}

static int slave_size(const mb_slave_opts_t* o, slave_sizing_t* sz) {
  sz->ranges_max = 0u; /* only CONCURRENT with the lock on tracks ranges */
  switch (o->queue_strategy) {
    case MB_QUEUE_DROP_STALE:
      sz->queue_cap = 1u; /* always <=1 under DROP_STALE (slave.h:44-45) */
      sz->pool_n = 2u;    /* 1 req + 1 broadcast-fanout bookkeeping slot */
      break;
    case MB_QUEUE_FIFO:
    case MB_QUEUE_DEDUPLICATE:
      sz->queue_cap = o->queue_len != 0u ? o->queue_len : 4u;
      sz->pool_n = 2u;
      break;
    case MB_QUEUE_CONCURRENT:
      if (o->proto != MB_PROTO_TCP) {
        return -1; /* CONCURRENT is TCP-only (base.h:119-121) */
      }
      sz->queue_cap = 0u; /* bypass the queue, dispatch immediately */
      sz->pool_n = o->max_inflight != 0u ? o->max_inflight : 16u;
      /* the lock tracks ranges only when enabled (slave.h:46-62): 0 =
       * default 1, covering every standard FC */
      if (o->write_range_lock != 0u) {
        sz->ranges_max = 0u; /* lock disabled: no range storage */
      } else if (o->lock_ranges_max != 0u) {
        sz->ranges_max = o->lock_ranges_max;
      } else {
        sz->ranges_max = 1u; /* default 1 covers every standard FC */
      }
      break;
    default:
      return -1;
  }
  return 0;
}

/* ---- Layout planning (shared by mb_slave_sizeof and create) ---- */
typedef struct {
  slave_sizing_t sz;
  size_t total;
  size_t proto_off;
  size_t pool_off;
  size_t queue_off;
  size_t tx_off;
} slave_layout_t;

static size_t slave_align(size_t v) {
  const size_t a = MBI_MAX_ALIGN;
  return (v + (a - 1u)) & ~(a - 1u);
}

/* 0 = not creatable (unknown/disabled proto or invalid strategy) */
static size_t slave_plan(const mb_slave_opts_t* o, slave_layout_t* lay) {
  if (slave_size(o, &lay->sz) != 0) {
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
      return 0u; /* disabled protocol */
  }
  size_t off = slave_align(sizeof(mb_slave_t));
  lay->proto_off = off;
  off += slave_align(proto_sz);
  lay->pool_off = off;
  off += slave_align((size_t)lay->sz.pool_n *
                     slave_req_stride(lay->sz.ranges_max));
  lay->queue_off = off;
  off += slave_align((size_t)lay->sz.queue_cap * sizeof(slave_qent_t));
  lay->tx_off = off;
  off += slave_align(tx_sz);
  lay->total = off;
  return lay->total;
}

size_t mb_slave_sizeof(const mb_slave_opts_t* opts) {
  if (opts == NULL) {
    return 0u;
  }
  slave_layout_t lay;
  return slave_plan(opts, &lay); /* 0 when not creatable */
}

void mb_slave_opts_init(mb_slave_opts_t* opts) {
  memset(opts, 0, sizeof *opts);
  opts->struct_size = sizeof(*opts);
}

#if MB_CONF_SLAVE
/* ---- Protocol-layer upcalls (the slave is the layer's host) ---- */
static void slave_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                           const uint8_t* pdu, size_t pdu_len);
static void slave_on_frame_error(void* ctx, mb_frame_err_t err,
                                 const uint8_t* data, size_t len);
#endif

mb_err_t mb_slave_create(const mb_slave_opts_t* opts, mb_slave_t** out) {
#if MB_CONF_SLAVE
  if (opts == NULL || out == NULL) {
    return MB_ERR_INVALID;
  }
  if (opts->struct_size != sizeof(mb_slave_opts_t)) {
    return MB_ERR_INVALID; /* ABI guard */
  }
  if (opts->transport.write == NULL || opts->clock == NULL) {
    return MB_ERR_INVALID;
  }
  if (opts->proto == MB_PROTO_RTU && opts->u.rtu.frame_gap_us != 0u &&
      opts->u.rtu.frame_gap_us < opts->u.rtu.inter_char_timeout_us) {
    return MB_ERR_INVALID; /* base.h:96-97: t3.5 must not be below t1.5 */
  }

  slave_layout_t lay;
  if (slave_plan(opts, &lay) == 0u) {
    return MB_ERR_INVALID; /* unknown/disabled proto or bad strategy */
  }

  uint8_t* block = (uint8_t*)opts->memory;
  if (block != NULL) {
    if (opts->memory_len < lay.total) {
      return MB_ERR_NO_MEMORY; /* no side effects (slave.h:64-66) */
    }
  } else {
    block = (uint8_t*)malloc(lay.total);
    if (block == NULL) {
      return MB_ERR_NO_MEMORY;
    }
  }

  memset(block, 0, lay.total);
  mb_slave_t* s = (mb_slave_t*)block;
  s->transport = opts->transport;
  s->clock = opts->clock;
  s->clock_ctx = opts->clock_ctx;
  s->now = 0u;
  s->proto = opts->proto;
  s->strategy = opts->queue_strategy;
  s->arena_provided = (uint8_t)(opts->memory != NULL);
  /* slave.h:46-51: 0 = default = enabled (the njs default) */
  s->write_lock = (uint8_t)(opts->write_range_lock == 0u);
  s->diag = opts->diag;

  /* carve the arena sections */
  s->layer = (mbi_proto_t*)(block + lay.proto_off);
  s->ranges_max = lay.sz.ranges_max;
  mbi_pool_init(&s->pool, block + lay.pool_off,
                slave_req_stride(lay.sz.ranges_max), lay.sz.pool_n);
  s->queue = (slave_qent_t*)(block + lay.queue_off);
  s->queue_cap = lay.sz.queue_cap;
  s->tx_buf = block + lay.tx_off;
  s->tx_cap = lay.total - lay.tx_off;

  /* init the protocol layer (slave is the layer's host) */
  const mbi_proto_host_t host = {
      .ctx = s,
      .on_frame = slave_on_frame,
      .on_frame_error = slave_on_frame_error,
      .on_responded = NULL, /* a slave never originates requests */
  };
  switch (opts->proto) {
#if MB_CONF_PROTO_RTU
    case MB_PROTO_RTU:
      mbi_rtu_init((mbi_proto_rtu_t*)s->layer, &host, MBI_ROLE_SLAVE,
                   &opts->u.rtu, &s->fc_frames);
      break;
#endif
#if MB_CONF_PROTO_TCP
    case MB_PROTO_TCP:
      mbi_tcp_init((mbi_proto_tcp_t*)s->layer, &host);
      break;
#endif
#if MB_CONF_PROTO_ASCII
    case MB_PROTO_ASCII:
      mbi_ascii_init((mbi_proto_ascii_t*)s->layer, &host, &opts->u.ascii);
      break;
#endif
    default:
      break; /* unreachable: slave_plan already rejected */
  }

  *out = s;
  return MB_OK;
#else
  (void)opts;
  if (out != NULL) {
    *out = NULL;
  }
  return MB_ERR_INVALID;
#endif
}

#if MB_CONF_SLAVE

/* ---- Dispatch results ---- */
enum {
  DISP_FAILED = 0,  /* never reached a handler; exception already reported */
  DISP_TAKEN = 1,   /* a handler owns a fresh req slot */
  DISP_NO_SLOT = 2, /* response pool exhausted */
};

static void slave_drain(mb_slave_t* s);
static void call_handler(mb_slave_req_t* req, const mb_slave_store_t* store);

/* ---- Slots ---- */

/* Allocate a req slot; when the free list is empty, first reclaim slots
 * tombstoned by aborts (they are kept out of the free list precisely so
 * that stale handles keep failing the liveness check — see the file-top
 * comment). */
static mb_slave_req_t* slot_alloc(mb_slave_t* s) {
  mb_slave_req_t* req = (mb_slave_req_t*)mbi_pool_alloc(&s->pool);
  if (req == NULL && s->aborted > 0u) {
    for (uint16_t i = 0u; i < s->pool.capacity; i++) {
      mb_slave_req_t* r = (mb_slave_req_t*)mbi_pool_at(&s->pool, i);
      if (r != NULL && r->state == REQ_ABORTED) {
        mbi_pool_free(&s->pool, r); /* bumps the generation */
      }
    }
    s->aborted = 0u;
    req = (mb_slave_req_t*)mbi_pool_alloc(&s->pool);
  }
  return req;
}

/* A req is completable only while a handler owns it (slave.h:157-169). */
static bool req_live(const mb_slave_req_t* req) {
  return req->state == REQ_DISPATCHED && req->gen == req->hdr.gen;
}

/* ---- Wire writes and audit events ---- */

static mb_err_t slave_write(mb_slave_t* s, uint8_t unit, uint8_t fc,
                            const uint8_t* pdu, size_t pdu_len, uint16_t tid) {
  const size_t n = s->layer->vt->encode(s->layer, s->tx_buf, s->tx_cap, unit,
                                        fc, pdu, pdu_len, tid);
  if (n == 0u) {
    return MB_ERR_TRANSPORT; /* cannot happen: tx buffer sized by vt */
  }
#if MB_CONF_DIAG
  if (s->diag != NULL && s->diag->on_tx != NULL) {
    s->diag->on_tx(s, s->tx_buf, n, s->diag->user);
  }
#endif
  const mb_err_t err = s->transport.write(s->transport.ctx, s->tx_buf, n);
  if (err != MB_OK && s->audit != NULL && s->audit->on_write_failed != NULL) {
    /* transport rejected an encoded response frame (slave.h:139-142) */
    s->audit->on_write_failed(s, unit, fc, s->tx_buf, n, err, tid,
                              s->audit->user);
  }
  return err;
}

/* Exception frame TX; the audit event is the caller's job (ordering
 * differs between the njs paths, so each call site pins its own). */
static void slave_exc_tx(mb_slave_t* s, uint8_t unit, uint8_t fc, uint8_t code,
                         uint16_t tid) {
  uint8_t b = code;
  (void)slave_write(s, unit, (uint8_t)(fc | 0x80u), &b, 1u, tid);
}

static void audit_exception(mb_slave_t* s, uint8_t unit, uint8_t fc,
                            uint8_t code, const uint8_t* pdu, size_t pdu_len,
                            uint16_t tid) {
  if (s->audit != NULL && s->audit->on_exception_reply != NULL) {
    s->audit->on_exception_reply(s, unit, fc, code, pdu, pdu_len, tid,
                                 s->audit->user);
  }
}

static void audit_denied(mb_slave_t* s, mb_audit_denial_t kind, uint8_t unit,
                         uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                         uint16_t tid) {
  if (s->audit != NULL && s->audit->on_access_denied != NULL) {
    s->audit->on_access_denied(s, kind, unit, fc, pdu, pdu_len, tid,
                               s->audit->user);
  }
}

/* A core-originated exception classification (routing / PDU validation /
 * queue overflow / unsupported FC): a unicast request is answered, a
 * broadcast never is (slave.h:87-100); the audit event reports either way,
 * matching the njs protocolException emissions. */
static void core_exception(mb_slave_t* s, uint8_t unit, uint8_t fc,
                           uint8_t code, const uint8_t* pdu, size_t pdu_len,
                           uint16_t tid) {
  audit_exception(s, unit, fc, code, pdu, pdu_len, tid);
  if (unit != 0u) {
    slave_exc_tx(s, unit, fc, code, tid);
  }
}

/* ---- Function-code classification ---- */

/* The standard FC set (base.h wire constants) — everything else needs a
 * custom-FC registration to be dispatched */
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

static int fc_index(const mb_slave_t* s, uint8_t fc) {
  for (uint16_t i = 0u; i < s->fc_frames.len; i++) {
    if (s->fc_frames.entries[i].fc == fc) {
      return (int)i;
    }
  }
  return -1;
}

/* Dedup fingerprint at arrival: a registered custom FC's hook wins;
 * hook-less custom FCs and standard FCs dedup on byte identity
 * (unit+fc+PDU default hash — slave.h:286-291, matching njs and the
 * master side). Returns false when the FC is neither standard nor
 * registered — the njs generateRequestFingerprint == NULL path that
 * answers MB_EXC_ILLEGAL_FUNCTION. */
static bool resolve_fingerprint(mb_slave_t* s, uint8_t unit, uint8_t fc,
                                const uint8_t* pdu, size_t pdu_len,
                                uint32_t* out) {
  const int i = fc_index(s, fc);
  if (i >= 0 && s->fc_handlers[i].fingerprint != NULL) {
    *out = s->fc_handlers[i].fingerprint(unit, fc, pdu, pdu_len,
                                         s->fc_handlers[i].user);
    return true;
  }
  if (i >= 0 || is_standard_fc(fc)) {
    *out = mbi_fp32(unit, fc, pdu, pdu_len);
    return true;
  }
  return false;
}

/* ---- check_addr range extraction (slave.h:107-115, base.h:157-168) ----
 * Runs at arrival, before queueing — a malformed PDU too short to carry
 * its address fields bypasses the gate here and is answered with exception
 * 0x03 at dispatch instead. */
static uint8_t check_addr_range(mb_slave_t* s, uint8_t unit, mb_table_t table,
                                uint16_t start, uint32_t count) {
  const uint32_t end =
      start + count - 1u > 0xffffu ? 0xffffu : start + count - 1u;
  return s->check_addr(s->check_addr_ctx, unit, table, start, (uint16_t)end);
}

typedef struct {
  mb_slave_t* s;
  uint8_t unit;
  uint8_t verdict;
} addr_gate_t;

static void addr_gate_visit(mb_table_t table, uint16_t start, uint16_t end,
                            void* user) {
  addr_gate_t* g = (addr_gate_t*)user;
  if (g->verdict == 0u) {
    g->verdict =
        g->s->check_addr(g->s->check_addr_ctx, g->unit, table, start, end);
  }
}

static uint8_t slave_check_addr(mb_slave_t* s, uint8_t unit, uint8_t fc,
                                const uint8_t* pdu, size_t pdu_len) {
  /* the registry takes precedence even over standard FCs (njs
   * runCheckAddress consults the custom descriptor first): a registered
   * FC uses its addr_ranges hook, or bypasses check_addr when the hook
   * is NULL (slave.h:275) */
  const int i = fc_index(s, fc);
  if (i >= 0) {
    if (s->fc_handlers[i].addr_ranges == NULL) {
      return 0u; /* the FC bypasses check_addr (slave.h:275) */
    }
    addr_gate_t g = {.s = s, .unit = unit, .verdict = 0u};
    s->fc_handlers[i].addr_ranges(unit, fc, pdu, pdu_len, addr_gate_visit, &g);
    return g.verdict;
  }
  switch (fc) {
    case MB_FC_READ_COILS:
    case MB_FC_WRITE_MULTI_COILS:
      return pdu_len >= 4u ? check_addr_range(s, unit, MB_TABLE_COILS,
                                              mbi_be16(pdu), mbi_be16(pdu + 2))
                           : 0u;
    case MB_FC_READ_DISCRETE:
      return pdu_len >= 4u ? check_addr_range(s, unit, MB_TABLE_DISCRETE,
                                              mbi_be16(pdu), mbi_be16(pdu + 2))
                           : 0u;
    case MB_FC_READ_HOLDING:
    case MB_FC_WRITE_MULTI_REGS:
      return pdu_len >= 4u ? check_addr_range(s, unit, MB_TABLE_HOLDING_REGS,
                                              mbi_be16(pdu), mbi_be16(pdu + 2))
                           : 0u;
    case MB_FC_READ_INPUT:
      return pdu_len >= 4u ? check_addr_range(s, unit, MB_TABLE_INPUT_REGS,
                                              mbi_be16(pdu), mbi_be16(pdu + 2))
                           : 0u;
    case MB_FC_WRITE_SINGLE_COIL:
      return pdu_len >= 2u
                 ? check_addr_range(s, unit, MB_TABLE_COILS, mbi_be16(pdu), 1u)
                 : 0u;
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_MASK_WRITE_REG:
      return pdu_len >= 2u ? check_addr_range(s, unit, MB_TABLE_HOLDING_REGS,
                                              mbi_be16(pdu), 1u)
                           : 0u;
    case MB_FC_READWRITE_REGS:
      if (pdu_len < 8u) {
        return 0u;
      }
      {
        const uint8_t v = check_addr_range(s, unit, MB_TABLE_HOLDING_REGS,
                                           mbi_be16(pdu), mbi_be16(pdu + 2));
        if (v != 0u) {
          return v;
        }
        return check_addr_range(s, unit, MB_TABLE_HOLDING_REGS,
                                mbi_be16(pdu + 4), mbi_be16(pdu + 6));
      }
    default:
      return 0u; /* FCs without a data-table address bypass check_addr */
  }
}

/* ---- PDU validation (slave.h:176-182: shape and quantities per V1.1b3,
 * answered with MB_EXC_ILLEGAL_DATA_VALUE; njs _handleFC* same order) ----
 * On success *resp_cap receives the largest spec-legal response PDU
 * (slave.h:160-166). */

/* FC 1-4: len == 4, quantity 1..count_max; the response is byteCount +
 * packed bits (reads of coils/discrete) or registers (holding/input). */
static uint8_t validate_read(const uint8_t* pdu, size_t len, uint16_t count_max,
                             int bits, uint16_t* resp_cap) {
  if (len != 4u) {
    return MB_EXC_ILLEGAL_DATA_VALUE;
  }
  const uint16_t count = mbi_be16(pdu + 2);
  if (count < 1u || count > count_max) {
    return MB_EXC_ILLEGAL_DATA_VALUE;
  }
  *resp_cap = bits != 0 ? (uint16_t)(1u + mbi_bits_bytes(count))
                        : (uint16_t)(1u + (2u * count));
  return 0u;
}

/* FC 15/16: byteCount-delimited write; count 1..count_max and the byte
 * count must match the count exactly. */
static uint8_t validate_write_multi(const uint8_t* pdu, size_t len,
                                    uint16_t count_max, int bits) {
  if (len <= 5u || len != 5u + pdu[4]) {
    return MB_EXC_ILLEGAL_DATA_VALUE;
  }
  const uint16_t count = mbi_be16(pdu + 2);
  const uint8_t want_bc =
      bits != 0 ? (uint8_t)mbi_bits_bytes(count) : (uint8_t)(2u * count);
  if (count < 1u || count > count_max || pdu[4] != want_bc) {
    return MB_EXC_ILLEGAL_DATA_VALUE;
  }
  return 0u;
}

/* Fixed-echo writes (FC 5/6/8) and FC 22: exact length, then per-FC
 * value checks. */
static uint8_t validate_echo(const uint8_t* pdu, size_t len, uint8_t fc) {
  switch (fc) {
    case MB_FC_WRITE_SINGLE_COIL: {
      const uint16_t v = len == 4u ? mbi_be16(pdu + 2) : 0xffffu;
      if (v != 0xff00u && v != 0x0000u) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      return 0u;
    }
    case MB_FC_DIAGNOSTICS:
      /* only sub-function 0x0000 (return query data) is supported */
      return len == 4u && mbi_be16(pdu) == 0u ? 0u : MB_EXC_ILLEGAL_DATA_VALUE;
    default: /* MB_FC_WRITE_SINGLE_REG */
      return len == 4u ? 0u : MB_EXC_ILLEGAL_DATA_VALUE;
  }
}

static uint8_t pdu_validate(uint8_t fc, const uint8_t* pdu, size_t len,
                            uint16_t* resp_cap) {
  switch (fc) {
    case MB_FC_READ_COILS:
    case MB_FC_READ_DISCRETE:
      return validate_read(pdu, len, 2000u, 1, resp_cap);
    case MB_FC_READ_HOLDING:
    case MB_FC_READ_INPUT:
      return validate_read(pdu, len, 125u, 0, resp_cap);
    case MB_FC_WRITE_SINGLE_COIL:
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_DIAGNOSTICS:
      *resp_cap = 4u; /* echo */
      return validate_echo(pdu, len, fc);
    case MB_FC_WRITE_MULTI_COILS:
      *resp_cap = 4u; /* addr + count echo */
      return validate_write_multi(pdu, len, 1968u, 1);
    case MB_FC_WRITE_MULTI_REGS:
      *resp_cap = 4u; /* addr + count echo */
      return validate_write_multi(pdu, len, 123u, 0);
    case MB_FC_REPORT_SERVER_ID:
      if (len != 0u) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      /* byteCount + server-id payload; byteCount must stay <= 251
       * (slave.h:214-220) */
      *resp_cap = 252u;
      return 0u;
    case MB_FC_MASK_WRITE_REG:
      if (len != 6u) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      *resp_cap = 6u; /* echo */
      return 0u;
    case MB_FC_READWRITE_REGS: {
      if (len <= 9u || len != 9u + pdu[8]) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      const uint16_t read_count = mbi_be16(pdu + 2);
      const uint16_t write_count = mbi_be16(pdu + 6);
      if (read_count < 1u || read_count > 125u || write_count < 1u ||
          write_count > 121u || pdu[8] != (uint8_t)(2u * write_count)) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      *resp_cap = (uint16_t)(1u + (2u * read_count));
      return 0u;
    }
    case MB_FC_READ_DEVICE_ID:
      if (len != 3u || pdu[0] != 0x0eu || pdu[1] < 1u || pdu[1] > 4u) {
        return MB_EXC_ILLEGAL_DATA_VALUE;
      }
      /* 6-byte header + objects within the PDU budget (V1.1b3 §6.21) */
      *resp_cap = 252u;
      return 0u;
    default:
      return MB_EXC_ILLEGAL_FUNCTION; /* unreachable: gated at arrival */
  }
}

/* NULL handler per FC → exception 0x01 (slave.h:172-174) */
static bool store_handler_missing(const mb_slave_store_t* st, uint8_t fc) {
  switch (fc) {
    case MB_FC_READ_COILS:
      return st->read_coils == NULL;
    case MB_FC_READ_DISCRETE:
      return st->read_discrete == NULL;
    case MB_FC_READ_HOLDING:
      return st->read_holding == NULL;
    case MB_FC_READ_INPUT:
      return st->read_input == NULL;
    case MB_FC_WRITE_SINGLE_COIL:
      return st->write_coil == NULL;
    case MB_FC_WRITE_SINGLE_REG:
      return st->write_reg == NULL;
    case MB_FC_DIAGNOSTICS:
      return st->diag_return_query_data == NULL;
    case MB_FC_WRITE_MULTI_COILS:
      return st->write_multi_coils == NULL;
    case MB_FC_WRITE_MULTI_REGS:
      return st->write_multi_regs == NULL;
    case MB_FC_REPORT_SERVER_ID:
      return st->report_server_id == NULL;
    case MB_FC_MASK_WRITE_REG:
      return st->mask_write_reg == NULL;
    case MB_FC_READWRITE_REGS:
      return st->readwrite_regs == NULL;
    case MB_FC_READ_DEVICE_ID:
      return st->read_device_id == NULL;
    default:
      return false;
  }
}

/* ---- Write-range lock (slave.h:46-51; CONCURRENT mode only — the njs
 * _processUnitWrite / enableWriteRangeLock equivalent) ----
 * Ranges are inclusive. Overlap is checked only against DISPATCHED
 * reqs carrying ranges on the same real unit (the njs inFlight set);
 * LOCKED reqs pend until their conflict settles. */

/* Inclusive end of a count-long write starting at start, clamped to the
 * 16-bit address space (addr + count may nominally overflow; addresses
 * beyond 0xFFFF do not exist, so clamping is exact). */
static uint16_t lock_end(uint16_t start, uint16_t count) {
  const uint32_t end = (uint32_t)start + count - 1u;
  return end > 0xffffu ? 0xffffu : (uint16_t)end;
}

/* The per-slot range tail (right after the fixed struct). */
static slave_lock_range_t* req_ranges(mb_slave_req_t* req) {
  return (slave_lock_range_t*)((uint8_t*)req + sizeof(struct mb_slave_req));
}

static const slave_lock_range_t* req_ranges_c(const mb_slave_req_t* req) {
  return (const slave_lock_range_t*)((const uint8_t*)req +
                                     sizeof(struct mb_slave_req));
}

typedef struct {
  mb_slave_t* s;
  mb_slave_req_t* req;
} lock_collect_t;

static void lock_collect_visit(mb_table_t table, uint16_t start, uint16_t end,
                               void* user) {
  (void)table;
  lock_collect_t* c = (lock_collect_t*)user;
  mb_slave_req_t* req = c->req;
  slave_lock_range_t* ranges = req_ranges(req);
  if (req->n_ranges >= c->s->ranges_max) {
    /* more ranges than configured: lock the whole unit — conservative,
     * never under-locked (slave.h:56-60) */
    req->n_ranges = 1u;
    ranges[0].start = 0u;
    ranges[0].end = 0xffffu; /* the whole unit */
    return;
  }
  uint16_t lo = start;
  uint16_t hi = end;
  if (lo > hi) { /* njs swaps inverted declarations */
    const uint16_t t = lo;
    lo = hi;
    hi = t;
  }
  const uint8_t n = req->n_ranges;
  ranges[n].start = lo;
  ranges[n].end = hi;
  req->n_ranges++;
}

static void compute_write_ranges(mb_slave_t* s, mb_slave_req_t* req) {
  req->n_ranges = 0u;
  const uint8_t* pdu = req->pdu;
  slave_lock_range_t* ranges = req_ranges(req);
  switch (req->fc) {
    case MB_FC_WRITE_SINGLE_COIL:
    case MB_FC_WRITE_SINGLE_REG:
    case MB_FC_MASK_WRITE_REG:
      ranges[0].start = mbi_be16(pdu);
      ranges[0].end = ranges[0].start;
      req->n_ranges = 1u;
      break;
    case MB_FC_WRITE_MULTI_COILS:
    case MB_FC_WRITE_MULTI_REGS:
      ranges[0].start = mbi_be16(pdu);
      ranges[0].end = lock_end(ranges[0].start, mbi_be16(pdu + 2));
      req->n_ranges = 1u;
      break;
    case MB_FC_READWRITE_REGS:
      /* FC 23 locks its write range only (slave.h:50-51) */
      ranges[0].start = mbi_be16(pdu + 4);
      ranges[0].end = lock_end(ranges[0].start, mbi_be16(pdu + 6));
      req->n_ranges = 1u;
      break;
    default: {
      const int i = fc_index(s, req->fc);
      if (i >= 0 && s->fc_handlers[i].addr_ranges != NULL) {
        lock_collect_t c = {.s = s, .req = req};
        s->fc_handlers[i].addr_ranges(req->real_unit, req->fc, pdu,
                                      req->pdu_len, lock_collect_visit, &c);
      }
      break;
    }
  }
}

/* njs rangesOverlap, on inclusive ranges */
static bool ranges_overlap(const mb_slave_req_t* a, const mb_slave_req_t* b) {
  const slave_lock_range_t* ar = req_ranges_c(a);
  const slave_lock_range_t* br = req_ranges_c(b);
  for (uint8_t i = 0u; i < a->n_ranges; i++) {
    for (uint8_t j = 0u; j < b->n_ranges; j++) {
      if (ar[i].start <= br[j].end && br[j].start <= ar[i].end) {
        return true;
      }
    }
  }
  return false;
}

/* true when w conflicts with an in-flight (DISPATCHED) range-carrying req
 * on the same real unit */
static bool write_conflicts(const mb_slave_t* s, const mb_slave_req_t* w) {
  for (uint16_t i = 0u; i < s->pool.capacity; i++) {
    const mb_slave_req_t* o = (const mb_slave_req_t*)mbi_pool_at(&s->pool, i);
    if (o != NULL && o != w && o->state == REQ_DISPATCHED && o->n_ranges > 0u &&
        o->real_unit == w->real_unit && ranges_overlap(o, w)) {
      return true;
    }
  }
  return false;
}

/* Release LOCKED reqs whose conflict has settled (njs _flushPendingWrites:
 * pending are re-checked in order; non-conflicting ones may leapfrog a
 * still-conflicting earlier one). Returns nonzero when anything moved. */
static int promote_locked(mb_slave_t* s) {
  int moved = 0;
  for (uint16_t i = 0u; i < s->pool.capacity; i++) {
    mb_slave_req_t* r = (mb_slave_req_t*)mbi_pool_at(&s->pool, i);
    if (r == NULL || r->state != REQ_LOCKED || write_conflicts(s, r)) {
      continue;
    }
    r->state = REQ_DISPATCHED;
    moved = 1;
    call_handler(r, r->store); /* may settle r synchronously */
  }
  return moved;
}

/* ---- Dispatch ---- */

/* Parse arguments and call the store handler; every handler only ever
 * sees spec-legal arguments (slave.h:176-182). */
static void call_handler(mb_slave_req_t* req, const mb_slave_store_t* store) {
  void* c = store->ctx;
  const uint8_t* pdu = req->pdu;
  switch (req->fc) {
    case MB_FC_READ_COILS:
      store->read_coils(c, req, mbi_be16(pdu), mbi_be16(pdu + 2));
      break;
    case MB_FC_READ_DISCRETE:
      store->read_discrete(c, req, mbi_be16(pdu), mbi_be16(pdu + 2));
      break;
    case MB_FC_READ_HOLDING:
      store->read_holding(c, req, mbi_be16(pdu), mbi_be16(pdu + 2));
      break;
    case MB_FC_READ_INPUT:
      store->read_input(c, req, mbi_be16(pdu), mbi_be16(pdu + 2));
      break;
    case MB_FC_WRITE_SINGLE_COIL:
      store->write_coil(c, req, mbi_be16(pdu), mbi_be16(pdu + 2) == 0xff00u);
      break;
    case MB_FC_WRITE_SINGLE_REG:
      store->write_reg(c, req, mbi_be16(pdu), mbi_be16(pdu + 2));
      break;
    case MB_FC_DIAGNOSTICS:
      store->diag_return_query_data(c, req, mbi_be16(pdu + 2));
      break;
    case MB_FC_WRITE_MULTI_COILS:
      /* packed bits are borrowed, valid inside the callback (slave.h:196) */
      store->write_multi_coils(c, req, mbi_be16(pdu), pdu + 5,
                               mbi_be16(pdu + 2));
      break;
    case MB_FC_WRITE_MULTI_REGS: {
      const uint16_t count = mbi_be16(pdu + 2);
      for (uint16_t i = 0u; i < count; i++) {
        req->values[i] = mbi_be16(pdu + 5 + ((size_t)i * 2u));
      }
      store->write_multi_regs(c, req, mbi_be16(pdu), req->values, count);
      break;
    }
    case MB_FC_REPORT_SERVER_ID:
      store->report_server_id(c, req);
      break;
    case MB_FC_MASK_WRITE_REG:
      store->mask_write_reg(c, req, mbi_be16(pdu), mbi_be16(pdu + 2),
                            mbi_be16(pdu + 4));
      break;
    case MB_FC_READWRITE_REGS: {
      const uint16_t write_count = mbi_be16(pdu + 6);
      for (uint16_t i = 0u; i < write_count; i++) {
        req->values[i] = mbi_be16(pdu + 9 + ((size_t)i * 2u));
      }
      /* the write is performed before the read (slave.h:204-208) */
      store->readwrite_regs(c, req, mbi_be16(pdu), mbi_be16(pdu + 2),
                            mbi_be16(pdu + 4), req->values, write_count);
      break;
    }
    case MB_FC_READ_DEVICE_ID:
      store->read_device_id(c, req, pdu[1], pdu[2]);
      break;
    default: {
      mb_slave_t* s = req->owner;
      const int i = fc_index(s, req->fc);
      if (i >= 0) {
        s->fc_handlers[i].handler(s->fc_handlers[i].user, req);
      }
      break;
    }
  }
}

/* Dispatch a (gated) frame to one unit's store. wire_unit is the frame's
 * unit (0 for broadcast); real_unit identifies the store. fan, when set,
 * is the owning broadcast-fanout slot. */
static int dispatch_unit(mb_slave_t* s, const mb_slave_store_t* store,
                         uint8_t wire_unit, uint8_t real_unit, uint8_t fc,
                         const uint8_t* pdu, size_t pdu_len, uint16_t tid,
                         struct mb_slave_req* fan) {
  const int ci = is_standard_fc(fc) ? -1 : fc_index(s, fc);
  uint16_t resp_cap = 0u;
  if (ci >= 0) {
    resp_cap = s->fc_handlers[ci].resp_len >= 0
                   ? (uint16_t)s->fc_handlers[ci].resp_len
                   : (uint16_t)MBI_PDU_MAX;
  } else {
    /* routing's 0x0A precedes the shape check's 0x03, which precedes the
     * NULL-handler 0x01 (slave.h:176-182) */
    const uint8_t exc = pdu_validate(fc, pdu, pdu_len, &resp_cap);
    if (exc != 0u) {
      core_exception(s, wire_unit, fc, exc, pdu, pdu_len, tid);
      return DISP_FAILED;
    }
    if (store_handler_missing(store, fc)) {
      core_exception(s, wire_unit, fc, MB_EXC_ILLEGAL_FUNCTION, pdu, pdu_len,
                     tid);
      return DISP_FAILED;
    }
  }

  mb_slave_req_t* req = slot_alloc(s);
  if (req == NULL) {
    return DISP_NO_SLOT;
  }
  req->owner = s;
  req->store = store;
  req->fan = fan;
  req->gen = req->hdr.gen;
  req->tid = tid;
  req->pdu_len = (uint16_t)pdu_len;
  req->resp_cap = resp_cap;
  req->unit = wire_unit;
  req->real_unit = real_unit;
  req->fc = fc;
  req->state = REQ_DISPATCHED;
  req->n_ranges = 0u;
  if (pdu_len > 0u) {
    memcpy(req->pdu, pdu, pdu_len);
  }
  if (s->strategy == MB_QUEUE_CONCURRENT && s->write_lock != 0u) {
    compute_write_ranges(s, req);
    if (req->n_ranges > 0u && write_conflicts(s, req)) {
      /* pend until the conflicting in-flight write settles (slave.h:46) */
      req->state = REQ_LOCKED;
      return DISP_TAKEN;
    }
  }
  call_handler(req, store);
  return DISP_TAKEN;
}

/* ---- Broadcast fan-out (slave.h:87-100): one req per registered unit;
 * the fanout slot holds the frame copy and the scan cursor so the fan-out
 * survives asynchronous handlers and pool pressure. ---- */
/* Find the compact-table entry index for a unit id, or -1 when absent. */
static int unit_find_index(const mb_slave_t* s, uint8_t unit) {
  for (uint16_t i = 0u; i < s->unit_count; i++) {
    if (s->unit_ids[i] == unit) {
      return (int)i;
    }
  }
  return -1;
}

/* Store lookup by unit id; unregistered or non-unicast unit ids yield NULL
 * (the caller answers unicast misses with exception 0x0A). */
static inline const mb_slave_store_t* unit_lookup(const mb_slave_t* s,
                                                  uint8_t unit) {
  const int idx = unit_find_index(s, unit);
  return idx >= 0 ? s->unit_stores[idx] : NULL;
}

/* Returns the number of unit reqs dispatched (0 = paused on pool
 * pressure or finished). */
static int fanout_step(mb_slave_t* s, mb_slave_req_t* fan) {
  int dispatched = 0;
  while (fan->fan_next < s->unit_count) {
    const uint16_t idx = fan->fan_next;
    fan->fan_pending++;
    const int r = dispatch_unit(s, s->unit_stores[idx], 0u /* wire unit */,
                                s->unit_ids[idx], fan->fc, fan->pdu,
                                fan->pdu_len, fan->tid, fan);
    if (r == DISP_NO_SLOT) {
      /* pool exhausted: pause the fan-out; the next settlement resumes it
       * from the same entry index (fan_next not advanced) */
      fan->fan_pending--;
      return dispatched;
    }
    fan->fan_next = (uint16_t)(idx + 1u);
    if (r == DISP_FAILED) {
      fan->fan_pending--;
    } else {
      dispatched++;
    }
  }
  return dispatched;
}

/* true when the fan-out has no work left (units to probe or reqs to
 * settle) */
static bool fanout_done(const mb_slave_t* s, const mb_slave_req_t* fan) {
  return fan->fan_next >= s->unit_count && fan->fan_pending == 0u;
}

/* NULL when the fan-out never started (no slot — a broadcast is never
 * answered, so it drops silently) */
static mb_slave_req_t* fanout_begin(mb_slave_t* s, uint8_t fc,
                                    const uint8_t* pdu, size_t pdu_len,
                                    uint16_t tid) {
  mb_slave_req_t* fan = slot_alloc(s);
  if (fan == NULL) {
    return NULL;
  }
  fan->owner = s;
  fan->store = NULL;
  fan->fan = NULL;
  fan->tid = tid;
  fan->pdu_len = (uint16_t)pdu_len;
  fan->unit = 0u;
  fan->real_unit = 0u;
  fan->fc = fc;
  fan->state = REQ_FANOUT;
  fan->fan_next = 0u;
  fan->fan_pending = 0u;
  if (pdu_len > 0u) {
    memcpy(fan->pdu, pdu, pdu_len);
  }
  fanout_step(s, fan);
  return fan;
}

/* Step every live fan-out and free the finished ones. Returns nonzero
 * only when a unit req was dispatched or a fan-out completed — a paused
 * fan-out is not progress (the drain loop relies on this to terminate). */
static int fanout_step_all(mb_slave_t* s) {
  int moved = 0;
  for (uint16_t i = 0u; i < s->pool.capacity; i++) {
    mb_slave_req_t* fan = (mb_slave_req_t*)mbi_pool_at(&s->pool, i);
    if (fan == NULL || fan->state != REQ_FANOUT) {
      continue;
    }
    if (fanout_step(s, fan) > 0) {
      moved = 1;
    }
    if (fanout_done(s, fan)) {
      mbi_pool_free(&s->pool, fan);
      s->active = 0u; /* the broadcast frame is fully processed */
      moved = 1;
    }
  }
  return moved;
}

/* ---- Queue ring ---- */
static void queue_push(mb_slave_t* s, uint16_t tid, uint8_t unit, uint8_t fc,
                       const uint8_t* pdu, size_t pdu_len,
                       uint32_t fingerprint) {
  slave_qent_t* e =
      &s->queue[(uint16_t)(s->queue_head + s->queue_len) % s->queue_cap];
  e->fingerprint = fingerprint;
  e->tid = tid;
  e->pdu_len = (uint16_t)pdu_len;
  e->unit = unit;
  e->fc = fc;
  if (pdu_len > 0u) {
    memcpy(e->pdu, pdu, pdu_len);
  }
  s->queue_len++;
}

static slave_qent_t* queue_pop_head(mb_slave_t* s) {
  slave_qent_t* e = &s->queue[s->queue_head];
  s->queue_head = (uint16_t)(s->queue_head + 1u) % s->queue_cap;
  s->queue_len--;
  return e;
}

/* Pruning per strategy (base.h:122-130): silent — a queued frame was
 * never dispatched, so there is no one to settle (slave.h:97-100). */
static void queue_prune(mb_slave_t* s, uint32_t fingerprint) {
  if (s->strategy == MB_QUEUE_DROP_STALE) {
    s->queue_len = 0u;
    s->queue_head = 0u;
    return;
  }
  if (s->strategy == MB_QUEUE_DEDUPLICATE) {
    uint16_t i = 0u;
    while (i < s->queue_len) {
      const uint16_t idx = (uint16_t)(s->queue_head + i) % s->queue_cap;
      if (s->queue[idx].fingerprint == fingerprint) {
        /* shift the tail over the pruned entry */
        for (uint16_t j = i; j + 1u < s->queue_len; j++) {
          const uint16_t a = (uint16_t)(s->queue_head + j) % s->queue_cap;
          const uint16_t b = (uint16_t)(s->queue_head + j + 1u) % s->queue_cap;
          s->queue[a] = s->queue[b];
        }
        s->queue_len--;
      } else {
        i++;
      }
    }
  }
}

/* ---- Dispatch loop: runs from entry points only; the draining guard
 * keeps a synchronous reply inside a handler from recursing into the next
 * dispatch ---- */
static void slave_drain(mb_slave_t* s) {
  if (s->draining != 0u) {
    return;
  }
  s->draining = 1u;
  for (;;) {
    int moved = fanout_step_all(s);
    if (s->strategy == MB_QUEUE_CONCURRENT) {
      moved |= promote_locked(s);
    }
    if (s->strategy != MB_QUEUE_CONCURRENT && s->active == 0u &&
        s->queue_len > 0u) {
      slave_qent_t* e = queue_pop_head(s);
      s->active = 1u;
      if (e->unit == 0u) {
        if (fanout_begin(s, e->fc, e->pdu, e->pdu_len, e->tid) == NULL) {
          s->active = 0u;
        }
      } else {
        const mb_slave_store_t* store = unit_lookup(s, e->unit);
        if (store == NULL) {
          /* unknown unit: 0x0A (slave.h:87-92) */
          core_exception(s, e->unit, e->fc, MB_EXC_GATEWAY_PATH_UNAVAILABLE,
                         e->pdu, e->pdu_len, e->tid);
          s->active = 0u;
        } else {
          const int r = dispatch_unit(s, store, e->unit, e->unit, e->fc, e->pdu,
                                      e->pdu_len, e->tid, NULL);
          if (r == DISP_NO_SLOT) {
            core_exception(s, e->unit, e->fc, MB_EXC_SERVER_DEVICE_BUSY, e->pdu,
                           e->pdu_len, e->tid);
          }
          if (r != DISP_TAKEN) {
            s->active = 0u;
          }
        }
      }
      moved = 1;
    }
    if (moved == 0) {
      break;
    }
  }
  s->draining = 0u;
}

/* ---- Settlement (slave.h:157-169): the state is zeroed and the
 * generation bumped (by the pool free) so a later reply on the stale
 * handle is inert. ---- */
static void settle_req(mb_slave_t* s, mb_slave_req_t* req) {
  if (req->fan != NULL) {
    req->fan->fan_pending--;
  } else if (s->strategy != MB_QUEUE_CONCURRENT) {
    s->active = 0u; /* a unicast frame is fully processed */
  }
  req->state = REQ_NONE;
  mbi_pool_free(&s->pool, req); /* bumps the slot generation */
  slave_drain(s);
}

#endif /* MB_CONF_SLAVE */

void mb_slave_destroy(mb_slave_t* s) {
#if MB_CONF_SLAVE
  if (s == NULL) {
    return;
  }
  mb_slave_reset(s); /* flush + abort every pending req (slave.h:67-68) */
  if (s->arena_provided == 0u) {
    free(s);
  }
#else
  (void)s;
#endif
}

void mb_slave_set_diag(mb_slave_t* s, const mb_slave_diag_cbs_t* diag) {
#if MB_CONF_SLAVE && MB_CONF_DIAG
  s->diag = diag;
#else
  (void)s;
  (void)diag;
#endif
}

void mb_slave_input(mb_slave_t* s, const uint8_t* data, size_t len) {
#if MB_CONF_SLAVE
  if (data == NULL || len == 0u) {
    return;
  }
  s->now = mbi_clock_sample(s->clock, s->clock_ctx, s->now);
#if MB_CONF_DIAG
  if (s->diag != NULL && s->diag->on_rx != NULL) {
    s->diag->on_rx(s, data, len, s->diag->user);
  }
#endif
  s->layer->vt->decode(s->layer, data, len, s->now);
#else
  (void)s;
  (void)data;
  (void)len;
#endif
}

void mb_slave_pump(mb_slave_t* s) {
#if MB_CONF_SLAVE
  s->now = mbi_clock_sample(s->clock, s->clock_ctx, s->now);
  /* the slave owns no request timers; pump drives protocol timing only
   * (RTU silence deadlines — slave.h:77-80) */
  if (s->layer->vt->expire != NULL) {
    s->layer->vt->expire(s->layer, s->now);
  }
#else
  (void)s;
#endif
}

int mb_slave_next_delay(mb_slave_t* s) {
#if MB_CONF_SLAVE
  s->now = mbi_clock_sample(s->clock, s->clock_ctx, s->now);
  if (s->layer->vt->next_deadline != NULL) {
    const mb_time_us deadline = s->layer->vt->next_deadline(s->layer);
    if (deadline != MBI_DEADLINE_NONE) {
      const mb_time_us diff = deadline > s->now ? deadline - s->now : 0u;
      return diff > (mb_time_us)INT_MAX ? INT_MAX : (int)diff;
    }
  }
  return -1; /* no timers (slave.h:77-79) */
#else
  (void)s;
  return -1;
#endif
}

void mb_slave_reset(mb_slave_t* s) {
#if MB_CONF_SLAVE
  s->now = mbi_clock_sample(s->clock, s->clock_ctx, s->now);
  s->layer->vt->flush(s->layer);
  /* kill every handler-owned req (slave.h:90-97); locked
   * (never-delivered) reqs and queued frames are dropped silently, like
   * the njs queue teardown */
  for (uint16_t i = 0u; i < s->pool.capacity; i++) {
    mb_slave_req_t* r = (mb_slave_req_t*)mbi_pool_at(&s->pool, i);
    if (r == NULL) {
      continue;
    }
    if (r->state == REQ_DISPATCHED) {
      if (r->fan != NULL) {
        r->fan->fan_pending--;
      }
      /* tombstone: later replies fail (slave.h:166-168). No notification —
       * the caller of reset/destroy knows; see slave.h:90-97 */
      r->state = REQ_ABORTED;
      s->aborted++;
    } else if (r->state == REQ_LOCKED || r->state == REQ_FANOUT) {
      mbi_pool_free(&s->pool, r);
    }
  }
  s->queue_len = 0u;
  s->queue_head = 0u;
  s->active = 0u;
#else
  (void)s;
#endif
}

mb_err_t mb_slave_add_unit(mb_slave_t* s, uint8_t unit,
                           const mb_slave_store_t* store) {
#if MB_CONF_SLAVE
  if (store == NULL || unit < 1u || unit > 247u) {
    return MB_ERR_INVALID; /* slave.h: unit 1..247 */
  }
  const int idx = unit_find_index(s, unit);
  if (idx >= 0) {
    /* re-adding an existing unit replaces its store even when full */
    s->unit_stores[idx] = store;
    return MB_OK;
  }
  if (s->unit_count >= (uint16_t)MB_CONF_UNIT_MAX) {
    return MB_ERR_NO_MEMORY; /* registry full of distinct unit ids */
  }
  const uint16_t slot = s->unit_count;
  s->unit_ids[slot] = unit;
  s->unit_stores[slot] = store;
  s->unit_count = (uint16_t)(slot + 1u);
  return MB_OK;
#else
  (void)s;
  (void)unit;
  (void)store;
  return MB_ERR_INVALID;
#endif
}

void mb_slave_remove_unit(mb_slave_t* s, uint8_t unit) {
#if MB_CONF_SLAVE
  const int idx = unit_find_index(s, unit);
  if (idx >= 0) {
    /* swap with the last live entry and shrink the compact table */
    const uint16_t last = (uint16_t)(s->unit_count - 1u);
    s->unit_ids[idx] = s->unit_ids[last];
    s->unit_stores[idx] = s->unit_stores[last];
    s->unit_count = last;
  }
#else
  (void)s;
  (void)unit;
#endif
}

void mb_slave_set_check_unit(mb_slave_t* s, mb_check_unit_fn fn, void* ctx) {
#if MB_CONF_SLAVE
  s->check_unit = fn;
  s->check_unit_ctx = ctx;
#else
  (void)s;
  (void)fn;
  (void)ctx;
#endif
}

void mb_slave_set_check_addr(mb_slave_t* s, mb_check_addr_fn fn, void* ctx) {
#if MB_CONF_SLAVE
  s->check_addr = fn;
  s->check_addr_ctx = ctx;
#else
  (void)s;
  (void)fn;
  (void)ctx;
#endif
}

void mb_slave_set_check_runtime(mb_slave_t* s, mb_check_runtime_fn fn,
                                void* ctx) {
#if MB_CONF_SLAVE
  s->check_runtime = fn;
  s->check_runtime_ctx = ctx;
#else
  (void)s;
  (void)fn;
  (void)ctx;
#endif
}

void mb_slave_set_audit(mb_slave_t* s, const mb_slave_audit_cbs_t* audit) {
#if MB_CONF_SLAVE
  s->audit = audit;
#else
  (void)s;
  (void)audit;
#endif
}

uint8_t mb_slave_req_unit(const mb_slave_req_t* req) {
#if MB_CONF_SLAVE
  return req->unit; /* 0 for a broadcast-dispatched req (slave.h:149-154) */
#else
  (void)req;
  return 0u;
#endif
}

uint8_t mb_slave_req_fc(const mb_slave_req_t* req) {
#if MB_CONF_SLAVE
  return req->fc;
#else
  (void)req;
  return 0u;
#endif
}

uint16_t mb_slave_req_transaction(const mb_slave_req_t* req) {
#if MB_CONF_SLAVE
  return req->tid;
#else
  (void)req;
  return 0u;
#endif
}

void mb_slave_req_pdu(const mb_slave_req_t* req, const uint8_t** pdu,
                      size_t* len) {
#if MB_CONF_SLAVE
  if (pdu != NULL) {
    *pdu = req->pdu_len > 0u ? req->pdu : NULL;
  }
  if (len != NULL) {
    *len = req->pdu_len;
  }
#else
  (void)req;
  if (pdu != NULL) {
    *pdu = NULL;
  }
  if (len != NULL) {
    *len = 0u;
  }
#endif
}

uint8_t* mb_slave_resp_buf(mb_slave_req_t* req, size_t* cap) {
#if MB_CONF_SLAVE
  if (!req_live(req)) {
    if (cap != NULL) {
      *cap = 0u;
    }
    return NULL;
  }
  if (cap != NULL) {
    *cap = req->resp_cap;
  }
  return req->resp;
#else
  (void)req;
  if (cap != NULL) {
    *cap = 0u;
  }
  return NULL;
#endif
}

mb_err_t mb_slave_reply(mb_slave_req_t* req, size_t len) {
#if MB_CONF_SLAVE
  if (!req_live(req)) {
    return MB_ERR_INVALID;
  }
  if (len > req->resp_cap) {
    return MB_ERR_INVALID; /* the req is still owned by the handler */
  }
  mb_slave_t* s = req->owner;

  /* check_runtime gates the successful response (slave.h:107-115,
   * base.h:147-149); it runs with the real unit, also for broadcasts */
  uint8_t verdict = 0u;
  if (s->check_runtime != NULL) {
    verdict = s->check_runtime(s->check_runtime_ctx, req->real_unit, req->fc,
                               req->pdu, req->pdu_len);
  }

  if (verdict == 0u) {
    if (req->unit != 0u) { /* broadcasts never produce a frame */
      (void)slave_write(s, req->unit, req->fc, req->resp, len, req->tid);
    }
  } else {
    /* a coded denial replies the exception, a silent one sends nothing;
     * either is reported (slave.h:107-115) */
    if (verdict != MB_CHECK_DENY_SILENT && req->unit != 0u) {
      slave_exc_tx(s, req->unit, req->fc, verdict, req->tid);
    }
    audit_denied(s, MB_AUDIT_RUNTIME_DENIED, req->real_unit, req->fc, req->pdu,
                 req->pdu_len, req->tid);
  }
  settle_req(s, req);
  return MB_OK;
#else
  (void)req;
  (void)len;
  return MB_ERR_INVALID;
#endif
}

mb_err_t mb_slave_reply_exception(mb_slave_req_t* req, uint8_t exc_code) {
#if MB_CONF_SLAVE
  if (!req_live(req)) {
    return MB_ERR_INVALID;
  }
  mb_slave_t* s = req->owner;
  if (req->unit != 0u) {
    /* slave.h:130-134: the exception reply is reported with the request's
     * PDU context */
    audit_exception(s, req->unit, req->fc, exc_code, req->pdu, req->pdu_len,
                    req->tid);
    slave_exc_tx(s, req->unit, req->fc, exc_code, req->tid);
  }
  /* broadcast: frees the slot without TX and without on_exception_reply
   * (slave.h:165-169) */
  settle_req(s, req);
  return MB_OK;
#else
  (void)req;
  (void)exc_code;
  return MB_ERR_INVALID;
#endif
}

mb_err_t mb_slave_on_custom_fc(mb_slave_t* s, uint8_t fc,
                               const mb_slave_custom_fc_t* custom) {
#if MB_CONF_SLAVE
  if (custom == NULL || custom->handler == NULL) {
    return MB_ERR_INVALID; /* the handler is required (slave.h:267) */
  }
  /* RTU only: a variable-length request without a frame_len hook cannot
   * be framed (slave.h:270-274) */
  if (s->proto == MB_PROTO_RTU && custom->req_len < 0 &&
      custom->frame_len == NULL) {
    return MB_ERR_INVALID;
  }
  uint16_t i = 0u;
  while (i < s->fc_frames.len && s->fc_frames.entries[i].fc != fc) {
    i++;
  }
  if (i == s->fc_frames.len) {
    if (s->fc_frames.len >= MB_CONF_CUSTOM_FC_MAX) {
      return MB_ERR_NO_MEMORY;
    }
    s->fc_frames.len++;
  }
  /* the slave decodes requests: the framing view uses req_len */
  s->fc_frames.entries[i].fc = fc;
  s->fc_frames.entries[i].fixed_pdu_len = custom->req_len;
  s->fc_frames.entries[i].frame_len = custom->frame_len;
  s->fc_frames.entries[i].user = custom->user;
  s->fc_handlers[i].handler = custom->handler;
  s->fc_handlers[i].addr_ranges = custom->addr_ranges;
  s->fc_handlers[i].fingerprint = custom->fingerprint;
  s->fc_handlers[i].resp_len = custom->resp_len;
  s->fc_handlers[i].user = custom->user;
  return MB_OK;
#else
  (void)s;
  (void)fc;
  (void)custom;
  return MB_ERR_INVALID;
#endif
}

void mb_slave_off_custom_fc(mb_slave_t* s, uint8_t fc) {
#if MB_CONF_SLAVE
  for (uint16_t i = 0u; i < s->fc_frames.len; i++) {
    if (s->fc_frames.entries[i].fc == fc) {
      /* swap with the last entry; keep the parallel arrays in sync */
      s->fc_frames.entries[i] = s->fc_frames.entries[s->fc_frames.len - 1u];
      s->fc_handlers[i] = s->fc_handlers[s->fc_frames.len - 1u];
      s->fc_frames.len--;
      return;
    }
  }
#else
  (void)s;
  (void)fc;
#endif
}

void mb_slave_off_all_custom_fc(mb_slave_t* s) {
#if MB_CONF_SLAVE
  s->fc_frames.len = 0u;
#else
  (void)s;
#endif
}

/* The supplied table plus the defaulted mandatory band: value of an id,
 * or NULL when absent. ids are sorted ascending (slave.h:245-246). */
static const char* fc43_value(const uint8_t* ids, const char* const* values,
                              size_t count, unsigned id) {
  for (size_t i = 0u; i < count; i++) {
    if (ids[i] == id) {
      return values[i];
    }
  }
  return id <= 0x02u ? "null" : NULL;
}

/* Read-code validation and start-id normalization (njs _handleFC43_14),
 * plus the supplied-table checks. Returns nonzero with *exc set on a
 * validation failure (for mb_slave_reply_exception). */
static int fc43_validate(uint8_t read_code, uint8_t* object_id,
                         const uint8_t* ids, const char* const* values,
                         size_t count, uint8_t* exc) {
  switch (read_code) {
    case 1: /* BASIC stream: 0x00..0x02 */
    case 2: /* REGULAR stream: 0x00..0x06 */
      if (*object_id > (read_code == 1u ? 0x02u : 0x06u)) {
        *object_id = 0u;
      }
      break;
    case 3: /* EXTENDED stream: 0x00..0x06 + 0x80..0xFF */
      if (*object_id > 0x06u && *object_id < 0x80u) {
        *object_id = 0u;
      }
      break;
    case 4: /* SPECIFIC access */
      if (*object_id > 0x06u && *object_id < 0x80u) {
        *exc = MB_EXC_ILLEGAL_DATA_ADDRESS;
        return 1;
      }
      break;
    default:
      *exc = MB_EXC_ILLEGAL_DATA_VALUE;
      return 1;
  }

  /* reject the reserved band 0x07..0x7F in the supplied table (njs
   * server_device_failure) */
  for (size_t i = 0u; i < count; i++) {
    if (ids[i] >= 0x07u && ids[i] <= 0x7fu) {
      *exc = MB_EXC_SERVER_DEVICE_FAILURE;
      return 1;
    }
  }

  /* SPECIFIC access misses fail with 0x02 (njs data_address_illegal);
   * a stream start id that names no object restarts at 0x00 (njs) */
  if (fc43_value(ids, values, count, *object_id) == NULL) {
    if (read_code == 4u) {
      *exc = MB_EXC_ILLEGAL_DATA_ADDRESS;
      return 1;
    }
    *object_id = 0u;
  }
  return 0;
}

/* Stateless FC 43 (MEI 0x0E) window encoder (slave.h:235-253): a pure
 * function carrying the njs slave's in-library FC43 rules. The object
 * table arrives as sorted-ascending ids + parallel NUL-terminated values;
 * missing mandatory ids 0x00..0x02 default to "null". */
int mb_slave_fc43_encode(uint8_t* buf, size_t cap, uint8_t read_code,
                         uint8_t object_id, const uint8_t* ids,
                         const char* const* values, size_t count,
                         uint8_t* exc) {
  if (exc == NULL) {
    return -1;
  }
  *exc = 0u;
  if (fc43_validate(read_code, &object_id, ids, values, count, exc)) {
    return -1;
  }

  /* conformity derives from the highest present id (defaults included) */
  unsigned max_id = 0x02u;
  for (size_t i = 0u; i < count; i++) {
    if (ids[i] > max_id) {
      max_id = ids[i];
    }
  }
  uint8_t conformity = 0x01u; /* BASIC */
  if (max_id >= 0x80u) {
    conformity = 0x03u; /* EXTENDED */
  } else if (max_id > 0x02u) {
    conformity = 0x02u; /* REGULAR */
  }

  /* the PDU budget: header 6 + objects, at most 252 (253 minus the FC
   * byte, njs totalLength accounting) and never beyond cap */
  if (cap < 6u) {
    return -1; /* *exc == 0: cap too small */
  }
  const size_t budget = cap < 252u ? cap : 252u;

  size_t off = 6u;
  uint8_t n_objs = 0u;
  uint8_t more = 0u;
  uint8_t next = 0u;
  for (unsigned id = object_id; id <= 0xffu; id++) {
    /* stream-category boundaries (V1.1b3 §6.21) */
    if ((read_code == 1u && id > 0x02u) || (read_code == 2u && id > 0x06u) ||
        (read_code == 4u && id != object_id)) {
      break;
    }
    if (id >= 0x07u && id < 0x80u) {
      continue; /* reserved band (the supplied table already rejected it) */
    }
    const char* v = fc43_value(ids, values, count, id);
    if (v == NULL) {
      continue;
    }
    const size_t len = strlen(v);
    /* njs checks the per-value cap for every in-stream object, even past
     * the fragment boundary */
    if (len > 244u) {
      *exc = MB_EXC_SERVER_DEVICE_FAILURE;
      return -1;
    }
    if (more != 0u) {
      continue;
    }
    if (len + 2u > budget - off) {
      more = 0xffu;
      next = (uint8_t)id; /* first unpacked id: the continuation cursor */
      continue;
    }
    buf[off++] = (uint8_t)id;
    buf[off++] = (uint8_t)len;
    for (size_t k = 0u; k < len; k++) {
      buf[off + k] = (uint8_t)v[k]; /* value bytes, no NUL on the wire */
    }
    off += len;
    n_objs++;
  }

  buf[0] = 0x0eu; /* MEI type */
  buf[1] = read_code;
  buf[2] = conformity;
  buf[3] = more;
  buf[4] = next;
  buf[5] = n_objs;
  return (int)off;
}

#if MB_CONF_SLAVE

/* ---- Protocol-layer upcalls ---- */
static void slave_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                           const uint8_t* pdu, size_t pdu_len) {
  mb_slave_t* s = (mb_slave_t*)ctx;

#if MB_CONF_DIAG
  if (s->diag != NULL && s->diag->on_frame != NULL) {
    s->diag->on_frame(s, unit, fc, pdu, pdu_len, s->diag->user);
  }
#endif

  /* Gates run at arrival (base.h:147; njs onFrame): check_unit and
   * check_addr once with the frame's unit (0 for broadcast — slave.h:107) */
  if (s->check_unit != NULL) {
    const uint8_t v = s->check_unit(s->check_unit_ctx, unit);
    if (v != 0u) {
      if (v != MB_CHECK_DENY_SILENT && unit != 0u) {
        slave_exc_tx(s, unit, fc, v, tid);
      }
      audit_denied(s, MB_AUDIT_UNIT_DENIED, unit, fc, pdu, pdu_len, tid);
      return;
    }
  }

  /* unsupported FC (neither standard nor registered): 0x01, before
   * queueing and routing — the njs fingerprint == NULL path */
  uint32_t fingerprint = 0u;
  if (!resolve_fingerprint(s, unit, fc, pdu, pdu_len, &fingerprint)) {
    core_exception(s, unit, fc, MB_EXC_ILLEGAL_FUNCTION, pdu, pdu_len, tid);
    return;
  }

  if (s->check_addr != NULL) {
    const uint8_t v = slave_check_addr(s, unit, fc, pdu, pdu_len);
    if (v != 0u) {
      if (v != MB_CHECK_DENY_SILENT && unit != 0u) {
        slave_exc_tx(s, unit, fc, v, tid);
      }
      audit_denied(s, MB_AUDIT_ADDR_DENIED, unit, fc, pdu, pdu_len, tid);
      return;
    }
  }

  if (s->strategy == MB_QUEUE_CONCURRENT) {
    /* bypass the queue (base.h:129-130): dispatch immediately */
    if (unit == 0u) {
      (void)fanout_begin(s, fc, pdu, pdu_len, tid);
    } else {
      const mb_slave_store_t* store = unit_lookup(s, unit);
      if (store == NULL) {
        core_exception(s, unit, fc, MB_EXC_GATEWAY_PATH_UNAVAILABLE, pdu,
                       pdu_len, tid);
      } else {
        const int r =
            dispatch_unit(s, store, unit, unit, fc, pdu, pdu_len, tid, NULL);
        if (r == DISP_NO_SLOT) {
          /* a full pool answers with exception 0x06 (slave.h:40-43) */
          core_exception(s, unit, fc, MB_EXC_SERVER_DEVICE_BUSY, pdu, pdu_len,
                         tid);
        }
      }
    }
    slave_drain(s);
    return;
  }

  /* non-concurrent: prune (silent), enqueue a frame copy, drain */
  queue_prune(s, fingerprint);
  if (s->queue_len >= s->queue_cap) {
    /* dispatch-queue overflow (slave.h:97-100); a broadcast is never
     * answered, so it is dropped silently like a pruning */
    if (unit != 0u) {
      core_exception(s, unit, fc, MB_EXC_SERVER_DEVICE_BUSY, pdu, pdu_len, tid);
    }
    return;
  }
  queue_push(s, tid, unit, fc, pdu, pdu_len, fingerprint);
  slave_drain(s);
}

static void slave_on_frame_error(void* ctx, mb_frame_err_t err,
                                 const uint8_t* data, size_t len) {
  mb_slave_t* s = (mb_slave_t*)ctx;
  /* pure notification on the slave: dispatched reqs are unaffected
   * (slave.h:19-21) */
#if MB_CONF_DIAG
  if (s->diag != NULL && s->diag->on_frame_error != NULL) {
    s->diag->on_frame_error(s, err, data, len, s->diag->user);
  }
#else
  (void)s;
  (void)err;
  (void)data;
  (void)len;
#endif
}

#endif /* MB_CONF_SLAVE */
