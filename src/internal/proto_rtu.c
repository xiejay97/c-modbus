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

/* RTU protocol layer — see internal/proto_rtu.h for the contract.
 *
 * Decode is a sliding-window scan over a contiguous buffer (the njs
 * virtual two-buffer indexing is reshaped: with no residual pending the
 * input chunk is scanned zero-copy; otherwise the chunk is consolidated
 * into the residual buffer first). Per position the frame length is
 * predicted from the custom-FC registry (first), the exception shortcut
 * and the role-selected FC tables; the CRC16 confirms the frame boundary
 * (a mismatch slides the window by one byte, silently — base.h:174-177).
 */
#include "internal/proto_rtu.h"

#include <string.h>

#include "cmodbus/mb_config.h"
#include "internal/crc.h"

#if MB_CONF_PROTO_RTU

#define PREDICT_NEED_MORE 0
#define PREDICT_UNKNOWN (-1)
#define FC43_WALK (-999)
/* Variable-length table entry: total frame length = base + buf[offset]
 * (the byte-count byte), matching the njs -(offset<<8 | base) encoding */
#define PREDICT_VAR(off, base) ((int16_t)(-((((off) & 0xff) << 8) | (base))))

#if MB_CONF_MASTER
/* Response lengths for the master role (njs RES_TABLE) */
static const int16_t res_table[256] = {
    [MB_FC_READ_COILS] = PREDICT_VAR(2, 5),
    [MB_FC_READ_DISCRETE] = PREDICT_VAR(2, 5),
    [MB_FC_READ_HOLDING] = PREDICT_VAR(2, 5),
    [MB_FC_READ_INPUT] = PREDICT_VAR(2, 5),
    [MB_FC_WRITE_SINGLE_COIL] = 8,
    [MB_FC_WRITE_SINGLE_REG] = 8,
    [MB_FC_DIAGNOSTICS] = 8,
    [MB_FC_WRITE_MULTI_COILS] = 8,
    [MB_FC_WRITE_MULTI_REGS] = 8,
    [MB_FC_REPORT_SERVER_ID] = PREDICT_VAR(2, 5),
    [MB_FC_MASK_WRITE_REG] = 10,
    [MB_FC_READWRITE_REGS] = PREDICT_VAR(2, 5),
    [MB_FC_READ_DEVICE_ID] = FC43_WALK,
};
#endif

#if MB_CONF_SLAVE
/* Request lengths for the slave role (njs REQ_TABLE) */
static const int16_t req_table[256] = {
    [MB_FC_READ_COILS] = 8,
    [MB_FC_READ_DISCRETE] = 8,
    [MB_FC_READ_HOLDING] = 8,
    [MB_FC_READ_INPUT] = 8,
    [MB_FC_WRITE_SINGLE_COIL] = 8,
    [MB_FC_WRITE_SINGLE_REG] = 8,
    [MB_FC_DIAGNOSTICS] = 8,
    [MB_FC_WRITE_MULTI_COILS] = PREDICT_VAR(6, 9),
    [MB_FC_WRITE_MULTI_REGS] = PREDICT_VAR(6, 9),
    [MB_FC_REPORT_SERVER_ID] = 4,
    [MB_FC_MASK_WRITE_REG] = 10,
    [MB_FC_READWRITE_REGS] = PREDICT_VAR(10, 13),
    [MB_FC_READ_DEVICE_ID] = 7,
};
#endif

/* Predict the total frame length (unit + PDU + CRC) from the bytes at buf
 * (buf[0] = unit). Returns the length, PREDICT_NEED_MORE (len too short to
 * decide), or PREDICT_UNKNOWN (can never be a frame — slide past it). */
static int rtu_predict(const mbi_proto_rtu_t* r, const uint8_t* buf,
                       size_t len) {
  const uint8_t fc = buf[1];
  /* custom FCs take precedence (njs consults the registry first) */
  for (uint16_t i = 0u; i < r->custom_fcs->len; i++) {
    const mbi_fc_frame_t* c = &r->custom_fcs->entries[i];
    if (c->fc == fc) {
      if (c->fixed_pdu_len >= 0) {
        return c->fixed_pdu_len + 4;
      }
      return c->frame_len(fc, buf, len, c->user);
    }
  }
  if (r->is_master && (fc & 0x80u) != 0u) {
    return 5; /* exception response: unit + fc + code + CRC */
  }
  const int16_t val = r->table[fc];
  if (val > 0) {
    return val;
  }
  if (val == FC43_WALK) {
    /* FC 43/14 response: walk the object list (njs inlines this) */
    if (len < 8u) {
      return PREDICT_NEED_MORE;
    }
    if (buf[2] != 0x0eu) {
      return PREDICT_UNKNOWN;
    }
    size_t cursor = 8u;
    const uint8_t n_objs = buf[7];
    for (uint8_t i = 0u; i < n_objs; i++) {
      if (len < cursor + 2u) {
        return PREDICT_NEED_MORE;
      }
      cursor += 2u + buf[cursor + 1u];
    }
    return (int)(cursor + 2u);
  }
  if (val < 0) {
    const unsigned enc = (unsigned)(-val);
    const size_t offset = enc >> 8;
    const int base = (int)(enc & 0xffu);
    if (len <= offset) {
      return PREDICT_NEED_MORE;
    }
    return base + buf[offset];
  }
  return PREDICT_UNKNOWN;
}

