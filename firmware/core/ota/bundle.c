// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* The application bundle format (bundle.h). */

#include "bundle.h"

#include <string.h>

#include "qcbor/qcbor_spiffy_decode.h"

uint32_t bundle_header_len(const uint8_t prefix[BUNDLE_PREFIX_LEN])
{
  if (memcmp(prefix, BUNDLE_MAGIC, 4) != 0) {
    return 0;
  }
  uint32_t h = (uint32_t)prefix[4] | ((uint32_t)prefix[5] << 8) | ((uint32_t)prefix[6] << 16) |
               ((uint32_t)prefix[7] << 24);
  return (h == 0 || h > BUNDLE_HEADER_MAX) ? 0 : h;
}

static bool chars_ok(const char *s, const char *extra, bool upper)
{
  for (; *s != '\0'; s++) {
    char c = *s;
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (upper && c >= 'A' && c <= 'Z') ||
        strchr(extra, c) != NULL) {
      continue;
    }
    return false;
  }
  return true;
}

bool bundle_path_ok(const char *path)
{
  size_t n = strlen(path);
  if (n == 0 || n >= BUNDLE_PATH_MAX || path[0] == '/' || path[n - 1] == '/') {
    return false;
  }
  const char *seg = path;
  for (;;) {
    const char *end = strchr(seg, '/');
    size_t len = end != NULL ? (size_t)(end - seg) : strlen(seg);
    if (len == 0 || (len == 1 && seg[0] == '.') || (len == 2 && seg[0] == '.' && seg[1] == '.')) {
      return false;
    }
    for (size_t i = 0; i < len; i++) {
      char c = seg[i];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
            c == '.' || c == '-')) {
        return false;
      }
    }
    if (end == NULL) {
      return true;
    }
    seg = end + 1;
  }
}

static bool copy_text(UsefulBufC text, char *out, size_t size)
{
  if (text.ptr == NULL || text.len == 0 || text.len >= size || memchr(text.ptr, 0, text.len) != NULL) {
    return false;
  }
  memcpy(out, text.ptr, text.len);
  out[text.len] = '\0';
  return true;
}

