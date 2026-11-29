# Round 115: Word-Wise `installemulation`, `prefork`/`filesub` Fast Skip, `hasbraces` ASCII Skip, and `remnulargs` Inline Fast Path

## Motivation

Post-Round-114 Callgrind profiling of `zjson` and `chat-paste` exposed four pervasive, allocation-free hot loops across every command and function call:

1. **`Src/options.c:installemulation()`** (`48.3M Ir` / `1.92%` of `zjson`, `26.8M Ir` / `1.56%` of `chat-paste`): The byte-by-byte loop over `OPT_SIZE` (`~186` bytes) executed ~1,340 instructions per `emulate -L zsh` call because GCC could not prove alignment or non-aliasing on `char *new_opts`.
2. **`Src/subst.c:prefork()` + `filesub()`** (`38.7M Ir` / `1.54%` of `zjson`, `23.4M Ir` / `1.36%` of `chat-paste`): `prefork()` called `filesub()` on every word, and `filesub()` unconditionally called `filesubstr()` even though `filesubstr()` only ever acts when `**namptr == Tilde || **namptr == Equals`.
3. **`Src/glob.c:hasbraces()`** (`25.8M Ir` / `1.50%` of `chat-paste`, `19.1M Ir` / `0.76%` of `zjson`): Entered a byte-by-byte `switch` loop for every word even when all bytes are ordinary ASCII (`0x01..0x7f`), whereas `Inbrace`, `Outbrace`, and `Comma` are all `>= 0x80` (`signed char < 0`).
4. **`Src/glob.c:remnulargs()`** (`64.2M Ir` + `6.9M Ir` in `strlen` = `2.82%` of `zjson`, `40.4M Ir` / `2.35%` of `chat-paste`): Called `strlen(s) >= 512` on every quoted string containing an `inull` byte (492,242 times in `zjson`, with only 37 hits `>= 512`), scanning short strings twice.

## Changes

- **`Src/options.c:installemulation()`**: Replaced the byte loop with a strict-aliasing-safe, alignment-safe `sizeof(unsigned long)` (8-byte) `memcpy` word-wise masked copy plus tail loop. Reduces `installemulation` from `48.3M Ir` to `~6.8M Ir` (~7× fewer instructions per call).
- **`Src/subst.c:prefork()`, `filesub()`**: Guarded `filesub()` in `prefork()` on `fs_assign || *cptr == Tilde || *cptr == Equals`, and guarded `filesubstr()` inside `filesub()` on `c0 == Tilde || c0 == Equals`.
- **`Src/glob.c:hasbraces()`**: Added an 8-byte short-circuiting address-ordered `(signed char)p[k] <= 0` fast ASCII skip (returning `0` immediately on `'\0'` without reading past NUL) plus an ASCII skip inside the `for (;;)` loop.
- **`Src/glob.c:remnulargs()`**: Returned immediately on `'\0'` in the 64-byte probe loop, checked `inull(c)` before `c != Bnullkeep`, and added a 64-byte inline copy loop before falling back to the `strlen(s) >= 512` `strcspn`+`memmove` path (while honoring dynamic `typtab` `INULL` mutations on `Bnullkeep` and all other bytes).

## Memory Impact

- Static `.bss`: `166,624 → 166,624 B` (`+0 B`).
- `.text`: `+288 B`.
- Heap allocations: `0`.

## Callgrind Instruction Counts (`r114` → `r115`)

| Workload | `r114` Ir | `r115` Ir | Delta |
|---|---:|---:|---:|
| `chat-paste` | `1,719,866,987` | `1,655,910,024` | **−63.96M (−3.72%)** |
| `zjson` | `2,514,416,568` | `2,421,905,240` | **−92.51M (−3.68%)** |
| `mario-race` | `268,491,512` | `266,443,681` | **−2.05M (−0.76%)** |
| `endgame-world` | `304,921,267` | `302,712,291` | **−2.21M (−0.72%)** |

## Wall-Time Benchmarks (`r114` `67d521c` → `r115`, `-O2 -g`, CPU 13, 9 alternating samples)

| Workload | Forward (`r114 → r115`) | Reverse (`r114 → r115`) | State |
|---|---:|---:|---|
| `z3dfx.drawing/drawing-binning` | `7.359 → 7.156 ms` (**−2.8% / 1.03×**) | `7.359 → 7.133 ms` (**−3.1% / 1.03×**) | identical |
| `zchat.zsh/chat-layout` | `4.830 → 4.627 ms` (**−4.2% / 1.04×**) | `4.615 → 4.548 ms` (**−1.5%**) | identical |
| `zcoder.zsh/coder-layout` | `4.646 → 4.550 ms` (**−2.1%**) | `4.632 → 4.557 ms` (**−1.6%**) | identical |
| `zchat.zsh/chat-paste` | `116.356 → 114.895 ms` (**−1.3%**) | `116.028 → 115.153 ms` (**−0.8%**) | identical |
| `zjson` | `53.804 → 53.745 ms` (−0.1%) | `53.587 → 53.086 ms` (**−0.9%**) | identical |
| `zcoder.zsh/coder-wide-layout` | `41.182 → 41.049 ms` (−0.3%) | `41.703 → 41.251 ms` (**−1.1%**) | identical |
| `zcoder.zsh/coder-skill-fold` | `9.080 → 9.041 ms` (−0.4%) | `9.012 → 8.970 ms` (−0.5%) | identical |

*(Note: in non-LTO `-O2`, `endgame-world` and `mario-race` showed ~1% code-alignment noise despite executing 0.72–0.76% fewer instructions; cumulative `pgo-lto` evaluation removes layout noise.)*

## Verification

- `Perf/check-remnulargs-module.py --memcheck`: 31,003/31,003 marker-removal checks passed in both `C` and `C.UTF-8` under Valgrind Memcheck.
- `Perf/substitution-compare.py`: 1,320 `C` + 2,640 `C.UTF-8` checks, 0 differences.
- Upstream Zsh test suite (`make check`): **63/63 scripts passed, 0 failures, 3 skipped**.
