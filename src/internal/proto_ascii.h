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

/* ASCII protocol layer (V1.1b3 §2.5.2): ':' + uppercase hex body + LRC +
 * CRLF. Port of the njs AsciiProtocolLayer
 * (src/layers/protocol/ascii-protocol-layer.ts).
 *
 * Port note: njs buffers raw hex characters and decodes at the terminator;
 * this port decodes incrementally into the decoded-byte buffer (half the
 * RAM). The LRC check uses the njs lrc.test.ts property (sum of all bytes
 * including the LRC is 0 mod 256), so no byte is special-cased.
 */
#ifndef CMODBUS_INTERNAL_PROTO_ASCII_H
#define CMODBUS_INTERNAL_PROTO_ASCII_H

#include "internal/proto.h"

/* hex chars between ':' and CRLF (njs MAX_FRAME_LENGTH) */
#define MBI_ASCII_MAX_HEX 512u
/* ':' + hex(unit + FC + PDU + LRC) + CRLF at the max PDU (253) */
#define MBI_ASCII_MAX_FRAME_LEN 515u

enum {
  ASCII_IDLE = 0,      /* waiting for ':' */
  ASCII_RECEPTION = 1, /* collecting the hex body */
  ASCII_WAIT_END = 2,  /* got CR, expecting LF */
};

typedef struct {
  mbi_proto_t base; /* must be the first member */
  uint16_t hex_len; /* hex chars collected (the njs limits key on this) */
  uint16_t body_len;
  int8_t pending; /* pending high nibble 0..15, -1 = none */
  uint8_t sum;    /* running LRC byte sum */
  uint8_t state;  /* ASCII_* */
  uint8_t lenient;
  uint8_t body[MBI_PDU_MAX + 3u]; /* decoded: unit + FC + PDU + LRC */
} mbi_proto_ascii_t;

extern const mbi_proto_vtable_t mbi_ascii_vtable;

void mbi_ascii_init(mbi_proto_ascii_t* p, const mbi_proto_host_t* host,
                    const mb_ascii_opts_t* opts);

#endif /* CMODBUS_INTERNAL_PROTO_ASCII_H */
