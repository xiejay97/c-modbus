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

/* Custom-FC capacity knob tests (MB_CONF_CUSTOM_FC_MAX, master.h / slave.h).
 *
 * CMake builds this file twice from the library sources directly (not linked
 * against libcmodbus, which uses the default capacity):
 *   test_custom_fc_cap_min — MB_CONF_CUSTOM_FC_MAX = 1
 *   test_custom_fc_cap_max — MB_CONF_CUSTOM_FC_MAX = 256
 * Manual matrix runs work too:
 *   gcc -DMB_CONF_CUSTOM_FC_MAX=16 -DCAP_TEST_EXPECT_MAX=16 ... (or without
 *   CAP_TEST_EXPECT_MAX, which defaults to MB_CONF_CUSTOM_FC_MAX).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cmodbus/mb.h"
#include "cmodbus/mb_config.h"
#include "greatest.h"
#include "internal/crc.h"
#include "testkit.h"

#ifndef CAP_TEST_EXPECT_MAX
#define CAP_TEST_EXPECT_MAX MB_CONF_CUSTOM_FC_MAX
#endif

#if MB_CONF_CUSTOM_FC_MAX != CAP_TEST_EXPECT_MAX
#error "CAP_TEST_EXPECT_MAX does not match MB_CONF_CUSTOM_FC_MAX"
#endif

/* 4 dedicated non-standard FCs (never dispatched by the built-in store
 * switch) plus 1 extra FC used to check slot reuse after unregistering. */
#define CAP_N_TEST_SLOTS 4u
#define CAP_N_TRACK (CAP_N_TEST_SLOTS + 1u)

#if MB_CONF_PROTO_RTU
static const uint8_t cap_test_fcs[CAP_N_TEST_SLOTS] = {0x41u, 0x43u, 0x45u,
                                                       0x47u};

static size_t cap_n_test(void) {
  return (size_t)MB_CONF_CUSTOM_FC_MAX < (size_t)CAP_N_TEST_SLOTS
             ? (size_t)MB_CONF_CUSTOM_FC_MAX
             : (size_t)CAP_N_TEST_SLOTS;
}

static bool is_cap_test_fc(uint8_t fc) {
  for (size_t j = 0u; j < CAP_N_TEST_SLOTS; j++) {
    if (cap_test_fcs[j] == fc) {
      return true;
    }
  }
  return false;
}

/* ordinal-th FC outside cap_test_fcs (252 exist; ordinals used are < 256). */
static uint8_t filler_fc(size_t ordinal) {
  for (uint16_t v = 0u; v < 256u; v++) {
    if (!is_cap_test_fc((uint8_t)v)) {
      if (ordinal == 0u) {
        return (uint8_t)v;
      }
      ordinal--;
    }
  }
  return 0u; /* unreachable for the ordinals used here */
}
#endif /* MB_CONF_PROTO_RTU */

static mb_proto_t test_proto(void) {
#if MB_CONF_PROTO_RTU
  return MB_PROTO_RTU;
#elif MB_CONF_PROTO_TCP
  return MB_PROTO_TCP;
#else
  return MB_PROTO_ASCII;
#endif
}

#if MB_CONF_PROTO_RTU
static size_t make_rtu_frame(uint8_t* out, uint8_t unit, uint8_t fc,
                             const uint8_t* pdu, size_t pdu_len) {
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
#endif /* MB_CONF_PROTO_RTU */

/* ---- Master registry bounds (any protocol) ---------------------------- */
#if MB_CONF_MASTER

static bool master_registry_bounds_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_master_opts_t o;
  mb_master_opts_init(&o);
  o.proto = test_proto();
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_master_t* m = NULL;
  if (mb_master_create(&o, &m) != MB_OK) {
    return false;
  }
  const mb_master_custom_fc_t reg = {
      .req_len = 1,
      .resp_len = 1,
      .frame_len = NULL,
      .fingerprint = NULL,
      .user = NULL,
  };
  bool ok = true;
  for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX && ok; k++) {
    ok = mb_master_register_fc(m, (uint8_t)k, &reg) == MB_OK;
  }
  ok = ok && mb_master_register_fc(m, 0u, &reg) == MB_OK; /* update full */
