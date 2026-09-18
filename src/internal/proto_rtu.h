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

/* RTU protocol layer (V1.1b3 §2.5.1): unit + FC + PDU + CRC16(LE) frames,
 * delimited by t3.5 silence. Port of the njs RtuProtocolLayer
 * (src/layers/protocol/rtu-protocol-layer.ts).
 */
#ifndef CMODBUS_INTERNAL_PROTO_RTU_H
#define CMODBUS_INTERNAL_PROTO_RTU_H

#include "internal/proto.h"

/* unit 1 + PDU 253 + CRC 2 (njs MAX_FRAME_LENGTH) */
#define MBI_RTU_MAX_FRAME_LEN 256u
/* unit + FC + CRC (njs MIN_FRAME_LENGTH) */
#define MBI_RTU_MIN_FRAME_LEN 4u

typedef struct {
  mbi_proto_t base; /* must be the first member */
  const mbi_fc_frames_t* custom_fcs;
  const int16_t* table;        /* role-selected length-prediction table */
  mb_time_us last_chunk_us;    /* slice 1.4 */
  mb_time_us silence_deadline; /* slice 1.4 */
  uint32_t t35_us;
  uint32_t t15_us;
  uint16_t residual_len;
  uint16_t expected_len; /* pinned total frame length; 0 = none */
  uint16_t t15_marker;   /* slice 1.4 */
  uint8_t is_master;
  uint8_t timing_enabled;
  uint8_t t15_strict;
  uint8_t residual[MBI_RTU_MAX_FRAME_LEN];
} mbi_proto_rtu_t;

extern const mbi_proto_vtable_t mbi_rtu_vtable;

void mbi_rtu_init(mbi_proto_rtu_t* p, const mbi_proto_host_t* host,
                  mbi_role_t role, const mb_rtu_opts_t* opts,
                  const mbi_fc_frames_t* custom_fcs);

#endif /* CMODBUS_INTERNAL_PROTO_RTU_H */
