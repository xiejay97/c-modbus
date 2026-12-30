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

/* c-modbus master API: issue request -> callback -> exactly-once settlement */
#ifndef CMODBUS_MASTER_H
#define CMODBUS_MASTER_H

#include "cmodbus/base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  uint8_t unit, fc;
  uint8_t exception_code; /* valid when err==MB_ERR_EXCEPTION, or
                             err==MB_ERR_DENIED for a coded denial */
  uint16_t transaction;   /* TCP only */
  const uint8_t* pdu;     /* valid only inside the callback */
  size_t pdu_len;
} mb_response_t;

typedef void (*mb_resp_cb)(mb_master_t* m, mb_master_req_t* req, mb_err_t err,
                           const mb_response_t* resp, void* user);

/* ---- Diagnostics callbacks: standalone struct, shareable across instances,
 * attachable/detachable at runtime ---- */
typedef struct {
  void (*on_frame)(mb_master_t* m, const mb_response_t* resp, void* user);
  /* A framing failure (classification in base.h) also settles ALL in-flight
     requests with MB_ERR_TRANSPORT; queued requests are unaffected and keep
     draining. In TCP CONCURRENT mode this clears the whole pool —
     deliberately: a framing failure means the stream's frame boundaries can
     no longer be trusted, so no in-flight exchange on the connection is
     safe to keep. (RTU CRC mismatches never surface here — see base.h — so
     they leave requests to their normal timeouts.) */
  void (*on_frame_error)(mb_master_t* m, mb_frame_err_t err,
                         const uint8_t* data, size_t len, void* user);
  void (*on_tx)(mb_master_t* m, const uint8_t* frame, size_t len, void* user);
  void (*on_rx)(mb_master_t* m, const uint8_t* data, size_t len, void* user);
  void* user;
} mb_master_diag_cbs_t;

/* ---- Core opts: a snapshot consumed only by create; 0/NULL = library
 * default ---- */
typedef struct {
  uint32_t struct_size; /* = sizeof(mb_master_opts_t), ABI guard */

  /* Required */
  mb_transport_t transport;
  mb_proto_t proto;
  mb_clock_fn clock; /* monotonic microsecond clock */
  void* clock_ctx;

  /* Queue and resource pools (0 = library default) */
  mb_queue_strategy_t
      queue_strategy;    /* DROP_STALE default; CONCURRENT TCP-only */
  uint16_t max_inflight; /* CONCURRENT only; other strategies are in-flight=1;
                            matches the 16-bit TCP transaction id space */
  uint16_t queue_len;    /* bounded queue length; always <=1 under DROP_STALE */

  /* Master-level timeout defaults: 0 = built-in default (1000 ms /
     unbounded), mirrors the njs three-tier model.
     response_timeout = first-byte deadline, armed at dispatch: once any
     response byte is observed (TCP: the MBAP header; RTU/ASCII: any RX
     byte) it stops applying and total_timeout covers the remainder.
     total_timeout = full-cycle cap, armed at dispatch. */
  uint32_t default_response_timeout_ms;
  uint32_t default_total_timeout_ms;

  /* Protocol-specific parameters, interpreted per proto (see base.h) */
  mb_proto_opts_t u;

  /* Memory: a single arena block. NULL/0 = the library mallocs; otherwise the
     layout is planned on this block and create fails with MB_ERR_NO_MEMORY if
     it does not fit. Alignment: max_align_t (suitable for any object type).
     destroy does not free caller-provided memory — who lends the block
     reclaims it. */
  void* memory;
  size_t memory_len;

  const mb_master_diag_cbs_t* diag; /* NULL = no diagnostics */
} mb_master_opts_t;

/* Query the required arena size before create (depends only on the pool
   configuration, not on the memory field). With static allocation the caller
   picks the size and create validates it, failing with MB_ERR_NO_MEMORY (no
   side effects); recommended boot-time self-check:
   assert(mb_master_sizeof(&opts) <= sizeof mb_mem) */
size_t mb_master_sizeof(const mb_master_opts_t* opts);
/* Zero + fill defaults; the caller then overwrites the required fields */
void mb_master_opts_init(mb_master_opts_t* opts);
/* On failure there are no side effects: *out is not written and a
   caller-provided arena is left untouched. */
mb_err_t mb_master_create(const mb_master_opts_t* opts, mb_master_t** out);
/* Synchronously settles every queued and in-flight request with
   MB_ERR_CANCELLED — the last callbacks the instance fires; the handle is
   invalid on return (contrast mb_master_reset(), which keeps hooks, diag
   and registrations alive). */
void mb_master_destroy(mb_master_t* m);

/* ---- Runtime-mutable: diagnostics callbacks and access hooks (the njs
 * EventEmitter on/off equivalent) ----
   Timeouts are read-only snapshots taken at create, mirroring njs readonly
   responseTimeout/totalTimeout */
void mb_master_set_diag(mb_master_t*,
                        const mb_master_diag_cbs_t*); /* NULL detaches */
