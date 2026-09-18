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

/* Slice 0.6 — ADU fingerprint.
 *
 * Contract: same request -> same fingerprint, different request ->
 * different fingerprint; the fingerprint never goes on the wire, so the
 * algorithm is free (FNV-1a; njs uses MurmurHash3, not matched) +
 * include/cmodbus/base.h:127-128 (MB_QUEUE_DEDUPLICATE keys queued
 * requests on the ADU fingerprint).
 */
#include "cmodbus/base.h"
#include "greatest.h"
#include "internal/fp.h"

/* contract: determinism — identical (unit, fc, pdu) tuples hash equal;
 * this is what makes dedup possible at all */
TEST fingerprint_is_deterministic(void) {
  static const uint8_t pdu[] = {0x00, 0x6b, 0x00, 0x03};
  const uint32_t a = mbi_fp32(0x11, MB_FC_READ_HOLDING, pdu, sizeof pdu);
  const uint32_t b = mbi_fp32(0x11, MB_FC_READ_HOLDING, pdu, sizeof pdu);
  ASSERT_EQ_FMT(a, b, "%u");
  PASS();
}

/* contract: the unit byte is part of the identity — same PDU addressed to
 * a different unit is a different request */
TEST fingerprint_covers_unit(void) {
  static const uint8_t pdu[] = {0x00, 0x6b, 0x00, 0x03};
  const uint32_t a = mbi_fp32(0x11, MB_FC_READ_HOLDING, pdu, sizeof pdu);
  const uint32_t b = mbi_fp32(0x12, MB_FC_READ_HOLDING, pdu, sizeof pdu);
  ASSERT(a != b);
  PASS();
}

/* contract: the function code is part of the identity */
TEST fingerprint_covers_fc(void) {
  static const uint8_t pdu[] = {0x00, 0x6b, 0x00, 0x03};
  const uint32_t a = mbi_fp32(0x11, MB_FC_READ_HOLDING, pdu, sizeof pdu);
  const uint32_t b = mbi_fp32(0x11, MB_FC_READ_INPUT, pdu, sizeof pdu);
  ASSERT(a != b);
  PASS();
}

/* contract: every payload byte is part of the identity — flipping any one
 * byte changes the fingerprint (addr/count/value windows must not
 * collapse) */
TEST fingerprint_covers_every_payload_byte(void) {
  static const uint8_t pdu[] = {0x00, 0x00, 0x00, 0x0a, 0x02, 0xcd, 0x01};
  const uint32_t base =
      mbi_fp32(0x11, MB_FC_WRITE_MULTI_COILS, pdu, sizeof pdu);
  for (size_t i = 0u; i < sizeof pdu; i++) {
    uint8_t mutated[sizeof pdu];
    for (size_t j = 0u; j < sizeof pdu; j++) {
      mutated[j] = pdu[j];
    }
    mutated[i] ^= 0x01u;
    ASSERT(base !=
           mbi_fp32(0x11, MB_FC_WRITE_MULTI_COILS, mutated, sizeof mutated));
  }
  PASS();
}

/* contract: length is part of the identity — a request and its zero-padded
 * extension must not collapse (different byte counts on the wire) */
TEST fingerprint_covers_length(void) {
  static const uint8_t short_pdu[] = {0x00, 0x6b, 0x00, 0x03};
  static const uint8_t long_pdu[] = {0x00, 0x6b, 0x00, 0x03, 0x00};
  const uint32_t a =
      mbi_fp32(0x11, MB_FC_READ_HOLDING, short_pdu, sizeof short_pdu);
  const uint32_t b =
      mbi_fp32(0x11, MB_FC_READ_HOLDING, long_pdu, sizeof long_pdu);
  ASSERT(a != b);
  PASS();
}

/* contract: a parameterless request (e.g. FC 17 Report Server ID) still
 * fingerprints — unit + fc alone */
TEST fingerprint_handles_empty_pdu(void) {
  const uint32_t a = mbi_fp32(0x11, MB_FC_REPORT_SERVER_ID, NULL, 0u);
  const uint32_t b = mbi_fp32(0x11, MB_FC_REPORT_SERVER_ID, NULL, 0u);
  const uint32_t c = mbi_fp32(0x12, MB_FC_REPORT_SERVER_ID, NULL, 0u);
  ASSERT_EQ_FMT(a, b, "%u");
  ASSERT(a != c);
  PASS();
}

SUITE(fp_suite) {
  RUN_TEST(fingerprint_is_deterministic);
  RUN_TEST(fingerprint_covers_unit);
  RUN_TEST(fingerprint_covers_fc);
  RUN_TEST(fingerprint_covers_every_payload_byte);
  RUN_TEST(fingerprint_covers_length);
  RUN_TEST(fingerprint_handles_empty_pdu);
}