/* Scan buf[0..len) for frames; fires on_frame per CRC-valid frame and
 * returns the consumed prefix length (the unconsumed tail is a pending
 * partial frame or garbage within the last 3 bytes). */
static size_t rtu_scan(mbi_proto_rtu_t* r, const uint8_t* buf, size_t len) {
  if (r->expected_len > 0u && len < r->expected_len) {
    return 0u; /* a pinned frame is still incomplete: wait for more bytes */
  }
  r->expected_len = 0u;
  size_t i = 0u;
  while (len - i >= MBI_RTU_MIN_FRAME_LEN) {
    const int pred = rtu_predict(r, buf + i, len - i);
    if (pred == PREDICT_UNKNOWN) {
      i++;
      continue;
    }
    if (pred == PREDICT_NEED_MORE) {
      break;
    }
    if (pred < (int)MBI_RTU_MIN_FRAME_LEN ||
        pred > (int)MBI_RTU_MAX_FRAME_LEN) {
      i++;
      continue;
    }
    if (len - i < (size_t)pred) {
      r->expected_len = (uint16_t)pred; /* pin: skip re-scanning until then */
      break;
    }
    const uint16_t want_crc =
        (uint16_t)(buf[i + (size_t)pred - 2u] |
                   ((uint16_t)buf[i + (size_t)pred - 1u] << 8));
    if (mbi_crc16(buf + i, (size_t)pred - 2u) != want_crc) {
      i++;
      continue;
    }
    /* strict timing: a t1.5 gap strictly inside the frame discards it
     * even with a valid CRC (base.h:187-188) */
    const uint8_t drop =
        (uint8_t)(r->t15_strict != 0u && r->t15_marker > (uint16_t)i &&
                  r->t15_marker < (uint16_t)i + pred);
    if (drop == 0u) {
      const mbi_proto_host_t* h = &r->base.host;
      h->on_frame(h->ctx, 0u, buf[i], buf[i + 1u], buf + i + 2u,
                  (size_t)pred - 4u);
    }
    i += (size_t)pred;
  }
  return i;
}

static void rtu_decode(mbi_proto_t* base, const uint8_t* data, size_t len,
                       mb_time_us now) {
  mbi_proto_rtu_t* r = (mbi_proto_rtu_t*)base;
  if (len == 0u) {
    return;
  }

  /* Timing: any bus activity disarms the pending silence deadline; the gap
   * since the last chunk classifies against t3.5 (drop the partial frame)
   * and t1.5 (mark it; strict mode reports + drops affected frames). */
  if (r->silence_deadline != MBI_DEADLINE_NONE) {
    const mb_time_us gap = now - r->last_chunk_us;
    r->silence_deadline = MBI_DEADLINE_NONE;
    const mbi_proto_host_t* h = &r->base.host;
    if (gap > r->t35_us) {
      h->on_frame_error(h->ctx, MB_FRAME_ERR_T35_TIMEOUT, r->residual,
                        r->residual_len);
      r->residual_len = 0u;
      r->expected_len = 0u;
      r->t15_marker = 0u;
    } else if (r->t15_us > 0u && gap > r->t15_us) {
      r->t15_marker = r->residual_len; /* the gap sits at the boundary */
      if (r->t15_strict != 0u) {
        h->on_frame_error(h->ctx, MB_FRAME_ERR_T15_TIMEOUT, r->residual,
                          r->residual_len);
      }
    }
  }

  if (r->residual_len == 0u) {
    /* zero-copy: scan the input chunk directly */
    const size_t consumed = rtu_scan(r, data, len);
    size_t tail = len - consumed;
    if (tail > 0u) {
      if (tail > MBI_RTU_MAX_FRAME_LEN) {
        /* keep the last bytes, drop the oldest (njs keeps ≤ MAX) */
        tail = MBI_RTU_MAX_FRAME_LEN;
        r->expected_len = 0u; /* the pinned frame's head was dropped */
      }
      memcpy(r->residual, data + (len - tail), tail);
      r->residual_len = (uint16_t)tail;
    }
  } else {
    /* consolidate the chunk into the residual buffer, then scan */
    size_t off = 0u;
    for (;;) {
      const size_t room = MBI_RTU_MAX_FRAME_LEN - r->residual_len;
      const size_t n = room < len - off ? room : len - off;
      memcpy(r->residual + r->residual_len, data + off, n);
      r->residual_len = (uint16_t)(r->residual_len + n);
      off += n;

      const size_t consumed = rtu_scan(r, r->residual, r->residual_len);
      if (consumed > 0u) {
        memmove(r->residual, r->residual + consumed,
                r->residual_len - consumed);
        r->residual_len = (uint16_t)(r->residual_len - consumed);
        /* shift the t1.5 marker into the new buffer coordinates */
        r->t15_marker = r->t15_marker > (uint16_t)consumed
                            ? (uint16_t)(r->t15_marker - (uint16_t)consumed)
                            : 0u;
      }
      if (off >= len) {
        break;
      }
      /* A full residual always makes progress (pure garbage scans to
       * within the last 3 bytes), so the loop terminates. */
    }
  }

  /* arm the silence deadline while a partial frame is pending */
  if (r->timing_enabled != 0u && r->residual_len > 0u) {
    r->last_chunk_us = now;
    r->silence_deadline = now + r->t35_us;
  } else {
    r->silence_deadline = MBI_DEADLINE_NONE;
    r->t15_marker = 0u;
  }
}