/* Pre-queue gates (see base.h): denial settles the request with
   MB_ERR_DENIED at the next mb_master_pump() — a coded denial carries
   the code in resp->exception_code, a silent denial
   (MB_CHECK_DENY_SILENT) settles with resp == NULL; NULL detaches */
void mb_master_set_check_unit(mb_master_t*, mb_check_unit_fn, void* ctx);
void mb_master_set_check_addr(mb_master_t*, mb_check_addr_fn, void* ctx);
void mb_master_set_check_runtime(mb_master_t*, mb_check_runtime_fn,
                                 void* ctx); /* NULL detaches */

/* ---- Per-request overrides: NULL = follow master defaults ---- */
#define MB_TIMEOUT_INFINITE \
  UINT32_MAX /* disables either timer (the njs Infinity value) */

typedef struct {
  uint32_t response_timeout_ms; /* 0 = follow master default;
                                   MB_TIMEOUT_INFINITE = disabled */
  uint32_t total_timeout_ms;    /* 0 = follow master default;
                                   MB_TIMEOUT_INFINITE = unbounded */
} mb_req_opts_t;

/* ---- Event-loop interface (with reset() and destroy(), the only functions
 * that fire callbacks) ---- */
void mb_master_input(mb_master_t*, const uint8_t* data, size_t len);
void mb_master_pump(mb_master_t*); /* advance timers, settle expired requests */
int mb_master_next_delay(
    mb_master_t*); /* <0 no timers; else us to next expiry, saturating at
                      INT_MAX us (re-querying makes the clamp harmless).
                      Re-query after every library call — timers change only
                      then */
void mb_master_tx_done(
    mb_master_t*); /* write-completion notification from the transport —
                      MANDATORY: every accepted write must eventually be
                      reported (a transport without a completion signal
                      calls it right after write() returns MB_OK). A
                      broadcast request settles here with MB_OK — its only
                      settlement path (a failed transport->write settles it
                      with MB_ERR_TRANSPORT instead): timeouts are response
                      deadlines and do not apply to transmission. A
                      broadcast whose tx_done never comes stays pending;
                      mb_master_reset() recovers such a wedged instance.
                      Holding the broadcast until tx_done also enforces the
                      RTU bus turnaround (the next request is not dispatched
                      while the previous frame is still leaving the wire) */
/* Call after the transport dropped or reconnected: flush all framing state
   (RTU sliding window, ASCII half-frame, TCP partial MBAP) and settle every
   pending request — queued and in-flight — with MB_ERR_TRANSPORT. Hooks,
   diag and custom FC registrations are retained. The library never
   resubmits on its own: whether a request is safe to retry after a
   transport failure is application knowledge (a write may already have
   executed), so retransmission queues belong to the caller. */
void mb_master_reset(mb_master_t*);

/* ---- Request APIs (req_opts always after protocol args, before cb; NULL =
 * all defaults) ----
   Returns the request handle; NULL = rejected (queue full / concurrency pool
   full).

   Settlement (matching njs): TCP responses are matched by the MBAP
   transaction id — a frame with an unmatched id is silently discarded and
   the request runs into its timeouts; RTU/ASCII match the single in-flight
   request. On a matched frame: fc == (request fc | 0x80) settles
   MB_ERR_EXCEPTION (resp->exception_code); a unit/fc mismatch, or a
   payload failing the library's consistency checks (byte-count/length for
   the read FCs, echo for FC 5/6/15/16/22; custom FCs are checked for
   unit/fc only), settles MB_ERR_TRANSPORT; a fully consistent frame
   settles MB_OK with the raw PDU in resp. Broadcast (unit 0) requests
   never await a frame — they settle at mb_master_tx_done().

   Arguments are not range-validated beyond the C type widths (matching
   njs — unit/addr/count are encoded as given); cb must be non-NULL. */
