# Round 124: Bulk `environ` Import, Pre-Sized `paramtab`, and Fast `add_autoparam()`

## Motivation

Post-Round-123 Callgrind profiling of cold startup (`psh -dfc ':'`, `1,487,065 Ir`) showed two dominant startup bottlenecks (see [roadmap-post-rc7.md](roadmap-post-rc7.md), Phase A2):

1. **`createparamtable()` (`Src/params.c`, `616,466 Ir` / `41.46%` of cold startup)**: Every inherited environment variable (`FOO=bar`) went through `split_env_string()` (metafying the name onto the heap) → `isident()` → `strchr('[')` → `paramtab->getnode()` → `metafy()` → `assignsparam()` (`isident` → `strchr` → `getvalue`/`fetchvalue` → `createparam` → `getvalue`/`fetchvalue` → `assignstrvalue`) → `ztrdup(*envp2)` — performing 7 scans and 5 hash lookups per variable, plus mid-startup rehashing on large environments. The 15 built-in startup constants (`MAILCHECK`, `CPUTYPE`, `OSTYPE`, etc.) also ran full `setiparam()`/`setsparam()`.
2. **`init_bltinmods()` → `add_autoparam()` (`Src/module.c`, `95,620 Ir` / `6.43%` of cold startup)**: All 40 autoloaded module parameters called `setsparam(dupstring(pnam), ztrdup(module))` right after `checkaddparam()` confirmed the parameter did not exist.

## Changes

- **`Src/params.c`**:
  - Pre-counted `environ` and sized `realparamtab` to the next power of 2 ≥ `env_count + 160` (starting from 256) so large environments never rehash during startup.
  - Added a direct fast path inside `createparamtable()`'s `environ` loop for ordinary plain-ASCII `NAME=VALUE` entries not already in `paramtab` (when `!isset(AUTONAMEDIRS)`): single scan + inline hash + direct `Param` allocation + direct `memcpy()` for meta-free values (calling `metafy()` only if an `imeta` byte is present). Special parameters, duplicate names, non-ASCII names, and `AUTONAMEDIRS` fall through unchanged to `split_env_string()` + `assignsparam()`.
  - Added `create_startup_int()` and `create_startup_scalar()` helpers for built-in startup defaults (falling back to `setsparam()` if an environment variable already defined the parameter).
- **`Src/module.c`**:
  - Added a direct fast path in `add_autoparam()` at `locallevel == 0` for plain-ASCII identifiers not already present in `paramtab`, bypassing `dupstring()` + `setsparam()` while preserving all existing collision/error/`-i`/local checks via fallback.

## Measurements (`r122` → `r123` → `r124`, CPU 13, alternating order)

| Metric | `r122` | `r123` | `r124` | `r124` vs `r122` |
| --- | ---: | ---: | ---: | ---: |
| Cold startup `psh -dfc ':'` (Callgrind `Ir`) | `1,754,979 Ir` | `1,487,065 Ir` | **`1,215,669 Ir`** | **−30.7%** (−18.3% vs `r123`) |
| 50× startup (current dev env, 11 samples) | `33.529 ms` | `31.270 ms` | **`29.347 ms`** | **1.14× (−12.5%)** |
| 50× startup (+150 extra env vars, 11 samples) | `38.800 ms` | `36.540 ms` | **`32.551 ms`** | **1.19× (−16.1%)** |

## Verification

- **210-var stress environment differential test** (200 ASCII vars, UTF-8 + raw Meta bytes `0x83`/`0x84`/`0xa2`, empty values, `OSTYPE`/`MAILCHECK`/`SHLVL`, invalid names `123BAD`/`BAD-NAME`/`ARR[0]`, `unset` + child `/usr/bin/env` visibility, module autoload parameters): bit-identical stdout/stderr against `r123`.
- **Valgrind Memcheck** on the 210-var stress script: **0 errors**.
- **Binary size (`size`)**: `.text` `907,678 → 909,558 B` (+1,880 B), `.data` `25,752 B` (+0 B), `.bss` `190,464 B` (+0 B).
