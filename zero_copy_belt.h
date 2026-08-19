#ifndef ZERO_COPY_BELT_H
#define ZERO_COPY_BELT_H

#include <stdatomic.h>
#include <stdalign.h> // Required for clean, standard C11 alignment

#define SHM_NAME "/zero_copy_belt"
#define BUFFER_SIZE 64  // Must be a power of two for bitwise optimization
#define SLOT_PAYLOAD_SIZE 4096 // 4KB per data chunk (matches Linux page size)

struct __attribute__((aligned(64))) DataSlot {
    unsigned int sequence;
    unsigned char payload[SLOT_PAYLOAD_SIZE];
};

/*
 * The corrected mechanical structure.
 * Head and Tail are now explicitly padded to 64-byte boundaries,
 * ensuring they never occupy the same CPU cache line (no false sharing).
 */
struct ZeroCopyBuffer {
    alignas(64) _Atomic unsigned int head; // Dedicated cache line for Producer updates
    alignas(64) _Atomic unsigned int tail; // Dedicated cache line for Consumer updates

    // The physical conveyor belt slots remain cache-aligned
    struct DataSlot slots[BUFFER_SIZE];
};

/* ------------------------------------------------------------------ *
 *  Index mask for branch-free power-of-two wrapping:                  *
 *      slot_index = counter & BELT_MASK                               *
 *  head/tail are free-running monotonic counters; the occupancy is    *
 *  (head - tail) in modular unsigned arithmetic, which is exact as    *
 *  long as BUFFER_SIZE divides 2^32 (guaranteed: power of two).       *
 * ------------------------------------------------------------------ */
#define BELT_MASK (BUFFER_SIZE - 1u)

/* Lightweight CPU spin hint: PAUSE on x86, yield elsewhere. Keeps the  *
 * busy-wait from melting the core / starving the sibling hyperthread.  */
#if defined(__x86_64__) || defined(__i386__)
#  define BELT_RELAX() __builtin_ia32_pause()
#else
#  include <sched.h>
#  define BELT_RELAX() sched_yield()
#endif

#endif // ZERO_COPY_BELT_H
