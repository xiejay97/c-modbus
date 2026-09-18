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

/* Internal clock sampling with the monotonicity clamp (base.h core
 * contract 2: time enters only via the mb_clock_fn, sampled once at each
 * entry point's top): every entry point samples the clock through this
 * helper, so a regressing clock (a 32-bit hardware tick extended in
 * software with a race, RTC slew) can never move the library's notion of
 * time backwards. */
#ifndef CMODBUS_INTERNAL_CLOCK_H
#define CMODBUS_INTERNAL_CLOCK_H

#include "cmodbus/base.h"

/* Sample the clock once and clamp against the previous sample:
 * max(prev, now). The caller keeps the returned value and passes it back
 * as prev on the next entry point. */
static inline mb_time_us mbi_clock_sample(mb_clock_fn fn, void* ctx,
                                          mb_time_us prev) {
  const mb_time_us now = fn(ctx);
  return now < prev ? prev : now;
}

#endif /* CMODBUS_INTERNAL_CLOCK_H */
