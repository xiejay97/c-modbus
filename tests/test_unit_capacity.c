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

/* Unit store table capacity knob tests (MB_CONF_UNIT_TABLE_SIZE, slave.h).
 *
 * CMake compiles this file from the library sources with non-default values:
 *   test_unit_cap_min          — N = 2   (only unit 1 fits)
 *   test_unit_cap_edge         — N = 247 (fan-out last slot 246 < 247)
 *   test_unit_cap_pmax         — N = 248 (holds all protocol units 1..247)
 * Manual runs also work with just -DMB_CONF_UNIT_TABLE_SIZE=N.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cmodbus/mb.h"
#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/crc.h"
#include "testkit.h"

#ifndef UNIT_CAP_EXPECT
#define UNIT_CAP_EXPECT MB_CONF_UNIT_TABLE_SIZE
#endif

#if MB_CONF_UNIT_TABLE_SIZE != UNIT_CAP_EXPECT
#error "UNIT_CAP_EXPECT does not match MB_CONF_UNIT_TABLE_SIZE"
#endif

#if MB_CONF_SLAVE

/* Largest unit id that fits in N slots 0..N-1 under the 1..247 rule. */
static uint16_t max_reg_unit(void) {
  const uint16_t cap_last = (uint16_t)(MB_CONF_UNIT_TABLE_SIZE - 1u);
  return cap_last < 247u ? cap_last : (uint16_t)247u;
}

static mb_proto_t any_proto(void) {
#if MB_CONF_PROTO_RTU
  return MB_PROTO_RTU;
#elif MB_CONF_PROTO_TCP
  return MB_PROTO_TCP;
#else
  return MB_PROTO_ASCII;
#endif
}

static void counting_write_reg(void* ctx, mb_slave_req_t* req, uint16_t addr,
                               uint16_t value) {
  unsigned* calls = (unsigned*)ctx;
  (void)addr;
  (void)value;
  (*calls)++;
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = 0u;
  buf[1] = 1u;
  buf[2] = 0u;
  buf[3] = 3u;
  (void)mb_slave_reply(req, 4u);
}

static bool api_bounds_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_slave_opts_t o;
  mb_slave_opts_init(&o);
  o.proto = any_proto();
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_slave_t* s = NULL;
  if (mb_slave_create(&o, &s) != MB_OK || s == NULL) {
    return false;
  }
  const mb_slave_store_t st = {.ctx = NULL, .write_reg = counting_write_reg};
  /* error-code priority: malformed unit/store is INVALID even when the
   * table is tiny (never confused with NO_MEMORY capacity exhaustion) */
  bool ok = mb_slave_add_unit(s, 0u, &st) == MB_ERR_INVALID;
  ok = ok && mb_slave_add_unit(s, 248u, &st) == MB_ERR_INVALID;
  ok = ok && mb_slave_add_unit(s, 1u, NULL) == MB_ERR_INVALID;

  const uint16_t max_u = max_reg_unit();
  for (uint16_t u = 1u; u <= max_u && ok; u++) {
    ok = mb_slave_add_unit(s, (uint8_t)u, &st) == MB_OK;
  }
  /* re-adding an existing unit replaces its store even when full */
  ok = ok && mb_slave_add_unit(s, (uint8_t)max_u, &st) == MB_OK;

#if MB_CONF_UNIT_TABLE_SIZE < 248
  const uint8_t outside = (uint8_t)MB_CONF_UNIT_TABLE_SIZE; /* in 2..247 */
  ok = ok && mb_slave_add_unit(s, outside, &st) == MB_ERR_NO_MEMORY;
  ok = ok && mb_slave_add_unit(s, outside, &st) == MB_ERR_NO_MEMORY;
  /* remove a registered slot -> the freed slot accepts a new unit */
  /* freeing an in-table slot does NOT make an out-of-table id fit: the cap
   * is a slot-index bound (slots 0..N-1), not a count of live entries */
  mb_slave_remove_unit(s, (uint8_t)max_u);
  ok = ok && mb_slave_add_unit(s, outside, &st) == MB_ERR_NO_MEMORY;
  ok = ok && mb_slave_add_unit(s, (uint8_t)max_u, &st) == MB_OK;
#endif

  /* remove_unit on out-of-table ids must never write outside the table */
  mb_slave_remove_unit(s, 0u);
  mb_slave_remove_unit(s, 248u);
  mb_slave_remove_unit(s, 255u);
  ok = ok && mb_slave_add_unit(s, 1u, &st) == MB_OK;
  mb_slave_destroy(s);
  return ok;
}

#if MB_CONF_PROTO_RTU

