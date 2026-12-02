# Podex startup with the native zjson document index

The psh module builds the index used by `zjson_parse_document` for eligible
large documents. It validates the full input, publishes the index only on
success, and leaves escaped value decoding to `zjson_document_get`. The
bundled shell scanner handles syntax and encoding diagnostics, Unicode
escapes, escaped or non-ASCII keys, repeated keys, and inputs above the
module's size limits.

## Composer startup

On spurven (x86-64, 100 × 28 PTY), each round used 30 warm launches per
variant in rotating order after warmup. The fixture used Podex `e81d169`,
a 46,168-byte configuration, and the 667,893-byte Codex reference catalog
from revision `8fe2646705`. The native variants disabled the Python catalog
reader in a disposable copy of Podex. The Python control used the original
reader on psh build `a223fbc54cb5` in the first round and on the candidate
`22de1a03feb6` in the second.

| Reader | Round 1 median | Round 1 p95 | Round 2 median | Round 2 p95 |
|---|---:|---:|---:|---:|
| Python fallback | 105.5 ms | 114.2 ms | 107.5 ms | 117.9 ms |
| Previous psh native | 180.5 ms | 188.7 ms | 179.5 ms | 190.7 ms |
| Candidate psh native | 88.3 ms | 97.9 ms | 89.0 ms | 104.3 ms |

Both native builds produced the same full settings projection as Python
with an empty command path. The candidate cut p95 by 86–91 ms from the
previous native build and beat Python by 14–16 ms.

Separate memory runs collected the shell process's RSS high-water mark
and anonymous proportional set size (PSS) after the composer appeared.
Across the two rounds, peak RSS was 24.9–25.0 MiB on the previous native
build and 25.3–25.6 MiB on the candidate. Median retained anonymous PSS
was 6.30 MiB and 6.22 MiB, respectively. The Python-control shell peaked
at 19.6–19.8 MiB RSS and retained 5.44–5.45 MiB anonymous PSS. Those
figures cover the shell process itself.

## Catalog index

The isolated comparison measured the same catalog over 20 rotating warm
samples per release. Each reader returned the same typed context window.
Peak RSS came from separate fresh-process runs.

| Interpreter and index | Median | Peak RSS |
|---|---:|---:|
| Pristine Zsh 5.9.2 with zjson 0.3.2 | 190.17 ms | 10.74 MiB |
| Previous psh with zjson 0.3.2 | 93.63 ms | 10.40 MiB |
| Candidate psh with the native index | 6.52 ms | 11.20 MiB |

In the previous build's separate `zprof` run, token advance, string
scanning, and index construction accounted for 81 ms of self time during
the 98 ms indexing run. Raw timings, process memory samples, binary
hashes, profile logs, and the PTY fixture driver are under
`.work/podex-json/`.

The candidate passed the installed zjson differential checks and the
14,865 upstream checks in each of `C` and `C.UTF-8`. Valgrind reported
no memory errors in the reference catalog and differential probes. Podex
passed its offline release suite with Codex parity and syscall checks.
The package passed all eight suites, 24 interactive Oh My Zsh sessions,
and 14 native-library observations.
