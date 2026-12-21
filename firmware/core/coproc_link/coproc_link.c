// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

/* coproc_link — message encoding and argument decoding for the link to the
 * coprocessor (coproc_link.h). */

#include "coproc_link.h"

#include <string.h>
#include "qcbor/qcbor_spiffy_decode.h"
#include "../secure_zero.h"
#include "uart_rpc/uart_sender.h"

#if MAX_PAYLOAD_SIZE < COPROC_LINK_MAX_PAYLOAD + 2 || MAX_COBS_FRAME_SIZE < COPROC_LINK_MAX_PAYLOAD + 2 + (COPROC_LINK_MAX_PAYLOAD / 254) + 1
#error "uart_rpc's sizes are below COPROC_LINK_MAX_PAYLOAD: define them in the image's CMakeLists.txt"
#endif

void coproc_link_init(coproc_link_t *link, uart_rpc_context_t *rpc)
{
  memset(link, 0, sizeof *link);
  link->rpc = rpc;
}

QCBOREncodeContext *coproc_link_begin(coproc_link_t *link, const char *name)
{
  QCBOREncode_Init(&link->enc, (UsefulBuf){ link->buf, COPROC_LINK_MAX_PAYLOAD });
  QCBOREncode_OpenArray(&link->enc);
  QCBOREncode_AddSZString(&link->enc, name);
  QCBOREncode_OpenArray(&link->enc);
  return &link->enc;
}

int coproc_link_send(coproc_link_t *link)
{
  QCBOREncode_CloseArray(&link->enc);
  QCBOREncode_CloseArray(&link->enc);
  UsefulBufC out;
  if (QCBOREncode_Finish(&link->enc, &out) != QCBOR_SUCCESS) {
    link->tx_errors++;
    secure_zero(link->buf, sizeof link->buf);
    return -1;
  }
  uart_send_packet(link->rpc->uart_handle, link->buf, out.len);
  // A message may carry a secret (the coprocessor's joining code in an ot_cli
  // reply): none of it stays in the buffer once it is on the wire.
  secure_zero(link->buf, out.len + 2);
  return 0;
}

void coproc_link_args_enter(QCBORDecodeContext *d)
{
  QCBORDecode_EnterArray(d, NULL);
}

int64_t coproc_link_get_int(QCBORDecodeContext *d)
{
  int64_t v = 0;
  QCBORDecode_GetInt64(d, &v);
  return v;
}

bool coproc_link_get_bool(QCBORDecodeContext *d)
{
  bool v = false;
  QCBORDecode_GetBool(d, &v);
  return v;
}

float coproc_link_get_float(QCBORDecodeContext *d)
{
  double v = 0.0;
  QCBORDecode_GetDouble(d, &v);
  return (float)v;
}

UsefulBufC coproc_link_get_bytes(QCBORDecodeContext *d)
{
  UsefulBufC v = NULLUsefulBufC;
  QCBORDecode_GetByteString(d, &v);
  return v;
}

void coproc_link_get_text(QCBORDecodeContext *d, char *out, size_t out_size)
{
  UsefulBufC v = NULLUsefulBufC;
  QCBORDecode_GetTextString(d, &v);
  size_t n = (v.ptr != NULL && v.len < out_size) ? v.len : (v.ptr != NULL ? out_size - 1 : 0);
  if (n > 0) {
    memcpy(out, v.ptr, n);
  }
  out[n] = '\0';
}

bool coproc_link_args_exit(QCBORDecodeContext *d)
{
  QCBORDecode_ExitArray(d);
  return QCBORDecode_GetError(d) == QCBOR_SUCCESS;
}
