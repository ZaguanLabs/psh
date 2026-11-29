# Round 113 — bounded pools for high-churn `startpatternscope`, `Heapstack`, and `struct param` allocations

Fresh DHAT heap profiling of `v1.0.0-rc4` (`pgo-lto`) identified three zero-retention `malloc`/`free` churn hotspots across real workloads:
- `createparam()` / `freeparamnode()` (`sizeof(struct param)` = 80 B): **68.1% of all `zjson` malloc bytes** (`108,066` allocs, `end=0.0 KB`) and **43.3% of `chat-paste`** (`60,042` allocs, `end=0.0 KB`).
- `startpatternscope()` / `endpatternscope()` (`Src/pattern.c:4419`): `zalloc`/`zfree` on every shell function call (`40,026` allocs in `chat-paste`, `12,012` in `zjson`).
- `pushheap()` / `popheap()` (`Src/mem.c:364`): `34,688` `Heapstack` `zalloc`/`zfree` pairs in `coder-wide` `while` loops.

## Changes (`Src/pattern.c`, `Src/mem.c`, `Src/params.c`)

- **Fixed-depth pattern-disable stack (`Src/pattern.c`)**: `zpc_disables_buf[64]` (256 bytes BSS) handles function nesting depths `0..63` with zero heap allocations, overflowing seamlessly to the existing `zpc_disables_stack` linked list at depth `>= 64`.
- **Bounded `Heapstack` freelist (`Src/mem.c`)**: Recycles up to 64 `Heapstack` blocks (max ~1.5 KiB retained) inside `pushheap()`/`popheap()` (already inside `queue_signals()`).
- **Bounded `struct param` freelist (`Src/params.c`)**: Recycles up to 64 genuine `zalloc(sizeof(struct param))` blocks (max ~5.1 KiB retained) between `freeparamnode()` and `createparam()` under `queue_signals()`, zeroing popped blocks via `memset(pm, 0, sizeof *pm)`. Because every pooled block is a real `zalloc()` allocation, external/native callers that free a `Param` directly remain safe.

## Heap Churn (DHAT, `r112` → `r113`)

| Workload | Total malloc bytes | Delta | Total allocs | Delta | End retained |
| --- | ---: | ---: | ---: | ---: | ---: |
| `zjson` | 12.73 → **3.50 MB** | **−72.5%** | 593,613 → **449,493** | **−24.3%** | 143.7 → 144.2 KB (+0.5 KB) |
| `zchat.zsh/chat-paste` | 11.11 → **5.66 MB** | **−49.0%** | 462,316 → **362,233** | **−21.6%** | 117.5 → 118.0 KB (+0.5 KB) |
| `zcoder.zsh/coder-wide-layout` | 13.80 → **13.23 MB** | **−4.1%** | 263,849 → **228,951** | **−13.2%** | 360.5 → 363.6 KB (+3.1 KB) |

## Linux `/proc` 20-Cycle Private Resident Memory (`Perf/memory-checkpoints.py`, 3 alternating samples)

| Workload | `r112` cycle-20 Private | `r113` cycle-20 Private | Delta |
| --- | ---: | ---: | ---: |
| `zchat.zsh/chat-paste` | 1,656 KiB | **1,584 KiB** | **−72 KiB** |
| `endgame/endgame-world` | 2,204 KiB | **2,140 KiB** | **−64 KiB** |
| `zcoder.zsh/coder-wide-layout` | 2,200 KiB | 2,224 KiB | +24 KiB (flat after cycle 5) |

## Measurements (`r113` vs `r112`, release `-O2 -g`, 9 alternating samples on CPU 13, both starting orders)

| Workload | Forward (`112` → `113`) | Forward Δ | Reverse (`112` → `113`) | Reverse Δ |
| --- | ---: | ---: | ---: | ---: |
| `zcoder.zsh/coder-paste` | 70.464 → 69.067 ms | **−2.0%** | 70.887 → 69.484 ms | **−2.0%** |
| `zchat.zsh/chat-paste` | 117.088 → 115.383 ms | **−1.5%** | 117.869 → 116.361 ms | **−1.3%** |
| `zjson` | 54.532 → 54.108 ms | **−0.8%** | 53.801 → 53.374 ms | **−0.8%** |
| `z3dfx.drawing/drawing-binning` | 7.454 → 7.339 ms | −1.5% | 7.450 → 7.449 ms | −0.0% |
| `zchat.zsh/chat-wide-layout` | 41.791 → 41.521 ms | −0.6% | 41.289 → 41.409 ms | +0.3% |
| `zcoder.zsh/coder-wide-layout` | 41.221 → 40.985 ms | −0.6% | 41.262 → 41.460 ms | +0.5% |
| `endgame/endgame-world` | 12.646 → 12.715 ms | +0.5% | 12.700 → 12.813 ms | +0.9% |
| `z3dfx.mario/mario-race` | 14.509 → 14.446 ms | −0.4% | 14.510 → 14.553 ms | +0.3% |
| `zfetch/fetch-encode` | 9.365 → 9.353 ms | −0.1% | 9.333 → 9.457 ms | +1.3% |

All 15 customer workloads produced identical application state hashes.

## Compatibility

- 75-level recursive function test crossing the 64-frame `zpc_disables_buf` overflow boundary with `setopt localoptions localpatterns`, `disable -p '~'`, and local params matched `/usr/bin/zsh` bit-for-bit with 0 Valgrind Memcheck errors.
- Upstream `make check`: 63 passed, 0 failed, 3 skipped.
