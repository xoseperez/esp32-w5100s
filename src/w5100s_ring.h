/*
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 * SPDX-License-Identifier: Apache-2.0
 *
 * Chip addresses of a transfer in one of the W5100S's buffer rings.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A run of consecutive chip addresses. */
typedef struct {
    uint16_t addr; /**< First chip address. */
    uint16_t len;  /**< Bytes. */
} w5100s_span_t;

/**
 * @brief Split a ring transfer into the chip addresses it covers.
 *
 * The W5100S's socket pointers (Sn_TX_WR, Sn_RX_RD) are free-running 16-bit counters, and the
 * chip doesn't wrap the host's accesses to its buffer memory: a transfer that runs past the end of
 * the ring has to be split, its second part starting again at the ring's base. Pure function, no
 * chip access.
 *
 * @param base Chip address of the ring's first byte.
 * @param size Ring size in bytes, a power of two.
 * @param ptr  Ring pointer of the transfer's first byte, any 16-bit value; only ptr & (size - 1) counts.
 * @param len  Bytes to transfer.
 * @param out  The one or two spans, in transfer order.
 * @return 1 or 2 spans; 0 when len is 0, len is larger than the ring, or size is not a power of two.
 */
size_t w5100s_ring_spans(uint16_t base, uint16_t size, uint16_t ptr, uint16_t len, w5100s_span_t out[2]);

#ifdef __cplusplus
}
#endif
