/* consumer.c — single-consumer side of the zero-copy belt.
 *
 * Opens the already-created shared segment, maps it, and drains slots in
 * order. Observes published data with an acquire load on `head`; frees a
 * slot back to the producer with a release store on `tail`. The payload is
 * read in place (zero-copy) — nothing is copied out of the mapping.
 *
 * Does NOT unlink the object (the producer owns its lifetime); on SIGINT it
 * only unmaps its own view.
 */

#define _POSIX_C_SOURCE 200809L

#include "zero_copy_belt.h"

#include <fcntl.h>      /* shm_open, O_* */
#include <sys/mman.h>   /* mmap, munmap, shm_open */
#include <unistd.h>     /* close */
#include <signal.h>     /* sigaction, SIGINT */
#include <stdio.h>      /* fprintf, perror */
#include <stdlib.h>     /* exit */

static volatile sig_atomic_t g_stop = 0;
static void on_sigint(int sig) { (void)sig; g_stop = 1; }

int main(void)
{
    const size_t shm_size = sizeof(struct ZeroCopyBuffer);

    struct sigaction sa = {0};
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);

    /* Attach to the existing segment (producer must have created it). */
    int fd = shm_open(SHM_NAME, O_RDWR, 0666);
    if (fd < 0) {
        perror("shm_open");
        fprintf(stderr, "[consumer] is the producer running? start it first.\n");
        return 1;
    }

    struct ZeroCopyBuffer *buf =
        mmap(NULL, shm_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (buf == MAP_FAILED) { perror("mmap"); close(fd); return 1; }
    close(fd);

    fprintf(stderr, "[consumer] attached: draining belt\n");

    /* Single consumer owns `tail`: keep a local copy. */
    unsigned int tail = atomic_load_explicit(&buf->tail, memory_order_relaxed);
    unsigned long long drained = 0ull, bad = 0ull;

    while (!g_stop) {
        /* Acquire-load head: pairs with the producer's release store. */
        unsigned int head = atomic_load_explicit(&buf->head, memory_order_acquire);
        if (head == tail) {
            BELT_RELAX();          /* belt empty: spin-hint / yield */
            continue;
        }

        const struct DataSlot *slot = &buf->slots[tail & BELT_MASK];

        /* Zero-copy validate: read the sequence straight out of the slot.
         * In a correct SPSC run it must equal the expected tail counter. */
        unsigned int seq = slot->sequence;
        unsigned char first = slot->payload[0];   /* in-place payload read */
        (void)first;

        if (seq != tail) {
            ++bad;
            fprintf(stderr, "[consumer] seq mismatch: got %u expected %u\n",
                    seq, tail);
        }

        /* Free the slot back to the producer (release pairs with its acquire). */
        atomic_store_explicit(&buf->tail, tail + 1u, memory_order_release);
        tail++;
        ++drained;

        if ((tail & 0x3FFFFFu) == 0u)
            fprintf(stderr, "[consumer] drained %llu slots (%llu bad)\n",
                    drained, bad);
    }

    fprintf(stderr, "\n[consumer] SIGINT: %llu slots drained, %llu bad. detaching\n",
            drained, bad);
    munmap(buf, shm_size);
    return 0;
}
