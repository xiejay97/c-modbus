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

/* Slices 1.1-1.4 — the RTU protocol layer (internal/proto_rtu.*).
 *
 * Contract: njs src/layers/protocol/rtu-protocol-layer.ts + its tests
 * (ported vectors), V1.1b3 §2.5.1 (RTU framing: unit + FC + PDU + CRC16
 * little-endian, t3.5/t1.5 silence), include/cmodbus/base.h:174-190 (frame
 * error classification; CRC mismatches are dropped silently, never
 * reported).
 */
#include <string.h>

#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/crc.h"
#include "internal/proto_rtu.h"

#if MB_CONF_PROTO_RTU

/* ---- Recording host: captures every upcall for assertions ---- */
typedef struct {
  uint16_t tid;
  uint8_t unit;
  uint8_t fc;
  uint8_t pdu[256];
  size_t pdu_len;
} frame_rec_t;

typedef struct {
  mb_frame_err_t err;
  size_t len; /* raw byte count; content is not asserted */
} error_rec_t;

typedef struct {
  mbi_proto_rtu_t rtu;
  mbi_fc_frames_t fcs;
  frame_rec_t frames[8];
  size_t n_frames;
  error_rec_t errors[8];
  size_t n_errors;
  uint16_t responded[8];
  size_t n_responded;
} rtu_fix_t;

static void rec_on_frame(void* ctx, uint16_t tid, uint8_t unit, uint8_t fc,
                         const uint8_t* pdu, size_t pdu_len) {
  rtu_fix_t* f = (rtu_fix_t*)ctx;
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
  rtu_fix_t* f = (rtu_fix_t*)ctx;
  (void)data;
  error_rec_t* r = &f->errors[f->n_errors++];
  r->err = err;
  r->len = len;
}

static void rec_on_responded(void* ctx, uint16_t tid) {
  rtu_fix_t* f = (rtu_fix_t*)ctx;
  f->responded[f->n_responded++] = tid;
}

static void rtu_fix_init(rtu_fix_t* f, mbi_role_t role,
                         const mb_rtu_opts_t* opts) {
  memset(f, 0, sizeof *f);
  static const mb_rtu_opts_t timing_off;
  const mbi_proto_host_t host = {
      .ctx = f,
      .on_frame = rec_on_frame,
      .on_frame_error = rec_on_frame_error,
      .on_responded = rec_on_responded,
  };
  mbi_rtu_init(&f->rtu, &host, role, opts != NULL ? opts : &timing_off,
               &f->fcs);
}

/* contract: njs rtu-protocol-layer.test.ts "should encode a frame with a
 * valid CRC" — frame = unit + FC + PDU + CRC16 little-endian (V1.1b3
 * §2.5.1.2); the known vector below pins the exact wire bytes */
#if MB_CONF_MASTER
TEST rtu_encode_known_vector(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a};
  static const uint8_t expected[] = {0x01, 0x03, 0x00, 0x00,
                                     0x00, 0x0a, 0xc5, 0xcd};
  uint8_t out[16];

  const size_t n =
      f.rtu.base.vt->encode(&f.rtu.base, out, sizeof out, 0x01,
                            MB_FC_READ_HOLDING, pdu, sizeof pdu, 0u /* tid */);
  ASSERT_EQ(8u, n);
  ASSERT_MEM_EQ(expected, out, sizeof expected);
  PASS();
}
#endif

/* contract: njs rtu-protocol-layer.ts encode — "transaction: Ignored by
 * RTU; present only for signature compatibility" */
#if MB_CONF_MASTER
TEST rtu_encode_ignores_transaction_id(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a};
  uint8_t a[16];
  uint8_t b[16];

  const size_t na = f.rtu.base.vt->encode(
      &f.rtu.base, a, sizeof a, 0x01, MB_FC_READ_HOLDING, pdu, sizeof pdu, 0u);
  const size_t nb =
      f.rtu.base.vt->encode(&f.rtu.base, b, sizeof b, 0x01, MB_FC_READ_HOLDING,
                            pdu, sizeof pdu, 0xbeefu);
  ASSERT_EQ(na, nb);
  ASSERT_MEM_EQ(a, b, na);
  PASS();
}
#endif

/* contract: V1.1b3 §6.17 — a parameterless request (FC 17) encodes as
 * unit + FC + CRC */
