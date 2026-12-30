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

/* c-modbus slave API: fully asynchronous handlers, mirroring the master */
#ifndef CMODBUS_SLAVE_H
#define CMODBUS_SLAVE_H

#include "cmodbus/base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The store callback table is defined at the bottom of this file */
typedef struct mb_slave_store mb_slave_store_t;

/* ---- Diagnostics callbacks: the slave receives requests, so the frame
 * callback signature differs from the master side ---- */
typedef struct {
  void (*on_frame)(mb_slave_t* s, uint8_t unit, uint8_t fc, const uint8_t* pdu,
                   size_t pdu_len, void* user);
  /* Pure notification: framing failures have no settlement consequence on
     the slave — dispatched reqs are unaffected (unlike the master, which
     settles all in-flight requests; see master.h) */
  void (*on_frame_error)(mb_slave_t* s, mb_frame_err_t err, const uint8_t* data,
                         size_t len, void* user);
  void (*on_tx)(mb_slave_t* s, const uint8_t* frame, size_t len, void* user);
  void (*on_rx)(mb_slave_t* s, const uint8_t* data, size_t len, void* user);
  void* user;
} mb_slave_diag_cbs_t;

/* ---- opts: mirrors the master; a snapshot consumed only by create ---- */
typedef struct {
  uint32_t struct_size;

  mb_transport_t transport;
  mb_proto_t proto;
  mb_clock_fn clock;
  void* clock_ctx;

  mb_queue_strategy_t
      queue_strategy;       /* same four strategies; CONCURRENT TCP-only */
  uint16_t max_inflight;    /* CONCURRENT limit = response pool slots; a
                               full pool answers the request with exception
                               MB_EXC_SERVER_DEVICE_BUSY (0x06), consistent
                               with dispatch-queue overflow */
  uint16_t queue_len;       /* dispatch queue length; always <=1 under
                               DROP_STALE; unused under CONCURRENT */
  uint8_t write_range_lock; /* serialize overlapping writes to the
                               same unit under concurrency (the njs
                               enableWriteRangeLock equivalent);
                               0 = default (enabled, the njs default).
                               Locked FCs: 5/6/15/16/22/23 — FC 23 locks
                               its write range only */
  uint8_t lock_ranges_max;  /* address ranges tracked per req for the
                               write-range lock; 0 = default 1, which
                               covers every standard FC. Custom FCs declare
                               ranges via mb_slave_custom_fc_t.addr_ranges —
                               a request declaring more ranges than this
                               limit locks the whole unit instead
                               (conservative, never under-locked). Only
                               affects CONCURRENT sizing; reflected in
                               mb_slave_sizeof() */

  /* Protocol-specific parameters, interpreted per proto (see base.h) */
  mb_proto_opts_t u;

  void* memory; /* same arena semantics as the master */
  size_t memory_len;

  const mb_slave_diag_cbs_t* diag;
} mb_slave_opts_t;

size_t mb_slave_sizeof(const mb_slave_opts_t* opts);
void mb_slave_opts_init(mb_slave_opts_t* opts);
/* On failure there are no side effects: *out is not written and a
   caller-provided arena is left untouched. */
mb_err_t mb_slave_create(const mb_slave_opts_t* opts, mb_slave_t** out);
void mb_slave_destroy(
    mb_slave_t* s); /* every pending req dies with the instance; a later
                       reply on a stashed handle returns MB_ERR_INVALID */

void mb_slave_set_diag(mb_slave_t*,
                       const mb_slave_diag_cbs_t*); /* NULL detaches */

/* ---- Event-loop interface: the master's entry points minus tx_done
 * (the slave never originates frames, so it needs no write-completion
 * notification) ---- */
void mb_slave_input(mb_slave_t*, const uint8_t* data, size_t len);
void mb_slave_pump(mb_slave_t*);
/* <0 no timers; else us to next expiry, saturating at INT_MAX us.
   Re-query after every library call */
int mb_slave_next_delay(mb_slave_t*);
/* Call after the transport dropped or reconnected: flush all framing state
   and kill every pending req (undispatched queue items are dropped silently
   — they never reached a handler). Units, hooks and registrations are
   retained. Req death is not notified: the library never kills reqs on its
   own, so the caller knows the moment — drop your outstanding-req
   bookkeeping at your own reset/destroy call sites. A reply on a killed req
   returns MB_ERR_INVALID, never touching a reused slot. */