#if MB_CONF_CUSTOM_FC_MAX < 256
  const uint8_t extra = (uint8_t)MB_CONF_CUSTOM_FC_MAX; /* not registered */
  ok = ok && mb_master_register_fc(m, extra, &reg) == MB_ERR_NO_MEMORY;
  mb_master_unregister_fc(m, 0u);
  ok = ok && mb_master_register_fc(m, extra, &reg) == MB_OK;
  ok = ok && mb_master_register_fc(m, 0u, &reg) == MB_ERR_NO_MEMORY;
  mb_master_unregister_fc(m, extra);
  ok = ok && mb_master_register_fc(m, 0u, &reg) == MB_OK;
#endif
  mb_master_unregister_all_fc(m);
  ok = ok && mb_master_register_fc(m, 0u, &reg) == MB_OK;
  mb_master_destroy(m);

  /* mb_master_sizeof() must track the internal table size (contract 4):
   * an exact arena works, one byte short fails with no side effects. */
  o.memory = NULL;
  o.memory_len = 0u;
  const size_t need = mb_master_sizeof(&o);
  uint8_t* arena = (uint8_t*)malloc(need);
  if (arena == NULL) {
    return false;
  }
  o.memory = arena;
  o.memory_len = need - 1u;
  mb_master_t* am = (mb_master_t*)arena;
  ok = ok && mb_master_create(&o, &am) == MB_ERR_NO_MEMORY &&
       am == (mb_master_t*)arena;
  o.memory_len = need;
  ok = ok && mb_master_create(&o, &am) == MB_OK && am == (mb_master_t*)arena;
  if (am != NULL && am != (mb_master_t*)arena) {
    mb_master_destroy(am);
  }
  if (ok) {
    for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX; k++) {
      if (mb_master_register_fc(am, (uint8_t)k, &reg) != MB_OK) {
        ok = false;
        break;
      }
    }
    mb_master_destroy(am);
  }
  free(arena);
  return ok;
}

#endif /* MB_CONF_MASTER */

/* ---- Slave registry bounds (any protocol) ----------------------------- */
#if MB_CONF_SLAVE

static void cap_bounds_handler(void* ctx, mb_slave_req_t* req) {
  (void)ctx;
  (void)mb_slave_reply(req, 0u);
}

static bool slave_registry_bounds_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_slave_opts_t o;
  mb_slave_opts_init(&o);
  o.proto = test_proto();
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_slave_t* s = NULL;
  if (mb_slave_create(&o, &s) != MB_OK) {
    return false;
  }
  const mb_slave_custom_fc_t cfc = {
      .handler = cap_bounds_handler,
      .req_len = 1,
      .resp_len = 0,
      .user = NULL,
  };
  bool ok = true;
  for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX && ok; k++) {
    ok = mb_slave_on_custom_fc(s, (uint8_t)k, &cfc) == MB_OK;
  }
  ok = ok && mb_slave_on_custom_fc(s, 0u, &cfc) == MB_OK; /* update full */
#if MB_CONF_CUSTOM_FC_MAX < 256
  const uint8_t extra = (uint8_t)MB_CONF_CUSTOM_FC_MAX; /* not registered */
  ok = ok && mb_slave_on_custom_fc(s, extra, &cfc) == MB_ERR_NO_MEMORY;
  mb_slave_off_custom_fc(s, 0u);
  ok = ok && mb_slave_on_custom_fc(s, extra, &cfc) == MB_OK;
  ok = ok && mb_slave_on_custom_fc(s, 0u, &cfc) == MB_ERR_NO_MEMORY;
  mb_slave_off_custom_fc(s, extra);
  ok = ok && mb_slave_on_custom_fc(s, 0u, &cfc) == MB_OK;