mb_master_req_t* mb_master_read_coils(mb_master_t*, uint8_t unit, uint16_t addr,
                                      uint16_t count,
                                      const mb_req_opts_t* req_opts,
                                      mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_read_discrete(mb_master_t*, uint8_t unit,
                                         uint16_t addr, uint16_t count,
                                         const mb_req_opts_t* req_opts,
                                         mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_read_holding(mb_master_t*, uint8_t unit,
                                        uint16_t addr, uint16_t count,
                                        const mb_req_opts_t* req_opts,
                                        mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_read_input(mb_master_t*, uint8_t unit, uint16_t addr,
                                      uint16_t count,
                                      const mb_req_opts_t* req_opts,
                                      mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_write_single_coil(mb_master_t*, uint8_t unit,
                                             uint16_t addr, bool on,
                                             const mb_req_opts_t* req_opts,
                                             mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_write_single_reg(mb_master_t*, uint8_t unit,
                                            uint16_t addr, uint16_t value,
                                            const mb_req_opts_t* req_opts,
                                            mb_resp_cb cb, void* user);
/* bits: bit-packed coil values, matching the wire format */
mb_master_req_t* mb_master_write_multi_coils(mb_master_t*, uint8_t unit,
                                             uint16_t addr, const uint8_t* bits,
                                             uint16_t count,
                                             const mb_req_opts_t* req_opts,
                                             mb_resp_cb cb, void* user);
mb_master_req_t* mb_master_write_multi_regs(
    mb_master_t*, uint8_t unit, uint16_t addr, const uint16_t* values,
    uint16_t count, const mb_req_opts_t* req_opts, mb_resp_cb cb, void* user);
/* FC 22 (Mask Write Register): new = (current & and_mask) |
   (or_mask & ~and_mask) */
mb_master_req_t* mb_master_mask_write_reg(mb_master_t*, uint8_t unit,
                                          uint16_t addr, uint16_t and_mask,
                                          uint16_t or_mask,
                                          const mb_req_opts_t* req_opts,
                                          mb_resp_cb cb, void* user);
/* FC 23 (Read/Write Multiple Registers): the write is performed before the
   read */
mb_master_req_t* mb_master_readwrite_regs(
    mb_master_t*, uint8_t unit, uint16_t read_addr, uint16_t read_count,
    uint16_t write_addr, const uint16_t* values, uint16_t write_count,
    const mb_req_opts_t* req_opts, mb_resp_cb cb, void* user);
/* FC 8 sub-function 0x0000 (Diagnostics: Return Query Data): the slave
   echoes data verbatim */
mb_master_req_t* mb_master_diag_return_query_data(mb_master_t*, uint8_t unit,
                                                  uint16_t data,
                                                  const mb_req_opts_t* req_opts,
                                                  mb_resp_cb cb, void* user);
/* FC 17 (Report Server ID); resp->pdu layout per V1.1b3 §6.17 */
mb_master_req_t* mb_master_report_server_id(mb_master_t*, uint8_t unit,
                                            const mb_req_opts_t* req_opts,
                                            mb_resp_cb cb, void* user);
/* FC 43 MEI 0x0E (Read Device Identification); resp->pdu carries the object
   list per V1.1b3 §6.21 */
mb_master_req_t* mb_master_read_device_id(mb_master_t*, uint8_t unit,
                                          uint8_t read_code, uint8_t object_id,
                                          const mb_req_opts_t* req_opts,
                                          mb_resp_cb cb, void* user);
/* Rejected (NULL) when fc is neither a standard code nor registered
 * (the njs 'Unsupported function code 0x..' rejection — a request the
 * library cannot validate or frame must not go on the wire) */
mb_master_req_t* mb_master_custom_fc(mb_master_t*, uint8_t unit, uint8_t fc,
                                     const uint8_t* pdu, size_t pdu_len,
                                     const mb_req_opts_t* req_opts,
                                     mb_resp_cb cb, void* user);
/* A cancelled request settles normally with MB_ERR_CANCELLED */
void mb_master_cancel(mb_master_t*, mb_master_req_t*);
/* Custom FC registration, the njs CustomFunctionCode equivalent:
   req_len/resp_len are fixed PDU lengths after the FC byte (-1 = variable)
   and drive framing; the optional fingerprint hook lets a custom FC
   participate in MB_QUEUE_DEDUPLICATE with custom identity logic (e.g.
   excluding volatile payload bytes); NULL = byte-identity dedup via the
   default hash over unit+fc+PDU (matching njs). */
typedef struct {
  int req_len;  /* fixed request PDU length; -1 = variable */
  int resp_len; /* fixed response PDU length; -1 = variable */
  /* RTU only, when resp_len == -1: determine the pending response frame's
     total length (the njs determineFrameLength equivalent). buf starts at
     the unit byte; return >0 = total frame length (unit + PDU + CRC),
     0 = need more bytes, -1 = undeterminable. On RTU a variable-length FC
     without this hook fails registration with MB_ERR_INVALID */
  int (*frame_len)(uint8_t fc, const uint8_t* buf, size_t len, void* user);
  uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                          size_t pdu_len, void* user);
  void* user;
} mb_master_custom_fc_t;

/* Custom FC registry: up to MB_CONF_CUSTOM_FC_MAX (default 8, mb_config.h)
   distinct custom FCs per instance. Registering a NEW FC when full fails
   with MB_ERR_NO_MEMORY and leaves the registry unchanged; re-registering an
   already-registered FC always updates it and returns MB_OK. Unregistering
   frees a slot for a new FC. NULL descriptor, or variable-length resp_len
   (-1) without frame_len on RTU, fails with MB_ERR_INVALID. */
mb_err_t mb_master_register_fc(mb_master_t*, uint8_t fc,
                               const mb_master_custom_fc_t*);
void mb_master_unregister_fc(mb_master_t*, uint8_t fc);
void mb_master_unregister_all_fc(mb_master_t*);

#ifdef __cplusplus
}
#endif

#endif /* CMODBUS_MASTER_H */
