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

/* Internal ADU fingerprint: FNV-1a over (unit, fc, pdu) — the
 * MB_QUEUE_DEDUPLICATE key (base.h). The fingerprint never leaves the
 * process, so the hash need not match the njs MurmurHash3; FNV-1a is one
 * multiply-xor per byte with no table.
 */
#ifndef CMODBUS_INTERNAL_FP_H
#define CMODBUS_INTERNAL_FP_H

#include <stddef.h>
#include <stdint.h>

static inline uint32_t mbi_fp32(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                                size_t len) {
  uint32_t h = 2166136261u; /* FNV offset basis */
  h = (h ^ unit) * 16777619u;
  h = (h ^ fc) * 16777619u;
  for (size_t i = 0u; i < len; i++) {
    h = (h ^ pdu[i]) * 16777619u;
  }
  return h;
}

#endif /* CMODBUS_INTERNAL_FP_H */
