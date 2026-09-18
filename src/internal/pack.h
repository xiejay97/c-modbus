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

/* Internal big-endian and bit-packing helpers — hot path: inline small
 * ops, zero allocation.
 *
 * Modbus PDUs are big-endian (V1.1b3 §4.1); frames arrive as byte streams,
 * so all accessors work on unaligned uint8_t pointers. Coil/discrete
 * values pack LSB-first (V1.1b3 §6.11): bit i of byte i/8, values masked
 * with & 1, partial final byte zero-padded — matching the njs
 * writeMultipleCoils inline pack.
 */
#ifndef CMODBUS_INTERNAL_PACK_H
#define CMODBUS_INTERNAL_PACK_H

#include <stddef.h>
#include <stdint.h>

static inline uint16_t mbi_be16(const uint8_t* p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline void mbi_put_be16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)(v & 0xffu);
}

static inline uint32_t mbi_be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}

static inline void mbi_put_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)((v >> 16) & 0xffu);
  p[2] = (uint8_t)((v >> 8) & 0xffu);
  p[3] = (uint8_t)(v & 0xffu);
}

/* Bytes needed for count LSB-first packed bits: ceil(count / 8). */
static inline uint16_t mbi_bits_bytes(uint16_t count) {
  return (uint16_t)((count + 7u) / 8u);
}

/* Bit idx of a packed bit array (LSB-first), 0 or 1. */
static inline uint8_t mbi_bits_get(const uint8_t* packed, uint16_t idx) {
  return (uint8_t)((packed[idx / 8u] >> (idx % 8u)) & 1u);
}

/* Pack vals[0..count) (& 1 each) LSB-first into out; out must hold
 * mbi_bits_bytes(count) bytes. Returns the bytes written. */
uint16_t mbi_bits_pack(uint8_t* out, const uint8_t* vals, uint16_t count);

#endif /* CMODBUS_INTERNAL_PACK_H */
