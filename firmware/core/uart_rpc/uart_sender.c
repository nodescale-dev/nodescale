// SPDX-FileCopyrightText: Firia, Inc. and NodeScale contributors
// SPDX-License-Identifier: Apache-2.0

#include "uart_sender.h"
#include "crc16.h"
#include "cobs.h"
#include "uart_hal.h"
#include "uart_rpc.h"   // the sizes (UART_RPC_SIZES)
#include "../secure_zero.h"

// The frame of uart_frame.h, written out here rather than
// through uart_frame_encode(): the framing must not change, since existing
// devices and tools read it. test_uart_frame checks that the two agree.

// Define a maximum payload size for buffer allocation.
// This should be large enough for your biggest possible CBOR message.
#ifndef MAX_PAYLOAD_SIZE
#define MAX_PAYLOAD_SIZE 300
#endif
uint8_t cobs_encoded_buffer[MAX_PAYLOAD_SIZE + (MAX_PAYLOAD_SIZE / 254) + 1 + 1];  // +1 for frame delimiter


// Add CRC16, COBS encode, and send payload. Buffer must have room to append 2-byte CRC.
void uart_send_packet(uart_hal_handle_t uart_handle, uint8_t *payload, size_t length) {
    if (length + 2 > MAX_PAYLOAD_SIZE) {  // Payload will include CRC
        uart_hal_log_err("RPC TX: payload too large");
        return;
    }

    // Calculate and append CRC
    uint16_t crc = crc16_ccitt_calculate(payload, length);
    payload[length] = (uint8_t)(crc >> 8);   // Big-endian CRC
    payload[length + 1] = (uint8_t)(crc & 0xFF);
    size_t total_length = length + CRC_SIZE;

    // COBS encode the result
    size_t encoded_len = cobs_encode(payload, total_length, cobs_encoded_buffer);

    // Transmit the COBS frame followed by the delimiter
    cobs_encoded_buffer[encoded_len] = 0x00;  // Frame delimiter
    // A frame may carry a secret: cleared once written. A write that timed out
    // may still have the DMA reading it, and keeps it until the next frame.
    if (uart_hal_write(uart_handle, cobs_encoded_buffer, encoded_len + 1) == UART_HAL_STATUS_OK) {
        secure_zero(cobs_encoded_buffer, encoded_len + 1);
    }
}
