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

/* c-modbus compile-time feature switches: trim code size for constrained
 * targets. All defaults are ON.
 *
 * First line of defense is the linker, not these macros: build with
 * -ffunction-sections -fdata-sections and link with -Wl,--gc-sections
 * (embedded toolchains do this by default). The switches below only cover
 * what internal dispatch keeps reachable (protocol layers, diag call sites).
 *
 * Binding rules:
 *   - Switches trim IMPLEMENTATION ONLY, never the API: headers stay
 *     complete, opts structs never change with configuration, and a disabled
 *     feature fails at create with MB_ERR_INVALID. The ABI is therefore
 *     configuration-independent (struct_size / mb_xxx_sizeof() stay
 *     meaningful).
 *   - Coarse-grained by code size (KB-scale) only. NO per-function-code
 *     switches: byte-scale FCs are already covered by runtime NULL handlers
 *     (slave replies exception 0x01) and linker GC of unreferenced request
 *     APIs. Corollary: request APIs must never be referenced from static
 *     tables — that would defeat linker GC.
 *
 * Override any switch with -DMB_CONF_XXX=0 (or by defining it before this
 * header is first included). Applications do not need this header; it
 * configures the library build only.
 */
#ifndef CMODBUS_MB_CONFIG_H
#define CMODBUS_MB_CONFIG_H

/* Master side. 0 = mb_master_create() fails with MB_ERR_INVALID, all other
 * master entry points compile to no-ops. */
#ifndef MB_CONF_MASTER
#define MB_CONF_MASTER 1
#endif

/* Slave side. Same semantics as MB_CONF_MASTER. */
#ifndef MB_CONF_SLAVE
#define MB_CONF_SLAVE 1
#endif

/* Protocol layers. Disabling a protocol drops its codec/framing code;
 * create with that proto fails with MB_ERR_INVALID. */
#ifndef MB_CONF_PROTO_TCP
#define MB_CONF_PROTO_TCP 1
#endif
#ifndef MB_CONF_PROTO_RTU
#define MB_CONF_PROTO_RTU 1
#endif
#ifndef MB_CONF_PROTO_ASCII
#define MB_CONF_PROTO_ASCII 1
#endif

/* Diagnostics callbacks. 0 compiles the call sites out entirely (not even a
 * NULL check on hot paths); mb_*_set_diag() remain as no-ops. */
#ifndef MB_CONF_DIAG
#define MB_CONF_DIAG 1
#endif

/* CRC16 implementation: 1 = table-driven (~512 B ROM, fast), 0 = bitwise
 * (slow, minimal code). Only relevant to RTU targets (ASCII uses LRC). */
#ifndef MB_CONF_CRC_TABLE
#define MB_CONF_CRC_TABLE 1
#endif

#if !MB_CONF_MASTER && !MB_CONF_SLAVE
#error "c-modbus: at least one of MB_CONF_MASTER / MB_CONF_SLAVE must be 1"
#endif

#if !MB_CONF_PROTO_TCP && !MB_CONF_PROTO_RTU && !MB_CONF_PROTO_ASCII
#error "c-modbus: at least one protocol layer must be enabled"
#endif

#endif /* CMODBUS_MB_CONFIG_H */