#if MB_CONF_MASTER
TEST rtu_encode_empty_pdu(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t expected[] = {0x05, 0x11, 0xc2, 0xec};
  uint8_t out[16];

  const size_t n = f.rtu.base.vt->encode(&f.rtu.base, out, sizeof out, 0x05,
                                         MB_FC_REPORT_SERVER_ID, NULL, 0u, 0u);
  ASSERT_EQ(4u, n);
  ASSERT_MEM_EQ(expected, out, sizeof expected);
  PASS();
}
#endif

/* contract: njs rtu-protocol-layer.test.ts "should use the large-payload
 * encode path" — payloads beyond the small-copy path encode identically
 * (the whole frame validates to CRC residue 0) */
#if MB_CONF_MASTER
TEST rtu_encode_large_pdu(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  uint8_t pdu[64];
  for (size_t i = 0u; i < sizeof pdu; i++) {
    pdu[i] = (uint8_t)i;
  }
  uint8_t out[80];

  const size_t n =
      f.rtu.base.vt->encode(&f.rtu.base, out, sizeof out, 0x11,
                            MB_FC_READ_HOLDING, pdu, sizeof pdu, 0u);
  ASSERT_EQ(4u + sizeof pdu, n);
  ASSERT_EQ(0x11, out[0]);
  ASSERT_EQ(MB_FC_READ_HOLDING, out[1]);
  ASSERT_MEM_EQ(pdu, out + 2, sizeof pdu);
  /* the trailing CRC validates the whole frame (phase-0 residue property) */
  ASSERT_EQ(0u, mbi_crc16(out, n));
  PASS();
}
#endif

/* contract: internal/proto.h — encode returns 0 when the output buffer is
 * too small or the PDU exceeds the protocol maximum (253) */
#if MB_CONF_MASTER
TEST rtu_encode_rejects_overflow(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a};
  uint8_t out[300];

  /* need 8, give 7 */
  ASSERT_EQ(0u, f.rtu.base.vt->encode(&f.rtu.base, out, 7u, 0x01,
                                      MB_FC_READ_HOLDING, pdu, sizeof pdu, 0u));
  /* PDU beyond the 253-byte RTU ceiling */
  ASSERT_EQ(0u, f.rtu.base.vt->encode(&f.rtu.base, out, sizeof out, 0x01,
                                      MB_FC_READ_HOLDING, out, 254u, 0u));
  PASS();
}
#endif

/* contract: internal/proto.h — the vtable publishes the RTU max frame
 * length (unit 1 + PDU 253 + CRC 2 = 256, njs MAX_FRAME_LENGTH) */
TEST rtu_vtable_publishes_max_frame_len(void) {
  ASSERT_EQ(256u, mbi_rtu_vtable.max_frame_len);
  PASS();
}

/* ================= slice 1.2 — decode ================= */

/* Master-role response fixture: 01 03 04 12 34 56 78 81 07 (CRC-valid). */
#if MB_CONF_MASTER
static const uint8_t resp_frame[] = {0x01, 0x03, 0x04, 0x12, 0x34,
                                     0x56, 0x78, 0x81, 0x07};
#endif

/* contract: njs "should parse a complete response frame via the fast path
 * (MASTER)" — a complete frame in one chunk fires on_frame once with the
 * PDU stripped of unit/FC/CRC */
#if MB_CONF_MASTER
TEST rtu_decode_complete_response_frame(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, sizeof resp_frame, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0u, f.frames[0].tid); /* tid is TCP-only */
  ASSERT_EQ(0x01, f.frames[0].unit);
  ASSERT_EQ(0x03, f.frames[0].fc);
  static const uint8_t pdu[] = {0x04, 0x12, 0x34, 0x56, 0x78};
  ASSERT_EQ(sizeof pdu, f.frames[0].pdu_len);
  ASSERT_MEM_EQ(pdu, f.frames[0].pdu, sizeof pdu);
  ASSERT_EQ(0u, f.n_errors);
  PASS();
}
#endif

/* contract: njs "should reassemble a response frame split across multiple
 * data chunks" — trailing bytes stay in the residual buffer until the
 * frame completes */
#if MB_CONF_MASTER
TEST rtu_decode_reassembles_split_chunks(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 4u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame + 4, sizeof resp_frame - 4u,
                        0u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x03, f.frames[0].fc);
  PASS();
}
#endif

/* contract: njs "should parse an exception response" — exception frames
 * (fc | 0x80) are fixed-length 5 on the master side */