#endif
  mb_slave_off_all_custom_fc(s);
  ok = ok && mb_slave_on_custom_fc(s, 0u, &cfc) == MB_OK;
  mb_slave_destroy(s);

  o.memory = NULL;
  o.memory_len = 0u;
  const size_t need = mb_slave_sizeof(&o);
  uint8_t* arena = (uint8_t*)malloc(need);
  if (arena == NULL) {
    return false;
  }
  o.memory = arena;
  o.memory_len = need - 1u;
  mb_slave_t* as = (mb_slave_t*)arena;
  ok = ok && mb_slave_create(&o, &as) == MB_ERR_NO_MEMORY &&
       as == (mb_slave_t*)arena;
  o.memory_len = need;
  ok = ok && mb_slave_create(&o, &as) == MB_OK && as == (mb_slave_t*)arena;
  if (as != NULL && as != (mb_slave_t*)arena) {
    mb_slave_destroy(as);
  }
  if (ok) {
    for (uint16_t k = 0u; k < MB_CONF_CUSTOM_FC_MAX; k++) {
      if (mb_slave_on_custom_fc(as, (uint8_t)k, &cfc) != MB_OK) {
        ok = false;
        break;
      }
    }
    mb_slave_destroy(as);
  }
  free(arena);
  return ok;
}

#endif /* MB_CONF_SLAVE */

#if MB_CONF_PROTO_RTU

/* The RTU tests below key each test FC on a DIFFERENT fixed PDU length, so
 * a mis-indexed framing entry or swapped parallel array cannot pass by
 * accident. Test FCs are placed in the LAST slots of the full registry. */

/* ---- Master high-slot framing + fingerprint sync ---------------------- */
#if MB_CONF_MASTER

typedef struct {
  unsigned calls;
  mb_err_t err;
  size_t pdu_len;
  uint8_t first_byte;
} cap_mrec_t;

typedef struct {
  unsigned calls;
} cap_fpctx_t;

static void cap_mrec_cb(mb_master_t* m, mb_master_req_t* req, mb_err_t err,
                        const mb_response_t* resp, void* user) {
  (void)m;
  (void)req;
  cap_mrec_t* r = (cap_mrec_t*)user;
  r->calls++;
  r->err = err;
  if (resp != NULL) {
    r->pdu_len = resp->pdu_len;
    r->first_byte = resp->pdu_len > 0u ? resp->pdu[0] : 0u;
  }
}

static uint32_t cap_fp_hook(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                            size_t pdu_len, void* user) {
  (void)unit;
  (void)fc;
  (void)pdu;
  (void)pdu_len;
  cap_fpctx_t* ctx = (cap_fpctx_t*)user;
  ctx->calls++;
  return 0x5a5au;
}

static bool register_master_test_fcs(mb_master_t* m, size_t n_test,
                                     cap_fpctx_t* fp) {
  const size_t n_fill = (size_t)MB_CONF_CUSTOM_FC_MAX - n_test;
  for (size_t i = 0u; i < n_fill; i++) {
    const mb_master_custom_fc_t fill = {
        .req_len = 1,
        .resp_len = 1,
        .frame_len = NULL,
        .fingerprint = NULL,
        .user = NULL,
    };
    if (mb_master_register_fc(m, filler_fc(i), &fill) != MB_OK) {
      return false;
    }
  }
  for (size_t j = 0u; j < n_test; j++) {
    const mb_master_custom_fc_t reg = {
        .req_len = 2,
        .resp_len = (int)j + 1,
        .frame_len = NULL,
        .fingerprint = cap_fp_hook,
        .user = &fp[j],
    };
    if (mb_master_register_fc(m, cap_test_fcs[j], &reg) != MB_OK) {
      return false;
    }
  }
  return true;
}

