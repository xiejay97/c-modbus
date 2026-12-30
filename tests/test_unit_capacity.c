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

/* Unit registry capacity knob tests (MB_CONF_UNIT_MAX, slave.h).
 *
 * The cap bounds the NUMBER of registered units, never their values:
 * unit ids 1..247 may be sparse. Test unit ids are generated via a
 * permutation of Z/247Z (73 is coprime to 247 = 13*19), so the first N
 * values (N <= 247) are pairwise distinct and spread sparsely over 1..247.
 *
 * CMake compiles this file from the library sources with:
 *   test_unit_cap_min — MB_CONF_UNIT_MAX = 1
 *   test_unit_cap_mid — MB_CONF_UNIT_MAX = 16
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
#define UNIT_CAP_EXPECT MB_CONF_UNIT_MAX
#endif

#if MB_CONF_UNIT_MAX != UNIT_CAP_EXPECT
#error "UNIT_CAP_EXPECT does not match MB_CONF_UNIT_MAX"
#endif

#if MB_CONF_SLAVE

static uint8_t sparse_id(uint16_t j) {
  return (uint8_t)(((uint32_t)j * 73u) % 247u) + 1u;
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

static bool api_capacity_run(void) {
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
  const uint16_t cap = (uint16_t)MB_CONF_UNIT_MAX;

  bool ok = mb_slave_add_unit(s, 0u, &st) == MB_ERR_INVALID &&
            mb_slave_add_unit(s, 248u, &st) == MB_ERR_INVALID &&
            mb_slave_add_unit(s, 1u, NULL) == MB_ERR_INVALID;

  /* Register `cap` pairwise-distinct SPARSE unit ids in 1..247. */
  for (uint16_t j = 0u; j < cap && ok; j++) {
    ok = mb_slave_add_unit(s, sparse_id(j), &st) == MB_OK;
  }
  /* Re-adding an existing id replaces store even on a full table; bad args
   * still return INVALID even on a full table. */
  ok = ok && mb_slave_add_unit(s, sparse_id(0u), &st) == MB_OK;
  ok = ok && mb_slave_add_unit(s, 0u, &st) == MB_ERR_INVALID;

#if MB_CONF_UNIT_MAX < 247
  const uint8_t extra = sparse_id(cap); /* not among sparse_id(0..cap-1) */
  ok = ok && mb_slave_add_unit(s, extra, &st) == MB_ERR_NO_MEMORY;
  ok = ok && mb_slave_add_unit(s, extra, &st) == MB_ERR_NO_MEMORY;
  /* Removing one registered unit frees a COUNT slot; a NEW unit id then
   * fits again, refilling the table to capacity (so sparse_id(cap+1) is
   * still unregistered and now fails NO_MEMORY). */
  mb_slave_remove_unit(s, sparse_id((uint16_t)(cap / 2u)));
  ok = ok && mb_slave_add_unit(s, extra, &st) == MB_OK;
  ok = ok && mb_slave_add_unit(s, sparse_id((uint16_t)(cap + 1u)), &st) ==
                 MB_ERR_NO_MEMORY;
#endif

  /* remove_unit on unregistered / out-of-range ids is a safe no-op */
  mb_slave_remove_unit(s, 0u);
  mb_slave_remove_unit(s, 248u);
  mb_slave_remove_unit(s, 255u);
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

/* Feed one unicast FC6 request and verify ONLY calls[expect_entry] ticks
 * (pass expect_entry == tracked_entries when unregistered: 0 recorder ticks
 * and a 5-byte 0x0A exception; otherwise 8-byte normal FC6 reply). */
