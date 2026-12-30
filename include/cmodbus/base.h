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

/* c-modbus base types: clock, error codes, protocols, queue strategies,
 * and the transport abstraction.
 *
 * Core contracts:
 *   1. Single-threaded: no threads inside the library; callbacks fire only
 *      synchronously from the entry points (input / pump / tx_done /
 *      reset / destroy)
 *   2. Clock callback: an mb_clock_fn is registered at create; the library
 *      samples it once at the top of each entry point
 *   3. Exactly-once settlement
 *   4. Zero-allocation hot path: pools and buffers are allocated once at
 *      create (or supplied by the caller as an arena)
 *   5. Borrowed data inside callbacks + request handles invalidated on
 *      settlement
 *   6. Reentrant: request APIs may be called from inside callbacks (e.g.
 *      chained polling from a settlement callback)
 */
#ifndef CMODBUS_BASE_H
#define CMODBUS_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic clock, microseconds. */
typedef uint64_t mb_time_us;

/* Clock callback: must be monotonic, returns microseconds. The library
 * samples it once at the top of each entry point and caches the value.
 * Reference: clock_gettime(CLOCK_MONOTONIC) on POSIX; a hardware timer on
 * MCUs. Note: a 32-bit hardware tick wraps in ~72 min at 1us resolution;
 * extend it to 64 bits in software (accumulate a high word on overflow). */
typedef mb_time_us (*mb_clock_fn)(void* ctx);

typedef enum {
  MB_OK = 0,
  MB_ERR_TIMEOUT, /* response/total timeout */
  MB_ERR_TRANSPORT,
  MB_ERR_CANCELLED,
  MB_ERR_DROPPED,   /* pruned by the drop-stale/deduplicate queue policy */
  MB_ERR_INVALID,   /* bad argument; or reply on an aborted slave req */
  MB_ERR_EXCEPTION, /* peer returned an exception frame, see
                       resp->exception_code */
  MB_ERR_DENIED,    /* a local access gate (check_unit/check_addr/
                       check_runtime) rejected the request: a coded denial
                       carries the code in resp->exception_code, a silent
                       denial (MB_CHECK_DENY_SILENT) has resp == NULL */
  MB_ERR_NO_MEMORY, /* caller-provided arena too small at create, or custom
                     * FC / unit table capacity exceeded at registration
                     * (no side effects) */
} mb_err_t;

/* ---- Wire constants (V1.1b3 §6/§7): standard function codes and exception
 * codes — pure values, always available regardless of the feature
 * switches ---- */
typedef enum {
  MB_FC_READ_COILS = 0x01,
  MB_FC_READ_DISCRETE = 0x02,
  MB_FC_READ_HOLDING = 0x03,
  MB_FC_READ_INPUT = 0x04,
  MB_FC_WRITE_SINGLE_COIL = 0x05,
  MB_FC_WRITE_SINGLE_REG = 0x06,
  MB_FC_DIAGNOSTICS = 0x08,
  MB_FC_WRITE_MULTI_COILS = 0x0f,
  MB_FC_WRITE_MULTI_REGS = 0x10,
  MB_FC_REPORT_SERVER_ID = 0x11,
  MB_FC_MASK_WRITE_REG = 0x16,
  MB_FC_READWRITE_REGS = 0x17,
  MB_FC_READ_DEVICE_ID = 0x2b,
} mb_fc_t;

typedef enum {
  MB_EXC_ILLEGAL_FUNCTION = 0x01,
  MB_EXC_ILLEGAL_DATA_ADDRESS = 0x02,
  MB_EXC_ILLEGAL_DATA_VALUE = 0x03,
  MB_EXC_SERVER_DEVICE_FAILURE = 0x04,
  MB_EXC_ACKNOWLEDGE = 0x05,
  MB_EXC_SERVER_DEVICE_BUSY = 0x06,
  MB_EXC_MEMORY_PARITY_ERROR = 0x08,
  MB_EXC_GATEWAY_PATH_UNAVAILABLE = 0x0a,
  MB_EXC_GATEWAY_TARGET_FAILED = 0x0b,
} mb_exc_t;

typedef enum { MB_PROTO_TCP, MB_PROTO_RTU, MB_PROTO_ASCII } mb_proto_t;

/* ---- Protocol-specific options, interpreted per mb_proto_t; shared by the
 * master and slave opts. ---- */
typedef struct {
  uint16_t transaction_id; /* MBAP tid seed; 0 = library default. The slave
                              echoes the request's id and ignores this */
} mb_tcp_opts_t;

/* frame_gap_us != 0 && frame_gap_us < inter_char_timeout_us fails create
   with MB_ERR_INVALID (the njs "t3.5 cannot be less than t1.5" check) */
typedef struct {
  uint32_t frame_gap_us;          /* t3.5 silence; 0 = off. mb_rtu_t35_us(baud)
                                     computes the spec value */
  uint32_t inter_char_timeout_us; /* t1.5; 0 = off (the njs default); helper
                                     mb_rtu_t15_us(baud). No effect when
                                     frame_gap_us == 0 (njs forces t1.5 = 0
                                     when t3.5 is disabled) */
  uint8_t strict_timing;          /* treat t1.5 violations as frame errors; no
                                     effect when frame_gap_us == 0 */
} mb_rtu_opts_t;

typedef struct {
  uint8_t lenient_hex; /* tolerate non-strict ASCII hex */
} mb_ascii_opts_t;

typedef union {
  mb_tcp_opts_t tcp;
  mb_rtu_opts_t rtu;
  mb_ascii_opts_t ascii;
} mb_proto_opts_t;

