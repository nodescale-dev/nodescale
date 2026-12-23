// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* bundle — the application bundle format (TheoryOfOps.md 6.3).
 *
 * One file, <app>-<version>.fpk, built by firmware/python/tools/bundle.py:
 *
 *   0        "FPK1"
 *   4        header length H, 32-bit little-endian
 *   8        the header, a CBOR map of H bytes
 *   8 + H    the files' bodies, concatenated in the header's order
 *   then     SHA-256 over every byte before it: the bundle's hash (32 bytes)
 *   then     the signature, when the header names one (S bytes; none: S = 0)
 *
 * so the hash sits at N - 32 - S. A gateway that signs serves the signed form as
 * <app>-<version>.sfpk beside the original .fpk, and makes the delta and the
 * transit file below from that signed form. A core that reads them asks for
 * the delta, then the transit file, then the .sfpk, then the .fpk (a secure
 * build never asks for the .fpk, which it would refuse); a core
 * that reads signatures but neither asks for the .sfpk first, then the .fpk
 * if the gateway has none; an older core, which refuses a signed bundle, only
 * ever asks for the .fpk. The signature signs the hash, and the hash
 * covers the header, so the scheme the header names is signed too: stripping
 * the signature changes the header, the hash and the bundle's identity.
 *
 * The header's keys, all text:
 *
 *   "app"      the application's name, [a-z0-9_], 1 to 23 characters (no "-":
 *              the file name splits at its first)
 *   "version"  its version, [0-9A-Za-z.+-], 1 to 15 characters
 *   "api"      the lowest nodescale.API_VERSION it runs on
 *   "mpy"      the .mpy files it carries: the format version (low byte)
 *              and, when any carries native code, that .mpy header's feature
 *              byte, its native architecture and sub-version (next byte);
 *              0 or absent: it carries none
 *   "trial"    seconds the application has to call nodescale.sys.ready() after
 *              an install, 5 to 600; absent: 60
 *   "files"    [[path, length], ...], 1 to BUNDLE_MAX_FILES, paths relative
 *              to the application directory; "main.py" must be one
 *   "pack"     the pack the application belongs to, [a-z0-9_], 1 to 23
 *              characters: the namespace of its feature-set keys beside the
 *              core's (TheoryOfOps.md 5.3); absent: none
 *   "sig"      the signature scheme: 1 (BUNDLE_SIG_P256), an ECDSA P-256
 *              signature of the bundle's hash by the site key, r then s,
 *              32 bytes each, big-endian (S = 64); absent or 0: unsigned. A
 *              core older than this field refuses a signed bundle (its sizes
 *              do not add up), and every core refuses a scheme it does not know
 *   "core"     [name, ...], up to BUNDLE_CORE_MAX: the core's feature sets
 *              the application needs enabled, each [a-z0-9_], 1 to 15
 *              characters; the core enables them while it runs, and refuses
 *              a bundle naming one it does not have; absent: none
 *
 * Other unknown keys are ignored, so a later builder may add some.
 * Paths are of [A-Za-z0-9_.-] segments separated by "/", none of them "." or
 * "..", so nothing unpacks outside the application directory; "bundle.json"
 * is the installer's own (the bundle's name, version and hash). Any file type
 * may be carried: .py and .mpy code, and data (JSON, CBOR, CSV, binary) the
 * application reads with open(). Data the device writes for itself lives in
 * /data/<app>/, which no install touches.
 *
 * This file parses and validates the format only: what this core can run
 * (the API and .mpy versions) is the image's to decide. The one exception is
 * a secure build (NODESCALE_SECURE_BUILD), which refuses here any bundle whose
 * "mpy" declares native code: its signature covers the application, and
 * machine code the application carries would run outside everything the
 * core checks.
 */

