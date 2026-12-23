// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

// Reading a stored network name (firmware/node/nv_text.h) against an NVM3
// that, like the SDK's, reads an object only at exactly its stored length: a
// name of any length is read back, not lost to the default.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "nv_text.h"

static int s_checks;
#define CHECK(c) do { assert(c); s_checks++; } while (0)

#define KEY 0x11u
#define READ_DATA_SIZE 0xF00Du   // the SDK's status for a read at another length

static nvm3_Handle_t s_handle;
nvm3_Handle_t *nvm3_defaultHandle = &s_handle;

static unsigned char s_data[64];
static size_t s_len;   // 0: nothing stored
static bool s_fail_read;

Ecode_t nvm3_getObjectInfo(nvm3_Handle_t *h, nvm3_ObjectKey_t key, uint32_t *type, size_t *len)
{
  (void)h;
  if (key != KEY || s_len == 0) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  *type = NVM3_OBJECTTYPE_DATA;
  *len = s_len;
  return ECODE_NVM3_OK;
}

Ecode_t nvm3_readData(nvm3_Handle_t *h, nvm3_ObjectKey_t key, void *value, size_t len)
{
  (void)h;
  if (key != KEY || s_len == 0) {
    return ECODE_NVM3_ERR_KEY_NOT_FOUND;
  }
  if (len != s_len || s_fail_read) {
    return READ_DATA_SIZE;
  }
  memcpy(value, s_data, len);
  return ECODE_NVM3_OK;
}

static void store(const void *v, size_t len)
{
  memcpy(s_data, v, len);
  s_len = len;
}

int main(void)
{
  char out[33];

  // A name stored with its NUL, as `wisun name <name>` and `thread name
  // <name>` write it. A read at a fixed buffer size fails for it, shorter
  // or longer.
  store("mesh-a", sizeof "mesh-a");
  CHECK(nvm3_readData(nvm3_defaultHandle, KEY, out, sizeof out - 1) != ECODE_NVM3_OK);
  CHECK(nvm3_readData(nvm3_defaultHandle, KEY, out, 4) != ECODE_NVM3_OK);
  CHECK(nv_read_text(KEY, out, sizeof out) && strcmp(out, "mesh-a") == 0);

  // A name that fills the buffer exactly, its NUL included.
  char full[33];
  memset(full, 'x', 32);
  full[32] = '\0';
  store(full, sizeof full);
  CHECK(nv_read_text(KEY, out, sizeof out) && strcmp(out, full) == 0);

  // Stored without its NUL: still terminated.
  store("abc", 3);
  memset(out, 'z', sizeof out);
  CHECK(nv_read_text(KEY, out, sizeof out) && strcmp(out, "abc") == 0);

  // Without its NUL and filling the buffer: it would not fit, so refused, not cut.
  store(full, 33);
  memset(s_data + 32, 'x', 1);
  CHECK(!nv_read_text(KEY, out, sizeof out) && out[0] == '\0');

  // Too long for the buffer: refused, not cut.
  char longer[40];
  memset(longer, 'y', 39);
  longer[39] = '\0';
  store(longer, sizeof longer);
  CHECK(!nv_read_text(KEY, out, sizeof out) && out[0] == '\0');

  // Empty, missing, or unreadable: false and empty, so the caller uses its default.
  store("", 1);
  CHECK(!nv_read_text(KEY, out, sizeof out) && out[0] == '\0');
  s_len = 0;
  CHECK(!nv_read_text(KEY, out, sizeof out) && out[0] == '\0');
  store("mesh-a", sizeof "mesh-a");
  s_fail_read = true;
  CHECK(!nv_read_text(KEY, out, sizeof out) && out[0] == '\0');
  s_fail_read = false;

  // No room at all.
  CHECK(!nv_read_text(KEY, out, 0));

  printf("test_nv_text: %d checks\n", s_checks);
  return 0;
}
