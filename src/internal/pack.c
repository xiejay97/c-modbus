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

/* Bit-packing implementation — see internal/pack.h for the contract. The 8-way
 * pack mirrors the njs writeMultipleCoils inline body. */
#include "internal/pack.h"

uint16_t mbi_bits_pack(uint8_t* out, const uint8_t* vals, uint16_t count) {
  const uint16_t full = (uint16_t)(count / 8u);
  uint16_t o = 0u;
  for (uint16_t b = 0u; b < full; b++) {
    const uint16_t base = (uint16_t)(b * 8u);
    out[o++] = (uint8_t)((vals[base] & 1u) | ((vals[base + 1u] & 1u) << 1) |
                         ((vals[base + 2u] & 1u) << 2) |
                         ((vals[base + 3u] & 1u) << 3) |
                         ((vals[base + 4u] & 1u) << 4) |
                         ((vals[base + 5u] & 1u) << 5) |
                         ((vals[base + 6u] & 1u) << 6) |
                         ((vals[base + 7u] & 1u) << 7));
  }
  const uint16_t rem = (uint16_t)(count % 8u);
  if (rem != 0u) {
    const uint16_t base = (uint16_t)(full * 8u);
    uint8_t acc = 0u;
    for (uint16_t i = 0u; i < rem; i++) {
      acc |= (uint8_t)((vals[base + i] & 1u) << i);
    }
    out[o++] = acc;
  }
  return o;
}