static void rtu_expire(mbi_proto_t* base, mb_time_us now) {
  mbi_proto_rtu_t* r = (mbi_proto_rtu_t*)base;
  if (r->silence_deadline != MBI_DEADLINE_NONE && now >= r->silence_deadline) {
    const mbi_proto_host_t* h = &r->base.host;
    h->on_frame_error(h->ctx, MB_FRAME_ERR_T35_TIMEOUT, r->residual,
                      r->residual_len);
    r->residual_len = 0u;
    r->expected_len = 0u;
    r->t15_marker = 0u;
    r->silence_deadline = MBI_DEADLINE_NONE;
  }
}

static mb_time_us rtu_next_deadline(const mbi_proto_t* base) {
  const mbi_proto_rtu_t* r = (const mbi_proto_rtu_t*)base;
  return r->silence_deadline;
}

/* unit + FC + PDU + CRC16 little-endian (V1.1b3 §2.5.1.2); tid is TCP-only
 * and ignored here. */
static size_t rtu_encode(mbi_proto_t* p, uint8_t* out, size_t cap, uint8_t unit,
                         uint8_t fc, const uint8_t* pdu, size_t pdu_len,
                         uint16_t tid) {
  (void)p;
  (void)tid;
  if (pdu_len > 253u || cap < pdu_len + 4u) {
    return 0u;
  }
  out[0] = unit;
  out[1] = fc;
  if (pdu_len > 0u) {
    memcpy(out + 2, pdu, pdu_len);
  }
  const uint16_t crc = mbi_crc16(out, pdu_len + 2u);
  out[pdu_len + 2u] = (uint8_t)(crc & 0xffu);
  out[pdu_len + 3u] = (uint8_t)(crc >> 8);
  return pdu_len + 4u;
}

static void rtu_flush(mbi_proto_t* base) {
  mbi_proto_rtu_t* r = (mbi_proto_rtu_t*)base;
  r->residual_len = 0u;
  r->expected_len = 0u;
  r->t15_marker = 0u;
  r->last_chunk_us = 0u;
  r->silence_deadline = MBI_DEADLINE_NONE;
}

const mbi_proto_vtable_t mbi_rtu_vtable = {
    .max_frame_len = MBI_RTU_MAX_FRAME_LEN,
    .encode = rtu_encode,
    .decode = rtu_decode,
    .expire = rtu_expire,
    .next_deadline = rtu_next_deadline,
    .flush = rtu_flush,
};

void mbi_rtu_init(mbi_proto_rtu_t* p, const mbi_proto_host_t* host,
                  mbi_role_t role, const mb_rtu_opts_t* opts,
                  const mbi_fc_frames_t* custom_fcs) {
  p->base.vt = &mbi_rtu_vtable;
  p->base.host = *host;
  p->custom_fcs = custom_fcs;
  p->is_master = (uint8_t)(role == MBI_ROLE_MASTER);
#if MB_CONF_MASTER && MB_CONF_SLAVE
  p->table = p->is_master != 0u ? res_table : req_table;
#elif MB_CONF_MASTER
  p->table = res_table;
#else
  p->table = req_table;
#endif
  p->t35_us = opts->frame_gap_us;
  /* njs forces t1.5 off when t3.5 is disabled (base.h mb_rtu_opts_t) */
  p->t15_us = opts->frame_gap_us > 0u ? opts->inter_char_timeout_us : 0u;
  p->t15_strict = opts->strict_timing;
  p->timing_enabled = (uint8_t)(opts->frame_gap_us > 0u);
  p->residual_len = 0u;
  p->expected_len = 0u;
  p->t15_marker = 0u;
  p->last_chunk_us = 0u;
  p->silence_deadline = MBI_DEADLINE_NONE;
}

#endif /* MB_CONF_PROTO_RTU */
