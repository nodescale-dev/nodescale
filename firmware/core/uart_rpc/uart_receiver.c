// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#include "uart_receiver.h"
#include "cobs.h"
#include "crc16.h"
#include "uart_rpc.h" // The higher layer to dispatch to
#include "uart_hal.h"
#include "../secure_zero.h"

#include <string.h> // For memcpy

// The frame of uart_frame.h, read here rather than
// through uart_frame_decode(): the framing must not change, since existing
// devices and tools read it. test_uart_frame checks that the two agree.

// If no complete frame delimiter arrives within this time after first byte,
// discard the partial frame.  Prevents a single truncated message from
// corrupting every subsequent frame.
#define STALE_FRAME_TIMEOUT_MS  200

uint8_t decoded_buffer[MAX_COBS_FRAME_SIZE];   // Decoded COBS payload + CRC

void uart_receiver_init(uart_rpc_context_t *context) {
    context->frame_buffer_idx = 0;
    context->frame_start_ms = 0;
}

// Process a received COBS frame, invoke RPC decoder 
static void process_frame(uart_rpc_context_t *context) {
    if (context->frame_buffer_idx == 0) {
        return; // Empty frame
    }

    // Decode the COBS frame
    size_t decoded_len = cobs_decode(context->frame_buffer, context->frame_buffer_idx, decoded_buffer);

    if (decoded_len < CRC_SIZE) {
        // Frame is too short to contain a CRC
        uart_hal_log_err("RPC RX: frame too short for CRC");
        return;
    }

    // Validate the CRC
    size_t payload_len = decoded_len - CRC_SIZE;
    uint16_t received_crc = ((uint16_t)decoded_buffer[payload_len] << 8) | decoded_buffer[payload_len + 1];
    uint16_t calculated_crc = crc16_ccitt_calculate(decoded_buffer, payload_len);

    if (received_crc == calculated_crc) {
        // CRC is valid, dispatch the payload to the RPC layer
        uart_rpc_decode_and_dispatch(context, decoded_buffer, payload_len);
    } else {
        // CRC error, discard the frame
        uart_hal_log_err("RPC RX: CRC mismatch, frame discarded");
    }
}

// A frame may carry a secret (the coprocessor's joining code in an ot_cli
// reply): once handled or discarded, none of it stays in the frame buffer or
// in the decoded copy, which is never longer than the frame. A handler reads
// the frame only while it runs (coproc_link.h).
static void drop_frame(uart_rpc_context_t *context) {
    secure_zero(decoded_buffer, context->frame_buffer_idx);
    secure_zero(context->frame_buffer, context->frame_buffer_idx);
    context->frame_buffer_idx = 0;
}

// Poll UART for received bytes. Call periodically from main loop.
void uart_receiver_process(uart_rpc_context_t *context) {
  uart_hal_status_t status;
  uint8_t rxbuf[32];
  size_t bytes_read = 0;

  // Consume all available data
  while (1) {
    status = uart_hal_read(context->uart_handle, rxbuf, sizeof(rxbuf), &bytes_read);
    if (status == UART_HAL_STATUS_OK && bytes_read > 0) {
        uint8_t *bufp = rxbuf;
        while (bytes_read--) {
            uint8_t byte = *bufp++;
            if (byte == 0x00) {
                // Frame delimiter found, process the buffered frame
                process_frame(context);
                // Reset for the next frame
                drop_frame(context);
            } else {
                if (context->frame_buffer_idx < MAX_COBS_FRAME_SIZE) {
                    // Record timestamp of first byte in a new frame
                    if (context->frame_buffer_idx == 0) {
                        context->frame_start_ms = uart_hal_ms();
                    }
                    context->frame_buffer[context->frame_buffer_idx++] = byte;
                } else {
                    // Frame overflow, discard and reset
                    uart_hal_log_err("RPC RX: frame overflow, discarded");
                    drop_frame(context);
                }
            }
        }
    } else {
        // No more data available or error occurred
        break;
    }
  }

  // Stale-frame detection: if we have a partial frame that has been sitting
  // without a delimiter for too long, discard it.  This prevents a single
  // truncated message (e.g. from RX buffer overflow) from poisoning all
  // subsequent frames.
  if (context->frame_buffer_idx > 0) {
      uint32_t elapsed = uart_hal_ms() - context->frame_start_ms;
      if (elapsed > STALE_FRAME_TIMEOUT_MS) {
          uart_hal_log_err("RPC RX: stale partial frame discarded");
          drop_frame(context);
      }
  }
  secure_zero(rxbuf, sizeof rxbuf);
}
