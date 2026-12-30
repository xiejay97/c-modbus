# c-modbus

A C port of [njs-modbus](https://github.com/xiejay97/njs-modbus): a callback-driven Modbus protocol library with an external event loop (master / slave, TCP / RTU / ASCII).

[njs-modbus](https://github.com/xiejay97/njs-modbus) is a public library I maintain (TypeScript, zero dependencies, TCP / RTU / ASCII / UDP / TLS). c-modbus ports its core: master, slave, the protocol layers, and the abstract pipeline. Concrete transports are **excluded** — serial / TCP / UDP / TLS plug in through the transport vtable, so the same code runs in Linux userspace, on an RTOS, or on bare-metal MCUs.

## Current status

**Implemented**: master and slave over RTU / TCP / ASCII, all four queue strategies, the three-tier timeout model, custom function codes, access gates and audit hooks — fully unit-tested ([tests/](tests/)) against the public contract. Header comments under [include/cmodbus/](include/cmodbus/) are the authoritative contract; the full reference is [docs/API.md](docs/API.md).

## Design highlights

- **Single-threaded contract**: no threads, no locks inside the library. All callbacks fire synchronously from the entry points only: `mb_xxx_input()` (bytes received), `mb_xxx_pump()` (clock advance), `mb_xxx_reset()` (transport drop / reconnect), `mb_xxx_destroy()`, plus `mb_master_tx_done()` (write completion — master only; the slave has no `tx_done`). The event loop belongs to the caller (the libuv / lwIP / nghttp2 paradigm).
- **Clock callback**: instead of a `now` parameter, an `mb_clock_fn` is registered at create; the library samples it once per entry point and clamps it to be monotonic, defending against clock regressions.
- **Exactly-once settlement**: every master request settles exactly once (success / timeout / cancel / exception / transport error / dropped by queue policy / access-denied); every dispatched slave request is completed by its handler exactly once via `reply` / `reply_exception` (a pending slave request dies at `reset` / `destroy` — the caller initiated the teardown, so no notification is fired; a late reply fails with `MB_ERR_INVALID`). `destroy()` synchronously settles everything pending.
- **Zero-allocation hot path**: request pools and RX buffers are allocated once at create, or carved from a caller-provided arena (`mb_xxx_sizeof()` reports the required size). No malloc during a request's lifetime.
- **Borrowed data + settlement-invalidated handles**: PDU / frame pointers are valid only inside their callback; request handles die when the settlement callback returns (libuv handle semantics). Slave slots carry a generation counter, so a stale `reply` safely fails with `MB_ERR_INVALID`.

## Layout

```
├── include/cmodbus/        # public API
│   ├── mb.h                # umbrella header
│   ├── base.h              # clock / error codes / protocols / queue strategies / transport
│   ├── master.h            # master API (opts, four entry points, request APIs)
│   └── slave.h             # slave API (opts, unit routing, store table, completion channels)
├── src/                    # library implementation (+ internal/ building blocks)
├── tests/                  # unit tests (greatest + CTest)
└── third_party/greatest/   # vendored single-header test framework (ISC)
```

## Build

```bash
cmake -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug
```

Produces the static library `build/debug/src/libcmodbus.a`. Debug builds enable ASan/UBSan.

## Integrating into your project

**CMake `add_subdirectory`** (vendored copy or submodule) — warnings, sanitizers and tests stay inside this repo, only the `cmodbus` target is exposed:

```cmake
add_subdirectory(third_party/c-modbus)
target_link_libraries(your_app PRIVATE cmodbus)
```

**Install + `find_package`**:

```bash
cmake --install build/release --prefix /your/stage
```
```cmake
find_package(cmodbus REQUIRED)
target_link_libraries(your_app PRIVATE cmodbus::cmodbus)
```

**Source drop-in** (Keil / IAR / plain Makefiles): compile `src/*.c` + `src/internal/*.c` and add two include paths — `include/` (public API) and `src/` (needed only while compiling the library itself). No build system, no codegen, no dependencies. Sources are C11 and also compile cleanly as C99 / `gnu99` (`-std=gnu99 -Wall -Wextra -Wpedantic` warning-free).

Feature switches are compile-time `-D` flags, never API changes: `MB_CONF_MASTER` / `MB_CONF_SLAVE` / `MB_CONF_PROTO_{TCP,RTU,ASCII}` / `MB_CONF_DIAG` / `MB_CONF_CRC_TABLE`; a disabled feature fails at `create` with `MB_ERR_INVALID` and is dropped entirely by `--gc-sections`.

Capacity limits also live in `mb_config.h` (`#ifndef`-overridable) and size internal tables only — opts and the public ABI never change, `mb_xxx_sizeof()` reflects the chosen size: `MB_CONF_CUSTOM_FC_MAX` (default `8`, range `1..256`) caps how many distinct custom FCs one master or slave instance can have registered at once, and `MB_CONF_UNIT_MAX` (default `247`, range `1..247`) caps how many units one slave can have registered at once (unit ids `1..247` may be arbitrary and sparse, e.g. `{10, 200}` fits `MB_CONF_UNIT_MAX = 2`). A full registry rejects a new FC / unit id with `MB_ERR_NO_MEMORY` (no side effects) while still accepting updates to already-registered ones.

The only glue your project implements: a transport (`write`, optional `close`) and a monotonic microsecond clock.

## Test

```bash
ctest --test-dir build/debug --output-on-failure
```

## Usage model

The library owns no event loop; the caller drives the four entry points when event sources are ready:

```c
for (;;) {
    mb_master_pump(m);                        /* settle expired requests (callbacks fire here) */
    int delay = mb_master_next_delay(m);      /* the library reports the next timer */

    struct epoll_event ev[8];
    int n = epoll_wait(efd, ev, 8, delay < 0 ? -1 : (delay + 999) / 1000);

    for (int i = 0; i < n; i++) {             /* fds belong to the transport, unknown to the library */
        if (ev[i].events & EPOLLIN) {
            ssize_t r = read(fd, buf, sizeof buf);
            if (r > 0) mb_master_input(m, buf, r);    /* frame callbacks / settlements fire here */
        }
    }
}
```

One rule: **re-query `next_delay` after every library call**.

### Fully static allocation

No malloc is required: size the arena with `mb_xxx_sizeof()` and hand it in at create (an undersized arena fails with `MB_ERR_NO_MEMORY` and no side effects):

```c
static _Alignas(max_align_t) uint8_t arena[32768];

mb_slave_opts_t opts;
mb_slave_opts_init(&opts);
opts.transport = my_transport;
opts.proto = MB_PROTO_RTU;
opts.clock = my_clock;
assert(mb_slave_sizeof(&opts) <= sizeof arena);
opts.memory = arena;
opts.memory_len = mb_slave_sizeof(&opts);

mb_slave_t* s = NULL;
mb_slave_create(&opts, &s);
```

### A minimal slave

Handlers own the request and complete it once — synchronously inside the handler or asynchronously later:

```c
static void read_holding(void* ctx, mb_slave_req_t* req, uint16_t addr, uint16_t count) {
    my_regs_t* regs = ctx;
    if (addr + count > regs->len) { mb_slave_reply_exception(req, MB_EXC_ILLEGAL_DATA_ADDRESS); return; }
    uint8_t* buf = mb_slave_resp_buf(req, NULL);   /* zero-copy response slot */
    buf[0] = (uint8_t)(2 * count);
    for (uint16_t i = 0; i < count; i++) {
        buf[1 + 2 * i]     = (uint8_t)(regs->v[addr + i] >> 8);
        buf[2 + 2 * i] = (uint8_t)(regs->v[addr + i]);
    }
    mb_slave_reply(req, 1 + 2 * count);
}

static const mb_slave_store_t store = { .ctx = &my_regs, .read_holding = read_holding };
mb_slave_add_unit(s, 1, &store);
```

## Alignment with njs-modbus

- The four queue strategies (drop-stale / fifo / deduplicate / concurrent), the three-tier timeout model (library default → opts override → per-request override), slave unit routing (`addUnit`), and `writeRangeLock` map one-to-one onto the njs version.
- C-specific additions: bounded-queue overflow semantics (master rejects synchronously, slave replies exception 0x06), the arena memory model, the `mb_clock_fn` clock callback, and a create-time check that `concurrent` is TCP-only (njs restricts it at the type level only) — explicit choices forced by the absence of a GC and a runtime.

## License

[Business Source License 1.1](LICENSE) (the same license as njs-modbus): free production use for individuals, educational institutions, non-profits, and companies under US $1M annual revenue; converts to the Apache License 2.0 on 2029-06-24. Vendored code under `third_party/` keeps its own license (greatest: ISC).
