# c-modbus API reference

The complete public API. The authoritative contract is the header comments
under `include/cmodbus/`; this document is the same content organized for
reading, with recipes. Where they disagree, the headers win.

- [Concepts](#concepts)
- [Common types (base.h)](#common-types-baseh)
- [Master API](#master-api)
- [Slave API](#slave-api)
- [Compile-time configuration (mb_config.h)](#compile-time-configuration-mb_configh)
- [Reference tables](#reference-tables)
- [Recipes](#recipes)

---

## Concepts

### The event-loop model

The library owns no threads, no sockets, no timers of its own. All callbacks
fire **synchronously from the entry points**, called by your event loop:

| Entry point | Master | Slave | Fires |
|---|---|---|---|
| `mb_xxx_input(data, len)` | ✓ | ✓ | bytes received |
| `mb_xxx_pump()` | ✓ | ✓ | clock advance / frame timing |
| `mb_master_tx_done()` | ✓ | — | transport write completed |
| `mb_xxx_reset()` | ✓ | ✓ | transport dropped / reconnected |
| `mb_xxx_destroy()` | ✓ | ✓ | teardown |
| `mb_slave_reply*()` | — | ✓ | handler completes a request |

Everything is single-threaded: confine all calls to one thread (or serialize
them yourself). User callbacks may call back into the library (e.g. submit
another request from a settlement callback) — reentrancy is safe by design.

### The clock

An `mb_clock_fn` returning **microseconds** is registered at create and
sampled once per entry point, clamped to be monotonic — a regressing clock
(32-bit hardware tick wrap, RTC slew) never moves the library backwards.
Extend a 32-bit hardware timer to 64 bits in software (accumulate a high word
on overflow).

### Exactly-once settlement

- **Master**: every accepted request settles exactly once through its
  `mb_resp_cb` — success / timeout / cancel / exception / transport error /
  dropped by queue policy / access-denied. The request handle dies when the
  callback returns; using it afterwards is undefined behavior.
- **Slave**: every dispatched request is completed by its handler exactly
  once via `mb_slave_reply()` or `mb_slave_reply_exception()`. A pending
  request dies at `reset()` / `destroy()` — the caller initiated the
  teardown, so no notification fires; a late reply returns `MB_ERR_INVALID`.

### Zero-allocation memory model

All pools and buffers are allocated once at `create` — either a single
`malloc` or a caller-provided arena. Nothing allocates during a request's
lifetime. `mb_xxx_sizeof(opts)` reports the exact arena requirement; an
undersized arena fails `create` with `MB_ERR_NO_MEMORY` and no side effects.
`destroy` never frees caller-provided memory.

### Borrowed data

PDU / frame pointers handed to callbacks are valid **only inside the
callback**. Copy what you keep.

---

## Common types (base.h)

### `mb_transport_t` — the I/O plug-in

```c
typedef struct {
  void* ctx;
  mb_err_t (*write)(void* ctx, const uint8_t* frame, size_t len);
  void (*close)(void* ctx);
} mb_transport_t;
```

`write` is synchronous and non-blocking: `MB_OK` means the transport accepted
the frame (sent or internally buffered). The core keeps no TX queue — a full
TX buffer is the transport's problem to queue. The master additionally
requires `mb_master_tx_done()` per accepted write (see below).

### Protocols and per-protocol options

`mb_proto_t`: `MB_PROTO_TCP` / `MB_PROTO_RTU` / `MB_PROTO_ASCII`.
`mb_proto_opts_t u` in the opts is interpreted per protocol:

```c
typedef struct { uint16_t transaction_id; } mb_tcp_opts_t;  /* tid seed; 0 = library default (1). The slave echoes the request's id and ignores this */

typedef struct {
  uint32_t frame_gap_us;          /* t3.5 silence; 0 = off */
  uint32_t inter_char_timeout_us; /* t1.5; 0 = off; no effect when frame_gap_us == 0 */
  uint8_t strict_timing;          /* treat t1.5 violations as frame errors */
} mb_rtu_opts_t;

typedef struct { uint8_t lenient_hex; } mb_ascii_opts_t; /* tolerate non-strict ASCII hex */
```

RTU validity rule: `frame_gap_us != 0 && frame_gap_us < inter_char_timeout_us`
fails `create` with `MB_ERR_INVALID` ("t3.5 cannot be less than t1.5").

Timing helpers (both return 0 for `baud == 0`; above 19200 baud the spec fixes
t3.5/t1.5 at 1750/750 µs):

```c
uint32_t mb_rtu_t35_us(uint32_t baud);  /* inter-frame gap */
uint32_t mb_rtu_t15_us(uint32_t baud);  /* inter-char timeout */
```

### Queue strategies (`mb_queue_strategy_t`)

| Strategy | Master behavior | Slave behavior |
|---|---|---|
| `MB_QUEUE_DROP_STALE` (default) | a new submission supersedes all queued requests (they settle `MB_ERR_DROPPED`); the in-flight one is never pruned | a new frame supersedes all queued frames — **silently** (a queued frame was never dispatched, no one to settle) |
| `MB_QUEUE_FIFO` | strict first-in first-out | same |
| `MB_QUEUE_DEDUPLICATE` | queued requests with the same ADU fingerprint settle `MB_ERR_DROPPED` | queued frames with the same fingerprint are pruned, silently |
| `MB_QUEUE_CONCURRENT` | bypass the queue, dispatch immediately; TCP only | same |

`CONCURRENT` requires `proto == MB_PROTO_TCP`, checked at `create` with
`MB_ERR_INVALID` (a deliberate C tightening: njs restricts it at the type
level only).

### Access hooks

Synchronous downcalls, set/detached at runtime. Return protocol:

| Return | Meaning |
|---|---|
| `0` | allow |
| `1..0x0B` | reject with that Modbus exception code |
| `MB_CHECK_DENY_SILENT` (`0xFF`) | reject without any wire reply (stealth mode); audits still fire |

```c
uint8_t (*mb_check_unit_fn)(void* ctx, uint8_t unit);
uint8_t (*mb_check_addr_fn)(void* ctx, uint8_t unit, mb_table_t table,
                            uint16_t start, uint16_t end); /* [start, end] inclusive */
uint8_t (*mb_check_runtime_fn)(void* ctx, uint8_t unit, uint8_t fc,
                               const uint8_t* pdu, size_t len);
```

`mb_table_t`: `MB_TABLE_COILS` / `MB_TABLE_DISCRETE` / `MB_TABLE_INPUT_REGS` /
`MB_TABLE_HOLDING_REGS`.

**Timing differs per side** — master: `check_unit`/`check_addr` run inside the
request API before queueing (a denied request settles `MB_ERR_DENIED` at the
next `mb_master_pump()`; coded denial carries the code in
`resp->exception_code`, silent settles with `resp == NULL`);
`check_runtime` runs right before wire I/O. Slave: `check_unit`/`check_addr`
run at dispatch (frame arrival); `check_runtime` runs after the handler
produced a successful response.

Slow/asynchronous authorization belongs in the slave store handler, which
owns the req and may settle it at any time.

---

## Master API

### Lifecycle

```c
mb_master_opts_t opts;
mb_master_opts_init(&opts);              /* zero + defaults; then fill: */
opts.transport = my_transport;           /* required (write non-NULL)   */
opts.proto     = MB_PROTO_RTU;           /* required                    */
opts.clock     = my_clock;               /* required                    */

mb_master_t* m = NULL;
mb_err_t err = mb_master_create(&opts, &m);
```

| Function | Notes |
|---|---|
| `mb_master_opts_init(&opts)` | zero + `struct_size`; then overwrite required fields |
| `mb_master_sizeof(&opts)` | arena bytes needed; depends only on the pool configuration — callable before create |
| `mb_master_create(&opts, &m)` | validates; on failure `*out` untouched, caller arena untouched |
| `mb_master_destroy(m)` | synchronously settles every queued and in-flight request with `MB_ERR_CANCELLED` — the last callbacks the instance fires; the handle is invalid on return |
| `mb_master_reset(m)` | after transport drop/reconnect: flush framing state, settle every pending request with `MB_ERR_TRANSPORT`; hooks, diag and custom-FC registrations retained. The library never resubmits on its own — whether a write already executed is application knowledge, so retransmission queues belong to the caller |

Key opts fields beyond the required ones (0 = library default):

| Field | Default | Meaning |
|---|---|---|
| `queue_strategy` | `DROP_STALE` | see [Queue strategies](#queue-strategies-mb_queue_strategy_t) |
| `max_inflight` | 16 | CONCURRENT pool size; other strategies are in-flight=1 |
| `queue_len` | 4 | bounded queue length; always ≤1 under DROP_STALE |
| `default_response_timeout_ms` | 1000 | first-byte deadline, armed at dispatch; once any response byte is observed it stops applying |
| `default_total_timeout_ms` | unbounded | full-cycle cap, armed at dispatch |
| `memory` / `memory_len` | malloc | caller arena (alignment `_Alignof(max_align_t)`) |
| `diag` | NULL | diagnostics callbacks |

### Entry points

```c
mb_master_input(m, buf, n);   /* RX bytes → decode → settle matched requests */
mb_master_pump(m);            /* timers + queue drain; expired requests settle here */
int d = mb_master_next_delay(m);  /* <0: no timers; else µs to next expiry (saturates at INT_MAX) */
mb_master_tx_done(m);         /* MANDATORY per accepted write (see below) */
mb_master_reset(m);
mb_master_destroy(m);
```

**One rule: re-query `next_delay` after every library call.**

`mb_master_tx_done()` is the write-completion notification from the
transport. Every accepted `write` must eventually be reported; a transport
without a completion signal calls it right after `write()` returns `MB_OK`.
It is a broadcast request's only settlement path (settles `MB_OK`); timeouts
are response deadlines and never apply to broadcasts. Holding the broadcast
until tx_done also enforces the RTU bus turnaround — the next request is not
dispatched while the previous frame is still leaving the wire. A wedged
broadcast (tx_done never comes) is recovered by `mb_master_reset()`.

### Request APIs

All return the request handle, or `NULL` when rejected (queue/pool full, or
an FC neither standard nor registered). Arguments are not range-validated
beyond C type widths (matching njs — values are encoded as given). `cb` must
be non-NULL. `req_opts` is always after protocol args, before `cb`; NULL =
follow master defaults.

```c
mb_master_read_coils(m, unit, addr, count, ro, cb, user);          /* FC 1  */
mb_master_read_discrete(m, unit, addr, count, ro, cb, user);       /* FC 2  */
mb_master_read_holding(m, unit, addr, count, ro, cb, user);        /* FC 3  */
mb_master_read_input(m, unit, addr, count, ro, cb, user);          /* FC 4  */
mb_master_write_single_coil(m, unit, addr, on, ro, cb, user);      /* FC 5  */
mb_master_write_single_reg(m, unit, addr, value, ro, cb, user);    /* FC 6  */
mb_master_write_multi_coils(m, unit, addr, bits, count, ro, cb, user);   /* FC 15: bits are bit-packed, matching the wire format */
mb_master_write_multi_regs(m, unit, addr, values, count, ro, cb, user);  /* FC 16 */
mb_master_mask_write_reg(m, unit, addr, and_mask, or_mask, ro, cb, user);/* FC 22: new = (current & and_mask) | (or_mask & ~and_mask) */
mb_master_readwrite_regs(m, unit, raddr, rcount, waddr, values, wcount, ro, cb, user); /* FC 23: write performed before read */
mb_master_diag_return_query_data(m, unit, data, ro, cb, user);     /* FC 8 sub 0x0000: the slave echoes data verbatim */
mb_master_report_server_id(m, unit, ro, cb, user);                 /* FC 17 */
mb_master_read_device_id(m, unit, read_code, object_id, ro, cb, user);   /* FC 43 MEI 0x0E */
mb_master_custom_fc(m, unit, fc, pdu, pdu_len, ro, cb, user);      /* registered custom FCs */
mb_master_cancel(m, req);           /* settles with MB_ERR_CANCELLED */
```

Per-request timeout overrides:

```c
mb_req_opts_t ro = {
  .response_timeout_ms = 200,                 /* 0 = follow master default */
  .total_timeout_ms     = MB_TIMEOUT_INFINITE /* disables either timer      */
};
```

### Settlement semantics

TCP responses are matched by the MBAP transaction id — an unmatched id is
silently discarded and the request runs into its timeouts; RTU/ASCII match
the single in-flight request. On a matched frame:

| Frame | Settlement |
|---|---|
| `fc == (request fc \| 0x80)` | `MB_ERR_EXCEPTION`, code in `resp->exception_code` |
| unit/fc mismatch, or payload failing the consistency checks (byte-count/length for read FCs, echo for FC 5/6/15/16/22) | `MB_ERR_TRANSPORT` |
| fully consistent | `MB_OK`, raw PDU in `resp` (valid only inside the callback) |
| broadcast (unit 0) | never awaits a frame; settles `MB_OK` at `tx_done` |

A framing failure (`on_frame_error`) settles **all** in-flight requests with
`MB_ERR_TRANSPORT`; queued requests keep draining. In TCP CONCURRENT mode the
whole pool is cleared — a framing failure means the stream's frame boundaries
can no longer be trusted. RTU CRC mismatches never surface (bad frames are
dropped silently) and leave requests to their normal timeouts.

### Custom function codes

```c
typedef struct {
  int req_len;   /* fixed request PDU length after the FC byte; -1 = variable */
  int resp_len;  /* fixed response PDU length; -1 = variable */
  int (*frame_len)(uint8_t fc, const uint8_t* buf, size_t len, void* user);
  uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                          size_t pdu_len, void* user);
  void* user;
} mb_master_custom_fc_t;

mb_master_register_fc(m, fc, &custom);   /* MB_OK / MB_ERR_INVALID / MB_ERR_NO_MEMORY (registry full) */
mb_master_unregister_fc(m, fc);
mb_master_unregister_all_fc(m);
```

`req_len`/`resp_len` drive framing (the master decodes responses, so the RTU
length prediction keys on `resp_len`). `frame_len`: RTU only, required when
`resp_len == -1` — determine the pending frame's total length from the bytes
so far (`buf` starts at the unit byte; return >0 = total length incl. unit +
PDU + CRC, 0 = need more bytes, -1 = undeterminable); registration without it
fails `MB_ERR_INVALID`. `fingerprint`: custom dedup identity for
`MB_QUEUE_DEDUPLICATE` (e.g. excluding volatile payload bytes); NULL =
byte-identity default hash over unit+fc+PDU. The registry holds up to
`MB_CONF_CUSTOM_FC_MAX` distinct custom FCs (default `8`): when full,
registering a new FC fails with `MB_ERR_NO_MEMORY` and no side effects,
while re-registering an existing FC updates it and returns `MB_OK`.

### Diagnostics

```c
typedef struct {
  void (*on_frame)(mb_master_t*, const mb_response_t* resp, void* user);
  void (*on_frame_error)(mb_master_t*, mb_frame_err_t, const uint8_t*, size_t, void*);
  void (*on_tx)(mb_master_t*, const uint8_t* frame, size_t len, void*);
  void (*on_rx)(mb_master_t*, const uint8_t* data, size_t len, void*);
  void* user;
} mb_master_diag_cbs_t;

mb_master_set_diag(m, &diag);   /* NULL detaches; attach/detach at runtime */
```

---

## Slave API

### Lifecycle

```c
mb_slave_opts_t opts;
mb_slave_opts_init(&opts);
opts.transport = my_transport;   /* required */
opts.proto     = MB_PROTO_TCP;   /* required */
opts.clock     = my_clock;       /* required */

mb_slave_t* s = NULL;
mb_slave_create(&opts, &s);
```

Same lifecycle shape as the master (`opts_init` / `sizeof` / `create` /
`destroy`, same no-side-effects failure rule). Notable opts fields:

| Field | Default | Meaning |
|---|---|---|
| `queue_strategy` | `DROP_STALE` | same four strategies; CONCURRENT TCP-only |
| `max_inflight` | 16 | CONCURRENT limit = response pool slots; a full pool answers the request with exception `0x06`, consistent with dispatch-queue overflow |
| `queue_len` | 4 | dispatch queue length; always ≤1 under DROP_STALE; unused under CONCURRENT |
| `write_range_lock` | enabled (0) | serialize overlapping writes to the same unit under concurrency; nonzero = disabled. Locked FCs: 5/6/15/16/22/23 — FC 23 locks its write range only |
| `lock_ranges_max` | 1 | address ranges tracked per req for the write lock; covers every standard FC. A custom FC declaring more ranges locks the whole unit instead (conservative, never under-locked). Only affects CONCURRENT sizing; reflected in `mb_slave_sizeof()` |

No timeouts exist on the slave — settlement is handler-driven.

### Entry points

```c
mb_slave_input(s, buf, n);   /* RX bytes → frames → gates → queue/dispatch */
mb_slave_pump(s);            /* protocol timing only (RTU silence deadlines) */
mb_slave_next_delay(s);      /* <0: the slave owns no timers; else the layer's deadline */
mb_slave_reset(s);           /* flush framing state, kill every pending req */
mb_slave_destroy(s);         /* same + frees (library-malloc'd memory only) */
```

`reset`: undispatched queue items are dropped silently (they never reached a
handler); units, hooks and registrations are retained. Req death is **not
notified** — the library never kills reqs on its own, so the caller knows the
moment: drop your outstanding-req bookkeeping at your own reset/destroy call
sites. A reply on a killed req returns `MB_ERR_INVALID`, never touching a
reused slot (slots carry a generation counter).

### Units and the store table

One slave hosts multiple units; the core keeps a compact store table for up
to `MB_CONF_UNIT_MAX` registered units (default `247`, range `1..247`):

```c
mb_slave_add_unit(s, unit /* 1..247 */, &store);  /* MB_OK / MB_ERR_INVALID /
                                                    MB_ERR_NO_MEMORY (table full) */
mb_slave_remove_unit(s, unit);                    /* no-op when not registered */
```

Unit ids are matched by value: any sparse set of `MB_CONF_UNIT_MAX` distinct
ids in `1..247` fits — e.g. with `MB_CONF_UNIT_MAX = 2` both `unit = 10` and
`unit = 200` can be registered. Adding a **new** unit id when `MB_CONF_UNIT_MAX`
distinct units are already registered fails with `MB_ERR_NO_MEMORY` and no
side effects; re-adding an already-registered id always replaces its store
(`MB_OK`). `unit` outside `1..247` or `store == NULL` fails `MB_ERR_INVALID`
(regardless of whether the table is full). Removing a unit frees one entry
slot, so a new unit id can be registered again. A unicast to any unregistered
unit id is answered with exception `0x0A`. The fixed table costs
`sizeof(ptr) * N` for stores plus `N` bytes of unit ids, reflected in
`mb_slave_sizeof()`.

Routing outcomes (before any handler runs):

| Condition | Result |
|---|---|
| FC neither standard nor registered | exception `0x01` |
| unicast to an unregistered unit | exception `0x0A` (`MB_EXC_GATEWAY_PATH_UNAVAILABLE`) |
| PDU shape/quantity violation | exception `0x03` — handlers only ever see spec-legal arguments |
| NULL handler | exception `0x01` |
| dispatch queue overflow / full CONCURRENT pool | exception `0x06` |

The order is fixed: gate denials → unregistered FC (`0x01`) → routing
(`0x0A`) → shape (`0x03`) → NULL handler (`0x01`).

**Broadcast** (unit 0): never answered — dispatched to the handlers of ALL
registered units, every FC included. With no registered units it is a no-op.
A handler can spot it via `mb_slave_req_unit() == 0` and settle cheaply.
`mb_slave_reply*` on a broadcast req frees the slot without TX and without
audit events.

### Store handlers

```c
struct mb_slave_store {
  void* ctx;
  void (*read_coils)(void* ctx, mb_slave_req_t*, uint16_t addr, uint16_t count);           /* FC 1  */
  void (*read_discrete)(void* ctx, mb_slave_req_t*, uint16_t addr, uint16_t count);        /* FC 2  */
  void (*read_holding)(void* ctx, mb_slave_req_t*, uint16_t addr, uint16_t count);         /* FC 3  */
  void (*read_input)(void* ctx, mb_slave_req_t*, uint16_t addr, uint16_t count);           /* FC 4  */
  void (*write_coil)(void* ctx, mb_slave_req_t*, uint16_t addr, bool on);                  /* FC 5  */
  void (*write_reg)(void* ctx, mb_slave_req_t*, uint16_t addr, uint16_t value);            /* FC 6  */
  void (*write_multi_coils)(void* ctx, mb_slave_req_t*, uint16_t addr,
                            const uint8_t* bits, uint16_t count);     /* FC 15: packed bits borrowed, callback-only */
  void (*write_multi_regs)(void* ctx, mb_slave_req_t*, uint16_t addr,
                           const uint16_t* values, uint16_t count);   /* FC 16: values borrowed, callback-only */
  void (*mask_write_reg)(void* ctx, mb_slave_req_t*, uint16_t addr,
                         uint16_t and_mask, uint16_t or_mask);        /* FC 22 */
  void (*readwrite_regs)(void* ctx, mb_slave_req_t*, uint16_t read_addr, uint16_t read_count,
                         uint16_t write_addr, const uint16_t* values, uint16_t write_count); /* FC 23: write before read */
  void (*diag_return_query_data)(void* ctx, mb_slave_req_t*, uint16_t data);               /* FC 8 sub 0x0000: echo on success */
  void (*report_server_id)(void* ctx, mb_slave_req_t*);               /* FC 17 */
  void (*read_device_id)(void* ctx, mb_slave_req_t*, uint8_t read_code, uint8_t object_id);/* FC 43 MEI 0x0E */
};
```

Handlers **own the req** and must complete it exactly once — synchronously
inside the handler or asynchronously later. PDU shape and quantities are
validated before dispatch (FC1/2: 1..2000, FC3/4: 1..125, FC15 ≤ 1968,
FC16 ≤ 123, FC23 write ≤ 121), so handlers only ever see spec-legal
arguments.

### Completing a request

```c
uint8_t* mb_slave_resp_buf(req, &cap);      /* zero-copy response slot */
mb_slave_reply(req, len);                   /* success response on the wire */
mb_slave_reply_exception(req, exc_code);    /* exception response */
```

`resp_buf` capacity is exactly the largest spec-legal response to this req
(e.g. FC3 count 3 → 7 bytes: byteCount + 3 registers). A `len` over cap fails
`MB_ERR_INVALID` **without** settling — the handler still owns the req. After
settlement, all three return `MB_ERR_INVALID` / NULL.

Req accessors (valid until settlement):

```c
uint8_t  mb_slave_req_unit(req);         /* 0 for a broadcast-dispatched req — the store's ctx identifies the real unit */
uint8_t  mb_slave_req_fc(req);
uint16_t mb_slave_req_transaction(req);  /* MBAP tid (TCP only; 0 on RTU/ASCII) */
void     mb_slave_req_pdu(req, &pdu, &len);
```

### FC 17 and FC 43: handler-owned encoding

Deliberate deviation from njs (which encodes in-library): the handler owns
the response encoding.

- **FC 17** (`report_server_id`): fill `resp_buf` per V1.1b3 §6.17.
  byteCount = sidLen + 1 + extraLen must not exceed 251 (else
  `reply_exception` 0x04); a missing serverId defaults to the unit id; a
  missing run indicator encodes as `0xFF` (ON).
- **FC 43** (`read_device_id`): use the stateless encoder, which applies the
  full njs rule set (id validation, mandatory defaults, conformity
  derivation, stream boundaries, fragmentation):

```c
const uint8_t ids[]    = {0x00, 0x01, 0x02, 0x80};
const char* const vals[] = {"acme", "widgets", "2.1", "rev A9"};
uint8_t exc = 0;
int n = mb_slave_fc43_encode(resp_buf, cap, read_code, object_id,
                             ids, vals, 4, &exc);
if (n > 0)            mb_slave_reply(req, n);
else if (exc != 0)    mb_slave_reply_exception(req, exc);  /* validation failure */
else                  /* cap too small */;
```

The encoder packs one identification window per V1.1b3 §6.21: rejects the
reserved band 0x07..0x7F, defaults missing mandatory ids 0x00..0x02 to
`"null"`, derives the conformity level (BASIC/REGULAR/EXTENDED from the
highest present id), enforces the read_code stream boundary (BASIC
0x00..0x02 / REGULAR 0x00..0x06 / EXTENDED + 0x80..0xFF / SPECIFIC single),
the 244-byte per-value cap, and the PDU budget — fragmenting with
`moreFollows` / `nextObjectId`. Continuation is master-driven, so no state
is kept: pass the next request's `object_id` in again.

### Access gates and audit

```c
mb_slave_set_check_unit(s, fn, ctx);
mb_slave_set_check_addr(s, fn, ctx);
mb_slave_set_check_runtime(s, fn, ctx);
```

Slave timing: `check_unit`/`check_addr` run at dispatch (frame arrival);
`check_runtime` runs after the handler produced a successful response. For a
broadcast, `check_unit`/`check_addr` are called **once with unit 0** — a
denial is not answered but reported via `on_access_denied`; after passing,
each registered unit's handler runs `check_runtime` again with the real unit.
A coded denial replies the exception; a silent denial (`MB_CHECK_DENY_SILENT`)
sends nothing. Either way the audit event fires.

Custom FCs: an `addr_ranges` hook reports the ranges a request touches so
`check_addr` can gate them (NULL = the FC bypasses `check_addr`).

```c
typedef struct {
  void (*on_exception_reply)(mb_slave_t*, uint8_t unit, uint8_t fc, uint8_t exc_code,
                             const uint8_t* pdu, size_t pdu_len, uint16_t transaction, void*);
  void (*on_access_denied)(mb_slave_t*, mb_audit_denial_t kind, uint8_t unit, uint8_t fc,
                           const uint8_t* pdu, size_t pdu_len, uint16_t transaction, void*);
  void (*on_write_failed)(mb_slave_t*, uint8_t unit, uint8_t fc,
                          const uint8_t* frame, size_t len, mb_err_t err,
                          uint16_t transaction, void*);
  void* user;
} mb_slave_audit_cbs_t;

mb_slave_set_audit(s, &audit);   /* NULL detaches */
```

`mb_audit_denial_t`: `MB_AUDIT_UNIT_DENIED` / `MB_AUDIT_ADDR_DENIED` /
`MB_AUDIT_RUNTIME_DENIED`. `transaction` is the MBAP tid (TCP only; 0 on
RTU/ASCII), kept for log correlation. Audit callbacks are semantic events —
security logging — independent of the frame-level diag sniffing (different
consumers, different lifetimes). All data is borrowed, callback-only.

### Diagnostics

```c
typedef struct {
  void (*on_frame)(mb_slave_t*, uint8_t unit, uint8_t fc, const uint8_t* pdu, size_t pdu_len, void*);
  void (*on_frame_error)(mb_slave_t*, mb_frame_err_t, const uint8_t*, size_t, void*);  /* pure notification — dispatched reqs are unaffected (unlike the master) */
  void (*on_tx)(mb_slave_t*, const uint8_t* frame, size_t len, void*);
  void (*on_rx)(mb_slave_t*, const uint8_t* data, size_t len, void*);
  void* user;
} mb_slave_diag_cbs_t;

mb_slave_set_diag(s, &diag);
```

### Custom function codes (slave side)

```c
typedef struct {
  void (*handler)(void* ctx, mb_slave_req_t* req);  /* required */
  int req_len;    /* fixed request PDU length (RX framing); -1 = variable */
  int resp_len;   /* fixed response PDU length; -1 = variable */
  int (*frame_len)(uint8_t fc, const uint8_t* buf, size_t len, void* user); /* RTU only, when req_len == -1 */
  mb_addr_ranges_fn addr_ranges;  /* NULL = the FC bypasses check_addr */
  uint32_t (*fingerprint)(uint8_t unit, uint8_t fc, const uint8_t* pdu,
                          size_t pdu_len, void* user); /* NULL = byte-identity default */
  void* user;
} mb_slave_custom_fc_t;

mb_slave_on_custom_fc(s, fc, &custom);   /* MB_OK / MB_ERR_INVALID / MB_ERR_NO_MEMORY (registry full) */
mb_slave_off_custom_fc(s, fc);
mb_slave_off_all_custom_fc(s);
```

The handler owns the req like any store handler (`mb_slave_req_pdu` carries
the raw payload; complete via `mb_slave_reply*`). `frame_len` semantics are
the same as the master side, but keyed on `req_len` (the slave decodes
requests). Registry capacity, full-registry `MB_ERR_NO_MEMORY` behavior
and updates-to-existing-FC semantics match `mb_master_register_fc`.
Registering a standard FC number affects framing/fingerprint/
`addr_ranges` only — dispatch keeps preferring the built-in store handlers
(matching the njs `_handleFC` switch), while the access gates consult the
registration first (matching njs `runCheckAddress`).

`mb_addr_ranges_fn` reports one touched range per `visit` call:

```c
void my_ranges(uint8_t unit, uint8_t fc, const uint8_t* pdu, size_t pdu_len,
               mb_addr_range_visit_fn visit, void* user) {
  visit(MB_TABLE_HOLDING_REGS, start, end, user);   /* [start, end] inclusive */
}
```

---

## Compile-time configuration (mb_config.h)

All switches default to ON; override with `-DMB_CONF_XXX=0`. They trim the
implementation only, never the API — headers stay complete, opts structs
never change, a disabled feature fails at `create` with `MB_ERR_INVALID`, and
`--gc-sections` drops the code entirely. The ABI is configuration-independent.

| Switch | Off means |
|---|---|
| `MB_CONF_MASTER` | `mb_master_create` fails; master entry points are no-ops |
| `MB_CONF_SLAVE` | same for the slave |
| `MB_CONF_PROTO_TCP` / `MB_CONF_PROTO_RTU` / `MB_CONF_PROTO_ASCII` | that codec is dropped; create with it fails |
| `MB_CONF_DIAG` | diag call sites compiled out entirely (not even a NULL check) |
| `MB_CONF_CRC_TABLE` | CRC16 bitwise instead of table-driven (~512 B ROM saved; RTU only — ASCII uses LRC) |

The first line of defense is the linker, not these macros: build with
`-ffunction-sections -fdata-sections` and link with `-Wl,--gc-sections`.

### Capacity limits

Capacity limits are not on/off switches: they size fixed internal tables
inside the opaque instance, so public headers and opts structs never change
and `mb_xxx_sizeof()` always reflects the chosen value. Override with `-D`
(`#ifndef`-guarded in `mb_config.h`).

| Knob | Default | Range | Meaning |
|---|---|---|---|
| `MB_CONF_CUSTOM_FC_MAX` | `8` | `1..256` | max distinct custom FCs registered per master or slave instance. Full registry: registering a new FC fails `MB_ERR_NO_MEMORY` (no side effects), updating an already-registered FC still returns `MB_OK`; `unregister` / `off` frees a slot. |
| `MB_CONF_UNIT_MAX` | `247` | `1..247` | max number of distinct units simultaneously registered per slave instance. Unit ids in `1..247` may be arbitrary/sparse (only their count is capped by `MB_CONF_UNIT_MAX`, not their values). Full table rejects a new unit id with `MB_ERR_NO_MEMORY` (no side effects); updating an already-registered unit id still returns `MB_OK`; `mb_slave_remove_unit` frees a slot. Cuts the fixed unit table RAM. |

`MB_CONF_CUSTOM_FC_MAX = 0` or values above `256` fail at compile time with
`#error` (not registering any custom FC already costs nothing at runtime;
FC is one byte so at most 256 distinct values exist).

---

## Reference tables

### `mb_err_t`

| Code | Meaning |
|---|---|
| `MB_OK` | success |
| `MB_ERR_TIMEOUT` | response/total timeout (master) |
| `MB_ERR_TRANSPORT` | transport failure or an inconsistent response frame |
| `MB_ERR_CANCELLED` | cancelled by the user / destroyed |
| `MB_ERR_DROPPED` | pruned by the drop-stale/deduplicate queue policy (master) |
| `MB_ERR_INVALID` | bad argument; or reply on an aborted slave req |
| `MB_ERR_EXCEPTION` | peer returned an exception frame; code in `resp->exception_code` |
| `MB_ERR_DENIED` | a local access gate rejected the request (master) |
| `MB_ERR_NO_MEMORY` | caller-provided arena too small at create, or custom-FC / unit registry full at registration (no side effects) |

### Modbus exception codes (`mb_exc_t`)

`0x01` ILLEGAL_FUNCTION · `0x02` ILLEGAL_DATA_ADDRESS · `0x03`
ILLEGAL_DATA_VALUE · `0x04` SERVER_DEVICE_FAILURE · `0x05` ACKNOWLEDGE ·
`0x06` SERVER_DEVICE_BUSY · `0x08` MEMORY_PARITY_ERROR · `0x0A`
GATEWAY_PATH_UNAVAILABLE · `0x0B` GATEWAY_TARGET_FAILED

### Function codes (`mb_fc_t`)

| FC | Name | Constant |
|---|---|---|
| 0x01 | Read Coils | `MB_FC_READ_COILS` |
| 0x02 | Read Discrete Inputs | `MB_FC_READ_DISCRETE` |
| 0x03 | Read Holding Registers | `MB_FC_READ_HOLDING` |
| 0x04 | Read Input Registers | `MB_FC_READ_INPUT` |
| 0x05 | Write Single Coil | `MB_FC_WRITE_SINGLE_COIL` |
| 0x06 | Write Single Register | `MB_FC_WRITE_SINGLE_REG` |
| 0x08 | Diagnostics | `MB_FC_DIAGNOSTICS` |
| 0x0F | Write Multiple Coils | `MB_FC_WRITE_MULTI_COILS` |
| 0x10 | Write Multiple Registers | `MB_FC_WRITE_MULTI_REGS` |
| 0x11 | Report Server ID | `MB_FC_REPORT_SERVER_ID` |
| 0x16 | Mask Write Register | `MB_FC_MASK_WRITE_REG` |
| 0x17 | Read/Write Multiple Registers | `MB_FC_READWRITE_REGS` |
| 0x2B | Read Device Identification (MEI 0x0E) | `MB_FC_READ_DEVICE_ID` |

### Frame errors (`mb_frame_err_t`)

`MB_FRAME_ERR_HEX_CHAR` / `MB_FRAME_ERR_LRC` / `MB_FRAME_ERR_TOO_LONG` /
`MB_FRAME_ERR_LEN_SHORT` / `MB_FRAME_ERR_LEN_INVALID` (ASCII & TCP MBAP) ·
`MB_FRAME_ERR_T35_TIMEOUT` / `MB_FRAME_ERR_T15_TIMEOUT` (RTU) ·
`MB_FRAME_ERR_PROTOCOL_ID` (TCP). RTU CRC mismatches never surface here: the
CRC confirms frame boundaries, so bad frames are dropped silently.

---

## Recipes

### Driving the event loop (master, epoll-style)

```c
for (;;) {
    mb_master_pump(m);                        /* settle expired requests (callbacks fire here) */
    int delay = mb_master_next_delay(m);      /* the library reports the next timer */

    struct epoll_event ev[8];
    int n = epoll_wait(efd, ev, 8, delay < 0 ? -1 : (delay + 999) / 1000);

    for (int i = 0; i < n; i++) {             /* fds belong to the transport, unknown to the library */
        if (ev[i].events & EPOLLIN) {
            ssize_t r = read(fd, buf, sizeof buf);
            if (r > 0) mb_master_input(m, buf, r);
        }
        if (ev[i].events & EPOLLOUT) mb_master_tx_done(m); /* or per your transport's signal */
    }
}
```

Re-query `next_delay` after **every** library call.

### Fully static slave (no malloc)

```c
static _Alignas(max_align_t) uint8_t arena[8192];

mb_slave_opts_t opts;
mb_slave_opts_init(&opts);
opts.transport = my_transport;
opts.proto = MB_PROTO_RTU;
opts.u.rtu.frame_gap_us = mb_rtu_t35_us(9600);       /* spec timing helpers */
opts.u.rtu.inter_char_timeout_us = mb_rtu_t15_us(9600);
opts.clock = my_clock;

assert(mb_slave_sizeof(&opts) <= sizeof arena);      /* boot-time self-check */
opts.memory = arena;
opts.memory_len = mb_slave_sizeof(&opts);
mb_slave_t* s = NULL;
assert(mb_slave_create(&opts, &s) == MB_OK);
```

### A store handler with an asynchronous backend

```c
static void read_holding(void* ctx, mb_slave_req_t* req, uint16_t addr, uint16_t count) {
    my_unit_t* u = ctx;
    if (addr + count > u->len) {                     /* still validate your data window */
        mb_slave_reply_exception(req, MB_EXC_ILLEGAL_DATA_ADDRESS);
        return;
    }
    my_backend_fetch_async(u, addr, count, req);     /* hand the req off... */
}

static void on_fetch_done(my_unit_t* u, mb_slave_req_t* req) {
    uint8_t* buf = mb_slave_resp_buf(req, NULL);     /* ...complete it later, */
    /* fill buf[0..2*count] from u->regs ... */
    mb_slave_reply(req, 1 + 2 * count);              /* from any entry point */
}
```
