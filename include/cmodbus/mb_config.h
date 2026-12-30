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

/* c-modbus compile-time configuration: feature switches (trim code size for
 * constrained targets) and capacity limits. Feature switches default to ON.
 *
 * First line of defense is the linker, not these macros: build with
 * -ffunction-sections -fdata-sections and link with -Wl,--gc-sections
 * (embedded toolchains do this by default). The switches below only cover
 * what internal dispatch keeps reachable (protocol layers, diag call sites).
 *
 * Binding rules:
 *   - Switches trim IMPLEMENTATION ONLY, never the API: headers stay
 *     complete, opts structs never change with configuration, and a disabled
 *     feature fails at create with MB_ERR_INVALID. The public ABI is
 *     therefore configuration-independent (struct_size stays meaningful).
 *   - Coarse-grained by code size (KB-scale) only. NO per-function-code
 *     switches: byte-scale FCs are already covered by runtime NULL handlers
 *     (slave replies exception 0x01) and linker GC of unreferenced request
 *     APIs. Corollary: request APIs must never be referenced from static
 *     tables — that would defeat linker GC.
 *   - Capacity limits are NOT switches: they size fixed internal tables
 *     inside the opaque instance (allocated via malloc or carved from the
 *     caller's arena), so they only change mb_xxx_sizeof(), never public
 *     headers or opts structs.
 *
 * Override any entry with -D... (or by defining it before this header is
 * first included). Applications do not need this header; it configures the
 * library build only.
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

/* Custom-FC registry capacity: maximum number of distinct custom function
 * codes simultaneously registered on one master or slave instance.
 * Default 8; valid range 1..256 (one per uint8_t FC value). 0 is rejected
 * because not registering any custom FC already costs nothing at runtime.
 * This is a capacity limit, not a feature switch: opts structs and public
 * headers never change, only internal instance arena sizing follows the
 * knob (always reflected by mb_master_sizeof() / mb_slave_sizeof()).
 * A full registry rejects a NEW FC with MB_ERR_NO_MEMORY (no side effects)
 * while still accepting updates to already-registered FCs. */
#ifndef MB_CONF_CUSTOM_FC_MAX
#define MB_CONF_CUSTOM_FC_MAX 8
#endif

#if MB_CONF_CUSTOM_FC_MAX < 1 || MB_CONF_CUSTOM_FC_MAX > 256
#error "c-modbus: MB_CONF_CUSTOM_FC_MAX must be in [1, 256]"
#endif

/* Maximum number of distinct units simultaneously registered on one slave
 * instance (compact store table of MB_CONF_UNIT_MAX entries). Default 247
 * allows every protocol unit id (1..247) to be registered, matching the
 * previous 256-slot table's registration capability; valid range 1..247.
 * Unit ids are matched by value, so any sparse set in 1..247 fits as long
 * as its size <= MB_CONF_UNIT_MAX (e.g. 2 units {10, 200} with capacity 2).
 * Full table rejects a NEW unit id with MB_ERR_NO_MEMORY (no side effects)
 * while still accepting updates to already-registered unit ids.
 * Capacity limit, not a feature switch: only mb_slave_sizeof() changes. */
#ifndef MB_CONF_UNIT_MAX
#define MB_CONF_UNIT_MAX 247
#endif

#if MB_CONF_UNIT_MAX < 1 || MB_CONF_UNIT_MAX > 247
#error "c-modbus: MB_CONF_UNIT_MAX must be in [1, 247]"
#endif

#if !MB_CONF_MASTER && !MB_CONF_SLAVE
#error "c-modbus: at least one of MB_CONF_MASTER / MB_CONF_SLAVE must be 1"
#endif

#if !MB_CONF_PROTO_TCP && !MB_CONF_PROTO_RTU && !MB_CONF_PROTO_ASCII
#error "c-modbus: at least one protocol layer must be enabled"
#endif

#endif /* CMODBUS_MB_CONFIG_H */
