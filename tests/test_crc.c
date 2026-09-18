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

/* Slice 0.4 — CRC16 (Modbus) and LRC.
 *
 * Contract: mb_config.h MB_CONF_CRC_TABLE selects between the
 * table-driven and bitwise implementations — both must agree on the
 * known vectors + njs src/utils/crc.test.ts (empty range = seed 0xFFFF;
 * frame + CRC validates to 0; crcDual matches crcFixed) +
 * njs src/utils/lrc.test.ts (byte sum ≡ 0 mod 256; empty range = 0).
 */
#include <string.h>

#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/crc.h"

/* contract: CRC-16/MODBUS standard check value (poly 0x8005 reflected =
 * 0xA001, init 0xFFFF, no final XOR): CRC("123456789") = 0x4B37 */
TEST crc16_known_check_vector(void) {
  static const uint8_t s[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  ASSERT_EQ(0x4b37, mbi_crc16(s, sizeof s));
  PASS();
}

/* contract: njs crc.test.ts — an empty range yields the seed 0xFFFF */
TEST crc16_empty_range_is_seed(void) {
  ASSERT_EQ(0xffff, mbi_crc16(NULL, 0u));
  PASS();
}

/* contract: njs crc.test.ts — appending the CRC little-endian (wire order,
 * V1.1b3 §2.5.1.2) makes the whole frame validate to zero */
TEST crc16_appended_little_endian_validates_to_zero(void) {
  static const uint8_t body[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0a};
  const uint16_t crc = mbi_crc16(body, sizeof body);
  uint8_t frame[8];
  memcpy(frame, body, sizeof body);
  frame[6] = (uint8_t)(crc & 0xffu);
  frame[7] = (uint8_t)(crc >> 8);
  ASSERT_EQ(0, mbi_crc16(frame, sizeof frame));
  PASS();
}

/* contract: njs crc.test.ts ("should match crcDual when the range is
 * split") — the dual-segment form sweeps residual + fresh bytes as if
 * concatenated; here: at EVERY split point, not just one */
TEST crc16_dual_matches_single_at_every_split(void) {
  static const uint8_t data[] = {0x11, 0x03, 0x00, 0x6b, 0x00,
                                 0x03, 0xa5, 0x40, 0x00, 0xff};
  const uint16_t whole = mbi_crc16(data, sizeof data);
  for (size_t split = 0u; split <= sizeof data; split++) {
    ASSERT_EQ_FMT(
        whole, mbi_crc16_dual(data, split, data + split, sizeof data - split),
        "%d");
  }
  PASS();
}

#if MB_CONF_CRC_TABLE
/* contract: mb_config.h MB_CONF_CRC_TABLE=1 — table and bitwise
 * implementations agree; the dispatch picks the table. Deterministic
 * LCG bytes, no rand() (cert-msc32). */
TEST crc16_table_matches_bitwise(void) {
  uint8_t buf[256];
  uint32_t x = 0x12345678u;
  for (size_t i = 0u; i < sizeof buf; i++) {
    x = (x * 1103515245u) + 12345u;
    buf[i] = (uint8_t)(x >> 16);
  }
  for (size_t len = 0u; len <= sizeof buf; len++) {
    const uint16_t bitwise = mbi_crc16_bitwise(buf, len);
    ASSERT_EQ_FMT(bitwise, mbi_crc16_table(buf, len), "%d");
    ASSERT_EQ_FMT(bitwise, mbi_crc16(buf, len), "%d");
  }
  PASS();
}
#else
/* contract: mb_config.h MB_CONF_CRC_TABLE=0 — the bitwise
 * implementation backs mbi_crc16 */
TEST crc16_dispatch_uses_bitwise(void) {
  static const uint8_t s[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
  ASSERT_EQ(mbi_crc16_bitwise(s, sizeof s), mbi_crc16(s, sizeof s));
  PASS();
}
#endif

/* contract: V1.1b3 §2.5.2.2 — LRC is the two's complement of the byte sum;
 * 01 03 00 00 00 0A sums to 0x0E, so LRC = 0xF2 */
TEST lrc_known_vector(void) {
  static const uint8_t data[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0a};
  ASSERT_EQ(0xf2, mbi_lrc(data, sizeof data));
  PASS();
}

/* contract: njs lrc.test.ts — sum(data) + LRC ≡ 0 (mod 256) */
TEST lrc_makes_byte_sum_zero(void) {
  uint8_t buf[64];
  uint32_t x = 0xcafef00du;
  for (size_t i = 0u; i < sizeof buf; i++) {
    x = (x * 1103515245u) + 12345u;
    buf[i] = (uint8_t)(x >> 16);
  }
  unsigned sum = 0u;
  for (size_t i = 0u; i < sizeof buf; i++) {
    sum += buf[i];
  }
  sum += mbi_lrc(buf, sizeof buf);
  ASSERT_EQ(0u, sum & 0xffu);
  PASS();
}

/* contract: njs lrc.test.ts — an empty range yields 0 */
TEST lrc_empty_range_is_zero(void) {
  ASSERT_EQ(0, mbi_lrc(NULL, 0u));
  PASS();
}

SUITE(crc_suite) {
  RUN_TEST(crc16_known_check_vector);
  RUN_TEST(crc16_empty_range_is_seed);
  RUN_TEST(crc16_appended_little_endian_validates_to_zero);
  RUN_TEST(crc16_dual_matches_single_at_every_split);
#if MB_CONF_CRC_TABLE
  RUN_TEST(crc16_table_matches_bitwise);
#else
  RUN_TEST(crc16_dispatch_uses_bitwise);
#endif
  RUN_TEST(lrc_known_vector);
  RUN_TEST(lrc_makes_byte_sum_zero);
  RUN_TEST(lrc_empty_range_is_zero);
}
