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

/* Slice 2.1 — the TCP protocol layer (internal/proto_tcp.*).
 *
 * Contract: njs src/layers/protocol/tcp-protocol-layer.ts + its tests
 * (ported vectors), V1.1b3 §4.3.2 (MBAP: transaction id + protocol 0x0000 +
 * length + unit), include/cmodbus/base.h:184-190 (frame errors:
 * MB_FRAME_ERR_PROTOCOL_ID / MB_FRAME_ERR_LEN_INVALID).
 */
#include <string.h>

#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/proto_tcp.h"

#if MB_CONF_PROTO_TCP

/* ---- Recording host (same shape as the RTU suite) ---- */
typedef struct {
  uint16_t tid;
  uint8_t unit;
  uint8_t fc;
  uint8_t pdu[256];
  size_t pdu_len;
} frame_rec_t;

typedef struct {
  mbi_proto_tcp_t tcp;
  frame_rec_t frames[8];
  size_t n_frames;
  mb_frame_err_t errors[8];
  size_t n_errors;
  uint16_t responded[8];
  size_t n_responded;
} tcp_fix_t;

static void rec_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                         const uint8_t* pdu, size_t pdu_len) {
  tcp_fix_t* f = (tcp_fix_t*)ctx;
  frame_rec_t* r = &f->frames[f->n_frames++];
  r->tid = tid;
  r->unit = unit;
  r->fc = fc;
  r->pdu_len = pdu_len;
  if (pdu_len > 0u) {
    memcpy(r->pdu, pdu, pdu_len);
  }
}

static void rec_on_frame_error(void* ctx, mb_frame_err_t err,
                               const uint8_t* data, size_t len) {
  (void)data;
  (void)len;
  tcp_fix_t* f = (tcp_fix_t*)ctx;
  f->errors[f->n_errors++] = err;
}

static void rec_on_responded(void* ctx, uint16_t tid) {
  tcp_fix_t* f = (tcp_fix_t*)ctx;
  f->responded[f->n_responded++] = tid;
}

static void tcp_fix_init(tcp_fix_t* f) {
  memset(f, 0, sizeof *f);
  const mbi_proto_host_t host = {
      .ctx = f,
      .on_frame = rec_on_frame,
      .on_frame_error = rec_on_frame_error,
      .on_responded = rec_on_responded,
  };
  mbi_tcp_init(&f->tcp, &host);
}

/* MBAP fixture: tid 1, read holding 0..5 request frame body */
static const uint8_t read_req_pdu[] = {0x00, 0x00, 0x00, 0x05};

/* contract: njs "should encode a frame with an MBAP header" — tid BE +
 * protocol 0x0000 + length (unit + FC + PDU) BE + unit + FC + PDU */
TEST tcp_encode_mbap_header(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t expected[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x06,
                                     0x01, 0x03, 0x00, 0x00, 0x00, 0x05};
  uint8_t out[16];
  const size_t n = f.tcp.base.vt->encode(&f.tcp.base, out, sizeof out, 0x01,
                                         MB_FC_READ_HOLDING, read_req_pdu,
                                         sizeof read_req_pdu, 1u);
  ASSERT_EQ(12u, n);
  ASSERT_MEM_EQ(expected, out, sizeof expected);
  PASS();
}

/* contract: njs "should handle an explicit transaction ID in encode" */
TEST tcp_encode_explicit_tid(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  uint8_t out[16];
  const size_t n = f.tcp.base.vt->encode(&f.tcp.base, out, sizeof out, 0x01,
                                         MB_FC_READ_HOLDING, read_req_pdu,
                                         sizeof read_req_pdu, 42u);
  ASSERT_EQ(12u, n);
  ASSERT_EQ(0x00, out[0]);
  ASSERT_EQ(42, out[1]);
  PASS();
}

/* contract: njs "should parse a complete single frame via the fast path" */
TEST tcp_decode_complete_frame(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t frame[] = {0x00, 0x07, 0x00, 0x00, 0x00, 0x06,
                                  0x01, 0x03, 0x00, 0x00, 0x00, 0x05};
  f.tcp.base.vt->decode(&f.tcp.base, frame, sizeof frame, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(7u, f.frames[0].tid);
  ASSERT_EQ(0x01, f.frames[0].unit);
  ASSERT_EQ(0x03, f.frames[0].fc);
  ASSERT_MEM_EQ(read_req_pdu, f.frames[0].pdu, sizeof read_req_pdu);
  ASSERT_EQ(0u, f.n_errors);
  PASS();
}

/* contract: njs "should reassemble a frame split across multiple data
 * chunks" + "should reassemble a frame that spans residual and new data" */
TEST tcp_decode_split_frame(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t frame[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x06,
                                  0x01, 0x03, 0x00, 0x00, 0x00, 0x05};
  f.tcp.base.vt->decode(&f.tcp.base, frame, 7u, 0u); /* header only */
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_responded); /* header validated: response started */
  ASSERT_EQ(2u, f.responded[0]);
  f.tcp.base.vt->decode(&f.tcp.base, frame + 7, sizeof frame - 7u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(2u, f.frames[0].tid);
  PASS();
}

/* contract: njs "should parse an exception response" — exception frames
 * are length-driven like any other TCP frame */
TEST tcp_decode_exception_frame(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t frame[] = {0x00, 0x03, 0x00, 0x00, 0x00,
                                  0x03, 0x01, 0x83, 0x02};
  f.tcp.base.vt->decode(&f.tcp.base, frame, sizeof frame, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x83, f.frames[0].fc);
  ASSERT_EQ(1u, f.frames[0].pdu_len);
  ASSERT_EQ(0x02, f.frames[0].pdu[0]);
  PASS();
}

/* contract: base.h:189-190 — MBAP protocol id != 0x0000 is a frame error
 * (njs "should emit a framing error for an invalid protocol ID", plus both
 * split-across-buffers variants) */
TEST tcp_decode_invalid_protocol_id(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t bad[] = {0x00, 0x01, 0xab, 0xcd, 0x00,
                                0x04, 0x01, 0x03, 0x00, 0x00};
  f.tcp.base.vt->decode(&f.tcp.base, bad, sizeof bad, 0u);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_PROTOCOL_ID, f.errors[0]);
  ASSERT_EQ(0u, f.n_frames);
  PASS();
}

