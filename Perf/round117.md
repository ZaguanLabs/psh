# Round 117: Skip Redundant Zeroing of Recycled Spare Heap Arenas

## Motivation

Callgrind profiling on `r114`/`r115`/`r116` showed `old_heaps()` calling `memset(h, 0, clear)` on recycled 16 KiB `spareheaps` arenas (`55.4M Ir` / `2.34%` of `zjson`, plus dirty cache-line traffic in `coder-wide-layout` and `chat-wide-layout`).

`zhalloc()` has never guaranteed zeroed memory:
- `freeheap()` and `popheap()` rewind `h->used` without zeroing (and `ZSH_HEAP_DEBUG` explicitly poisons rewound regions with `0xff`).
- Non-`USE_MMAP` builds allocate arenas via `zalloc()` (`malloc()`, uninitialized).
- Callers requiring zeroed heap memory explicitly call `hcalloc()`.
- Every field of `struct heap` (`next`, `size`, `used`, `sp`) is explicitly initialized in `zhalloc()` upon popping from `spareheaps`.

## Pre-Change Safety Proof (0x55 Poison Test)

Before removing the clear, we temporarily changed `memset(h, 0, clear)` to `memset(h, 0x55, clear)` and ran:
- Full 63-script upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures**.
- Full `zjson` test suite in `C` and `C.UTF-8`: **14,237 + 14,237 = 28,474 checks, 0 failures**.

## Changes (`Src/mem.c`)

- Removed the `memset(h, 0, clear)` from `old_heaps()` when recycling standard-size `HEAP_BLOCK_SIZE` arenas into `spareheaps[]` (retaining `0xff` poisoning under `#ifdef ZSH_HEAP_DEBUG` to match `freeheap()`/`popheap()`).
- Removed the now-unneeded `rewound_extent` / `rewound_stack[32]` / `rewind_heap()` tracking across `new_heaps()`, `old_heaps()`, `switch_heaps()`, `freeheap()`, `popheap()`, and `hrealloc()`.

## Memory & Binary Impact

- `.text`: `875,072 → 874,616 B` (**−456 B**).
- `.bss`: `188,160 → 187,840 B` (**−320 B**).
- Heap allocations: `0`.

## Benchmarks (`r116b` `419cf99` → `r117`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r116b → r117`) | Reverse (`r116b → r117`) | State |
|---|---:|---:|---|
| `zcoder.zsh/coder-wide-layout` | `42.168 → 40.977 ms` (**−2.8% / 1.03×**) | `42.525 → 41.956 ms` (**−1.3%**) | identical |
| `zchat.zsh/chat-wide-layout` | `42.299 → 41.221 ms` (**−2.5% / 1.03×**) | `42.605 → 41.677 ms` (**−2.2%**) | identical |
| `zfetch/fetch-encode` | `9.449 → 9.301 ms` (**−1.6%**) | `9.382 → 9.324 ms` (**−0.6%**) | identical |
| `zcoder.zsh/coder-skill-fold` | `8.410 → 8.325 ms` (**−1.0%**) | `8.408 → 8.307 ms` (**−1.2%**) | identical |
| `zcoder.zsh/coder-paste` | `69.595 → 68.961 ms` (**−0.9%**) | `69.414 → 68.946 ms` (**−0.7%**) | identical |
| `zjson` | `51.751 → 51.352 ms` (**−0.8%**) | `51.679 → 51.284 ms` (**−0.8%**) | identical |

## Verification

- `0x55` heap-poison run: 63/63 upstream Zsh tests + 28,474 `zjson` checks passed with 0 failures.
- All 14 customer workloads + `zjson`: identical state hashes vs `r116b`.