#ifndef BUNDLE_H
#define BUNDLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BUNDLE_MAGIC        "FPK1"
#define BUNDLE_PREFIX_LEN   8          /* magic and header length */
#define BUNDLE_HASH_LEN     32
#define BUNDLE_SIG_P256     1          /* "sig": ECDSA P-256 of the hash, r then s */
#define BUNDLE_SIG_LEN      64         /* its length after the hash */
#define BUNDLE_EXT          "fpk"      /* <app>-<version>.fpk: the bundle as built */
#define BUNDLE_SIGNED_EXT   "sfpk"     /* <app>-<version>.sfpk: the form a gateway signed */
#define BUNDLE_Z_EXT        "fpz"      /* <app>-<version>.fpz: the bundle in transit, below */
#define BUNDLE_DELTA_EXT    "fpd"      /* <app>-<version>.<hash>.fpd: the bundle as a delta, below */
#define BUNDLE_HEADER_MAX   4096       /* 64 paths of 47 characters, and the rest */
#define BUNDLE_MAX_FILES    64
#define BUNDLE_APP_MAX      24         /* with the NUL */
#define BUNDLE_VERSION_MAX  16
#define BUNDLE_PATH_MAX     48
#define BUNDLE_TRIAL_DEFAULT_S 60
#define BUNDLE_PACK_MAX     24         /* with the NUL */
#define BUNDLE_CORE_MAX     8
#define BUNDLE_SET_NAME_MAX 16         /* with the NUL */

typedef enum {
  BUNDLE_OK,
  BUNDLE_E_MAGIC,      /* not a bundle */
  BUNDLE_E_HEADER,     /* the header is not the map above, or is too big */
  BUNDLE_E_NAME,       /* app or version missing or malformed */
  BUNDLE_E_PATH,       /* a path is malformed, repeated, or main.py is missing */
  BUNDLE_E_FILES,      /* no files, or too many */
  BUNDLE_E_SIZE,       /* the files and the hash do not add up to the bundle */
  BUNDLE_E_PACK,       /* pack or core malformed */
  BUNDLE_E_SIG,        /* a signature scheme this core does not know */
#if defined(NODESCALE_SECURE_BUILD)
  BUNDLE_E_NATIVE,     /* it carries native code, which a secure build never loads */
#endif
} bundle_err_t;

typedef struct {
  char path[BUNDLE_PATH_MAX];
  uint32_t offset;     /* from the start of the bundle */
  uint32_t len;
} bundle_file_t;

typedef struct {
  char app[BUNDLE_APP_MAX];
  char version[BUNDLE_VERSION_MAX];
  uint32_t api;
  uint32_t mpy;
  uint32_t trial_s;
  uint32_t size;       /* the whole bundle, hash and signature included */
  uint32_t hash_at;    /* where the hash is: the bytes before it are what it covers */
  uint32_t sig;        /* the signature scheme, BUNDLE_SIG_P256, or 0: unsigned */
  uint32_t nfiles;
  bundle_file_t files[BUNDLE_MAX_FILES];
  char pack[BUNDLE_PACK_MAX];                     /* "" for none */
  uint32_t ncore;
  char core[BUNDLE_CORE_MAX][BUNDLE_SET_NAME_MAX];
} bundle_info_t;

/** The header length a bundle's first BUNDLE_PREFIX_LEN bytes give, or 0 if
 *  they are not a bundle's, or the header would be over BUNDLE_HEADER_MAX. */
uint32_t bundle_header_len(const uint8_t prefix[BUNDLE_PREFIX_LEN]);

/**
 * Parse and validate a bundle's header.
 * @param header The H bytes after the prefix.
 * @param size   The whole bundle's size.
 */
bundle_err_t bundle_parse(const uint8_t *header, uint32_t header_len, uint32_t size, bundle_info_t *out);

/** Whether @p path is one a bundle may carry. */
bool bundle_path_ok(const char *path);

const char *bundle_err_name(bundle_err_t err);

