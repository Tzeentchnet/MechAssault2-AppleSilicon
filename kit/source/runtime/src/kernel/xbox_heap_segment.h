#pragma once
/* The heap-segment reservation rule (xbox_HeapSegmentPolicy, xbox_memory_layout.c), alone so a unit test
 * can run it (tests/game/heap_segment_test.c).
 *
 * A title's XAPI heap grows by reserving a new segment, asking first for the sum of every segment so far
 * (each new one twice the last) and, on STATUS_NO_MEMORY, for half of that, then half again, never below
 * what the allocation needs (RtlpExtendHeap). A refusal is that heap's normal way down to a smaller
 * segment. Refuse while the request leaves the heap less than `margin` of contiguous free space; never
 * refuse a request of `floor` bytes or less, so the last, smallest request is always tried. */
#include <stdint.h>

static inline int xbox_segment_should_refuse(uint32_t size, uint64_t largest_free, uint32_t margin, uint32_t floor)
{
    if (size <= floor)
        return 0;
    return (uint64_t)size + margin > largest_free;
}