static size_t rtu_frame(uint8_t* out, uint8_t unit, uint8_t fc,
                        const uint8_t* pdu, size_t pdu_len) {
  out[0] = unit;
  out[1] = fc;
  memcpy(out + 2, pdu, pdu_len);
  const uint16_t crc = mbi_crc16(out, pdu_len + 2u);
  out[pdu_len + 2u] = (uint8_t)(crc & 0xffu);
  out[pdu_len + 3u] = (uint8_t)(crc >> 8);
  return pdu_len + 4u;
}

/* Returns index of the newest TX frame length/bytes via transport arrays. */
static const uint8_t* last_frame(const tk_transport_t* tp, size_t* len) {
  if (tp->n_frames == 0u || tp->n_frames > TK_TRANSPORT_FRAMES_CAP) {
    return NULL;
  }
  const size_t last = tp->n_frames - 1u;
  *len = tp->frame_len[last];
  return tp->log + tp->frame_off[last];
}

static bool rtu_lookup_and_fanout_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_slave_opts_t o;
  mb_slave_opts_init(&o);
  o.proto = MB_PROTO_RTU;
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_slave_t* s = NULL;
  if (mb_slave_create(&o, &s) != MB_OK || s == NULL) {
    return false;
  }
  const uint16_t max_u = max_reg_unit();
  unsigned* calls = (unsigned*)calloc((size_t)max_u + 2u, sizeof(unsigned));
  mb_slave_store_t* stores =
      (mb_slave_store_t*)calloc((size_t)max_u + 2u, sizeof(mb_slave_store_t));
  if (calls == NULL || stores == NULL) {
    free(calls);
    free(stores);
    mb_slave_destroy(s);
    return false;
  }

  bool ok = true;
  for (uint16_t u = 1u; u <= max_u && ok; u++) {
    stores[u].ctx = &calls[u];
    stores[u].write_reg = counting_write_reg;
    ok = mb_slave_add_unit(s, (uint8_t)u, &stores[u]) == MB_OK;
  }

  /* Unicast to the first and last slot: each dispatches to its own store. */
  static const uint8_t pdu[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  uint8_t frame[16];
  size_t rlen = 0u;
  const uint8_t* r = NULL;
  const uint8_t probe_units[2] = {1u, (uint8_t)max_u};
  for (size_t k = 0u; k < 2u && ok; k++) {
    const uint16_t u = probe_units[k];
    const size_t n = rtu_frame(frame, (uint8_t)u, 0x06u, pdu, sizeof pdu);
    const size_t frames0 = tp.n_frames;
    const unsigned before = calls[u];
    mb_slave_input(s, frame, n);
    rlen = 0u;
    r = last_frame(&tp, &rlen);
    ok = ok && tp.n_frames == frames0 + 1u && r != NULL && rlen == 8u &&
         r[0] == u && r[1] == 0x06u && calls[u] == before + 1u;
  }

#if MB_CONF_UNIT_TABLE_SIZE < 248
  /* Unicast to an unregistered valid unit id beyond the table -> 0x0A,
   * proving lookup never indexes outside slots 0..N-1. */
  const uint8_t outside = (uint8_t)MB_CONF_UNIT_TABLE_SIZE;
  const size_t n_out = rtu_frame(frame, outside, 0x06u, pdu, sizeof pdu);
  const size_t frames0 = tp.n_frames;
  mb_slave_input(s, frame, n_out);
  rlen = 0u;
  r = last_frame(&tp, &rlen);
  ok = ok && tp.n_frames == frames0 + 1u && r != NULL && rlen == 5u &&
       r[1] == 0x86u && r[2] == 0x0Au;
#endif

  /* Protocol-reserved unit ids 248..255 are never registered -> 0x0A. */
  const size_t n_255 = rtu_frame(frame, 255u, 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, frame, n_255);
  rlen = 0u;
  r = last_frame(&tp, &rlen);
  ok = ok && r != NULL && rlen == 5u && r[1] == 0x86u && r[2] == 0x0Au;

  /* Broadcast (unit 0) fans out to EXACTLY the registered units 1..max_u —
   * neither stopping early at the last registered slot nor running past
   * the table into out-of-bounds memory (ASan also guards this). */
  unsigned before_sum = 0u;
  for (uint16_t u = 1u; u <= max_u; u++) {
    before_sum += calls[u];
  }
  const size_t writes0 = tp.writes;
  const size_t nb = rtu_frame(frame, 0u, 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, frame, nb);
  unsigned after_sum = 0u;
  for (uint16_t u = 1u; u <= max_u; u++) {
    after_sum += calls[u];
  }
  ok = ok && (after_sum - before_sum) == (unsigned)max_u &&
       tp.writes == writes0; /* broadcast never answered on the wire */

  /* Store replacement on a full table routes to the NEW store. */
  unsigned alt_calls = 0u;
  const mb_slave_store_t alt = {.ctx = &alt_calls,
                                .write_reg = counting_write_reg};
  ok = ok && mb_slave_add_unit(s, (uint8_t)max_u, &alt) == MB_OK;
  const size_t n_last =
      rtu_frame(frame, (uint8_t)max_u, 0x06u, pdu, sizeof pdu);
  const unsigned prev_max_calls = calls[max_u];
  mb_slave_input(s, frame, n_last);
  ok = ok && alt_calls == 1u && calls[max_u] == prev_max_calls;

  free(calls);
  free(stores);
  mb_slave_destroy(s);
  return ok;
}

