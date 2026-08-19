# Zero-Copy SHM Belt

**Two processes. One slab of shared memory. Zero copies, zero locks, zero dependencies, and zero excuses.**

Most ways of moving data between processes involve politely asking the kernel to copy your bytes into its house, and then copy them back out into someone else's house. This is very safe, very portable, and very much like mailing a letter to your roommate.

This is a conveyor belt bolted directly between the two rooms.

![C11](https://img.shields.io/badge/C-C11-blue) ![Linux](https://img.shields.io/badge/platform-Linux%20%7C%20WSL2-lightgrey) ![deps](https://img.shields.io/badge/dependencies-none-brightgreen) ![binary](https://img.shields.io/badge/binary-14.5%20KB-brightgreen) ![license](https://img.shields.io/badge/license-MIT-blue)

- **4.9 – 8.6 GB/s** of actual payload between two processes — on a **1.1 GHz Celeron**, a chip that struggles with Google Docs
- **10 – 15 million handoffs/sec** — no syscall, no lock, no compare-and-swap, no crying
- **14,544 bytes** stripped. The binary is smaller than most PNGs of a binary
- **Zero copies**, and I mean it literally — the reader reads the bytes where the writer wrote them
- **100M+ slots, 0 corrupted.** The one statistic where a zero is bragging

Don't take my word for any of it: `make bench`.

## What's the problem, exactly

You have two processes. They need to talk. Fast. Your options:

| How | Copies per message | Kernel involved? | Dependencies |
|---|---|---|---|
| Pipes, sockets, the usual | 2 (in, then out) | Every. Single. Time. | none, but you pay elsewhere |
| A message broker | 2+, plus a network stack | oh yes | a broker, a config file, a small ops team |
| **This belt** | **0** | **not on the hot path** | **none** |

That "2 copies" isn't a rounding error. Your bytes get memcpy'd into kernel space, then memcpy'd back out. You paid for that RAM bandwidth twice and got nothing for it.

The belt hands over a **pointer into memory both processes already have mapped**. The consumer reads the payload exactly where the producer left it. Nothing is copied, because there is nowhere to copy it *to* — it's already there. The kernel is invited to the setup and then firmly uninvited from the hot path.

**Good fit:** one writer, one reader, same Linux box, and you actually care about speed.
**Bad fit:** many writers, over a network, or you need the data to survive a reboot. Read the [caveats](#the-fine-print) before you fall in love.

## Try it in thirty seconds

```sh
make
./producer      # terminal 1 — start this one first, it builds the belt
./consumer      # terminal 2 — this one just shows up and eats
```

Ctrl-C when you're bored. The producer cleans up after itself, which is more than can be said for most software.

Or let the Makefile do the choreography:

```sh
make run        # producer in the background, consumer in front
```

You need Linux or WSL2, a C11 compiler, and `librt`. That's the entire shopping list.

## How it actually works

```
producer  ──"slot's ready" (release store on head)──▶  ┌──────────────┐
                                                        │  shared mmap │
consumer  ──"slot's free"  (release store on tail)────▶ └──────────────┘
```

Picture a ring of 64 buckets. The producer walks forward dropping data into buckets. The consumer walks behind it, emptying them. Two counters track where each one is standing: `head` for the producer, `tail` for the consumer.

That's genuinely the whole design. The producer never touches `tail`; the consumer never touches `head`. Each owns exactly one counter, which is *why* this needs no locks — a lock exists to stop two people writing the same thing, and here, nobody ever does.

The producer can't lap the consumer (belt full, so it waits). The consumer can't overtake the producer (belt empty, so it waits). Everything else is just making sure the CPU doesn't reorder your writes behind your back, which — spoiler — it absolutely will if you let it.

Everything below is the part where I show my work.

## The belt itself, byte for byte

```
 offset 0
 ┌───────────────────────────────────────────────────────────────────┐
 │ struct ZeroCopyBuffer                                               │
 │                                                                     │
 │  ┌─[64B cache line]──────┐  ← PRODUCER's counter                    │
 │  │ head : _Atomic u32    │    alignas(64): gets its own line        │
 │  │ (+ 60B padding)       │                                          │
 │  └───────────────────────┘                                         │
 │  ┌─[64B cache line]──────┐  ← CONSUMER's counter                    │
 │  │ tail : _Atomic u32    │    alignas(64): gets its own line        │
 │  │ (+ 60B padding)       │                                          │
 │  └───────────────────────┘                                         │
 │                                                                     │
 │  slots[64]  — each DataSlot __attribute__((aligned(64)))            │
 │                                                                     │
 │   slot 0  ┌─[64B cache-line aligned]───────────────────────────┐   │
 │          │ sequence:u32 │ payload[4096] ........................ │  │
 │          └──────────────────────────────────────────────────────┘  │
 │   slot 1  ┌──────────────────────────────────────────────────────┐ │
 │          │ sequence:u32 │ payload[4096] ........................ │  │
 │          └──────────────────────────────────────────────────────┘  │
 │   ...                                                               │
 │   slot 63 ┌──────────────────────────────────────────────────────┐ │
 │          │ sequence:u32 │ payload[4096] ........................ │  │
 │          └──────────────────────────────────────────────────────┘  │
 └───────────────────────────────────────────────────────────────────┘
```

Yes, 60 bytes of padding after a 4-byte counter. No, it isn't a typo, and no, I'm not being wasteful.

If `head` and `tail` shared a cache line, then every time the producer touched `head`, it would invalidate the consumer's copy of the line it's spinning on for `tail` — and vice versa. The two cores would spend their lives ping-ponging one cache line back and forth, doing no work, achieving nothing, like a meeting. This is called **false sharing**, and it will quietly eat 90% of your performance while every line of your code looks correct.

The fix costs 120 bytes of padding. Take the deal.

## Two counters and a bitwise trick

`head` and `tail` are **free-running monotonic 32-bit counters**. They never wrap back to zero by hand; they just count up forever and are allowed to overflow. The bucket for any counter is one AND instruction:

```
   slot_index = counter & (BUFFER_SIZE - 1)      // BUFFER_SIZE = 64 → mask 0x3F
```

Because 64 is a power of two, that's a modulo without a divide — and division, on the hot path, is how you turn a fast program into a slow one while feeling productive.

Occupancy is just subtraction, and the unsigned overflow is *load-bearing*, not a bug:

```
   in_flight = (head - tail)            // when this wraps, it wraps correctly
   FULL   when  in_flight == BUFFER_SIZE   // producer takes a breath
   EMPTY  when  head == tail               // consumer takes a breath
```

This is exact as long as `BUFFER_SIZE` divides 2³², which it does, because it's a power of two. The arithmetic works out even at the wraparound. That's not luck; that's the whole reason the counters are free-running.

```
            head & 0x3F                       tail & 0x3F
                │                                  │
                ▼                                  ▼
   ┌────┬────┬────┬────┬─  ...  ─┬────┬────┬────┬────┐
   │ 60 │ 61 │ 62 │ 63 │   wrap  │  0 │  1 │  2 │  3 │   (ring of 64 slots)
   └────┴────┴────┴────┴─  ...  ─┴────┴────┴────┴────┘
        producer runs ahead, consumer chases, both wrap 63 → 0
```

## Memory ordering: the entire synchronization budget

| step | producer | consumer |
|------|----------|----------|
| check the other guy | `acquire` load of `tail` | `acquire` load of `head` |
| touch the slot | write payload + `sequence` | read them, in place |
| announce it | `release` store of `head+1` | `release` store of `tail+1` |

Here's the one idea that makes the whole thing safe.

Your CPU and your compiler both reserve the right to reorder your writes. They are not being malicious; they are being fast. But it means the consumer could plausibly see `head` increment *before* it sees the payload that `head` was supposed to be announcing — and then it reads a slot full of yesterday's garbage.

A **release** store is a promise: *everything I wrote before this is visible to anyone who sees this store.* A matching **acquire** load is the other half: *if I see your flag, I see everything you did before you set it.* The producer's release on `head` publishes the payload. The consumer's acquire on `head` guarantees it sees that payload. Same deal, in reverse, for `tail` freeing the slot.

That acquire/release pair **is** the protocol. No mutex. No `compare_exchange`. Not because I'm showing off, but because with exactly one writer per counter, there is nothing to compare and nothing to swap.

When a side can't proceed, it spins with a `PAUSE` hint on x86 (or `sched_yield` elsewhere) instead of hammering the memory bus like it's got a personal grudge.

## Benchmarks, and the number I refuse to print

```sh
make bench
```

Measured on an **Intel Celeron N4020 @ 1.10 GHz, 2 cores, WSL2**. I want to be clear that this is not a fast computer, it's basically a rock.

| Workload | Handoffs/sec | Throughput |
|---|---|---|
| Full 4 KB payload, written and read | 1.2 – 1.9 M/s | **4.9 – 8.6 GB/s** *(bytes genuinely moved)* |
| Protocol only (1 byte/slot) | 10 – 15 M/s | — |

The range is honest run-to-run variance: two spinning processes fighting over two cores ( that's right folks!). On a real CPU you should do better — past a point the belt isn't the bottleneck, your DRAM is.

Now, the empty cell in that table. I could fill it in. The protocol row does ~15M handoffs/sec, and each slot holds 4096 bytes, and 15M × 4096 is a deeply attractive number north of 60 GB/s, and I could put *that* in the repo description and watch the stars roll in.

...But it would be dishonest and make me famous...

That row moves **one byte per slot**. Multiplying it by the slot size measures how much data the belt *could* have carried if it had bothered — that's *capacity*, not throughput. It's counting the seats on an empty bus. The moment you actually fill those 4 KB, you become memory-bandwidth-bound like every honest program that ever moved bytes, and you land at the first row.

So the first row is the number. The second row is there because it's genuinely useful — it isolates the protocol cost from memory bandwidth, which is exactly what you want when you're asking "how fast can this thing hand off a slot?" It's a good number. It's just not a throughput number, and I'd rather tell you that than have you find out in the comments.

Both rows come out of the same harness (`belt_bench.c`, which forks two real processes over the same mmap'd segment). Run it yourself. Trust nobody, including me AND my dog.

## Build targets

```sh
make            # build + strip producer and consumer
make size       # prove the binaries are as small as I claimed
make run        # the demo, choreographed
make bench      # reproduce the table above
make clean      # tidy up, including /dev/shm
```

## The fine print

- **SPSC only. One producer, one consumer.** This is not a suggestion. The entire lock-free trick rests on each counter having exactly one writer. Add a second producer and you don't get a slow belt — you get a *wrong* belt, with data races, at three in the morning. Multiple writers need `fetch_add`/CAS, which is a different (and slower) contract.
- **The padding is load-bearing.** See the false-sharing rant above. If you 'optimize' it away, you will make the program smaller and dramatically slower, and the code will still look right.
- **Zero-copy is not a metaphor.** The consumer validates and reads the payload directly in the shared mapping. Nothing is copied into a private buffer at any point.
- **Linux/POSIX only.** `shm_open` + `ftruncate` + `mmap`. Builds on Linux or WSL2. If you need Windows, this is not that, and probably never will be...
- **No persistence, no network, no durability.** It's a belt between two rooms. It does not mail anything anywhere, and if the power goes out, the belt is empty, Period.

## License

MIT. Take it, use it, sell it, don't blame me. See [LICENSE](LICENSE).
