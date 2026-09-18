# CLAUDE.md

c-modbus: a C port of [njs-modbus](https://github.com/xiejay97/njs-modbus) (the author's public TS library). Callback-driven with an external event loop; master / slave; TCP / RTU / ASCII.

**The public API contract is the headers under `include/cmodbus/`** — header comments state the contract.

## Commands (repo root)

```bash
cmake -B build/debug -DCMAKE_BUILD_TYPE=Debug && cmake --build build/debug
ctest --test-dir build/debug --output-on-failure
clang-format -i include/cmodbus/*.h src/*.c src/internal/*.[ch] tests/*.[ch]   # must run before committing
clang-tidy -p build/debug src/*.c src/internal/*.c tests/*.c
```

Done means: zero build warnings + ctest green + no format diff. clang-tidy noise inherent to the API (short params like `m`/`cb`, swappable same-type `addr/count`) must not be "fixed" by renaming the public API — tune `.clang-tidy` instead.

## Red lines (violating any of these is a bug)

1. Callbacks fire only synchronously from the entry points `input / pump / tx_done / reset / destroy`; no threads or locks inside the library.
2. Time enters only via the `mb_clock_fn` sampled once at each entry point's top, always with a monotonicity clamp.
3. Exactly-once settlement: five outcomes for master (success/timeout/cancel/exception/transport error), three for slave (reply / reply_exception / abort).
4. No malloc/free during a request's lifetime; resizing an internal struct must update `mb_xxx_sizeof()` accordingly.
5. Callback pointers are valid only inside the callback; handles die at settlement; reusing a slave pool slot must bump its generation counter.
6. Feature switches live only in `include/cmodbus/mb_config.h` (all on by default, `#ifndef`-overridable) and trim implementation, never API: headers stay complete, opts never change with config, a disabled feature fails at create with `MB_ERR_INVALID`. Only these coarse switches exist: `MB_CONF_MASTER` / `MB_CONF_SLAVE` / `MB_CONF_PROTO_{TCP,RTU,ASCII}` / `MB_CONF_DIAG` / `MB_CONF_CRC_TABLE`. No per-FC switches (runtime NULL handlers + `--gc-sections` already cover that); request APIs must never be referenced from static tables.

## Style

- C11, zero warnings under `-Wall -Wextra -Wpedantic`; formatting follows `.clang-format`.
- POSIX naming: functions/typedefs/structs lower_case with the `mb_` prefix; macros and enum constants UPPER_CASE.
- Comments in English; include as `#include "cmodbus/xxx.h"`.
- Hot paths (CRC/LRC, frame parsing, bit packing): inline small ops, zero allocation; control paths favor readability.

## Porting and process

- Before porting a module, read the corresponding njs-modbus source and tests. Landing order: RTU master → TCP master + concurrency pool → ASCII → slave → (v2) concurrency helpers. Do not skip steps.
- Tests use greatest (vendored; registry in `third_party/README.md`); assert on contracts, not implementation details; timing tests must use a fake clock — never sleep. Build and run ctest with at least two configurations: all-on (default) and minimal (one proto, `MB_CONF_DIAG=0`).
- Third-party code is always vendored into `third_party/` and registered.
- Commits follow Conventional Commits: `<type>(<scope>): <description>`, imperative present tense.