void mb_slave_reset(mb_slave_t*);

/* ---- Unit routing: the core keeps a compact store table for up to
 * MB_CONF_UNIT_MAX registered units (default 247); one slave hosts multiple
 * units with arbitrary unit ids in 1..247 (no contiguity required) ----
   Unknown unit: a unicast request is answered with exception
   MB_EXC_GATEWAY_PATH_UNAVAILABLE (0x0A) and reported via
   on_exception_reply, matching njs. A broadcast (unit 0) is never
   answered — it is dispatched to the
   handlers of ALL registered units, every FC included (matching njs;
   V1.1b3 §2.5 reserves broadcast for writes by convention, but a uniform
   fan-out removes all FC classification and a broadcast read has no
   wire-visible effect — a handler that cares can spot it via
   mb_slave_req_unit() == 0 and settle cheaply). With no registered units a
   broadcast is a no-op. Dispatch queue overflow -> exception
   MB_EXC_SERVER_DEVICE_BUSY (0x06); drop-stale/deduplicate pruning is
   silent (the request was never dispatched) */
/* Valid unit 1..247 with non-NULL store: registering a new unit id when fewer
   than MB_CONF_UNIT_MAX units are registered returns MB_OK; re-adding an
   already-registered unit id replaces its store (MB_OK, even when full).
   Registering a NEW unit id when already holding MB_CONF_UNIT_MAX distinct
   units fails with MB_ERR_NO_MEMORY and no side effects (capacity knob in
   mb_config.h, default 247, range 1..247). unit outside 1..247 or store ==
   NULL returns MB_ERR_INVALID. There is deliberately no remove_all: loop
   mb_slave_remove_unit(); remove_unit on an unregistered unit is a no-op. */
mb_err_t mb_slave_add_unit(mb_slave_t*, uint8_t unit /*1..247*/,
                           const mb_slave_store_t* store);
void mb_slave_remove_unit(mb_slave_t*, uint8_t unit);

/* Optional access hooks (see base.h for semantics and timing); NULL
   detaches. Broadcast: check_unit/check_addr are called once with unit 0 — a
   denial is not answered but reported via on_access_denied; after passing,
   each registered unit's handler runs check_runtime again with the real
   unit. A silent denial (MB_CHECK_DENY_SILENT) is handled like a broadcast
   denial even for unicast: nothing is sent, on_access_denied reports it. */
void mb_slave_set_check_unit(mb_slave_t*, mb_check_unit_fn, void* ctx);
void mb_slave_set_check_addr(mb_slave_t*, mb_check_addr_fn, void* ctx);
void mb_slave_set_check_runtime(mb_slave_t*, mb_check_runtime_fn, void* ctx);

/* ---- Audit callbacks: semantic events (the njs protocolException /
 * accessAudit / pipelineFault equivalents), independent of the frame-level
 * diag callbacks — security logging vs. debug sniffing have different
 * consumers and lifetimes. All data is borrowed, valid inside the callback
 * only. transaction is the request's MBAP tid (TCP only; 0 on RTU/ASCII),
 * kept for log correlation as in the njs events. ---- */
typedef enum {
  MB_AUDIT_UNIT_DENIED,    /* denied by check_unit */
  MB_AUDIT_ADDR_DENIED,    /* denied by check_addr */
  MB_AUDIT_RUNTIME_DENIED, /* denied by check_runtime */
} mb_audit_denial_t;

typedef struct {
  /* The slave produced an exception reply (core- or handler-originated);
     exc_code is the classification (no separate type enum) */
  void (*on_exception_reply)(mb_slave_t* s, uint8_t unit, uint8_t fc,
                             uint8_t exc_code, const uint8_t* pdu,
                             size_t pdu_len, uint16_t transaction, void* user);
  /* An access hook denied the request; kind says which gate denied it */
  void (*on_access_denied)(mb_slave_t* s, mb_audit_denial_t kind, uint8_t unit,
                           uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                           uint16_t transaction, void* user);
  /* transport->write rejected an encoded response frame */
  void (*on_write_failed)(mb_slave_t* s, uint8_t unit, uint8_t fc,
                          const uint8_t* frame, size_t len, mb_err_t err,
                          uint16_t transaction, void* user);
  void* user;
} mb_slave_audit_cbs_t;

