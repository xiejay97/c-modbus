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

/* Internal CRC16 (Modbus) / LRC primitives — hot path: strictly inline,
 * zero allocation.
 *
 * CRC-16/MODBUS: polynomial 0x8005 reflected (0xA001), init 0xFFFF, no
 * final XOR, byte-reflected; wire encoding little-endian (V1.1b3
 * §2.5.1.2). Two interchangeable implementations back mbi_crc16():
 * table-driven (~512 B ROM) or bitwise, selected by MB_CONF_CRC_TABLE.
 * mbi_crc16_bitwise() is always compiled; the table exists only when
 * MB_CONF_CRC_TABLE=1.
 *
 * LRC: V1.1b3 §2.5.2.2 — two's complement of the byte sum.
 */
#ifndef CMODBUS_INTERNAL_CRC_H
#define CMODBUS_INTERNAL_CRC_H

#include <stddef.h>
#include <stdint.h>

#include "cmodbus/mb_config.h"

/* Config-selected single-range CRC (len 0 yields the seed 0xFFFF). */
uint16_t mbi_crc16(const uint8_t* data, size_t len);
/* CRC across two consecutive ranges as if concatenated (a frame straddling
 * the residual buffer and a fresh chunk — no copy). */
uint16_t mbi_crc16_dual(const uint8_t* head, size_t head_len,
                        const uint8_t* tail, size_t tail_len);
/* Two's complement of the byte sum (len 0 yields 0). */
uint8_t mbi_lrc(const uint8_t* data, size_t len);

uint16_t mbi_crc16_bitwise(const uint8_t* data, size_t len);
#if MB_CONF_CRC_TABLE
uint16_t mbi_crc16_table(const uint8_t* data, size_t len);
#endif

#endif /* CMODBUS_INTERNAL_CRC_H */
