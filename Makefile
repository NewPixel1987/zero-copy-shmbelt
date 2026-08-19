# zero_copy_belt — lock-free SPSC shared-memory ring buffer
# Zero external deps; libc + POSIX (librt for shm_*) only.

CC      ?= cc
CFLAGS  := -O3 -Wall -Wextra -pedantic -std=c11 -pthread
LDLIBS  := -lrt
STRIP   ?= strip

BINS    := producer consumer

.PHONY: all clean run size bench

all: $(BINS)

producer: producer.c zero_copy_belt.h
	$(CC) $(CFLAGS) -o $@ producer.c $(LDLIBS)
	$(STRIP) --strip-all $@

consumer: consumer.c zero_copy_belt.h
	$(CC) $(CFLAGS) -o $@ consumer.c $(LDLIBS)
	$(STRIP) --strip-all $@

# Sizes should land well under the 30KB stripped target.
size: all
	@size $(BINS) 2>/dev/null || true
	@ls -l $(BINS)

# Reproduce the numbers in the README. Reports real payload throughput AND the
# protocol-only handoff rate, so neither can be quietly passed off as the other.
belt_bench: belt_bench.c zero_copy_belt.h
	$(CC) $(CFLAGS) -o $@ belt_bench.c $(LDLIBS)

bench: belt_bench
	@./belt_bench

clean:
	rm -f $(BINS) belt_bench
	-rm -f /dev/shm/zero_copy_belt
	-rm -f /dev/shm/zero_copy_belt_bench

# Auto-demo: producer in the background, consumer in the foreground.
# Press Ctrl-C to stop the consumer; the producer is then signalled to
# munmap + shm_unlink cleanly. For manual use, run each in its own terminal.
run: all
	@echo "[run] producer (bg) + consumer (fg). Ctrl-C to stop."
	@./producer & PROD=$$!; \
	 sleep 1; \
	 ./consumer; \
	 echo "[run] stopping producer (pid $$PROD)"; \
	 kill -INT $$PROD 2>/dev/null; wait $$PROD 2>/dev/null; true
