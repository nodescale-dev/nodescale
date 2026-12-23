// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#include "nv_text.h"

#include <stdint.h>

bool nv_read_text(nvm3_ObjectKey_t key, char *out, size_t size)
{
  if (size == 0) {
    return false;
  }
  uint32_t type;
  size_t len = 0;
  out[0] = '\0';
  if (nvm3_getObjectInfo(nvm3_defaultHandle, key, &type, &len) != ECODE_NVM3_OK || len == 0 || len > size ||
      nvm3_readData(nvm3_defaultHandle, key, out, len) != ECODE_NVM3_OK ||
      (len == size && out[size - 1] != '\0')) {
    out[0] = '\0';
    return false;
  }
  if (len < size) {
    out[len] = '\0';
  }
  return out[0] != '\0';
}
