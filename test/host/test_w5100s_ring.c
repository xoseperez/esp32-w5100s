/*
 * SPDX-FileCopyrightText: 2026 Xose Pérez
 * SPDX-License-Identifier: Apache-2.0
 *
 * The W5100S ring split: every transfer covers exactly its bytes, in order, inside the ring, and
 * splits only where it crosses the ring's end.
 */
#include "unity.h"
#include "w5100s_ring.h"

#define BASE 0x6000
#define SIZE 0x2000

void setUp(void) {}

void tearDown(void) {}

/* The spans must cover len bytes that, walked in order, are the ring offsets ptr, ptr+1, … mod size. */
static void check_cover(uint16_t ptr, uint16_t len)
{
    w5100s_span_t s[2];
    const size_t n = w5100s_ring_spans(BASE, SIZE, ptr, len, s);
    TEST_ASSERT_TRUE(n == 1 || n == 2);
    uint32_t expect = ptr & (SIZE - 1);
    uint32_t total = 0;
    for (size_t i = 0; i < n; i++) {
        TEST_ASSERT_TRUE(s[i].len > 0);
        TEST_ASSERT_TRUE(s[i].addr >= BASE);
        TEST_ASSERT_TRUE((uint32_t)s[i].addr + s[i].len <= BASE + SIZE);
        TEST_ASSERT_EQUAL_UINT32(expect, (uint32_t)(s[i].addr - BASE));
        expect = (expect + s[i].len) & (SIZE - 1);
        total += s[i].len;
    }
    TEST_ASSERT_EQUAL_UINT32(len, total);
    /* Two spans only when the transfer really crosses the end. */
    TEST_ASSERT_EQUAL(((ptr & (SIZE - 1)) + len > SIZE) ? 2 : 1, n);
}

static void test_start_at_zero(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(1, w5100s_ring_spans(BASE, SIZE, 0, 100, s));
    TEST_ASSERT_EQUAL_HEX16(BASE, s[0].addr);
    TEST_ASSERT_EQUAL(100, s[0].len);
}

static void test_ends_exactly_at_edge(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(1, w5100s_ring_spans(BASE, SIZE, SIZE - 100, 100, s));
    TEST_ASSERT_EQUAL_HEX16(BASE + SIZE - 100, s[0].addr);
    TEST_ASSERT_EQUAL(100, s[0].len);
}

static void test_crosses_edge_by_one(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(2, w5100s_ring_spans(BASE, SIZE, SIZE - 99, 100, s));
    TEST_ASSERT_EQUAL_HEX16(BASE + SIZE - 99, s[0].addr);
    TEST_ASSERT_EQUAL(99, s[0].len);
    TEST_ASSERT_EQUAL_HEX16(BASE, s[1].addr);
    TEST_ASSERT_EQUAL(1, s[1].len);
}

/* The 2-byte frame header itself can straddle the edge. */
static void test_header_split_one_and_one(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(2, w5100s_ring_spans(BASE, SIZE, SIZE - 1, 2, s));
    TEST_ASSERT_EQUAL_HEX16(BASE + SIZE - 1, s[0].addr);
    TEST_ASSERT_EQUAL(1, s[0].len);
    TEST_ASSERT_EQUAL_HEX16(BASE, s[1].addr);
    TEST_ASSERT_EQUAL(1, s[1].len);
}

/* The largest frame with its header, at every offset where it can touch the edge. */
static void test_largest_frame_at_every_edge_offset(void)
{
    for (uint32_t off = SIZE - 1516; off < SIZE; off++) {
        check_cover((uint16_t)off, 1516);
    }
}

/* The chip's pointers are free-running: only their low bits address the ring. */
static void test_pointer_wraps_past_ffff(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(2, w5100s_ring_spans(BASE, SIZE, 0xFFFF, 4, s));
    TEST_ASSERT_EQUAL_HEX16(BASE + SIZE - 1, s[0].addr);
    TEST_ASSERT_EQUAL(1, s[0].len);
    TEST_ASSERT_EQUAL_HEX16(BASE, s[1].addr);
    TEST_ASSERT_EQUAL(3, s[1].len);
    for (uint32_t ptr = 0xF000; ptr <= 0xFFFF; ptr += 7) {
        check_cover((uint16_t)ptr, 1516);
        check_cover((uint16_t)(ptr + 0x2000), 60); /* the same offset, one ring further on */
    }
}

static void test_refused_lengths(void)
{
    w5100s_span_t s[2];
    TEST_ASSERT_EQUAL(0, w5100s_ring_spans(BASE, SIZE, 5, 0, s));
    TEST_ASSERT_EQUAL(0, w5100s_ring_spans(BASE, SIZE, 5, SIZE + 1, s));
    TEST_ASSERT_EQUAL(0, w5100s_ring_spans(BASE, 0x1800, 5, 10, s)); /* not a power of two */
    TEST_ASSERT_EQUAL(2, w5100s_ring_spans(BASE, SIZE, 5, SIZE, s)); /* the whole ring */
}

static void test_every_offset_small_and_large(void)
{
    for (uint32_t off = 0; off < SIZE; off++) {
        check_cover((uint16_t)off, 1);
        check_cover((uint16_t)off, 2);
        check_cover((uint16_t)off, 60);
    }
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_start_at_zero);
    RUN_TEST(test_ends_exactly_at_edge);
    RUN_TEST(test_crosses_edge_by_one);
    RUN_TEST(test_header_split_one_and_one);
    RUN_TEST(test_largest_frame_at_every_edge_offset);
    RUN_TEST(test_pointer_wraps_past_ffff);
    RUN_TEST(test_refused_lengths);
    RUN_TEST(test_every_offset_small_and_large);
    return UNITY_END();
}