TEST tcp_decode_invalid_protocol_id_split(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t part1[] = {0x00, 0x01, 0xab};
  static const uint8_t part2[] = {0xcd, 0x00, 0x04, 0x01, 0x03, 0x00, 0x00};
  f.tcp.base.vt->decode(&f.tcp.base, part1, sizeof part1, 0u);
  f.tcp.base.vt->decode(&f.tcp.base, part2, sizeof part2, 0u);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_PROTOCOL_ID, f.errors[0]);
  PASS();
}

/* contract: base.h:184-186 — MBAP length out of range (njs "should emit a
 * framing error for an invalid length field split across buffers") */
TEST tcp_decode_invalid_length_field(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t part1[] = {0x00, 0x01, 0x00, 0x00};
  static const uint8_t part2[] = {0xff, 0xff, 0x01, 0x03, 0x00, 0x00};
  f.tcp.base.vt->decode(&f.tcp.base, part1, sizeof part1, 0u);
  f.tcp.base.vt->decode(&f.tcp.base, part2, sizeof part2, 0u);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_LEN_INVALID, f.errors[0]);
  PASS();
}

/* contract: njs "should handle back-to-back frames in one chunk" */
TEST tcp_decode_back_to_back_frames(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t chunk[] = {
      0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x01, 0x03, 0x00, 0x00, 0x00, 0x01,
      0x00, 0x02, 0x00, 0x00, 0x00, 0x06, 0x01, 0x04, 0x00, 0x00, 0x00, 0x01,
  };
  f.tcp.base.vt->decode(&f.tcp.base, chunk, sizeof chunk, 0u);
  ASSERT_EQ(2u, f.n_frames);
  ASSERT_EQ(1u, f.frames[0].tid);
  ASSERT_EQ(0x03, f.frames[0].fc);
  ASSERT_EQ(2u, f.frames[1].tid);
  ASSERT_EQ(0x04, f.frames[1].fc);
  PASS();
}

/* contract: njs "should buffer trailing bytes after a complete frame" */
TEST tcp_decode_buffers_trailing_partial(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t part1[] = {
      0x00, 0x01, 0x00, 0x00, 0x00, 0x06, 0x01, 0x03, 0x00,
      0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x00, 0x00, /* 5 bytes into the second
                                                         frame */
  };
  static const uint8_t part2[] = {0x06, 0x01, 0x04, 0x00, 0x00, 0x00, 0x01};
  f.tcp.base.vt->decode(&f.tcp.base, part1, sizeof part1, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(1u, f.frames[0].tid);
  f.tcp.base.vt->decode(&f.tcp.base, part2, sizeof part2, 0u);
  ASSERT_EQ(2u, f.n_frames);
  ASSERT_EQ(2u, f.frames[1].tid);
  ASSERT_EQ(0x04, f.frames[1].fc);
  PASS();
}

/* contract: njs "should append new data to existing residual when the
 * frame is still incomplete" — nothing fires until the frame completes.
 * (njs's own vectors actually trip frame_length_invalid — theirs asserts
 * only frames; these bytes are valid-but-incomplete, the honest case) */
TEST tcp_decode_incomplete_waits_quietly(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t part1[] = {0x00, 0x01, 0x00, 0x00};
  static const uint8_t part2[] = {0x00, 0x06, 0x01, 0x03};
  f.tcp.base.vt->decode(&f.tcp.base, part1, sizeof part1, 0u);
  f.tcp.base.vt->decode(&f.tcp.base, part2, sizeof part2, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(0u, f.n_errors);
  ASSERT_EQ(1u, f.n_responded); /* header complete: response started */
  ASSERT_EQ(1u, f.responded[0]);
  PASS();
}

/* contract: njs flush() — residual state dropped */
TEST tcp_decode_flush_drops_partial(void) {
  tcp_fix_t f;
  tcp_fix_init(&f);
  static const uint8_t frame[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x06,
                                  0x01, 0x03, 0x00, 0x00, 0x00, 0x05};
  f.tcp.base.vt->decode(&f.tcp.base, frame, 7u, 0u);
  f.tcp.base.vt->flush(&f.tcp.base);
  f.tcp.base.vt->decode(&f.tcp.base, frame + 7, sizeof frame - 7u, 0u);
  ASSERT_EQ(0u, f.n_frames); /* the first half is gone: no phantom frame */
  PASS();
}

SUITE(proto_tcp_suite) {
  RUN_TEST(tcp_encode_mbap_header);
  RUN_TEST(tcp_encode_explicit_tid);
  RUN_TEST(tcp_decode_complete_frame);
  RUN_TEST(tcp_decode_split_frame);
  RUN_TEST(tcp_decode_exception_frame);
  RUN_TEST(tcp_decode_invalid_protocol_id);
  RUN_TEST(tcp_decode_invalid_protocol_id_split);
  RUN_TEST(tcp_decode_invalid_length_field);
  RUN_TEST(tcp_decode_back_to_back_frames);
  RUN_TEST(tcp_decode_buffers_trailing_partial);
  RUN_TEST(tcp_decode_incomplete_waits_quietly);
  RUN_TEST(tcp_decode_flush_drops_partial);
}

#else
SUITE(proto_tcp_suite) {}
#endif