#if MB_CONF_MASTER
TEST rtu_decode_exception_response(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t frame[] = {0x02, 0x84, 0x03, 0xf3, 0x01};
  f.rtu.base.vt->decode(&f.rtu.base, frame, sizeof frame, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x02, f.frames[0].unit);
  ASSERT_EQ(0x84, f.frames[0].fc);
  ASSERT_EQ(1u, f.frames[0].pdu_len);
  ASSERT_EQ(0x03, f.frames[0].pdu[0]);
  PASS();
}
#endif

/* contract: base.h:174-177 — RTU CRC mismatches are dropped silently (the
 * CRC confirms frame boundaries): no frame, no error event */
#if MB_CONF_MASTER
TEST rtu_decode_bad_crc_dropped_silently(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  uint8_t bad[sizeof resp_frame];
  memcpy(bad, resp_frame, sizeof bad);
  bad[sizeof bad - 1u] ^= 0xffu; /* corrupt the CRC */
  f.rtu.base.vt->decode(&f.rtu.base, bad, sizeof bad, 0u);

  ASSERT_EQ(0u, f.n_frames);
  ASSERT_EQ(0u, f.n_errors);
  PASS();
}
#endif

/* contract: njs rtu-protocol-layer.ts resync tests ("should skip leading
 * garbage bytes and parse the following frame") — the sliding window walks
 * past undecodable bytes */
#if MB_CONF_MASTER
TEST rtu_decode_skips_garbage_prefix(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t buf[] = {0xff, 0xff, 0x01, 0x03, 0x04, 0x12,
                                0x34, 0x56, 0x78, 0x81, 0x07};
  f.rtu.base.vt->decode(&f.rtu.base, buf, sizeof buf, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x01, f.frames[0].unit);
  ASSERT_EQ(5u, f.frames[0].pdu_len);
  PASS();
}
#endif

/* contract: coalesced frames in one chunk each fire on_frame, in wire
 * order (njs parse loop advances by frame length) */
#if MB_CONF_MASTER
TEST rtu_decode_coalesced_frames_in_order(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  static const uint8_t buf[] = {0x01, 0x03, 0x04, 0x12, 0x34, 0x56, 0x78,
                                0x81, 0x07, 0x02, 0x84, 0x03, 0xf3, 0x01};
  f.rtu.base.vt->decode(&f.rtu.base, buf, sizeof buf, 0u);

  ASSERT_EQ(2u, f.n_frames);
  ASSERT_EQ(0x01, f.frames[0].unit);
  ASSERT_EQ(0x03, f.frames[0].fc);
  ASSERT_EQ(0x02, f.frames[1].unit);
  ASSERT_EQ(0x84, f.frames[1].fc);
  PASS();
}
#endif

#if MB_CONF_SLAVE
/* contract: njs "should parse a complete request frame via the fast path
 * (SLAVE)" — the slave role predicts request lengths from REQ_TABLE */
TEST rtu_decode_slave_request_fixed_length(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_SLAVE, NULL);
  static const uint8_t frame[] = {0x01, 0x03, 0x00, 0x00,
                                  0x00, 0x0a, 0xc5, 0xcd};
  f.rtu.base.vt->decode(&f.rtu.base, frame, sizeof frame, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x03, f.frames[0].fc);
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a};
  ASSERT_MEM_EQ(pdu, f.frames[0].pdu, sizeof pdu);
  PASS();
}

/* contract: variable-length standard FCs resolve via the prediction
 * tables (njs REQ_TABLE byte-count form: frame = base + buf[offset]) —
 * FC16 request: total = 9 + byte_count(at offset 6) = 13 */
TEST rtu_decode_slave_variable_length_fc16(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_SLAVE, NULL);
  static const uint8_t frame[] = {0x01, 0x10, 0x00, 0x00, 0x00, 0x02, 0x04,
                                  0x0a, 0x0b, 0x0c, 0x0d, 0x45, 0x70};
  f.rtu.base.vt->decode(&f.rtu.base, frame, 8u, 0u); /* split at the bc */
  ASSERT_EQ(0u, f.n_frames);
  f.rtu.base.vt->decode(&f.rtu.base, frame + 8, sizeof frame - 8u, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x10, f.frames[0].fc);
  ASSERT_EQ(9u, f.frames[0].pdu_len);
  PASS();
}

/* contract: njs "should support custom function code length predictors" —
 * a registered custom FC frames via its registration (fixed_pdu_len) */