/* Queue strategy, mirrors njs ModbusQueueStrategy; CONCURRENT requires
 * proto==TCP, checked at create — a deliberate C tightening: njs restricts
 * it at the type level only. */
typedef enum {
  MB_QUEUE_DROP_STALE = 0, /* default; superseded queued requests settle
                              with MB_ERR_DROPPED (the in-flight request is
                              never pruned) */
  MB_QUEUE_FIFO,           /* strict first-in first-out */
  MB_QUEUE_DEDUPLICATE,    /* queued items with the same ADU fingerprint
                              settle with MB_ERR_DROPPED */
  MB_QUEUE_CONCURRENT,     /* bypass the queue, dispatch immediately */
} mb_queue_strategy_t;

/* ---- Access hooks (the njs AccessAuthorizer equivalents) ----
   Synchronous downcalls; the return value selects the outcome:
     0                    = allow
     1..0x0B              = reject with that Modbus exception code
     MB_CHECK_DENY_SILENT = reject without a reply — the njs `return false`
                            equivalent (stealth mode; the audit callbacks
                            still report the denial)
   Slow/asynchronous authorization belongs in the slave store handler, which
   owns the req and may settle it at any time.

   Master: check_unit/check_addr run inside the request API before queueing;
   a denied request settles with MB_ERR_DENIED at the next
   mb_master_pump() — a coded denial carries the code in
   resp->exception_code, a silent denial settles with resp == NULL.
   check_runtime runs after the queue drains, right before wire I/O.
   Slave: check_unit/check_addr run at dispatch; check_runtime runs after the
   handler produced a successful response; a coded denial replies the
   exception, a silent denial sends nothing. */
/* Access-hook return sentinel: deny the request without any wire reply
   (silent drop). 0xFF is not a legal Modbus exception code, so it cannot
   collide with a coded denial. */
#define MB_CHECK_DENY_SILENT 0xFF

typedef uint8_t (*mb_check_unit_fn)(void* ctx, uint8_t unit);

/* Modbus data tables, for mb_check_addr_fn and mb_addr_ranges_fn */
typedef enum {
  MB_TABLE_COILS,
  MB_TABLE_DISCRETE,
  MB_TABLE_INPUT_REGS,
  MB_TABLE_HOLDING_REGS,
} mb_table_t;

/* Invoked once per touched address range; [start, end] is inclusive
   (the njs convention) */
typedef uint8_t (*mb_check_addr_fn)(void* ctx, uint8_t unit, mb_table_t table,
                                    uint16_t start, uint16_t end);

/* Last-chance gate with full PDU context */
typedef uint8_t (*mb_check_runtime_fn)(void* ctx, uint8_t unit, uint8_t fc,
                                       const uint8_t* pdu, size_t len);

/* Frame-level error classification for the on_frame_error diag callback,
   mirroring the njs FrameErrorEventType. RTU CRC mismatches never surface
   here: the CRC confirms frame boundaries, so bad frames are dropped
   silently. */
typedef enum {
  MB_FRAME_ERR_HEX_CHAR,    /* ASCII: char outside 0-9A-F (lowercase when
                               strict) */
  MB_FRAME_ERR_LRC,         /* ASCII: LRC mismatch */
  MB_FRAME_ERR_TOO_LONG,    /* ASCII: hex body over the 512-char limit */
  MB_FRAME_ERR_LEN_SHORT,   /* ASCII: body under 6 chars (unit + FC + LRC) */
  MB_FRAME_ERR_LEN_INVALID, /* ASCII: odd char count; TCP: MBAP length out of
                               range */
  MB_FRAME_ERR_T35_TIMEOUT, /* RTU: t3.5 silence before a complete frame */
  MB_FRAME_ERR_T15_TIMEOUT, /* RTU: t1.5 inter-char timeout (strict timing
                               only) */
  MB_FRAME_ERR_PROTOCOL_ID, /* TCP: MBAP protocol id != 0x0000 */
} mb_frame_err_t;

/* ---- RTU timing helpers: inter-frame delays per the Modbus serial line
   spec, in microseconds. A char time is 11 bit-times (8N1); above 19200 baud
   the spec fixes t3.5/t1.5 at 1750us/750us. baud == 0 returns 0. ---- */
static inline uint32_t mb_rtu_t35_us(uint32_t baud) {
  if (baud == 0) {
    return 0;
  }
  if (baud > 19200) {
    return 1750;
  }
  return (38500000u + baud / 2) / baud;
}

static inline uint32_t mb_rtu_t15_us(uint32_t baud) {
  if (baud == 0) {
    return 0;
  }
  if (baud > 19200) {
    return 750;
  }
  return (16500000u + baud / 2) / baud;
}

/* Transport (pipeline abstraction): serial/TCP/UDP/TLS are plugged in by the
 * caller. */
typedef struct {
  void* ctx;
  /* Synchronous non-blocking write: MB_OK means the transport accepted the
     frame (sent or buffered internally). When the TX buffer is full the
     transport queues it — the core keeps no TX queue. */
  mb_err_t (*write)(void* ctx, const uint8_t* frame, size_t len);
  void (*close)(void* ctx);
} mb_transport_t;

/* Instance handles: returned by create, invalid after destroy. */
typedef struct mb_master mb_master_t;
typedef struct mb_slave mb_slave_t;
/* Request handles: returned on acceptance, invalid once the settlement
 * callback returns (use afterwards is UB). */
typedef struct mb_master_req mb_master_req_t;
typedef struct mb_slave_req mb_slave_req_t;

#ifdef __cplusplus
}
#endif

#endif /* CMODBUS_BASE_H */