/* A bundle in transit: <app>-<version>.fpz, the bundle compressed for the
 * mesh. The gateway writes it beside each .fpk, from the form it serves: the
 * .sfpk when it signs, else the .fpk. A node expands it into the slot as the
 * bundle itself before anything reads it, so the bundle's hash, signature,
 * header, install, trial and rollback are that form's exactly. Nothing in the
 * transit file is trusted: the stream is expanded within the bounds below,
 * and the bundle it makes is checked as one fetched whole, its signature
 * included, before it installs.
 *
 *   0   "FPZ1"
 *   4   method: 1, LZMA (a raw LZMA stream, with or without an end mark)
 *   5   the LZMA properties byte, (pb * 5 + lp) * 9 + lc; lc + lp at most 3
 *   6   0, 0
 *   8   the dictionary's size, 32-bit little-endian, 4 KB to 64 KB
 *   12  the bundle's size N
 *   16  the bundle's CRC-32 (crc32.h)
 *   20  the stream, which expands to exactly N bytes (a node makes the first
 *       N and reads no further)
 *
 * The bounds are the node's memory: the dictionary and the decoder's
 * probabilities (6 KB to 16 KB as lc + lp goes 0 to 3) are allocated only
 * while a bundle expands, from the C heap.
 *
 * A bundle as a delta: <app>-<version>.<base>.fpd, where <base> is the first
 * 16 hex digits of the hash of the bundle the node runs (app.hash: the hash
 * the bundle carries, signed or not, never its signature). It is
 * a transit file of method 2, whose stream expands to a patch that rebuilds
 * the bundle from what the node holds of that bundle: the files of the
 * application's image (app_area.h), in the image's order (each directory's
 * entries by name), their bytes concatenated, without bundle.json, the
 * installer's own. Its header is longer:
 *
 *   0   "FPZ1"
 *   4   method: 2, a delta
 *   5   to 19, as above
 *   20  the base: the first 8 bytes of its bundle's SHA-256
 *   28  the base's length, 32-bit little-endian
 *   32  the stream
 *
 * The patch is records until the bundle is whole, each:
 *
 *   varint d, then d bytes, each added (mod 256) to the base's byte at the
 *              base offset, which moves on by d
 *   varint e, then e bytes of the bundle as they are
 *   varint z, the base offset's move: z / 2, negative when z is odd
 *
 * a varint being 7 bits a byte, least significant first, the top bit set on
 * all but the last. A patch writer makes at most one record for each byte of
 * the bundle, plus one, and a record's three varints take at most 15 bytes,
 * so a patch is at most 16 bytes for each byte of the bundle, plus 16
 * (BUNDLE_Z_PATCH_MAX): a node refuses a longer one, which bounds the work
 * an expansion does before any check. The bundle's CRC-32 is checked as it is
 * made, and then
 * its SHA-256 as for any bundle, so a base that is not the one the delta was
 * made from never installs.
 */
#define BUNDLE_Z_MAGIC      "FPZ1"
#define BUNDLE_Z_HEADER_LEN 20
#define BUNDLE_Z_DELTA_HEADER_LEN 32
#define BUNDLE_Z_PATCH_MAX(size) (16ull * (size) + 16u)
#define BUNDLE_Z_LZMA       1
#define BUNDLE_Z_DELTA      2
#define BUNDLE_Z_BASE_ID_LEN 8
#define BUNDLE_Z_DICT_MIN   4096
#define BUNDLE_Z_DICT_MAX   65536
#define BUNDLE_Z_LCLP_MAX   3

typedef struct {
  uint8_t method;
  uint8_t props;       /* the LZMA properties byte */
  uint32_t dict;       /* the dictionary's size */
  uint32_t size;       /* the bundle's */
  uint32_t crc;        /* the bundle's CRC-32 */
  uint8_t base_id[BUNDLE_Z_BASE_ID_LEN];   /* a delta's base; else zero */
  uint32_t base_len;   /* a delta's base's length; else 0 */
  uint32_t header_len; /* where the stream starts */
} bundle_z_t;

/** Parse a transit header, @p len bytes from the file's start. False when
 *  they are not one this node can expand: another magic or method, bounds
 *  past the ones above, a header longer than @p len, or a bundle too short
 *  to be one. */
bool bundle_z_parse(const uint8_t *head, uint32_t len, bundle_z_t *out);

#ifdef __cplusplus
}
#endif

#endif /* BUNDLE_H */