TEST rtu_decode_custom_fc_predictor(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_SLAVE, NULL);
  f.fcs.entries[0].fc = 0x65;
  f.fcs.entries[0].fixed_pdu_len = 2;
  f.fcs.entries[0].frame_len = NULL;
  f.fcs.len = 1u;
  static const uint8_t frame[] = {0x07, 0x65, 0xaa, 0xbb, 0x2f, 0x9c};
  f.rtu.base.vt->decode(&f.rtu.base, frame, sizeof frame, 0u);

  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0x07, f.frames[0].unit);
  ASSERT_EQ(0x65, f.frames[0].fc);
  ASSERT_EQ(2u, f.frames[0].pdu_len);
  ASSERT_EQ(0xaa, f.frames[0].pdu[0]);
  PASS();
}
#endif /* MB_CONF_SLAVE */

/* contract: njs "should clear residual state on flush" — flush() drops a
 * buffered partial frame; decoding resumes cleanly */
#if MB_CONF_MASTER
TEST rtu_decode_flush_drops_partial_frame(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 4u, 0u);
  ASSERT_EQ(0u, f.n_frames);
  f.rtu.base.vt->flush(&f.rtu.base);
  /* the first 4 bytes are gone: feeding the rest must NOT make a frame */
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame + 4, sizeof resp_frame - 4u,
                        0u);
  ASSERT_EQ(0u, f.n_frames);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, sizeof resp_frame, 0u);
  ASSERT_EQ(1u, f.n_frames);
  PASS();
}
#endif

/* ================= slices 1.3/1.4 — silence timing ================= */

/* t3.5 = 1000us, t1.5 = 500us; strict per fixture */
#if MB_CONF_MASTER
static const mb_rtu_opts_t timing = {1000u, 500u, 0u};
#endif
#if MB_CONF_MASTER
static const mb_rtu_opts_t timing_strict = {1000u, 500u, 1u};
#endif

/* contract: njs "should emit a framing error after t3.5 silence on
 * incomplete data" — a gap > t3.5 before the next chunk drops the partial
 * frame with MB_FRAME_ERR_T35_TIMEOUT, and the new chunk is parsed fresh */
#if MB_CONF_MASTER
TEST rtu_t35_gap_drops_partial_and_reports(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  ASSERT_EQ(0u, f.n_frames);

  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, sizeof resp_frame, 2500u);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_T35_TIMEOUT, f.errors[0].err);
  ASSERT_EQ(3u, f.errors[0].len); /* the dropped partial frame */
  ASSERT_EQ(1u, f.n_frames);      /* the fresh chunk parsed standalone */
  PASS();
}
#endif

/* contract: njs rtu-protocol-layer.ts — the t3.5 deadline is armed only
 * while a partial frame is buffered, and expiring it drops the partial
 * (MB_FRAME_ERR_T35_TIMEOUT) */
#if MB_CONF_MASTER
TEST rtu_expire_fires_t35_only_when_due(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing);
  ASSERT_EQ(MBI_DEADLINE_NONE, f.rtu.base.vt->next_deadline(&f.rtu.base));

  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  ASSERT_EQ_FMT((unsigned long long)2000u,
                (unsigned long long)f.rtu.base.vt->next_deadline(&f.rtu.base),
                "%llu");

  f.rtu.base.vt->expire(&f.rtu.base, 1999u); /* not yet */
  ASSERT_EQ(0u, f.n_errors);
  f.rtu.base.vt->expire(&f.rtu.base, 2000u); /* due */
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_T35_TIMEOUT, f.errors[0].err);
  ASSERT_EQ(3u, f.errors[0].len);
  ASSERT_EQ(MBI_DEADLINE_NONE, f.rtu.base.vt->next_deadline(&f.rtu.base));
  PASS();
}
#endif

/* contract: njs "should allow a t1.5 gap and continue parsing when strict
 * timing is disabled" — a gap in (t1.5, t3.5] marks the frame but does not
 * drop it */
#if MB_CONF_MASTER
TEST rtu_t15_gap_lenient_still_parses(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame + 3, sizeof resp_frame - 3u,
                        1600u); /* gap 600: t1.5 < gap <= t3.5 */
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(0u, f.n_errors);
  PASS();
}
#endif

/* contract: njs "should emit a t1.5 error in strict timing mode" + the
 * drop logic — a t1.5 gap inside the frame reports
 * MB_FRAME_ERR_T15_TIMEOUT and the frame is discarded even though the CRC
 * is valid (base.h:187-188) */
