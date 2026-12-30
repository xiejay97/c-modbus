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

/* Internal protocol-layer interface: the boundary between the cores
 * (master/slave — queueing, settlement, timers, access gates) and the wire
 * framings (RTU/TCP/ASCII — CRC16/LRC trailers, MBAP headers, delimiters,
 * silence timing). Port of the njs AbstractProtocolLayer, reshaped for C:
 *
 * - vtable chosen once at create via an #if MB_CONF_PROTO_*-guarded switch
 *   — never a static lookup table (a static table would keep every
 *   protocol's code reachable and defeat --gc-sections; a disabled
 *   protocol fails at create with MB_ERR_INVALID instead)
 * - zero allocation: encode() writes into the core's TX buffer; decode()
 *   reports frames as borrowed pointers (into the input chunk or the
 *   layer's own residual buffer) valid only inside the upcall (base.h core
 *   contract 5)
 * - the layer owns no clock and no timers: it receives the sampled now on
 *   decode/expire and publishes its next deadline via next_deadline(); the
 *   core's pump drives expire() (base.h core contract 2)
 * - upcalls fire synchronously from inside decode/expire; the core must
 *   not re-enter decode/expire from an upcall (the public request APIs
 *   stay reentrant — base.h core contract 6)
 */
#ifndef CMODBUS_INTERNAL_PROTO_H
#define CMODBUS_INTERNAL_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cmodbus/base.h"
#include "cmodbus/mb_config.h"

typedef struct mbi_proto mbi_proto_t;

/* Which side of the wire the layer frames for: masters decode responses,
 * slaves decode requests (RTU frame-length prediction keys on this). */
typedef enum { MBI_ROLE_MASTER, MBI_ROLE_SLAVE } mbi_role_t;

/* next_deadline() return value when the layer has no pending deadline */
#define MBI_DEADLINE_NONE UINT64_MAX

/* V1.1b3 §1.0: the PDU never exceeds 253 bytes (serial line PDU limit) */
#define MBI_PDU_MAX 253u

/* ---- Upcalls: layer -> core. All pointed-to data is borrowed, valid only
 * inside the call. ---- */
typedef struct {
  void* ctx;
  /* A complete, valid frame. tid is the MBAP transaction id (TCP only;
   * 0 on RTU/ASCII). pdu excludes unit/fc and any trailer. */
  void (*on_frame)(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                   const uint8_t* pdu, size_t pdu_len);
  /* A framing failure (classification per mb_frame_err_t). The CONSEQUENCE
   * is the core's: the master settles all in-flight requests with
   * MB_ERR_TRANSPORT, the slave only notifies (master.h/slave.h). RTU CRC
   * mismatches never surface here — bad frames are dropped silently. */
  void (*on_frame_error)(void* ctx, mb_frame_err_t err, const uint8_t* data,
                         size_t len);
  /* TCP only: the MBAP header of an inbound frame is validated but its PDU
   * is still incomplete — the peer has started answering, so the core can
   * mark the matching in-flight request "responded" (the first-byte
   * deadline stops applying, njs onTransactionId). RTU/ASCII never fire
   * this: the core marks its single in-flight request responded on any RX
   * byte instead. May be NULL (slave host): the layer only calls it when
   * non-NULL. */
  void (*on_responded)(void* ctx, uint16_t tid);
} mbi_proto_host_t;

/* ---- Downcalls: core -> layer ---- */
typedef struct {
  /* Wire length of a frame carrying the maximum PDU (253 B): the core
   * sizes its TX buffer from this. RTU 256, TCP 260, ASCII 515. */
  uint16_t max_frame_len;
  /* Frame unit/fc/pdu into out (capacity cap). tid is written into the
   * MBAP header (TCP) and ignored elsewhere. Returns the frame length,
   * or 0 when cap is insufficient / pdu_len exceeds the protocol maximum
   * (never happens when the core sizes the buffer from max_frame_len). */
  size_t (*encode)(mbi_proto_t* p, uint8_t* out, size_t cap, uint8_t unit,
                   uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                   uint16_t tid);
  /* Push RX bytes; fires on_frame/on_frame_error/on_responded as frames
   * resolve. Incomplete trailing bytes stay in the layer's residual
   * buffer. */
  void (*decode)(mbi_proto_t* p, const uint8_t* data, size_t len,
                 mb_time_us now);
  /* Pump-driven timing (RTU silence deadlines); fires on_frame_error when
   * a deadline expires with a partial frame buffered. NULL = the layer
   * has no timing. */
  void (*expire)(mbi_proto_t* p, mb_time_us now);
  /* The layer's earliest pending deadline, MBI_DEADLINE_NONE when none.
   * NULL = the layer has no timing. The core's next_delay is the min of
   * this and the core's own timer heap. */
  mb_time_us (*next_deadline)(const mbi_proto_t* p);
  /* Drop all framing state (residual bytes, pinned lengths, silence
   * deadlines) — the core's reset() entry point. */
  void (*flush)(mbi_proto_t* p);
} mbi_proto_vtable_t;

/* Common prefix of every per-protocol state struct (mbi_proto_rtu_t etc.,
 * defined in internal/proto_<name>.h); the cores embed the active one in a
 * config-guarded union and pass around the base pointer. */
struct mbi_proto {
  const mbi_proto_vtable_t* vt;
  mbi_proto_host_t host;
};

/* ---- Custom function codes: the framing view of a registration ----
 * The cores own the registry (the master also keys dedup fingerprints and
 * response validation on it); the RTU layer holds a const pointer and
 * reads it during decode to predict frame lengths. */
typedef struct {
  uint8_t fc;
  /* PDU length after the FC byte for the DECODE direction (master:
   * resp_len, slave: req_len); -1 = variable — frame_len decides. */
  int fixed_pdu_len;
  /* Variable-length only: determine the pending frame's total length from
   * the bytes so far (buf starts at the unit byte). >0 = total frame
   * length (unit + PDU + CRC), 0 = need more bytes, -1 = undeterminable
   * (the bytes are slid past). The njs determineFrameLength equivalent. */
  int (*frame_len)(uint8_t fc, const uint8_t* buf, size_t len, void* user);
  void* user;
} mbi_fc_frame_t;

/* Registry capacity comes from mb_config.h (MB_CONF_CUSTOM_FC_MAX, range
 * 1..256); len is uint16_t so a full 256-entry table is representable. */
typedef struct {
  mbi_fc_frame_t entries[MB_CONF_CUSTOM_FC_MAX];
  uint16_t len;
} mbi_fc_frames_t;

#endif /* CMODBUS_INTERNAL_PROTO_H */
