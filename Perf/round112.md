# Round 112 — bounded sequential scalar-index cursor cache in `getarg()`

Fresh Callgrind profiling of `v1.0.0-rc4` (`pgo-lto`) showed `Src/params.c:getarg()` consuming **32.05% of `zfetch/fetch-encode`** (`74.0M` instructions across 12,360 calls — ~6,000 instructions/call) because sequential `${text[i]}` indexing walked from byte 0 on every iteration (`O(N²)` total work), and similarly affected wide-layout / skill-fold string indexing.

## Changes (`Src/params.c`)

- **8-entry static-BSS scalar cursor cache (`scalar_index_cache[8]`, 384 bytes BSS)**:
  - Stores `(Param pm, const char *str, zlong char_pos, zlong byte_off, int lastcharlen, unsigned char mb, unsigned long gen)` keyed on `((uintptr_t)pm >> 4) & 7`.
  - Active in `getarg()` (`r > 0`) only for standard `PM_SCALAR` parameters (`v->start == 0 && v->end == -1 && PM_TYPE(flags) == PM_SCALAR && gsu.s == &stdscalar_gsu && s == pm->u.str`) under stateless character modes (`!isset(MULTIBYTE)` or UTF-8 via `psh_ctype_is_utf8()`).
  - On a hit where `r >= ce->char_pos`, resumes scanning from `s + ce->byte_off` with `nchars = r - ce->char_pos` and restored `lastcharlen`, turning sequential `${s[i]}` loops from `O(N²)` to `O(N)`.
  - Skips `MB_METACHARINIT()` and `MB_METACHARLEN()` when `!mb`, using `1 + (*t == Meta)` directly for `nextcharlen`.
  - Guarded with `queue_signals()` / `unqueue_signals()` around cache reads and updates.
- **Invalidation hooks**:
  - `invalidate_scalar_cursor(pm)` in `strsetfn()`, in-place same-length `memcpy` in `assignstrvalue()`, and `freeparamnode()`.
  - `invalidate_all_scalar_cursors()` in `getsparam()` so external/native callers obtaining a mutable scalar pointer never see stale cursor entries.

## Measurements (`r112` vs `r111b`, release `-O2 -g`, 9 alternating samples on CPU 13, both starting orders)

| Workload | Forward (`111b` → `112`) | Forward Δ | Reverse (`111b` → `112`) | Reverse Δ |
| --- | ---: | ---: | ---: | ---: |
| `zfetch/fetch-encode` | 10.945 → 9.344 ms | **−14.6% (1.17×)** | 10.948 → 9.363 ms | **−14.5% (1.17×)** |
| `zcoder.zsh/coder-skill-fold` | 9.190 → 9.051 ms | **−1.5%** | 9.251 → 9.122 ms | **−1.4%** |
| `zcoder.zsh/coder-wide-layout` | 41.631 → 41.106 ms | **−1.3%** | 41.626 → 41.136 ms | **−1.2%** |
| `zchat.zsh/chat-wide-layout` | 41.726 → 41.133 ms | **−1.4%** | 41.771 → 41.413 ms | **−0.9%** |
| `zcoder.zsh/coder-paste` | 70.724 → 70.477 ms | −0.3% | 70.721 → 70.215 ms | −0.7% |
| `zchat.zsh/chat-paste` | 117.525 → 117.294 ms | −0.2% | 117.792 → 117.735 ms | −0.0% |
| `endgame/endgame-world` | 12.645 → 12.581 ms | −0.5% | 12.639 → 12.664 ms | +0.2% |
| `zjson` | 53.618 → 53.640 ms | +0.0% | 53.716 → 53.688 ms | −0.1% |
| `z3dfx.mario/mario-race` | 14.439 → 14.509 ms | +0.5% | 14.520 → 14.523 ms | +0.0% |
| `z3dfx/shooter-step` | 7.709 → 7.704 ms | −0.1% | 7.721 → 7.695 ms | −0.3% |

All 15 customer workloads produced identical application state hashes. Static memory overhead: **384 bytes BSS** (zero heap allocations).

## Compatibility

- Targeted differential + Valgrind Memcheck suite vs `/usr/bin/zsh` (`C` and `C.UTF-8`): mixed ASCII + 2/3/4-byte UTF-8 + Meta-escaped bytes (`0x83..0x9f`), forward/backward/slice indexing, in-place same-length overwrite (`m[7]=Z`), append (`m+=...`), `NO_MULTIBYTE` walk, and toggling `MULTIBYTE` on the same parameter — 0 mismatches, 0 Memcheck errors.
- Upstream `make check`: 63 passed, 0 failed, 3 skipped.