static bool check_master_exchange(mb_master_t* m, tk_transport_t* tp,
                                  uint8_t fc, size_t resp_len,
                                  size_t expect_idx, cap_mrec_t* rec,
                                  cap_fpctx_t* fp) {
  static const uint8_t req_pdu[2] = {0x31u, 0x32u};
  static const uint8_t resp_pdu[4] = {0x51u, 0x52u, 0x53u, 0x54u};
  const unsigned calls0 = rec[expect_idx].calls;
  unsigned fp0[CAP_N_TRACK];
  for (size_t k = 0u; k < CAP_N_TRACK; k++) {
    fp0[k] = fp[k].calls;
  }
  const size_t frames0 = tp->n_frames;

  mb_master_req_t* h = mb_master_custom_fc(m, 1u, fc, req_pdu, sizeof req_pdu,
                                           NULL, cap_mrec_cb, &rec[expect_idx]);
  if (h == NULL) {
    return false;
  }
  mb_master_pump(m);
  if (tp->n_frames != frames0 + 1u || rec[expect_idx].calls != calls0) {
    return false;
  }
  for (size_t k = 0u; k < CAP_N_TRACK; k++) {
    const unsigned want = fp0[k] + (k == expect_idx ? 1u : 0u);
    if (fp[k].calls != want) {
      return false;
    }
  }

  uint8_t frame[16];
  const size_t n = make_rtu_frame(frame, 1u, fc, resp_pdu, resp_len);
  mb_master_input(m, frame, n);
  return rec[expect_idx].calls == calls0 + 1u && rec[expect_idx].err == MB_OK &&
         rec[expect_idx].pdu_len == resp_len &&
         rec[expect_idx].first_byte == resp_pdu[0];
}

static bool check_master_unregistered(mb_master_t* m, tk_transport_t* tp,
                                      uint8_t fc) {
  cap_mrec_t rec = {0};
  const size_t frames0 = tp->n_frames;
  mb_master_req_t* h =
      mb_master_custom_fc(m, 1u, fc, NULL, 0u, NULL, cap_mrec_cb, &rec);
  return h == NULL && rec.calls == 0u && tp->n_frames == frames0;
}

static bool master_high_slot_run(void) {
  tk_clock_t clock = {0};
  tk_transport_t tp;
  tk_transport_init(&tp);
  mb_master_opts_t o;
  mb_master_opts_init(&o);
  o.proto = MB_PROTO_RTU;
  o.transport = tp.pub;
  o.clock = tk_clock_now;
  o.clock_ctx = &clock;

  mb_master_t* m = NULL;
  if (mb_master_create(&o, &m) != MB_OK) {
    return false;
  }
  cap_mrec_t rec[CAP_N_TRACK] = {{0}};
  cap_fpctx_t fp[CAP_N_TRACK] = {{0}};
  const size_t n_test = cap_n_test();
  bool ok = register_master_test_fcs(m, n_test, fp);

  for (size_t j = 0u; j < n_test && ok; j++) {
    ok = check_master_exchange(m, &tp, cap_test_fcs[j], j + 1u, j, rec, fp);
  }

  /* Unregister the FIRST test FC (sits at slot CAP - n_test): swap-with-last
   * moves the very last registered FC into its slot. Full-table scans below
   * (missing FC in RTU predictor and in resolve_fingerprint) also verify
   * loop counters do not wrap at 256 entries. */
  mb_master_unregister_fc(m, cap_test_fcs[0]);
  ok = ok && check_master_unregistered(m, &tp, cap_test_fcs[0]);
  for (size_t j = 1u; j < n_test && ok; j++) {
    ok = check_master_exchange(m, &tp, cap_test_fcs[j], j + 1u, j, rec, fp);
  }

  /* Reuse the freed slot for a brand-new FC with its own recorder/hook. */
  const mb_master_custom_fc_t reuse = {
      .req_len = 2,
      .resp_len = 3,
      .frame_len = NULL,
      .fingerprint = cap_fp_hook,
      .user = &fp[CAP_N_TRACK - 1u],
  };
  ok = ok && mb_master_register_fc(m, 0x51u, &reuse) == MB_OK;
  ok =
      ok && check_master_exchange(m, &tp, 0x51u, 3u, CAP_N_TRACK - 1u, rec, fp);

  mb_master_unregister_all_fc(m);
  ok = ok && check_master_unregistered(m, &tp, cap_test_fcs[n_test - 1u]);
  mb_master_destroy(m);
  return ok;
}

#endif /* MB_CONF_MASTER */