void mb_slave_set_audit(mb_slave_t*,
                        const mb_slave_audit_cbs_t*); /* NULL detaches */

/* ---- req accessors (mb_slave_req_unit returns 0 for a
 * broadcast-dispatched req — the store's ctx identifies the real unit;
 * check_runtime and the write lock still use the real unit) ---- */
uint8_t mb_slave_req_unit(const mb_slave_req_t*);
uint8_t mb_slave_req_fc(const mb_slave_req_t*);
uint16_t mb_slave_req_transaction(const mb_slave_req_t*); /* TCP */
void mb_slave_req_pdu(const mb_slave_req_t*, const uint8_t** pdu, size_t* len);

/* ---- Completion channels (each req must take exactly one, exactly once) ----
   Slots carry a generation counter: reply after abort returns
   MB_ERR_INVALID, never touching a reused slot */
uint8_t* mb_slave_resp_buf(mb_slave_req_t*,
                           size_t* cap); /* zero-copy response slot; cap fits
                                            the largest spec-legal response
                                            to this req (arguments are
                                            validated before dispatch) */
mb_err_t mb_slave_reply(mb_slave_req_t*,
                        size_t len); /* broadcast: frees the slot without TX */
/* broadcast: frees the slot without TX and does not fire
   on_exception_reply (no reply is produced) */
mb_err_t mb_slave_reply_exception(mb_slave_req_t*, uint8_t exc_code);

/* ---- Store callback table: data handlers ----
   Handlers own the req and must later complete it with mb_slave_reply*();
   void return, no synchronous path. A NULL handler: the library replies with
   exception MB_EXC_ILLEGAL_FUNCTION (0x01).
   The library validates PDU shape and quantities per V1.1b3 before
   dispatch — after unit routing, before the handler runs — including the
   quantity ceilings (FC1/2: 1..2000, FC3/4: 1..125, FC15 <= 1968,
   FC16 <= 123, FC23 write <= 121); a violation is answered with exception
   MB_EXC_ILLEGAL_DATA_VALUE (0x03) and reported via on_exception_reply, so
   handlers only ever see spec-legal arguments (matching njs: routing's
   0x0A precedes the shape check's 0x03, which precedes the NULL-handler
   0x01). */
struct mb_slave_store {
  void* ctx;
  void (*read_coils)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                     uint16_t count);
  void (*read_discrete)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                        uint16_t count);
  void (*read_holding)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                       uint16_t count);
  void (*read_input)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                     uint16_t count);
  void (*write_coil)(void* ctx, mb_slave_req_t* req, uint16_t addr, bool on);
  void (*write_reg)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                    uint16_t value);
  /* bits/values are valid only inside the callback; copy to keep them */
  void (*write_multi_coils)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                            const uint8_t* bits, uint16_t count);
  void (*write_multi_regs)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                           const uint16_t* values, uint16_t count);
  /* FC 22: new = (current & and_mask) | (or_mask & ~and_mask) */
  void (*mask_write_reg)(void* ctx, mb_slave_req_t* req, uint16_t addr,
                         uint16_t and_mask, uint16_t or_mask);
  /* FC 23: the write is performed before the read; values are valid only
     inside the callback. A dedicated handler because the njs model-layer
     read+write decomposition cannot work here: a handler owns the req and
     settles it exactly once, so one wire request cannot fan out to two
     handlers */
  void (*readwrite_regs)(void* ctx, mb_slave_req_t* req, uint16_t read_addr,
                         uint16_t read_count, uint16_t write_addr,
                         const uint16_t* values, uint16_t write_count);
  /* FC 8 sub-function 0x0000: echo data on success */
  void (*diag_return_query_data)(void* ctx, mb_slave_req_t* req, uint16_t data);
  /* FC 17: fill resp_buf with the server-id payload (V1.1b3 §6.17).
     Deliberate deviation from njs, which encodes in-library from a
     structured ServerId — under the zero-allocation model the handler owns
     encoding and must apply the njs rules itself: byteCount =
     sidLen + 1 + extraLen must not exceed 251 (else reply_exception 0x04),
     a missing serverId defaults to the unit id, a missing run indicator
     encodes as 0xFF (ON) */
  void (*report_server_id)(void* ctx, mb_slave_req_t* req);
  /* FC 43 MEI 0x0E: encode the object list per V1.1b3 §6.21. The same
     deliberate deviation as FC 17 — njs validates ids, defaults the
     mandatory objects, derives the conformity level and fragments the
     response in-library; here the handler owns it, and
     mb_slave_fc43_encode() below performs exactly those rules
     statelessly */
  void (*read_device_id)(void* ctx, mb_slave_req_t* req, uint8_t read_code,
                         uint8_t object_id);
};

