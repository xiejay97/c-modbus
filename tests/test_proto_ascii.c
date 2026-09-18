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

/* Slice 3.1 — the ASCII protocol layer (internal/proto_ascii.*).
 *
 * Contract: njs src/layers/protocol/ascii-protocol-layer.ts + its tests,
 * V1.1b3 §2.5.2 (':' + hex body + LRC + CRLF), include/cmodbus/base.h:179-186
 * (the five ASCII frame errors).
 *
 * Port note: the njs layer buffers the raw hex characters and decodes at
 * the terminator; this port decodes incrementally into the decoded-byte
 * buffer (half the RAM) — the error raw payload therefore carries decoded
 * bytes, and the LRC check uses the njs lrc.test.ts sum≡0 property.
 */
#include <string.h>

#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/proto_ascii.h"

#if MB_CONF_PROTO_ASCII

/* ---- Recording host ---- */
typedef struct {
  uint8_t unit;
  uint8_t fc;
  uint8_t pdu[256];
  size_t pdu_len;
} frame_rec_t;

typedef struct {
  mbi_proto_ascii_t ascii;
  frame_rec_t frames[8];
  size_t n_frames;
  mb_frame_err_t errors[8];
  size_t n_errors;
} ascii_fix_t;

static void rec_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                         const uint8_t* pdu, size_t pdu_len) {
  ascii_fix_t* f = (ascii_fix_t*)ctx;
  frame_rec_t* r = &f->frames[f->n_frames++];
  (void)tid;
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
  ascii_fix_t* f = (ascii_fix_t*)ctx;
  f->errors[f->n_errors++] = err;
}

static void ascii_fix_init(ascii_fix_t* f, const mb_ascii_opts_t* opts) {
  memset(f, 0, sizeof *f);
  static const mb_ascii_opts_t strict;
  const mbi_proto_host_t host = {
      .ctx = f,
      .on_frame = rec_on_frame,
      .on_frame_error = rec_on_frame_error,
      .on_responded = NULL,
  };
  mbi_ascii_init(&f->ascii, &host, opts != NULL ? opts : &strict);
}

/* contract: njs "should encode a frame with a valid LRC" — ':' + uppercase
 * hex of unit+FC+PDU+LRC + CRLF (V1.1b3 §2.5.2) */
TEST ascii_encode_known_vector(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a};
  static const uint8_t expected[] = ":01030000000AF2\r\n";
  uint8_t out[24];
  const size_t n =
      f.ascii.base.vt->encode(&f.ascii.base, out, sizeof out, 0x01,
                              MB_FC_READ_HOLDING, pdu, sizeof pdu, 0u);
  ASSERT_EQ(sizeof expected - 1u, n);
  ASSERT_MEM_EQ(expected, out, sizeof expected - 1u);
  PASS();
}

/* contract: njs "should parse a complete response frame via the fast path
 * (MASTER)" — a complete frame in one chunk fires on_frame with the
 * decoded PDU */
TEST ascii_decode_complete_frame(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":010302002BCF\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x01, f.frames[0].unit);
  ASSERT_EQ(0x03, f.frames[0].fc);
  static const uint8_t pdu[] = {0x02, 0x00, 0x2b};
  ASSERT_EQ(3u, f.frames[0].pdu_len);
  ASSERT_MEM_EQ(pdu, f.frames[0].pdu, sizeof pdu);
  ASSERT_EQ(0u, f.n_errors);
  PASS();
}

/* contract: njs "should reassemble a response frame split across multiple
 * data chunks" */
TEST ascii_decode_split_chunks(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":010302002BCF\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, 5u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  f.ascii.base.vt->decode(&f.ascii.base, frame + 5, sizeof frame - 1u - 5u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x2b, f.frames[0].pdu[2]);
  PASS();
}

/* contract: njs "should parse an exception response" */
TEST ascii_decode_exception_frame(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":0183027A\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x83, f.frames[0].fc);
  ASSERT_EQ(1u, f.frames[0].pdu_len);
  ASSERT_EQ(0x02, f.frames[0].pdu[0]);
  PASS();
}

/* contract: base.h:181-182 + njs "should reject a frame with a bad LRC" —
 * LRC mismatch reports MB_FRAME_ERR_LRC and drops the frame */
TEST ascii_decode_bad_lrc_drops_frame(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":01030000000AF3\r\n"; /* F2 -> F3 */
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_LRC, f.errors[0]);
  PASS();
}

/* contract: base.h:179-181 + njs "should emit a framing error for illegal
 * hex characters" */
