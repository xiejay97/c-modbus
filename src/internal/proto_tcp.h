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

/* TCP protocol layer (V1.1b3 §4.3.2): MBAP header (transaction id +
 * protocol 0x0000 + length + unit) + PDU. Port of the njs TcpProtocolLayer
 * (src/layers/protocol/tcp-protocol-layer.ts).
 *
 * Framing is length-driven (no silence timing, no CRC): a bad protocol id
 * or an out-of-range length circuit-breaks the stream — the residual and
 * the rest of the current chunk are dropped (frame boundaries can no
 * longer be trusted).
 */
#ifndef CMODBUS_INTERNAL_PROTO_TCP_H
#define CMODBUS_INTERNAL_PROTO_TCP_H

#include "internal/proto.h"

/* 7-byte MBAP + 253-byte PDU (njs MAX_FRAME_LENGTH) */
#define MBI_TCP_MAX_FRAME_LEN 260u
/* MBAP header: tid(2) + protocol(2) + length(2) + unit(1) */
#define MBI_TCP_MBAP_LEN 7u

typedef struct {
  mbi_proto_t base; /* must be the first member */
  uint16_t residual_len;
  uint8_t residual[MBI_TCP_MAX_FRAME_LEN];
} mbi_proto_tcp_t;

extern const mbi_proto_vtable_t mbi_tcp_vtable;

void mbi_tcp_init(mbi_proto_tcp_t* p, const mbi_proto_host_t* host);

#endif /* CMODBUS_INTERNAL_PROTO_TCP_H */