/* Stateless FC 43 (MEI 0x0E) response encoder — the njs slave's in-library
   FC43 machinery as a pure function (see the deviation note on
   read_device_id above). Packs one identification window into buf
   (typically mb_slave_resp_buf) per V1.1b3 §6.21: validates object ids
   (0x00..0xFF, rejecting the reserved band 0x07..0x7F), defaults missing
   mandatory ids 0x00..0x02 to "null", derives the conformity level,
   enforces the read_code stream boundary (BASIC 0x00..0x02 /
   REGULAR 0x00..0x06), the 244-byte per-value cap and the PDU budget,
   fragmenting with moreFollows/nextObjectId (continuation is
   master-driven, so no state is kept).
   ids/values: the complete object table, ids sorted ascending, values as
   NUL-terminated ASCII strings.
   Returns the encoded length (> 0) with *exc == 0 on success; -1 with *exc
   set for mb_slave_reply_exception() on a validation failure (read_code
   outside 1..4, bad object id, overlong value, specific-access miss);
   -1 with *exc == 0 when cap is too small. */
int mb_slave_fc43_encode(uint8_t* buf, size_t cap, uint8_t read_code,
                         uint8_t object_id, const uint8_t* ids,
                         const char* const* values, size_t count, uint8_t* exc);

/* Visitor passed to mb_addr_ranges_fn; reports one touched range */
typedef void (*mb_addr_range_visit_fn)(mb_table_t table, uint16_t start,
                                       uint16_t end, void* user);
/* Reports the ranges a custom-FC request touches so mb_check_addr_fn can
   gate them: call visit once per range (the njs requestAddressRange
   equivalent) */
typedef void (*mb_addr_ranges_fn)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                                  size_t pdu_len, mb_addr_range_visit_fn visit,
                                  void* user);

typedef struct {
  void (*handler)(void* ctx, mb_slave_req_t* req); /* required */
  int req_len;  /* fixed request PDU length (RX framing); -1 = variable */
  int resp_len; /* fixed response PDU length; -1 = variable */
  /* RTU only, when req_len == -1: determine the pending request frame's
     total length (the njs determineFrameLength equivalent). buf starts at
     the unit byte; return >0 = total frame length (unit + PDU + CRC),
     0 = need more bytes, -1 = undeterminable. On RTU a variable-length FC
     without this hook fails registration with MB_ERR_INVALID */
  int (*frame_len)(uint8_t fc, const uint8_t* buf, size_t len, void* user);
  mb_addr_ranges_fn addr_ranges; /* NULL = the FC bypasses check_addr */
  /* Dedup fingerprint for MB_QUEUE_DEDUPLICATE: the hook lets a custom FC
     deduplicate with custom identity logic (e.g. excluding volatile payload
     bytes); NULL = byte-identity dedup via the default hash over
     unit+fc+PDU (matching njs, and the master side). A non-idempotent
     custom FC should carry a sequence discriminator in its payload or
     provide this hook — byte-identical frames otherwise dedup together */
  uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                          size_t pdu_len, void* user);
  void* user;
} mb_slave_custom_fc_t;

/* Slave custom FC registry capacity and error semantics are the same as
   mb_master_register_fc (master.h): at most MB_CONF_CUSTOM_FC_MAX (default
   8, mb_config.h) distinct FCs per instance, full registry rejects a new FC
   with MB_ERR_NO_MEMORY (no side effects), re-registering an existing FC
   updates it. NULL custom/handler, or variable req_len (-1) without
   frame_len on RTU, fails with MB_ERR_INVALID. */
mb_err_t mb_slave_on_custom_fc(mb_slave_t*, uint8_t fc,
                               const mb_slave_custom_fc_t*);
void mb_slave_off_custom_fc(mb_slave_t*, uint8_t fc);
void mb_slave_off_all_custom_fc(mb_slave_t*);

#ifdef __cplusplus
}
#endif

#endif /* CMODBUS_SLAVE_H */