static bool unicast_expect(mb_slave_t* s, tk_transport_t* tp, uint8_t unit,
                           uint16_t expect_entry, unsigned* calls,
                           uint16_t tracked_entries) {
  static const uint8_t pdu[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  uint8_t frame[16];
  unsigned before[251];
  for (uint16_t k = 0u; k < tracked_entries; k++) {
    before[k] = calls[k];
  }
  const size_t frames0 = tp->n_frames;
  const size_t n = rtu_frame(frame, unit, 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, frame, n);

  for (uint16_t k = 0u; k < tracked_entries; k++) {
    const unsigned want = before[k] + (k == expect_entry ? 1u : 0u);
    if (calls[k] != want) {
      return false;
    }
  }
  if (tp->n_frames != frames0 + 1u || tp->n_frames > TK_TRANSPORT_FRAMES_CAP) {
    return false;
  }
  const size_t last = tp->n_frames - 1u;
  const uint8_t* r = tp->log + tp->frame_off[last];
  const size_t rlen = tp->frame_len[last];
  if (expect_entry < tracked_entries) {
    return rlen == 8u && r[0] == unit && r[1] == 0x06u;
  }
  return rlen == 5u && r[1] == 0x86u && r[2] == 0x0Au;
}

static bool rtu_lookup_broadcast_run(void) {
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
  const uint16_t cap = (uint16_t)MB_CONF_UNIT_MAX;
  unsigned* calls = (unsigned*)calloc(251u, sizeof(unsigned));
  mb_slave_store_t* stores =
      (mb_slave_store_t*)calloc(251u, sizeof(mb_slave_store_t));
  if (calls == NULL || stores == NULL) {
    free(calls);
    free(stores);
    mb_slave_destroy(s);
    return false;
  }

  bool ok = true;
  for (uint16_t j = 0u; j < cap && ok; j++) {
    stores[j].ctx = &calls[j];
    stores[j].write_reg = counting_write_reg;
    ok = mb_slave_add_unit(s, sparse_id(j), &stores[j]) == MB_OK;
  }

  const uint16_t probes[3] = {0u, (uint16_t)(cap / 2u), (uint16_t)(cap - 1u)};
  for (size_t p = 0u; p < 3u && ok; p++) {
    const uint16_t j = probes[p];
    ok = unicast_expect(s, &tp, sparse_id(j), j, calls, cap);
  }

#if MB_CONF_UNIT_MAX < 247
  ok = ok && unicast_expect(s, &tp, sparse_id(cap), cap, calls, cap);
#endif
  ok = ok && unicast_expect(s, &tp, 255u, cap, calls, cap);

  /* Broadcast reaches EVERY registered sparse unit exactly once. */
  unsigned before_b[251];
  for (uint16_t k = 0u; k < cap; k++) {
    before_b[k] = calls[k];
  }
  const size_t writes0 = tp.writes;
  static const uint8_t pdu[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  uint8_t bframe[16];
  const size_t nb = rtu_frame(bframe, 0u, 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, bframe, nb);
  for (uint16_t k = 0u; k < cap && ok; k++) {
    ok = calls[k] == before_b[k] + 1u;
  }
  ok = ok && tp.writes == writes0;

  free(calls);
  free(stores);
  mb_slave_destroy(s);
  return ok;
}

/* Independent fresh instance: store replacement on a full table and
 * swap-with-last removal never shuffle unit-id -> store mapping. */
static bool rtu_replace_remove_run(void) {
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
  const uint16_t cap = (uint16_t)MB_CONF_UNIT_MAX;
  unsigned* calls = (unsigned*)calloc(251u, sizeof(unsigned));
  mb_slave_store_t* stores =
      (mb_slave_store_t*)calloc(251u, sizeof(mb_slave_store_t));
  if (calls == NULL || stores == NULL) {
    free(calls);
    free(stores);
    mb_slave_destroy(s);
    return false;
  }

  bool ok = true;
  for (uint16_t j = 0u; j < cap && ok; j++) {
    stores[j].ctx = &calls[j];
    stores[j].write_reg = counting_write_reg;
    ok = mb_slave_add_unit(s, sparse_id(j), &stores[j]) == MB_OK;
  }

  /* Replace unit at index 0 with an alternative store; verify the new store
   * receives BOTH unicast and broadcast while calls[0] stays untouched. */
  unsigned alt_calls = 0u;
  const mb_slave_store_t alt_st = {.ctx = &alt_calls,
                                   .write_reg = counting_write_reg};
  ok = ok && mb_slave_add_unit(s, sparse_id(0u), &alt_st) == MB_OK;
  static const uint8_t pdu[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  uint8_t frame[16];
  const size_t n0 = rtu_frame(frame, sparse_id(0u), 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, frame, n0);
  ok = ok && alt_calls == 1u && calls[0] == 0u;
  const size_t nb = rtu_frame(frame, 0u, 0x06u, pdu, sizeof pdu);
  mb_slave_input(s, frame, nb);
  ok = ok && alt_calls == 2u && calls[0] == 0u;
  for (uint16_t k = 1u; k < cap && ok; k++) {
    ok = calls[k] == 1u; /* received broadcast once */
  }

  /* Remove middle entry (swap-with-last) and verify mapping intact. */
  const uint16_t del_j = (uint16_t)(cap / 2u);
  const uint8_t removed_id = sparse_id(del_j);
  mb_slave_remove_unit(s, removed_id);

  /* removed unit now answers 0x0A; reset the bounded tx recorder between
   * iterations so capacities > TK_TRANSPORT_FRAMES_CAP never overflow it */
  tk_transport_init(&tp);
  ok = ok && unicast_expect(s, &tp, removed_id, cap, calls, cap);
  for (uint16_t j = 0u; j < cap && ok; j++) {
    tk_transport_init(&tp);
    if (j == del_j) {
      continue;
    }
    if (j == 0u) {
      /* slot 0 uses alt_st -> check alt_calls delta and zero calls[] change */
      unsigned snap[251];
      for (uint16_t q = 0u; q < cap; q++) {
        snap[q] = calls[q];
      }
      const unsigned alt_before = alt_calls;
      const size_t n1 = rtu_frame(frame, sparse_id(0u), 0x06u, pdu, sizeof pdu);
      mb_slave_input(s, frame, n1);
      ok = alt_calls == alt_before + 1u;
      for (uint16_t q = 0u; q < cap && ok; q++) {
        ok = calls[q] == snap[q];
      }
    } else {
      ok = unicast_expect(s, &tp, sparse_id(j), j, calls, cap);
    }
  }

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
  const uint16_t rem = (uint16_t)(payload_len + 2u);
  out[4] = (uint8_t)(rem >> 8);
  out[5] = (uint8_t)(rem & 0xffu);
  out[6] = unit;
  out[7] = fc;
  if (payload_len > 0u) {
    memcpy(out + 8, payload, payload_len);
  }
  return payload_len + 8u;
}

static bool tcp_concurrent_run(void) {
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
  /* Even with capacity 1, an arbitrary sparse high unit id registers. */
  const uint8_t u_reg = sparse_id(17u);
  unsigned calls_reg = 0u;
  const mb_slave_store_t st = {.ctx = &calls_reg,
                               .write_reg = counting_write_reg};
  bool ok = mb_slave_add_unit(s, u_reg, &st) == MB_OK;

  uint8_t frame[32];
  static const uint8_t payload[4] = {0x00u, 0x01u, 0x00u, 0x03u};
  const size_t n1 =
      mbap_frame(frame, 1u, u_reg, 0x06u, payload, sizeof payload);
  mb_slave_input(s, frame, n1);
  ok = ok && calls_reg == 1u;

  const uint8_t u_other = (u_reg == 200u) ? 201u : 200u;
  const size_t n2 =
      mbap_frame(frame, 2u, u_other, 0x06u, payload, sizeof payload);
  mb_slave_input(s, frame, n2);
  const size_t last = tp.n_frames > 0u ? tp.n_frames - 1u : 0u;
  ok = ok && calls_reg == 1u && tp.n_frames >= 2u && tp.frame_len[last] == 9u &&
       tp.log[tp.frame_off[last] + 7u] == 0x86u &&
       tp.log[tp.frame_off[last] + 8u] == 0x0Au;

  mb_slave_destroy(s);
  return ok;
}

#endif /* MB_CONF_PROTO_TCP */

TEST unit_table_api_capacity_and_sparse_ids(void) {
  ASSERT(api_capacity_run());
  PASS();
}

#if MB_CONF_PROTO_RTU
TEST unit_table_rtu_sparse_dispatch_and_fanout(void) {
  ASSERT(rtu_lookup_broadcast_run());
  PASS();
}

TEST unit_table_rtu_replace_and_remove_mapping(void) {
  ASSERT(rtu_replace_remove_run());
  PASS();
}
#endif

#if MB_CONF_PROTO_TCP
TEST unit_table_tcp_concurrent_sparse_lookup(void) {
  ASSERT(tcp_concurrent_run());
  PASS();
}
#endif

SUITE(unit_table_capacity_suite) {
  RUN_TEST(unit_table_api_capacity_and_sparse_ids);
#if MB_CONF_PROTO_RTU
  RUN_TEST(unit_table_rtu_sparse_dispatch_and_fanout);
  RUN_TEST(unit_table_rtu_replace_and_remove_mapping);
#endif
#if MB_CONF_PROTO_TCP
  RUN_TEST(unit_table_tcp_concurrent_sparse_lookup);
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
