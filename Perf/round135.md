# Round 135 — Zero-Copy `${param:-def}`, `$'...'`, `${var[-K,-1]}`, and Literal `execcase`

## Changes
- `Src/params.c`:
  - Extended `psh_peek_word_value()` to handle:
    1. `${1:-def}`, `${1-def}`, `${var:-def}`, `${var-def}` (including the ubiquitous `${1:-}` / `${var:-}` empty-default idioms, preserving exact `:-` vs `-` and `NOUNSET` semantics).
    2. ANSI-C quoted literals `$'...'` (decoding `\e`, `\E`, `\n`, `\r`, `\t`, `\a`, `\b`, `\f`, `\v`, `\\`, `\'`, `\"`, `\xHH` into caller's stack `numbuf` with `*quoted_out = 1`, eliminating `stringsubstquote` / `getkeystring` on hot comparisons like `[[ ... == $'\e[201~' ]]`).
    3. Trailing ASCII scalar slices `${var[-K,-1]}` backed by `psh_scalar_caps` (`sc->ascii == 1`, O(1) pointer arithmetic with zero allocations under byte mode or UTF-8 `MULTIBYTE`).
  - In `psh_append_scalar_owned()`, initialized `ascii = psh_is_plain_ascii(z, olen)` on cache misses so scalars reset via `var="${var[-6,-1]}"` regain `sc->ascii == 1` immediately on the next `+=`, accelerating both `${#var}` and `${var[-K,-1]}`.
- `Src/loop.c`:
  - Updated `execcase()` to resolve the `case` word via `psh_peek_word_value()` (eliminating `dupstring` + `singsub` + `untokenize` on simple words) and match pure non-tokenized literal patterns (`!(pwc & 1)`) directly via `strncmp` under `CASEMATCH` (eliminating `queue_signals`, `patcompile`, and `pattry` for literal arms while preserving `;&`, `;|`, `XTRACE`, and `NO_CASE_MATCH`).

## Verification
- `Perf/check-convfloat-loaders.py`: **7/7 matched**.
- `Packaging/check-ohmyzsh.py`: **24/24 Oh My Zsh interactive sessions matched**; source files unchanged.
- Upstream Zsh tests (`A01grammar`, `C02cond`, `D04parameter`): **3/3 passed**.
- Differential + Valgrind Memcheck (23 lines covering `${1:-}`/`${2:-def}`/`${3-unset}`, `$'...'` escapes & literal-not-glob quoting, `${buf[-K,-1]}` ASCII & UTF-8 fallback, `case` literals, wildcards, `;|` mutation, `NO_CASE_MATCH`): **exact match vs pristine Zsh 5.9.2, 0 Valgrind errors**.

## Benchmarks (`r134` vs `r135`, CPU 13, 9 samples, forward + reverse, identical state hashes)
| Workload | `r134` (ms) | `r135` (ms) | Speedup (fwd) | Speedup (rev) | Cumulative vs `r125` |
|---|---:|---:|---:|---:|---:|
| `zcoder.zsh/coder-paste` | 22.547 | **16.142** | **1.40×** | **1.39×** | **3.58×** |
| `zchat.zsh/chat-paste` | 47.545 | **39.441** | **1.21×** | **1.20×** | **2.62×** |
| `zjson` | 25.670 | **24.656** | **1.04×** | — | **2.00×** |
| `zfetch/fetch-encode` | 3.935 | **3.803** | **1.03×** | **1.01×** | **1.76×** |
| `zcoder.zsh/coder-skill-fold` | 5.503 | **5.437** | **1.01×** | **1.01×** | **1.50×** |
| `z3dfx/shooter-step` | 5.287 | **5.194** | **1.02×** | **1.02×** | **1.42×** |

## Binary Size (`size`, unstripped `-O2 -g`)
- `r134`: `.text = 951,398 B`, `.data = 25,752 B`, `.bss = 88,960 B`
- `r135`: `.text = 955,062 B` (`+3,664 B`), `.data = 25,752 B`, `.bss = 88,960 B` (`+0 B`)
