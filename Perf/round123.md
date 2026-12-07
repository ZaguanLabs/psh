# Round 123: Linker Hygiene (`-Wl,--as-needed` / `--gc-sections`), O(1) `evalcond` `-n`/`-z`, and Bulk SWAR `readoutput()`

## Motivation

Post-Round-122 profiling and ELF inspection (see [roadmap-post-rc7.md](roadmap-post-rc7.md), Phase A1 + A3) revealed three high-leverage structural inefficiencies:

1. **Unused `DT_NEEDED` shared libraries on core `psh` and modules (`configure.ac`, `Packaging/compiler.py`)**: Core `psh` linked `libncursesw.so.6` and (in `--enable-pcre` builds) `libpcre2-8.so.0` with **zero undefined symbols** from either library, and every `.so` module (`zle.so`, `system.so`, `terminfo.so`, `mathfunc.so`, `zdraw.so`, etc.) pulled in the entire `LIBS` set. `ld.so` accounted for **33.5%** of cold startup (`psh -dfc ':'`).
2. **64-byte `read()` + `hcalloc()` doubling leak in `readoutput()` (`Src/exec.c`)**: Both `$(< file)` and `$(cmd)` read in **64-byte chunks** (`inbuf[64]`), expanded byte-by-byte through `imeta()`, and grew via `hcalloc(bsiz *= 2)`—zero-filling every new block and abandoning every previous block on the heap arena (16,384 `read(2)` syscalls per 1 MiB and ~2× peak heap RSS).
3. **O(N) `strlen()` in `evalcond()` `case 'n'` / `case 'z'` (`Src/cond.c`)**: `[[ -n $str ]]` and `[[ -z $str ]]` called `strlen(left)` instead of testing `*left`.

## Changes

- **`configure.ac` & `configure`**:
  - Added an `AC_CACHE_CHECK([if we can use -Wl,--as-needed], psh_cv_as_needed_available, ...)` probe appending `-Wl,--as-needed` to both `EXTRA_LDFLAGS` and `DLLDFLAGS` when supported by the host linker.
  - Core `psh` now links only `libtinfo.so.6`, `libm.so.6`, and `libc.so.6` (dropping `libncursesw.so.6` and `libpcre2-8.so.0`), while `curses.so` retains `libncursesw.so.6` and `pcre.so` retains `libpcre2-8.so.0`.
- **`Packaging/compiler.py`**:
  - Enabled `-ffunction-sections -fdata-sections` in `CFLAGS` and `-Wl,--gc-sections` in `LDFLAGS` for packaged builds.
- **`Src/cond.c`**:
  - Replaced `!strlen(left)` / `!!strlen(left)` in `evalcond()` `case 'n'` and `case 'z'` with `!*left` and `!!*left`.
- **`Src/exec.c`**:
  - Added `readoutput_sized(int in, int qt, int *readerror, size_t initial_size)` with an 8 KiB stack read buffer (`inbuf[8192]`), `size_t` buffer accounting, exact-need `hrealloc()` growth (avoiding zero-fill and abandoned heap blocks), and an 8-byte SWAR non-NUL ASCII scan (`(w | (w - 0x0101010101010101ULL)) & 0x8080808080808080ULL`) with bulk `memcpy()` before falling back to `imeta()` escaping.
  - In `getoutput()`, added an `fstat()` size hint for regular files in `$(< file)` (capped at 64 MiB; virtual files with `st_size == 0` fall back to 64 B and grow normally).

## Measurements (`r122` → `r123`, CPU 13, alternating order)

### Targeted Startup, Command Substitution & Peak Memory

| Workload | `r122` | `r123` | Delta / Speedup |
| --- | ---: | ---: | ---: |
| Cold startup `psh -dfc ':'` (Callgrind `Ir`) | `1,754,979 Ir` | **`1,487,065 Ir`** | **−15.3%** |
| Cold startup (50× `psh -dfc ':'`, 11 samples) | `33.703 ms` | **`31.752 ms`** | **1.06× (−5.8%)** |
| `$(< 1 MiB ASCII)` × 20 (11 samples) | `80.082 ms` | **`12.202 ms`** | **6.56× (−84.8%)** |
| `$(< ~350 KiB UTF-8/Meta)` × 20 (11 samples) | `23.713 ms` | **`8.249 ms`** | **2.87× (−65.2%)** |
| `$(cat 1 MiB ASCII)` × 10 (11 samples) | `44.244 ms` | **`16.336 ms`** | **2.71× (−63.1%)** |
| Peak RSS `$(< 8 MiB ASCII)` (`/usr/bin/time -f %M`) | `52,716 KiB` | **`27,900 KiB`** | **−47.1% (−24.2 MiB)** |

### Customer Controls (`r122` → `r123`, 5 samples, CPU 13, identical state hashes)

All 15 tracked customer workloads (`zcoder.zsh`, `zchat.zsh`, `endgame`, `z3dfx*`, `zfetch`, `zjson`) remained flat (`0.98×–1.01×`) with bit-identical state hashes.

## Footprint & Verification

- **Dynamic dependencies (`readelf -d`)**:
  - Core `psh`: `libtinfo.so.6`, `libm.so.6`, `libc.so.6` (`libncursesw.so.6` and `libpcre2-8.so.0` eliminated).
  - Modules: `curses.so` (`libncursesw`, `libtinfo`, `libc`), `zle.so` (`libtinfo`, `libc`), `system.so` (`libm`, `libc`), `terminfo.so` (`libtinfo`, `libc`), `mathfunc.so` (`libm`, `libc`).
- **Binary size (`size`)**: `.text` `907,183 → 907,678 B` (+495 B), `.data` `25,768 → 25,752 B` (−16 B), `.bss` `190,464 → 190,464 B` (+0 B).
- **Differential tests (`C.UTF-8` & `C`)**: Bit-identical stdout and exit status against `/usr/bin/zsh` and `r122` across empty, newline-only, 63/64/65B, 8191/8192/8193B, 1 MiB ASCII, UTF-8, raw Meta (`0x83..0xa2`), embedded NUL, full 0..255 byte stream, `/proc/version`, unquoted splitting, and error cases.
- **Valgrind Memcheck**: 0 errors across the complete `readoutput`/`evalcond` torture suite.
- **Upstream Zsh suite (`make check`)**: **63 successful test scripts, 0 failures, 3 skipped**.
- **Native-loader gate (`Perf/check-convfloat-loaders.py`)**: **7/7 matched**.
- **Unchanged Oh My Zsh gate (`Packaging/check-ohmyzsh.py`)**: **24/24 interactive sessions matched; source files unchanged**.