bundle_err_t bundle_parse(const uint8_t *header, uint32_t header_len, uint32_t size, bundle_info_t *out)
{
  memset(out, 0, sizeof *out);
  out->size = size;
  if (header_len == 0 || header_len > BUNDLE_HEADER_MAX) {
    return BUNDLE_E_HEADER;
  }

  QCBORDecodeContext dc;
  QCBORDecode_Init(&dc, (UsefulBufC){ header, header_len }, QCBOR_DECODE_MODE_NORMAL);
  QCBORDecode_EnterMap(&dc, NULL);
  if (QCBORDecode_GetError(&dc) != QCBOR_SUCCESS) {
    return BUNDLE_E_HEADER;
  }

  UsefulBufC app = NULLUsefulBufC, version = NULLUsefulBufC;
  QCBORDecode_GetTextStringInMapSZ(&dc, "app", &app);
  QCBORDecode_GetTextStringInMapSZ(&dc, "version", &version);
  if (QCBORDecode_GetAndResetError(&dc) != QCBOR_SUCCESS || !copy_text(app, out->app, sizeof out->app) ||
      !copy_text(version, out->version, sizeof out->version) || !chars_ok(out->app, "_", false) ||
      !chars_ok(out->version, ".+-", true)) {
    return BUNDLE_E_NAME;
  }

  uint64_t v;
  QCBORDecode_GetUInt64InMapSZ(&dc, "api", &v);
  if (QCBORDecode_GetAndResetError(&dc) != QCBOR_SUCCESS || v > UINT32_MAX) {
    return BUNDLE_E_HEADER;
  }
  out->api = (uint32_t)v;

  QCBORDecode_GetUInt64InMapSZ(&dc, "mpy", &v);
  QCBORError err = QCBORDecode_GetAndResetError(&dc);
  if (err == QCBOR_SUCCESS && v <= UINT32_MAX) {
    out->mpy = (uint32_t)v;
  } else if (err != QCBOR_ERR_LABEL_NOT_FOUND) {
    return BUNDLE_E_HEADER;
  }
#if defined(NODESCALE_SECURE_BUILD)
  if ((out->mpy >> 8) != 0U) {
    return BUNDLE_E_NATIVE;
  }
#endif

  out->trial_s = BUNDLE_TRIAL_DEFAULT_S;
  QCBORDecode_GetUInt64InMapSZ(&dc, "trial", &v);
  err = QCBORDecode_GetAndResetError(&dc);
  if (err == QCBOR_SUCCESS && v >= 5 && v <= 600) {
    out->trial_s = (uint32_t)v;
  } else if (err != QCBOR_ERR_LABEL_NOT_FOUND) {
    return BUNDLE_E_HEADER;
  }

  QCBORDecode_GetUInt64InMapSZ(&dc, "sig", &v);
  err = QCBORDecode_GetAndResetError(&dc);
  if (err == QCBOR_SUCCESS && (v == 0 || v == BUNDLE_SIG_P256)) {
    out->sig = (uint32_t)v;
  } else if (err == QCBOR_SUCCESS) {
    return BUNDLE_E_SIG;
  } else if (err != QCBOR_ERR_LABEL_NOT_FOUND) {
    return BUNDLE_E_HEADER;
  }

  UsefulBufC pack = NULLUsefulBufC;
  QCBORDecode_GetTextStringInMapSZ(&dc, "pack", &pack);
  err = QCBORDecode_GetAndResetError(&dc);
  if (err == QCBOR_SUCCESS) {
    if (!copy_text(pack, out->pack, sizeof out->pack) || !chars_ok(out->pack, "_", false)) {
      return BUNDLE_E_PACK;
    }
  } else if (err != QCBOR_ERR_LABEL_NOT_FOUND) {
    return BUNDLE_E_PACK;
  }

  QCBORItem core;
  QCBORDecode_GetItemInMapSZ(&dc, "core", QCBOR_TYPE_ARRAY, &core);
  err = QCBORDecode_GetAndResetError(&dc);
  if (err == QCBOR_SUCCESS) {
    if (core.val.uCount > BUNDLE_CORE_MAX) {
      return BUNDLE_E_PACK;
    }
    QCBORDecode_EnterArrayFromMapSZ(&dc, "core");
    for (uint32_t i = 0; i < core.val.uCount; i++) {
      UsefulBufC name = NULLUsefulBufC;
      QCBORDecode_GetTextString(&dc, &name);
      if (QCBORDecode_GetError(&dc) != QCBOR_SUCCESS || !copy_text(name, out->core[i], sizeof out->core[i]) ||
          !chars_ok(out->core[i], "_", false)) {
        return BUNDLE_E_PACK;
      }
    }
    QCBORDecode_ExitArray(&dc);
    out->ncore = core.val.uCount;
  } else if (err != QCBOR_ERR_LABEL_NOT_FOUND) {
    return BUNDLE_E_PACK;
  }

  QCBORItem files;
  QCBORDecode_GetItemInMapSZ(&dc, "files", QCBOR_TYPE_ARRAY, &files);
  if (QCBORDecode_GetAndResetError(&dc) != QCBOR_SUCCESS) {
    return BUNDLE_E_FILES;
  }
  if (files.val.uCount == 0 || files.val.uCount > BUNDLE_MAX_FILES) {
    return BUNDLE_E_FILES;
  }
  QCBORDecode_EnterArrayFromMapSZ(&dc, "files");
  uint32_t offset = BUNDLE_PREFIX_LEN + header_len;
  bool has_main = false;
  for (uint32_t i = 0; i < files.val.uCount; i++) {
    bundle_file_t *f = &out->files[i];
    UsefulBufC path = NULLUsefulBufC;
    uint64_t len = 0;
    QCBORDecode_EnterArray(&dc, NULL);
    QCBORDecode_GetTextString(&dc, &path);
    QCBORDecode_GetUInt64(&dc, &len);
    QCBORDecode_ExitArray(&dc);
    if (QCBORDecode_GetError(&dc) != QCBOR_SUCCESS || len > size) {
      return BUNDLE_E_HEADER;
    }
    if (!copy_text(path, f->path, sizeof f->path) || !bundle_path_ok(f->path)) {
      return BUNDLE_E_PATH;
    }
    for (uint32_t j = 0; j < i; j++) {
      if (strcmp(out->files[j].path, f->path) == 0) {
        return BUNDLE_E_PATH;
      }
    }
    if (strcmp(f->path, "bundle.json") == 0) {
      return BUNDLE_E_PATH;   // the installer's own record of the bundle
    }
    has_main |= strcmp(f->path, "main.py") == 0;
    f->offset = offset;
    f->len = (uint32_t)len;
    if ((uint64_t)offset + len > size) {
      return BUNDLE_E_SIZE;
    }
    offset += (uint32_t)len;
  }
  QCBORDecode_ExitArray(&dc);
  QCBORDecode_ExitMap(&dc);
  if (QCBORDecode_Finish(&dc) != QCBOR_SUCCESS) {
    return BUNDLE_E_HEADER;
  }
  if (!has_main) {
    return BUNDLE_E_PATH;
  }
  out->nfiles = files.val.uCount;
  uint32_t sig_len = out->sig == BUNDLE_SIG_P256 ? BUNDLE_SIG_LEN : 0;
  if ((uint64_t)offset + BUNDLE_HASH_LEN + sig_len != size) {
    return BUNDLE_E_SIZE;
  }
  out->hash_at = offset;
  return BUNDLE_OK;
}