#endif /* MB_CONF_PROTO_RTU */

#if MB_CONF_PROTO_TCP

static size_t mbap_frame(uint8_t* out, uint16_t tid, uint8_t unit, uint8_t fc,
                         const uint8_t* payload, size_t payload_len) {
  out[0] = (uint8_t)(tid >> 8);
  out[1] = (uint8_t)(tid & 0xffu);
  out[2] = 0u;
  out[3] = 0u;
  const uint16_t rem = (uint16_t)(payload_len + 2u); /* unit + fc + payload */
  out[4] = (uint8_t)(rem >> 8);
  out[5] = (uint8_t)(rem & 0xffu);
  out[6] = unit;
  out[7] = fc;
  if (payload_len > 0u) {
    memcpy(out + 8, payload, payload_len);
  }
  return payload_len + 8u;
}

static bool tcp_concurrent_lookup_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_slave_opts_t o;
  mb_slave_opts_init(&o);
  o.proto = MB_PROTO_TCP;
  o.queue_strategy = MB_QUEUE_CONCURRENT;
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_slave_t* s = NULL;
  if (mb_slave_create(&o, &s) != MB_OK || s == NULL) {
    return false;
  }
  unsigned calls1 = 0u;
  const mb_slave_store_t st1 = {.ctx = &calls1,
                                .write_reg = counting_write_reg};
  bool ok = mb_slave_add_unit(s, 1u, &st1) == MB_OK;

  uint8_t frame[32];
  static const uint8_t payload[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  const size_t n1 = mbap_frame(frame, 1u, 1u, 0x06u, payload, sizeof payload);
  mb_slave_input(s, frame, n1);
  ok = ok && calls1 == 1u;

#if MB_CONF_UNIT_TABLE_SIZE < 248
  unsigned calls_out = 0u;
  const mb_slave_store_t sto = {.ctx = &calls_out,
                                .write_reg = counting_write_reg};
  const uint8_t outside = (uint8_t)MB_CONF_UNIT_TABLE_SIZE;
  /* registering the out-of-table unit fails, then sending it answers 0x0A
   * through the CONCURRENT bypass lookup path (no handler invoked) */
  ok = ok && mb_slave_add_unit(s, outside, &sto) == MB_ERR_NO_MEMORY;
  const size_t no =
      mbap_frame(frame, 2u, outside, 0x06u, payload, sizeof payload);
  mb_slave_input(s, frame, no);
  const size_t last = tp.n_frames > 0u ? tp.n_frames - 1u : 0u;
  ok = ok && calls_out == 0u && calls1 == 1u && tp.n_frames >= 2u &&
       tp.frame_len[last] == 9u && tp.log[tp.frame_off[last] + 7u] == 0x86u &&
       tp.log[tp.frame_off[last] + 8u] == 0x0Au;
#endif

  mb_slave_destroy(s);
  return ok;
}

#endif /* MB_CONF_PROTO_TCP */

TEST unit_table_api_bounds_and_priority(void) {
  ASSERT(api_bounds_run());
  PASS();
}

#if MB_CONF_PROTO_RTU
TEST unit_table_rtu_unicast_and_broadcast(void) {
  ASSERT(rtu_lookup_and_fanout_run());
  PASS();
}
#endif

#if MB_CONF_PROTO_TCP
TEST unit_table_tcp_concurrent_lookup(void) {
  ASSERT(tcp_concurrent_lookup_run());
  PASS();
}
#endif

SUITE(unit_table_capacity_suite) {
#if (MB_CONF_SLAVE)
  RUN_TEST(unit_table_api_bounds_and_priority);
#if (MB_CONF_PROTO_RTU)
  RUN_TEST(unit_table_rtu_unicast_and_broadcast);
#endif
#if (MB_CONF_PROTO_TCP)
  RUN_TEST(unit_table_tcp_concurrent_lookup);
#endif
#endif
}

GREATEST_MAIN_DEFS(); /* NOLINT */

int main(int argc, char** argv) {
  GREATEST_MAIN_BEGIN();
  RUN_SUITE(unit_table_capacity_suite);
  GREATEST_MAIN_END();
}

#else /* !MB_CONF_SLAVE */

GREATEST_MAIN_DEFS(); /* NOLINT */

SUITE(empty_unit_cap_suite) {}

int main(int argc, char** argv) {
  GREATEST_MAIN_BEGIN();
  RUN_SUITE(empty_unit_cap_suite);
  GREATEST_MAIN_END();
}

#endif /* MB_CONF_SLAVE */
