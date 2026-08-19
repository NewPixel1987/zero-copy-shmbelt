/* producer.c — single-producer side of the zero-copy belt.
 *
 * Creates/opens the POSIX shared-memory object, maps it, and streams
 * monotonically-numbered slots into the ring. Publishes each slot with a
 * release store on `head`; observes free space with an acquire load on
 * `tail`. Single writer => head needs no RMW, just owner-local + release.
 *
 * Direct syscalls only (shm_open/ftruncate/mmap/munmap/shm_unlink).
 * No heap, no libc string ops on the hot path, no external deps.
 */

#define _POSIX_C_SOURCE 200809L

#include "zero_copy_belt.h"

#include <fcntl.h>      /* shm_open, O_* */
#include <sys/mman.h>   /* mmap, munmap, shm_open, shm_unlink */
#include <unistd.h>     /* ftruncate, close */
#include <signal.h>     /* sigaction, SIGINT */
#include <stdio.h>      /* fprintf, perror */
#include <stdlib.h>     /* exit */

static volatile sig_atomic_t g_stop = 0;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }

int main(void)
{
    const size_t shm_size = sizeof(struct ZeroCopyBuffer);

    /* Trap SIGINT so we can munmap + unlink the object on the way out. */
    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    /* Create (or open) the shared segment and size it exactly. */
    int fd = shm_open(SHM_NAME, O_CREAT | O_RDWR, 0666);
    if (fd < 0) { perror("shm_open"); return 1; }

    if (ftruncate(fd, (off_t)shm_size) != 0) {
        perror("ftruncate");
        close(fd);
        shm_unlink(SHM_NAME);
        return 1;
    }

    struct ZeroCopyBuffer *buf =
        mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) {
        perror("mmap");
        close(fd);
        shm_unlink(SHM_NAME);
        return 1;
    }
    close(fd); /* the mapping keeps the object alive; fd no longer needed */

    /* Fresh belt: reset the levers. */
    atomic_store_explicit(&buf->head, 0u, memory_order_relaxed);
    atomic_store_explicit(&buf->tail, 0u, memory_order_relaxed);

    fprintf(stderr, "[producer] belt up: %zu bytes, %u slots x %u B payload\n",
            shm_size, (unsigned)BUFFER_SIZE, (unsigned)SLOT_PAYLOAD_SIZE);

    /* Single producer owns `head`: keep a local copy, avoid re-loading. */
    unsigned int head = 0u;

    while (!g_stop) {
        /* Occupancy = head - tail (modular). Full when it hits BUFFER_SIZE. */
        unsigned int tail = atomic_load_explicit(&buf->tail, memory_order_acquire);
        if ((unsigned int)(head - tail) >= (unsigned int)BUFFER_SIZE) {
            BELT_RELAX();          /* belt full: back off without melting the CPU */
            continue;
        }

        struct DataSlot *slot = &buf->slots[head & BELT_MASK];

        /* Write payload first, publish sequence via the release store below.
         * "Dummy data" = touch the head of the payload; no alloc, no memcpy. */
        slot->payload[0] = (unsigned char)(head & 0xFFu);
        slot->sequence   = head;   /* monotonic id, validated by the consumer */

        /* Publish: release pairs with the consumer's acquire load of head. */
        atomic_store_explicit(&buf->head, head + 1u, memory_order_release);
        head++;

        if ((head & 0x3FFFFFu) == 0u)
            fprintf(stderr, "[producer] published %u slots\n", head);
    }

    fprintf(stderr, "\n[producer] SIGINT: tearing down belt\n");
    munmap(buf, shm_size);
    shm_unlink(SHM_NAME);   /* producer owns the object lifetime */
    return 0;
}