#if MB_CONF_MASTER
TEST rtu_t15_gap_strict_drops_frame(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing_strict);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame + 3, sizeof resp_frame - 3u,
                        1600u);
  ASSERT_EQ(1u, f.n_errors);
  ASSERT_EQ(MB_FRAME_ERR_T15_TIMEOUT, f.errors[0].err);
  ASSERT_EQ(0u, f.n_frames); /* dropped despite valid CRC */
  PASS();
}
#endif

/* contract: a completed frame disarms the silence deadline — nothing
 * pending afterwards (njs arms the timer only while residual bytes
 * remain) */
#if MB_CONF_MASTER
TEST rtu_deadline_disarmed_after_complete_frame(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, sizeof resp_frame, 1000u);
  ASSERT_EQ(1u, f.n_frames);
  ASSERT_EQ(MBI_DEADLINE_NONE, f.rtu.base.vt->next_deadline(&f.rtu.base));
  PASS();
}
#endif

/* contract: njs "should clear active t1.5 and t3.5 timers on flush" */
#if MB_CONF_MASTER
TEST rtu_flush_disarms_deadline(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, &timing);
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  ASSERT(f.rtu.base.vt->next_deadline(&f.rtu.base) != MBI_DEADLINE_NONE);
  f.rtu.base.vt->flush(&f.rtu.base);
  ASSERT_EQ(MBI_DEADLINE_NONE, f.rtu.base.vt->next_deadline(&f.rtu.base));
  PASS();
}
#endif

/* contract: njs "should handle t3.5 === 0 (timing disabled) and parse
 * immediately" + base.h:99-104 — frame_gap_us == 0 disables all silence
 * timing: no deadline, expire() inert */
#if MB_CONF_MASTER
TEST rtu_timing_disabled_when_frame_gap_zero(void) {
  rtu_fix_t f;
  rtu_fix_init(&f, MBI_ROLE_MASTER, NULL); /* zeros = timing off */
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame, 3u, 1000u);
  ASSERT_EQ(MBI_DEADLINE_NONE, f.rtu.base.vt->next_deadline(&f.rtu.base));
  f.rtu.base.vt->expire(&f.rtu.base, 1000000u);
  ASSERT_EQ(0u, f.n_errors);
  /* and the partial survives arbitrarily long silences */
  f.rtu.base.vt->decode(&f.rtu.base, resp_frame + 3, sizeof resp_frame - 3u,
                        2000000u);
  ASSERT_EQ(1u, f.n_frames);
  PASS();
}
#endif

SUITE(proto_rtu_suite) {
#if MB_CONF_MASTER
  RUN_TEST(rtu_encode_known_vector);
  RUN_TEST(rtu_encode_ignores_transaction_id);
  RUN_TEST(rtu_encode_empty_pdu);
  RUN_TEST(rtu_encode_large_pdu);
  RUN_TEST(rtu_encode_rejects_overflow);
#endif
  RUN_TEST(rtu_vtable_publishes_max_frame_len);
#if MB_CONF_MASTER
  RUN_TEST(rtu_decode_complete_response_frame);
  RUN_TEST(rtu_decode_reassembles_split_chunks);
  RUN_TEST(rtu_decode_exception_response);
  RUN_TEST(rtu_decode_bad_crc_dropped_silently);
  RUN_TEST(rtu_decode_skips_garbage_prefix);
  RUN_TEST(rtu_decode_coalesced_frames_in_order);
#endif
#if MB_CONF_SLAVE
  RUN_TEST(rtu_decode_slave_request_fixed_length);
  RUN_TEST(rtu_decode_slave_variable_length_fc16);
  RUN_TEST(rtu_decode_custom_fc_predictor);
#endif
#if MB_CONF_MASTER
  RUN_TEST(rtu_decode_flush_drops_partial_frame);
  RUN_TEST(rtu_t35_gap_drops_partial_and_reports);
  RUN_TEST(rtu_expire_fires_t35_only_when_due);
  RUN_TEST(rtu_t15_gap_lenient_still_parses);
  RUN_TEST(rtu_t15_gap_strict_drops_frame);
  RUN_TEST(rtu_deadline_disarmed_after_complete_frame);
  RUN_TEST(rtu_flush_disarms_deadline);
  RUN_TEST(rtu_timing_disabled_when_frame_gap_zero);
#endif
}

#else
SUITE(proto_rtu_suite) {}
#endif
