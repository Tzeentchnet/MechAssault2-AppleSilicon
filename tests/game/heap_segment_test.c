/* 1.2.3: the heap-segment reservation rule (kernel/xbox_heap_segment.h) against the title's own retry
 * (XAPI RtlpExtendHeap 0x002BA28A): ask for max(needed + 4 KB, SegmentReserve); on STATUS_NO_MEMORY halve,
 * never below needed + 4 KB, and give up when that one fails too. Built and run by
 * tests/installer/test_heap_123.py. */
#include <stdio.h>
#include <stdint.h>
#include "kernel/xbox_heap_segment.h"

#define MB (1024u * 1024u)
#define KB 1024u
static int fails;

/* The size RtlpExtendHeap ends up reserving, or 0 when it gives up. */
static uint32_t extend(uint32_t seg_reserve, uint32_t needed, uint64_t largest, uint32_t margin, uint32_t floor,
                       int *asks)
{
    uint32_t want = needed + 0x1000, r = want > seg_reserve ? want : seg_reserve;
    *asks = 0;
    for (;;) {
        ++*asks;
        if (!xbox_segment_should_refuse(r, largest, margin, floor))
            return r;
        if (r == want)
            return 0;
        r >>= 1;
        if (r < want) r = want;
    }
}

static void expect(const char *what, uint32_t seg_reserve, uint32_t needed, uint64_t largest, uint32_t want_size)
{
    int asks;
    uint32_t got = extend(seg_reserve, needed, largest, 16 * MB, 2 * MB, &asks);
    if (got != want_size) {
        printf("FAIL %s: reserved %u KB, want %u KB\n", what, got / KB, want_size / KB);
        fails++;
    } else
        printf("ok   %s: %u KB after %d ask(s)\n", what, got / KB, asks);
}

int main(void)
{
    /* Normal start: the front end's 8 MB segment with a 35.9 MB free tail is granted as before. */
    expect("front end 8 MB, 35936 KB free", 8 * MB, 300 * KB, 35936ull * KB, 8 * MB);
    /* The harvest chain (before: 16 MB taken, 5.3 MB left): 16 and 8 refused, 4 MB granted. */
    expect("campaign 16 MB, 22556 KB free", 16 * MB, 820 * KB, 22556ull * KB, 4 * MB);
    /* The report MA2 session at Mission_13a (18.2 MB free): down to 2 MB. */
    expect("report 16 MB, 18240 KB free", 16 * MB, 820 * KB, 18240ull * KB, 2 * MB);
    /* Plenty of room: untouched. */
    expect("16 MB, 40 MB free", 16 * MB, 820 * KB, 40ull * MB, 16 * MB);
    /* An odd SegmentReserve sum halves to a size under the floor, which is always asked for. */
    expect("odd sum 15 MB, 3 MB free", 15 * MB + 64 * KB, 900 * KB, 3ull * MB, (15 * MB + 64 * KB) >> 3);
    /* No room at all: the smallest request is still asked for (the heap answers, not the rule). */
    {
        int asks;
        uint32_t got = extend(16 * MB, 1000 * KB, 0, 16 * MB, 2 * MB, &asks);
        if (!got || got > 2 * MB || got < 1000 * KB + 0x1000) { printf("FAIL tight heap: %u KB\n", got / KB); fails++; }
        else printf("ok   tight heap: %u KB asked last\n", got / KB);
    }
    /* Every needed size an XAPI segment allocation can have (up to the ~1 MB direct-allocation threshold)
     * ends in a request the rule lets through, for any SegmentReserve and any free space. */
    for (uint32_t need = 4 * KB; need <= 1040 * KB; need += 4 * KB)
        for (uint32_t sr = 1 * MB; sr <= 64 * MB; sr += 3 * MB + 4 * KB) {
            int asks;
            uint32_t got = extend(sr, need, 0, 16 * MB, 2 * MB, &asks);
            if (!got || got < need + 0x1000 || asks > 8) {
                printf("FAIL need %u KB, reserve %u KB: got %u KB in %d asks\n", need / KB, sr / KB, got / KB, asks);
                fails++;
                need = 0x7FFFFFFF; break;
            }
        }
    /* Floor and below: never refused. */
    if (xbox_segment_should_refuse(2 * MB, 0, 16 * MB, 2 * MB) || xbox_segment_should_refuse(64 * KB, 0, 16 * MB, 2 * MB)) {
        printf("FAIL floor refused\n"); fails++;
    }
    printf(fails ? "%d failure(s)\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