static uint32_t le32_at(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool bundle_z_parse(const uint8_t *head, uint32_t len, bundle_z_t *out)
{
  memset(out, 0, sizeof *out);
  if (len < BUNDLE_Z_HEADER_LEN || memcmp(head, BUNDLE_Z_MAGIC, 4) != 0 || head[6] != 0 || head[7] != 0) {
    return false;
  }
  out->header_len = head[4] == BUNDLE_Z_LZMA    ? BUNDLE_Z_HEADER_LEN
                    : head[4] == BUNDLE_Z_DELTA ? BUNDLE_Z_DELTA_HEADER_LEN
                                                : UINT32_MAX;
  uint32_t props = head[5];
  uint32_t lc = props % 9u, lp = (props / 9u) % 5u, pb = props / 45u;
  if (len < out->header_len || pb > 4u || lc + lp > BUNDLE_Z_LCLP_MAX) {
    return false;
  }
  out->method = head[4];
  out->props = head[5];
  out->dict = le32_at(head + 8);
  out->size = le32_at(head + 12);
  out->crc = le32_at(head + 16);
  if (out->method == BUNDLE_Z_DELTA) {
    memcpy(out->base_id, head + 20, BUNDLE_Z_BASE_ID_LEN);
    out->base_len = le32_at(head + 28);
  }
  return out->dict >= BUNDLE_Z_DICT_MIN && out->dict <= BUNDLE_Z_DICT_MAX &&
         out->size > BUNDLE_PREFIX_LEN + BUNDLE_HASH_LEN;
}

const char *bundle_err_name(bundle_err_t err)
{
  switch (err) {
    case BUNDLE_OK:      return "ok";
    case BUNDLE_E_MAGIC: return "not a bundle";
    case BUNDLE_E_HEADER: return "bad header";
    case BUNDLE_E_NAME:  return "bad name or version";
    case BUNDLE_E_PATH:  return "bad path, or no main.py";
    case BUNDLE_E_FILES: return "no files, or too many";
    case BUNDLE_E_SIZE:  return "sizes do not add up";
    case BUNDLE_E_PACK:  return "bad pack or core sets";
    case BUNDLE_E_SIG:   return "an unknown signature scheme";
#if defined(NODESCALE_SECURE_BUILD)
    case BUNDLE_E_NATIVE: return "native code, which a secure build does not load";
#endif
  }
  return "?";
}
