/* Umbrella header for the c-modbus internal building blocks: clock clamp,
 * timer heap, slot pool, CRC/LRC, bit packing and big-endian helpers, ADU
 * fingerprint, protocol-layer interface.
 *
 * Internal only — nothing here is installed; the public API contract lives
 * in include/cmodbus/. Symbols carry the mbi_ prefix so they can never
 * collide with the public mb_ namespace.
 */
#ifndef CMODBUS_INTERNAL_H
#define CMODBUS_INTERNAL_H

#include "internal/clock.h"
#include "internal/crc.h"
#include "internal/fp.h"
#include "internal/pack.h"
#include "internal/pool.h"
#include "internal/proto.h"
#include "internal/timer.h"

#endif /* CMODBUS_INTERNAL_H */