/* ---- Slave high-slot framing + handler dispatch sync ------------------ */
#if MB_CONF_SLAVE

typedef struct {
  uint8_t tag;
  unsigned calls;
} cap_sslot_t;

static void cap_sslot_handler(void* ctx, mb_slave_req_t* req) {
  cap_sslot_t* slot = (cap_sslot_t*)ctx;
  slot->calls++;
  uint8_t* buf = mb_slave_resp_buf(req, NULL);
  buf[0] = slot->tag;
  (void)mb_slave_reply(req, 1u);
}

static cap_sslot_t cap_filler_sink; /* static zero-init; must stay 0 calls */

static bool register_slave_test_fcs(mb_slave_t* s, size_t n_test,
                                    cap_sslot_t* slots) {
  const size_t n_fill = (size_t)MB_CONF_CUSTOM_FC_MAX - n_test;
  for (size_t i = 0u; i < n_fill; i++) {
    const mb_slave_custom_fc_t fill = {
        .handler = cap_sslot_handler,
        .req_len = 1,
        .resp_len = 1,
        .frame_len = NULL,
        .addr_ranges = NULL,
        .fingerprint = NULL,
        .user = &cap_filler_sink,
    };
    if (mb_slave_on_custom_fc(s, filler_fc(i), &fill) != MB_OK) {
      return false;
    }
  }
  for (size_t j = 0u; j < n_test; j++) {
    slots[j].tag = (uint8_t)(0x80u + j);
    const mb_slave_custom_fc_t cfc = {
        .handler = cap_sslot_handler,
        .req_len = (int)j + 1,
        .resp_len = 1,
        .frame_len = NULL,
        .addr_ranges = NULL,
        .fingerprint = NULL,
        .user = &slots[j],
    };
    if (mb_slave_on_custom_fc(s, cap_test_fcs[j], &cfc) != MB_OK) {
      return false;
    }
  }
  return true;
}

static bool check_slave_hit(mb_slave_t* s, tk_transport_t* tp, uint8_t fc,
                            size_t pdu_len, size_t expect_idx,
                            cap_sslot_t* slots) {
  static const uint8_t payload[4] = {0x21u, 0x22u, 0x23u, 0x24u};
  uint8_t frame[16];
  const size_t n = make_rtu_frame(frame, 1u, fc, payload, pdu_len);
  unsigned calls0[CAP_N_TRACK];
  for (size_t k = 0u; k < CAP_N_TRACK; k++) {
    calls0[k] = slots[k].calls;
  }
  const size_t frames0 = tp->n_frames;

  mb_slave_input(s, frame, n);
  for (size_t k = 0u; k < CAP_N_TRACK; k++) {
    const unsigned want = calls0[k] + (k == expect_idx ? 1u : 0u);
    if (slots[k].calls != want) {
      return false;
    }
  }
  if (cap_filler_sink.calls != 0u || tp->n_frames != frames0 + 1u) {
    return false;
  }
  const size_t last = tp->n_frames - 1u;
  const uint8_t* out = tp->log + tp->frame_off[last];
  return tp->frame_len[last] == 5u && out[0] == 1u && out[1] == fc &&
         out[2] == slots[expect_idx].tag;
}

static bool check_slave_silent(mb_slave_t* s, tk_transport_t* tp, uint8_t fc,
                               size_t pdu_len, cap_sslot_t* slots) {
  static const uint8_t payload[4] = {0x11u, 0x12u, 0x13u, 0x14u};
  uint8_t frame[16];
  const size_t n = make_rtu_frame(frame, 1u, fc, payload, pdu_len);
  unsigned calls0[CAP_N_TRACK];
  for (size_t k = 0u; k < CAP_N_TRACK; k++) {
    calls0[k] = slots[k].calls;
  }
  const size_t writes0 = tp->writes;

  mb_slave_input(s, frame, n);
  bool ok = tp->writes == writes0 && cap_filler_sink.calls == 0u;
  for (size_t k = 0u; k < CAP_N_TRACK && ok; k++) {
    ok = slots[k].calls == calls0[k];
  }
  mb_slave_reset(s); /* drop slid bytes; registrations are retained */
  return ok;
}

