# Round 111 — fast in-place tokenization in `parse_subscript()` and `parsestrnoerr()`

Fresh Callgrind profiling of `v1.0.0-rc4` (`pgo-lto`) showed `parse_subscript()` + `parsestr()` + `dquote_parse()` + `ingetc()` taking **19.9% of `endgame/endgame-world`** (`terrain[$x,$y]`, `${landmarks[$x,$y]-}`) and **5.1% of `zjson`** (`${ZJSON_CHARS[(ib:ZJSON_POS:)[^${whitespace}]]}`, `${ZJSON_CHARS[(ib:ZJSON_POS:)[\"\\\\]]}`). Round 105's plain-ASCII fast path bailed out as soon as `$` or any pre-tokenized byte (`String`, `Qstring`, `Inpar`, `Outpar`, `Inbrack`, `Outbrack`, `Hat`, `Bnull`, `Inbrace`, `Outbrace`, `Comma`) appeared, running the full `zcontext_save()` / `untokenize()` / `inpush()` / `dquote_parse()` / `ingetc()` lexer pipeline up to three times per associative-array or reverse-subscript access.

## Changes (`Src/lex.c`)

- **`dquote_decode_byte()` & `dquote_fast_tokenize(char *start, int sub, char endchar)`**:
  - Retains the 3-instruction inline `dquote_plain_ascii` scan first in both `parsestrnoerr()` and `parse_subscript()` so plain subscripts (`arr[i]`, `arr[1]`) have zero added overhead.
  - When a non-plain byte is reached (`!zleactive`), decodes pre-tokenized bytes (`itok(c) && c != Nularg`) via `ztokens[c - Pound]` to match `untokenize()` + `dquote_parse(endchar, sub)` byte-for-byte.
  - Validates in Pass 1 without mutating `s`, tracking brace (`bct`), paren (`pct`), and bracket (`brct`) depth identically to `dquote_parse()`, handling `$var`, `${...}`, `$$`, balanced `()`/`[]`, quotes outside `${...}`, and length-preserving backslash escapes (`\$`, `\\`, `\"`, `\[`, `\]`, `\(`, `\)`, `\{`, `\}`, `` \` ``, `endchar`).
  - Falls back untouched to `dquote_parse()` on command/math substitutions (`$(...)`, `$((...))`, `$[...]`), backticks, quotes inside `${...}`, unbalanced delimiters, `Nularg`, `Meta`, raw non-ASCII bytes, or `zleactive`.
  - Applies the 1-to-1 tokenization in place in Pass 2 only when at least one byte changes (`need_write`), avoiding both `dupstring_wlen()` heap copies, `zcontext_save()`/`zcontext_restore()`, `inpush()`/`inpop()`, and per-character `ingetc()`.

## Earlier iteration (retained for comparison)

- `r111` v1 (called `dquote_fast_tokenize` before the inline plain-ASCII scan and did not decode `Outbrack`/`Inpar`/`Outpar`/`Inbrack`/`Bnull`): gained 1.18× on `endgame-world`, missed `zjson`'s reverse-subscript flags (`56.90 -> 56.78 ms`), and added ~1% overhead to plain-subscript workloads (`coder-wide`, `fetch-encode`, `drawing-binning`).
- `r111b` restored the inline plain-ASCII fast path ahead of `dquote_fast_tokenize` and decoded pre-tokenized bytes, raising `endgame-world` to **1.25×–1.26×**, unlocking **1.06×** on `zjson`, and eliminating the plain-subscript overhead.

## Measurements (`r111b` vs `r111-base` (`d54b2f1`), release `-O2 -g`, 9 alternating samples on CPU 13, both starting orders)

| Workload | Forward (`base` → `111b`) | Forward Δ | Reverse (`base` → `111b`) | Reverse Δ |
| --- | ---: | ---: | ---: | ---: |
| `endgame/endgame-world` | 16.013 → 12.680 ms | **−20.8% (1.26×)** | 16.754 → 13.384 ms | **−20.1% (1.25×)** |
| `zjson` | 57.262 → 53.945 ms | **−5.8% (1.06×)** | 58.202 → 55.121 ms | **−5.3% (1.06×)** |
| `zfetch/fetch-encode` | 11.658 → 10.900 ms | −6.5% | 11.747 → 11.628 ms | −1.0% |
| `zchat.zsh/chat-layout` | 4.699 → 4.623 ms | −1.6% | 4.652 → 4.618 ms | −0.7% |
| `zchat.zsh/chat-wide-layout` | 41.982 → 41.608 ms | −0.9% | 42.473 → 42.210 ms | −0.6% |
| `zcoder.zsh/coder-wide-layout` | 41.845 → 41.717 ms | −0.3% | 41.891 → 41.667 ms | −0.5% |
| `z3dfx.drawing/drawing-binning` | 7.307 → 7.337 ms | +0.4% | 7.533 → 7.366 ms | −2.2% |
| `z3dfx.mario/mario-race` | 14.621 → 14.547 ms | −0.5% | 14.703 → 14.674 ms | −0.2% |
| `z3dfx/shooter-step` | 7.731 → 7.702 ms | −0.4% | 7.761 → 7.747 ms | −0.2% |
| `zchat.zsh/chat-paste` | 116.898 → 116.992 ms | +0.1% | 117.419 → 117.811 ms | +0.3% |
| `zcoder.zsh/coder-paste` | 69.551 → 70.212 ms | +1.0% | 69.738 → 70.331 ms | +0.9% |
| `zcoder.zsh/coder-skill-fold` | 9.138 → 9.134 ms | −0.0% | 9.166 → 9.142 ms | −0.3% |

All 15 customer workloads produced identical application state hashes. Static memory overhead: **0 bytes**.

## Compatibility

- Targeted differential suite vs `/usr/bin/zsh` (`C` and `C.UTF-8`): `$x,$y`, `${x},${y}`, nested `${empty:-$x}`, `"$i,$j"`, `'$i,$j'`, `x}y`, `$(...)`, `$((...))`, `\$x`, `${h[$x,$y]-miss}`, `[(ib:pos:)[^${ws}]]`, `[(ib:pos:)[\"\\\\]]`, `${s:$i:$j}`, `${(e)...}`, `$$`, `PROMPT_SUBST`, UTF-8 keys, and unclosed delimiter errors — 0 mismatches.
- Bundled `zjson`: 14,237 checks, 0 failures in `C` and `C.UTF-8`.
- `Perf/substitution-compare.py` & `Perf/pattern-compare.py` vs `/usr/bin/zsh`: passed.
- Upstream `make check`: 63 passed, 0 failed, 3 skipped.
