/*
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 * SPDX-License-Identifier: Apache-2.0
 *
 * Chip addresses of a transfer in one of the W5100S's buffer rings.
 */
#include "w5100s_ring.h"

size_t w5100s_ring_spans(uint16_t base, uint16_t size, uint16_t ptr, uint16_t len, w5100s_span_t out[2])
{
    if (len == 0 || size == 0 || (size & (size - 1)) != 0 || len > size) {
        return 0;
    }
    const uint16_t offset = (uint16_t)(ptr & (size - 1));
    const uint16_t first = (uint16_t)(size - offset);
    out[0].addr = (uint16_t)(base + offset);
    if (len <= first) {
        out[0].len = len;
        return 1;
    }
    out[0].len = first;
    out[1].addr = base;
    out[1].len = (uint16_t)(len - first);
    return 2;
}
