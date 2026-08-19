/* belt_bench.c — honest throughput harness for the zero-copy belt.
 *
 * Forks two real processes over the same shm_open + mmap segment and the same
 * acquire/release protocol as producer.c / consumer.c. Reports TWO numbers,
 * because conflating them is how ring buffers end up with fantasy GB/s:
 *
 *   FULL     producer writes all SLOT_PAYLOAD_SIZE bytes, consumer reads them.
 *            -> GB/s here is bytes ACTUALLY MOVED. This is the throughput.
 *
 *   PROTOCOL producer touches one byte per slot (what the shipped demo does).
 *            -> isolates the atomics/cache-line/spin cost from memory bandwidth.
 *            Do NOT multiply this rate by the slot size: that counts slot
 *            CAPACITY, not bytes moved, and reports a number we never achieve.
 */

#define _POSIX_C_SOURCE 200809L

#include "zero_copy_belt.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BENCH_SHM   "/zero_copy_belt_bench"
#define RUN_SECS    6.0
#define CLOCK_CHECK 1024u   /* poll the clock every N slots (power of two) */

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* full=1 -> move a real SLOT_PAYLOAD_SIZE payload; full=0 -> protocol only. */
static void bench(int full, const char *label)
{
    const size_t shm_size = sizeof(struct ZeroCopyBuffer);

    shm_unlink(BENCH_SHM);
    int fd = shm_open(BENCH_SHM, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); exit(1); }
    if (ftruncate(fd, (off_t)shm_size) != 0) { perror("ftruncate"); exit(1); }

    struct ZeroCopyBuffer *buf =
        mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) { perror("mmap"); exit(1); }
    close(fd);

    atomic_store_explicit(&buf->head, 0u, memory_order_relaxed);
    atomic_store_explicit(&buf->tail, 0u, memory_order_relaxed);

    pid_t pid = fork();
    if (pid < 0) { perror("fork"); exit(1); }

    if (pid == 0) {
        /* ---- child: producer (identical protocol to producer.c) ---- */
        unsigned int head = 0u;
        double deadline = now_s() + RUN_SECS + 1.0;
        /* Poll the clock only every CLOCK_CHECK slots: calling clock_gettime on
         * every iteration costs more than the handoff it is trying to measure. */
        for (;;) {
            if ((head & (CLOCK_CHECK - 1u)) == 0u && now_s() >= deadline) break;

            unsigned int tail =
                atomic_load_explicit(&buf->tail, memory_order_acquire);
            if ((unsigned int)(head - tail) >= (unsigned int)BUFFER_SIZE) {
                BELT_RELAX();
                continue;
            }
            struct DataSlot *slot = &buf->slots[head & BELT_MASK];

            if (full)
                memset(slot->payload, (int)(head & 0xFFu), SLOT_PAYLOAD_SIZE);
            else
                slot->payload[0] = (unsigned char)(head & 0xFFu);

            slot->sequence = head;
            atomic_store_explicit(&buf->head, head + 1u, memory_order_release);
            head++;
        }
        munmap(buf, shm_size);
        _exit(0);
    }

    /* ---- parent: consumer (identical protocol to consumer.c) ---- */
    unsigned int tail = 0u;
    unsigned long long drained = 0ull, bad = 0ull, acc = 0ull;
    double t0 = now_s(), deadline = t0 + RUN_SECS, tend = t0;

    for (;;) {
        if ((tail & (CLOCK_CHECK - 1u)) == 0u) {
            tend = now_s();
            if (tend >= deadline) break;
        }
        unsigned int head = atomic_load_explicit(&buf->head, memory_order_acquire);
        if (head == tail) { BELT_RELAX(); continue; }

        const struct DataSlot *slot = &buf->slots[tail & BELT_MASK];
        if (slot->sequence != tail) ++bad;

        if (full) {
            /* read every cache line of the payload, in place */
            for (unsigned k = 0; k < SLOT_PAYLOAD_SIZE; k += 64)
                acc += slot->payload[k];
        } else {
            acc += slot->payload[0];
        }

        atomic_store_explicit(&buf->tail, tail + 1u, memory_order_release);
        tail++;
        ++drained;
    }
    double elapsed = tend - t0;

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    munmap(buf, shm_size);
    shm_unlink(BENCH_SHM);

    double mhs = (double)drained / elapsed / 1e6;
    if (full) {
        double gbs = (double)drained * SLOT_PAYLOAD_SIZE / elapsed / 1e9;
        printf("  %-26s %8.2f M/s   %8.2f GB/s   (%llu bad)\n",
               label, mhs, gbs, bad);
    } else {
        printf("  %-26s %8.2f M/s   %8s        (%llu bad)\n",
               label, mhs, "--", bad);
    }
    (void)acc;
}

int main(void)
{
    printf("\nzero-copy belt — %.0fs per run, two processes over shm_open+mmap\n",
           RUN_SECS);
    printf("  %-26s %10s   %11s\n", "workload", "handoffs", "throughput");
    printf("  ---------------------------------------------------------------\n");
    bench(1, "FULL 4KB payload");
    bench(0, "protocol only (1B/slot)");
    printf("  ---------------------------------------------------------------\n");
    printf("  Throughput = bytes ACTUALLY moved. The protocol row is intentionally\n"
           "  left blank: multiplying it by the %u B slot size would report slot\n"
           "  CAPACITY, not bytes moved.\n\n", (unsigned)SLOT_PAYLOAD_SIZE);
    return 0;
}