static bool slave_high_slot_run(void) {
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
  if (mb_slave_create(&o, &s) != MB_OK) {
    return false;
  }
  const mb_slave_store_t route_store = {.ctx = NULL};
  if (mb_slave_add_unit(s, 1u, &route_store) != MB_OK) {
    mb_slave_destroy(s);
    return false;
  }
  cap_sslot_t slots[CAP_N_TRACK] = {{0}};
  cap_filler_sink.calls = 0u;
  const size_t n_test = cap_n_test();
  bool ok = register_slave_test_fcs(s, n_test, slots);

  for (size_t j = 0u; j < n_test && ok; j++) {
    ok = check_slave_hit(s, &tp, cap_test_fcs[j], j + 1u, j, slots);
  }

  /* Unregister the first test FC (at slot CAP - n_test): the very last FC
   * swaps into its slot; remaining handlers/lengths must not shift. */
  mb_slave_off_custom_fc(s, cap_test_fcs[0]);
  ok = ok && check_slave_silent(s, &tp, cap_test_fcs[0], 1u, slots);
  for (size_t j = 1u; j < n_test && ok; j++) {
    ok = check_slave_hit(s, &tp, cap_test_fcs[j], j + 1u, j, slots);
  }

  /* Reuse the freed slot with a fresh FC (req_len = 2). */
  const mb_slave_custom_fc_t reuse = {
      .handler = cap_sslot_handler,
      .req_len = 2,
      .resp_len = 1,
      .frame_len = NULL,
      .addr_ranges = NULL,
      .fingerprint = NULL,
      .user = &slots[CAP_N_TRACK - 1u],
  };
  slots[CAP_N_TRACK - 1u].tag = 0x95u;
  ok = ok && mb_slave_on_custom_fc(s, 0x51u, &reuse) == MB_OK;
  ok = ok && check_slave_hit(s, &tp, 0x51u, 2u, CAP_N_TRACK - 1u, slots);

  mb_slave_off_all_custom_fc(s);
  ok = ok && check_slave_silent(s, &tp, 0x51u, 2u, slots);
  mb_slave_destroy(s);
  return ok;
}

#endif /* MB_CONF_SLAVE */

#endif /* MB_CONF_PROTO_RTU */

/* ---- TEST wrappers: greatest ASSERTs expand inside TEST bodies -------- */
#if MB_CONF_MASTER
TEST cap_master_registry_bounds(void) {
  ASSERT(master_registry_bounds_run());
  PASS();
}
#endif

#if MB_CONF_MASTER && MB_CONF_PROTO_RTU
TEST cap_master_high_slot_roundtrip_and_swap(void) {
  ASSERT(master_high_slot_run());
  PASS();
}
#endif

#if MB_CONF_SLAVE
TEST cap_slave_registry_bounds(void) {
  ASSERT(slave_registry_bounds_run());
  PASS();
}
#endif

#if MB_CONF_SLAVE && MB_CONF_PROTO_RTU
TEST cap_slave_high_slot_dispatch_and_swap(void) {
  ASSERT(slave_high_slot_run());
  PASS();
}
#endif

SUITE(custom_fc_capacity_suite) {
#if (MB_CONF_MASTER)
  RUN_TEST(cap_master_registry_bounds);
#endif
#if (MB_CONF_MASTER && MB_CONF_PROTO_RTU)
  RUN_TEST(cap_master_high_slot_roundtrip_and_swap);
#endif
#if (MB_CONF_SLAVE)
  RUN_TEST(cap_slave_registry_bounds);
#endif
#if (MB_CONF_SLAVE && MB_CONF_PROTO_RTU)
  RUN_TEST(cap_slave_high_slot_dispatch_and_swap);
#endif
}

GREATEST_MAIN_DEFS(); /* NOLINT */

int main(int argc, char** argv) {
  GREATEST_MAIN_BEGIN();
  RUN_SUITE(custom_fc_capacity_suite);
  GREATEST_MAIN_END();
}
