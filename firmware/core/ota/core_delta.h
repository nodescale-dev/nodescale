// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* core_delta — a core image sent as a delta from the core a node runs.
 *
 * <prefix>-v<M>_<m>.v<M>_<m>.gbd: the delta to the first version from the
 * second, which the node names from the version it runs (the self-applied
 * target's file prefix, fw_target.h). The node rebuilds the
 * new core's program bytes from its running core (read in place from flash)
 * and the patch, compresses them with lzma_enc.h, and writes an ordinary LZMA
 * GBL into the slot: the target GBL's head (its header and application tags,
 * carried here verbatim), one LZMA program tag, and the end tag
 * (FirmwareUpdate.md §2.5). The bootloader installs it as any GBL.
 *
 *   0   "GBD1"
 *   4   the patch stream's LZMA properties byte, (pb * 5 + lp) * 9 + lc;
 *       lc + lp at most 3
 *   5   the head's length H, a multiple of 4, at most 64
 *   6   0, 0
 *   8   the patch stream's dictionary, 4 KB to 16 KB
 *   12  the image's length N: its program bytes from its address, any gap 0xFF
 *   16  the image's CRC-32 (crc32.h)
 *   20  the image's address, the running core's start
 *   24  the base's length
 *   28  the first 8 bytes of the base's SHA-256: the running core's first
 *       base-length bytes
 *   36  the image's SHA-256
 *   68  the head: H bytes, a GBL header tag then an application tag
 *   68+H  a raw LZMA stream that expands to the patch: the records of a
 *       bundle's delta (bundle.h), from the base, until the image is whole
 *
 * The bounds are the node's memory: the stream's decoder takes at most
 * 16 KB of dictionary and 16 KB of probabilities, only while a core is
 * rebuilt. The image's SHA-256 is the judge: of the dry run that arms it, and
 * of the GBL read back from flash before its end tag is written.
 */
#ifndef CORE_DELTA_H
#define CORE_DELTA_H

#include <stdbool.h>
#include <stdint.h>

#include "bundle.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CORE_DELTA_MAGIC       "GBD1"
#define CORE_DELTA_FIXED_LEN   68u
#define CORE_DELTA_HEAD_MAX    64u
#define CORE_DELTA_DICT_MIN    4096u
#define CORE_DELTA_DICT_MAX    16384u
#define CORE_DELTA_LCLP_MAX    3u
#define CORE_DELTA_BASE_ID_LEN 8u
#define CORE_DELTA_SHA_LEN     32u

/* GBL tags (btl_gbl_format.h). */
#define GBL_TAG_ID_HEADER      0x03A617EBUL
#define GBL_TAG_ID_APPLICATION 0xF40A0AF4UL
#define GBL_TAG_ID_PROG_LZMA   0xFD0707FDUL
#define GBL_TAG_ID_END         0xFC0404FCUL
/* An application tag's value: type, version, capabilities, then the
 * 16-byte product ID (ApplicationData_t). */
#define GBL_APP_DATA_LEN       28u
#define GBL_APP_PRODUCT_AT     12u
#define GBL_PRODUCT_ID_LEN     16u
/* An LZMA program tag's value before its stream: the address, the
 * properties byte, the dictionary and the expanded length (8 bytes). */
#define GBL_LZMA_PREFIX_LEN    17u

typedef struct {
  bundle_z_t stream;       /* the patch stream, as a bundle delta's: its size and
                              CRC are the image's, its base the running core's */
  uint32_t address;
  uint8_t base_id[CORE_DELTA_BASE_ID_LEN];
  uint8_t sha[CORE_DELTA_SHA_LEN];
  const uint8_t *head;     /* inside the buffer parsed */
  uint32_t head_len;
  const uint8_t *product_id;   /* the head's application tag's */
} core_delta_t;

/** Parse a core delta's header, @p len bytes from the file's start (its
 *  first block will do). False when it is not one this node rebuilds:
 *  another magic, bounds past the ones above, a head that is not exactly a
 *  GBL header tag and an application tag, or a header longer than @p len. */
bool core_delta_parse(const uint8_t *buf, uint32_t len, core_delta_t *out);

/** The length of the GBL a core delta rebuilds into, given its compressed
 *  stream's length: the head, the LZMA program tag and the end tag. */
uint32_t core_delta_gbl_len(uint32_t head_len, uint32_t stream_len);

#ifdef __cplusplus
}
#endif

#endif /* CORE_DELTA_H */
