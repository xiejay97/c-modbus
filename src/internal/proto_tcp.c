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

/* TCP protocol layer — see internal/proto_tcp.h for the contract. */
#include "internal/proto_tcp.h"

#include <string.h>

#include "cmodbus/mb_config.h"
#include "internal/pack.h"

#if MB_CONF_PROTO_TCP

/* unit + FC + PDU, tid big-endian into the MBAP header (V1.1b3 §4.3.2). */
static size_t tcp_encode(mbi_proto_t* p, uint8_t* out, size_t cap, uint8_t unit,
                         uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                         uint16_t tid) {
  (void)p;
  if (pdu_len > MBI_PDU_MAX || cap < pdu_len + 8u) {
    return 0u;
  }
  mbi_put_be16(out, tid);
  out[2] = 0u; /* protocol id: always 0x0000 for Modbus TCP */
  out[3] = 0u;
  mbi_put_be16(out + 4, (uint16_t)(pdu_len + 2u)); /* unit + FC + PDU */
  out[6] = unit;
  out[7] = fc;
  if (pdu_len > 0u) {
    memcpy(out + 8, pdu, pdu_len);
  }
  return pdu_len + 8u;
}

/* Scan buf[0..len) for frames; returns the consumed prefix. A frame error
 * circuit-breaks: the whole buffer is dropped (returns len). */
static size_t tcp_scan(mbi_proto_tcp_t* r, const uint8_t* buf, size_t len) {
  const mbi_proto_host_t* h = &r->base.host;
  size_t i = 0u;
  while (len - i >= MBI_TCP_MBAP_LEN) {
    if (buf[i + 2] != 0u || buf[i + 3] != 0u) {
      h->on_frame_error(h->ctx, MB_FRAME_ERR_PROTOCOL_ID, buf + i, len - i);
      return len; /* circuit break: frame boundaries untrustworthy */
    }
    const uint16_t length = mbi_be16(buf + i + 4);
    const size_t frame_len = 6u + length;
    if (length < 2u || frame_len > MBI_TCP_MAX_FRAME_LEN) {
      h->on_frame_error(h->ctx, MB_FRAME_ERR_LEN_INVALID, buf + i, len - i);
      return len;
    }
    if (len - i < frame_len) {
      /* header valid, PDU incomplete: the peer started answering — surface
       * the tid so the master can mark the request responded (njs
       * onTransactionId); a slave passes NULL (never originates requests) */
      if (h->on_responded != NULL) {
        h->on_responded(h->ctx, mbi_be16(buf + i));
      }
      break;
    }
    h->on_frame(h->ctx, mbi_be16(buf + i), buf[i + 6], buf[i + 7], buf + i + 8,
                frame_len - 8u);
    i += frame_len;
  }
  return i;
}

static void tcp_decode(mbi_proto_t* base, const uint8_t* data, size_t len,
                       mb_time_us now) {
  mbi_proto_tcp_t* r = (mbi_proto_tcp_t*)base;
  (void)now; /* no timing on TCP */
  if (len == 0u) {
    return;
  }

  if (r->residual_len == 0u) {
    /* zero-copy: scan the input chunk directly */
    const size_t consumed = tcp_scan(r, data, len);
    const size_t tail = len - consumed;
    if (tail > 0u) {
      /* a tail longer than the buffer is impossible (errors circuit-break
       * first); a valid frame header caps at the buffer size */
      memcpy(r->residual, data + consumed, tail);
      r->residual_len = (uint16_t)tail;
    }
    return;
  }

  /* consolidate into the residual buffer, then scan */
  size_t off = 0u;
  for (;;) {
    const size_t room = MBI_TCP_MAX_FRAME_LEN - r->residual_len;
    const size_t n = room < len - off ? room : len - off;
    memcpy(r->residual + r->residual_len, data + off, n);
    r->residual_len = (uint16_t)(r->residual_len + n);
    off += n;

    const size_t consumed = tcp_scan(r, r->residual, r->residual_len);
    if (consumed > 0u) {
      memmove(r->residual, r->residual + consumed, r->residual_len - consumed);
      r->residual_len = (uint16_t)(r->residual_len - consumed);
    }
    if (off >= len || consumed == 0u) {
      break; /* input drained, or the pinned frame just needs more bytes */
    }
  }
}

static void tcp_flush(mbi_proto_t* base) {
  mbi_proto_tcp_t* r = (mbi_proto_tcp_t*)base;
  r->residual_len = 0u;
}

const mbi_proto_vtable_t mbi_tcp_vtable = {
    .max_frame_len = MBI_TCP_MAX_FRAME_LEN,
    .encode = tcp_encode,
    .decode = tcp_decode,
    .expire = NULL,        /* no timing */
    .next_deadline = NULL, /* no timing */
    .flush = tcp_flush,
};

void mbi_tcp_init(mbi_proto_tcp_t* p, const mbi_proto_host_t* host) {
  p->base.vt = &mbi_tcp_vtable;
  p->base.host = *host;
  p->residual_len = 0u;
}

#endif /* MB_CONF_PROTO_TCP */
