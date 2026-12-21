// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* secure_zero — clear memory that held a secret, in a way the compiler keeps.
 *
 * A memset of a buffer that is not read again is a dead store, and an
 * optimiser (link-time optimisation especially) may drop it, leaving the
 * secret where it was. Stores through a volatile pointer are part of the
 * program's observable behaviour, so none is dropped. Both chips and the host
 * tests use this one clear, the core's own buffers included.
 *
 * A pure header, so the host tests compile it as it is.
 */

#ifndef SECURE_ZERO_H
#define SECURE_ZERO_H

#include <stddef.h>
#include <stdint.h>

static inline void secure_zero(void *p, size_t n)
{
  volatile uint8_t *v = (volatile uint8_t *)p;
  while (n-- > 0) {
    *v++ = 0;
  }
}

#endif
