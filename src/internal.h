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

#include <stddef.h>

#include "internal/clock.h"
#include "internal/crc.h"
#include "internal/fp.h"
#include "internal/pack.h"
#include "internal/pool.h"
#include "internal/proto.h"
#include "internal/timer.h"

/* Maximum fundamental alignment, expressed in C99 so source drop-in builds
 * defaulting to -std=gnu99 (or strict c99) compile without C11 keywords.
 * alignof(max_align_t) equals the strictest of long long / long double on
 * mainstream ABIs; pointers cover architectures aligning them higher. */
typedef union {
  long long ll;
  long double ld;
  void* ptr;
  void (*fn)(void);
} mbi_align_max_t;

typedef struct {
  char c;
  mbi_align_max_t u;
} mbi_align_probe_t;

#define MBI_MAX_ALIGN offsetof(mbi_align_probe_t, u)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(MBI_MAX_ALIGN == _Alignof(max_align_t),
               "MBI_MAX_ALIGN must equal max_align_t alignment");
#endif

#endif /* CMODBUS_INTERNAL_H */
