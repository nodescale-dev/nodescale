// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* nv_text: read a NUL-terminated string stored in NVM3.
 *
 * NVM3 reads an object only at exactly its stored length, so a read at the
 * buffer's size fails for a string of any other length. This asks the
 * stored length first and reads exactly that.
 *
 * Host-tested (core/tests/test_nv_text.c).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "nvm3_default.h"

/** Read the string stored under @p key into @p out, which holds @p size
 *  bytes (at least one). False, with @p out empty, when none is stored, it
 *  is empty, it would not fit with its NUL, or the read fails. @p out is
 *  always NUL-terminated. */
bool nv_read_text(nvm3_ObjectKey_t key, char *out, size_t size);
