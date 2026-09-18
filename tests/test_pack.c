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

/* Slice 0.5 — big-endian and bit-packing helpers.
 *
 * Contract: FC1/15 LSB-first packing and BE16/32 read/write edges,
 * aligned with the njs test vectors.
 * Wire references: V1.1b3 §6.11 (FC15 example frame ... 02 CD 01) and the
 * njs src/master/master.ts writeMultipleCoils inline 8-way pack.
 */
#include <string.h>

#include "greatest.h"
#include "internal/pack.h"

/* contract: Modbus PDUs are big-endian (V1.1b3 §4.1); put then get must
 * round-trip, and the byte order on the wire is high byte first */
TEST be16_roundtrip_and_wire_order(void) {
  uint8_t buf[2];
  mbi_put_be16(buf, 0x1234u);
  ASSERT_EQ(0x12, buf[0]);
  ASSERT_EQ(0x34, buf[1]);
  ASSERT_EQ(0x1234, mbi_be16(buf));

  mbi_put_be16(buf, 0x0000u);
  ASSERT_EQ(0, mbi_be16(buf));
  mbi_put_be16(buf, 0xffffu);
  ASSERT_EQ(0xffff, mbi_be16(buf));
  mbi_put_be16(buf, 0x8000u);
  ASSERT_EQ(0x8000, mbi_be16(buf));
  PASS();
}

/* contract: as above, 32-bit (MBAP-adjacent fields, diag payloads) */
TEST be32_roundtrip_and_wire_order(void) {
  uint8_t buf[4];
  mbi_put_be32(buf, 0xdeadbeefu);
  ASSERT_EQ(0xde, buf[0]);
  ASSERT_EQ(0xad, buf[1]);
  ASSERT_EQ(0xbe, buf[2]);
  ASSERT_EQ(0xef, buf[3]);
  ASSERT_EQ_FMT(0xdeadbeefu, mbi_be32(buf), "%u");

  mbi_put_be32(buf, 0u);
  ASSERT_EQ_FMT(0u, mbi_be32(buf), "%u");
  mbi_put_be32(buf, 0xffffffffu);
  ASSERT_EQ_FMT(0xffffffffu, mbi_be32(buf), "%u");
  PASS();
}

/* contract: BE helpers read at unaligned offsets (frames are byte
 * streams, not structs) */
TEST be16_reads_at_any_offset(void) {
  uint8_t buf[5] = {0xff, 0x00, 0xab, 0xcd, 0xff};
  ASSERT_EQ(0xabcd, mbi_be16(buf + 2));
  ASSERT_EQ(0x00ab, mbi_be16(buf + 1));
  PASS();
}

/* contract: V1.1b3 §6.11 — byte count = ceil(quantity / 8) */
TEST bits_bytes_rounds_up(void) {
  ASSERT_EQ(0, mbi_bits_bytes(0u));
  ASSERT_EQ(1, mbi_bits_bytes(1u));
  ASSERT_EQ(1, mbi_bits_bytes(7u));
  ASSERT_EQ(1, mbi_bits_bytes(8u));
  ASSERT_EQ(2, mbi_bits_bytes(9u));
  ASSERT_EQ(246, mbi_bits_bytes(1968u)); /* FC15 quantity ceiling */
  PASS();
}

/* contract: V1.1b3 §6.11 example — the 10 coil values
 * 1,0,1,1,0,0,1,1,1,0 pack LSB-first into CD 01; matches the njs
 * writeMultipleCoils inline pack */
TEST bits_pack_matches_spec_example(void) {
  static const uint8_t vals[10] = {1u, 0u, 1u, 1u, 0u, 0u, 1u, 1u, 1u, 0u};
  uint8_t out[2] = {0u, 0u};
  ASSERT_EQ(2, mbi_bits_pack(out, vals, 10u));
  ASSERT_EQ(0xcd, out[0]);
  ASSERT_EQ(0x01, out[1]);
  PASS();
}

/* contract: LSB-first means bit i of byte (i/8); values are masked with
 * & 1 (njs packs value[i] & 1), and a partial final byte zero-pads the
 * high bits */
TEST bits_pack_masks_and_zero_pads(void) {
  static const uint8_t vals[3] = {2u, 3u, 1u}; /* & 1 -> 0, 1, 1 */
  uint8_t out[1] = {0xffu};
  ASSERT_EQ(1, mbi_bits_pack(out, vals, 3u));
  ASSERT_EQ(0x06, out[0]); /* bits 1,2 set; upper bits cleared */
  PASS();
}

/* contract: pack/get are inverse for every bit index, including across
 * byte boundaries */
TEST bits_pack_get_roundtrip(void) {
  uint8_t vals[25];
  uint32_t x = 0x0ddc0ffeU;
  for (size_t i = 0u; i < sizeof vals; i++) {
    x = (x * 1103515245u) + 12345u;
    vals[i] = (uint8_t)((x >> 16) & 1u);
  }
  uint8_t packed[4] = {0u};
  ASSERT_EQ(4, mbi_bits_pack(packed, vals, 25u));
  for (uint16_t i = 0u; i < 25u; i++) {
    ASSERT_EQ_FMT(vals[i], mbi_bits_get(packed, i), "%d");
  }
  PASS();
}

SUITE(pack_suite) {
  RUN_TEST(be16_roundtrip_and_wire_order);
  RUN_TEST(be32_roundtrip_and_wire_order);
  RUN_TEST(be16_reads_at_any_offset);
  RUN_TEST(bits_bytes_rounds_up);
  RUN_TEST(bits_pack_matches_spec_example);
  RUN_TEST(bits_pack_masks_and_zero_pads);
  RUN_TEST(bits_pack_get_roundtrip);
}
