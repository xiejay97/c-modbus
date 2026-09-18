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

/* ASCII protocol layer — see internal/proto_ascii.h for the contract. */
#include "internal/proto_ascii.h"

#include <string.h>

#include "cmodbus/mb_config.h"

#if MB_CONF_PROTO_ASCII

/* 0..15 for a hex char, 0xFF otherwise; lowercase only when lenient (the
 * njs HEX_DECODE / HEX_DECODE_STRICT tables as a three-compare helper). */
static uint8_t hex_nibble(uint8_t c, uint8_t lenient) {
  if (c >= (uint8_t)'0' && c <= (uint8_t)'9') {
    return (uint8_t)(c - (uint8_t)'0');
  }
  if (c >= (uint8_t)'A' && c <= (uint8_t)'F') {
    return (uint8_t)(c - (uint8_t)'A' + 10u);
  }
  if (lenient != 0u && c >= (uint8_t)'a' && c <= (uint8_t)'f') {
    return (uint8_t)(c - (uint8_t)'a' + 10u);
  }
  return 0xffu;
}

/* ':' + hex(unit + FC + PDU + LRC) + CRLF; tid is TCP-only. */
static size_t ascii_encode(mbi_proto_t* p, uint8_t* out, size_t cap,
                           uint8_t unit, uint8_t fc, const uint8_t* pdu,
                           size_t pdu_len, uint16_t tid) {
  (void)p;
  (void)tid;
  if (pdu_len > MBI_PDU_MAX || cap < (2u * pdu_len) + 9u) {
    return 0u;
  }
  static const char hex_digits[] = "0123456789ABCDEF";
  size_t o = 0u;
  out[o++] = (uint8_t)':';
  uint8_t sum = (uint8_t)(unit + fc);
  const uint8_t* seq[2] = {NULL, pdu};
  uint8_t head[2] = {unit, fc};
  seq[0] = head;
  for (size_t part = 0u; part < 2u; part++) {
    const uint8_t* bytes = seq[part];
    const size_t n = part == 0u ? 2u : pdu_len;
    for (size_t i = 0u; i < n; i++) {
      const uint8_t b = bytes[i];
      if (part != 0u) {
        sum = (uint8_t)(sum + b);
      }
      out[o++] = (uint8_t)hex_digits[b >> 4];
      out[o++] = (uint8_t)hex_digits[b & 0x0fu];
    }
  }
  const uint8_t lrc = (uint8_t)(-sum); /* two's complement (§2.5.2.2) */
  out[o++] = (uint8_t)hex_digits[lrc >> 4];
  out[o++] = (uint8_t)hex_digits[lrc & 0x0fu];
  out[o++] = (uint8_t)'\r';
  out[o++] = (uint8_t)'\n';
  return o;
}

static void ascii_restart(mbi_proto_ascii_t* r) {
  r->state = ASCII_RECEPTION;
  r->hex_len = 0u;
  r->body_len = 0u;
  r->pending = -1;
  r->sum = 0u;
}

static void ascii_decode(mbi_proto_t* base, const uint8_t* data, size_t len,
                         mb_time_us now) {
  mbi_proto_ascii_t* r = (mbi_proto_ascii_t*)base;
  (void)now; /* no timing on ASCII */
  const mbi_proto_host_t* h = &r->base.host;

  for (size_t i = 0u; i < len; i++) {
    const uint8_t c = data[i];
    switch (r->state) {
      case ASCII_IDLE:
        if (c == (uint8_t)':') {
          ascii_restart(r);
        }
        break;

      case ASCII_RECEPTION:
        if (c == (uint8_t)':') {
          ascii_restart(r); /* resync: a new colon abandons the partial */
          break;
        }
        if (c == (uint8_t)'\r') {
          r->state = ASCII_WAIT_END;
          break;
        }
        if (r->hex_len >= MBI_ASCII_MAX_HEX) {
          h->on_frame_error(h->ctx, MB_FRAME_ERR_TOO_LONG, r->body,
                            r->body_len);
          r->state = ASCII_IDLE;
          break;
        }
        const uint8_t nibble = hex_nibble(c, r->lenient);
        if (nibble == 0xffu) {
          h->on_frame_error(h->ctx, MB_FRAME_ERR_HEX_CHAR, r->body,
                            r->body_len);
          r->state = ASCII_IDLE;
          break;
        }
        r->hex_len++;
        if (r->pending >= 0) {
          const uint8_t byte = (uint8_t)((uint8_t)r->pending << 4 | nibble);
          r->body[r->body_len++] = byte;
          r->sum = (uint8_t)(r->sum + byte);
          r->pending = -1;
        } else {
          r->pending = (int8_t)nibble;
        }
        break;

      case ASCII_WAIT_END:
        if (c == (uint8_t)':') {
          ascii_restart(r); /* a colon after CR starts a new frame */
          break;
        }
        r->state = ASCII_IDLE;
        if (c != (uint8_t)'\n') {
          break; /* garbage after CR: dropped silently */
        }
        if (r->hex_len < 6u) {
          /* unit + FC + LRC = 6 hex chars minimum */
          h->on_frame_error(h->ctx, MB_FRAME_ERR_LEN_SHORT, r->body,
                            r->body_len);
          break;
        }
        if (r->pending >= 0) {
          h->on_frame_error(h->ctx, MB_FRAME_ERR_LEN_INVALID, r->body,
                            r->body_len);
          break;
        }
        /* LRC: the byte sum including the LRC byte is 0 mod 256 */
        if (r->sum != 0u) {
          h->on_frame_error(h->ctx, MB_FRAME_ERR_LRC, r->body, r->body_len);
          break;
        }
        h->on_frame(h->ctx, 0u, r->body[0], r->body[1], r->body + 2,
                    (size_t)r->body_len - 3u);
        break;

      default:
        r->state = ASCII_IDLE;
        break;
    }
  }
}

static void ascii_flush(mbi_proto_t* base) {
  mbi_proto_ascii_t* r = (mbi_proto_ascii_t*)base;
  r->state = ASCII_IDLE;
  r->hex_len = 0u;
  r->body_len = 0u;
  r->pending = -1;
  r->sum = 0u;
}

const mbi_proto_vtable_t mbi_ascii_vtable = {
    .max_frame_len = MBI_ASCII_MAX_FRAME_LEN,
    .encode = ascii_encode,
    .decode = ascii_decode,
    .expire = NULL,        /* no timing */
    .next_deadline = NULL, /* no timing */
    .flush = ascii_flush,
};

void mbi_ascii_init(mbi_proto_ascii_t* p, const mbi_proto_host_t* host,
                    const mb_ascii_opts_t* opts) {
  p->base.vt = &mbi_ascii_vtable;
  p->base.host = *host;
  p->lenient = opts != NULL ? opts->lenient_hex : 0u;
  ascii_flush(&p->base);
}

#endif /* MB_CONF_PROTO_ASCII */