TEST ascii_decode_invalid_hex_char(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":0103XX000AF2\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_HEX_CHAR, f.errors[0]);
  PASS();
}

/* contract: base.h:182-183 — hex body over 512 chars is TOO_LONG */
TEST ascii_decode_frame_too_long(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  uint8_t frame[1u + 513u];
  frame[0] = ':';
  memset(frame + 1, '0', 513u);
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_TOO_LONG, f.errors[0]);
  PASS();
}

/* contract: base.h:183-184 — hex body under 6 chars is LEN_SHORT */
TEST ascii_decode_frame_too_short(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":0103\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_LEN_SHORT, f.errors[0]);
  PASS();
}

/* contract: base.h:184-186 — odd hex char count is LEN_INVALID */
TEST ascii_decode_frame_odd_length(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":0103005\r\n"; /* 7 hex chars */
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_LEN_INVALID, f.errors[0]);
  PASS();
}

/* contract: njs lenientHex — lowercase is accepted when lenient... */
TEST ascii_decode_lowercase_lenient(void) {
  ascii_fix_t f;
  const mb_ascii_opts_t lenient = {.lenient_hex = 1u};
  ascii_fix_init(&f, &lenient);
  static const uint8_t frame[] = ":01030000000af2\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x0a, f.frames[0].pdu[3]);
  PASS();
}

/* ...and rejected (HEX_CHAR) when strict — njs "should reject lowercase
 * hex digits when lenientHex is disabled" */
TEST ascii_decode_lowercase_strict_rejected(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t frame[] = ":01030000000af2\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_HEX_CHAR, f.errors[0]);
  PASS();
}

/* contract: njs "should emit a framing error for an incomplete frame
 * without CRLF" — an unterminated frame never fires; a following complete
 * frame parses normally */
TEST ascii_decode_unterminated_frame_never_fires(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t partial[] = ":01030000000AF2"; /* no CRLF */
  f.ascii.base.vt->decode(&f.ascii.base, partial, sizeof partial - 1u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(0u, f.n_errors);
  static const uint8_t frame[] = ":010302002BCF\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(1u, f.n_frames);
  PASS();
}

/* contract: njs resync — a ':' anywhere restarts reception; a garbage
 * burst mid-frame errors once and the next frame parses */
TEST ascii_decode_colon_resyncs(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  /* garbage mid-frame, then a fresh ':' restarts; valid frame follows */
  static const uint8_t buf[] = ":0103ZZ:01030000000AF2\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, buf, sizeof buf - 1u, 0u);
  ASSERT_EQ(1u, f.n_errors); /* the ZZ burst: HEX_CHAR */
  ASSERT_EQ(MB_FRAME_ERR_HEX_CHAR, f.errors[0]);
  ASSERT_EQ(1u, f.n_frames); /* the resynced frame parsed */
  ASSERT_EQ(0x03, f.frames[0].fc);
  PASS();
}

/* contract: njs flush() — a partial frame is dropped */
TEST ascii_decode_flush_drops_partial(void) {
  ascii_fix_t f;
  ascii_fix_init(&f, NULL);
  static const uint8_t partial[] = ":010302";
  f.ascii.base.vt->decode(&f.ascii.base, partial, sizeof partial - 1u, 0u);
  f.ascii.base.vt->flush(&f.ascii.base);
  static const uint8_t frame[] = ":010302002BCF\r\n";
  f.ascii.base.vt->decode(&f.ascii.base, frame, sizeof frame - 1u, 0u);
  ASSERT_EQ(1u, f.n_frames); /* no leakage from the partial */
  PASS();
}

SUITE(proto_ascii_suite) {
  RUN_TEST(ascii_encode_known_vector);
  RUN_TEST(ascii_decode_complete_frame);
  RUN_TEST(ascii_decode_split_chunks);
  RUN_TEST(ascii_decode_exception_frame);
  RUN_TEST(ascii_decode_bad_lrc_drops_frame);
  RUN_TEST(ascii_decode_invalid_hex_char);
  RUN_TEST(ascii_decode_frame_too_long);
  RUN_TEST(ascii_decode_frame_too_short);
  RUN_TEST(ascii_decode_frame_odd_length);
  RUN_TEST(ascii_decode_lowercase_lenient);
  RUN_TEST(ascii_decode_lowercase_strict_rejected);
  RUN_TEST(ascii_decode_unterminated_frame_never_fires);
  RUN_TEST(ascii_decode_colon_resyncs);
  RUN_TEST(ascii_decode_flush_drops_partial);
}

#else
SUITE(proto_ascii_suite) {}
#endif
