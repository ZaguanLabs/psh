# ztoml

ztoml reads TOML 1.0 settings in Zsh 5.8 or later and psh 1.0.0-rc6 or later. It is a sourceable shell library built with shell functions, builtins, and the bundled Zsh modules. Parsing and querying start no subprocesses.

    source /path/to/ztoml/ztoml.zsh

The library exposes its version in `ZTOML_VERSION` after sourcing.

For a config with a table such as `[projects."/work/my.repo"]`, pass each path segment as a separate argument.

    if ztoml_load "${CODEX_HOME:-$HOME/.codex}/config.toml"; then
      if ztoml_get projects '/work/my.repo' trust_level; then
        print -r -- "$ZTOML_TYPE" "$REPLY"
      fi
    else
      print -ru2 -- "$ZTOML_ERROR"
    fi

| Function | Contract |
| --- | --- |
| `ztoml_load PATH` | Read a regular file. |
| `ztoml_parse TEXT [SOURCE]` | Parse text already in a shell parameter. |
| `ztoml_read FD [SOURCE]` | Read an open descriptor from its current position through EOF. The caller owns the descriptor. |
| `ztoml_get [SEGMENT ...]` | Set `ZTOML_TYPE` and `REPLY` for the requested node. |
| `ztoml_keys [SEGMENT ...]` | Set the array `reply` to a table's keys in insertion order or an array's indices in order. |

Each successful read replaces the current document. Read functions return 1 for invalid TOML and 2 for usage, I/O, or input size errors. `ZTOML_ERROR` holds the diagnostic, including the source, line and byte column for invalid TOML. A failed read leaves the current document available.

Queries start at the root table and use literal, case-sensitive keys and one-based array indices. A quoted empty key is an empty argument. Queries return 1 when the path does not exist or when `ztoml_keys` is called on a scalar. On success, the type is one of `table`, `array`, `string`, `bool`, `integer`, `float`, `datetime`, `datetime-local`, `date-local`, or `time-local`.

`REPLY` contains decoded string bytes or the original spelling of a non-string scalar, such as a hexadecimal integer, `nan`, or a date with fractional seconds. For a table or array it is empty. Enumerate containers with `ztoml_keys`, and quote array expansions when passing keys back to `ztoml_get`.

The parser accepts UTF-8 input of up to 4 MiB and up to 128 nested array and inline-table values. Integers must fit in signed 64 bits. Date and time values use seconds 00–59, matching Podex’s current Python reader. ztoml treats TOML as data. Podex owns config layer ordering, trust decisions and validation of fields it consumes.

Run the smoke test with `zsh -f tests/smoke.zsh` or `psh -f tests/smoke.zsh`. It uses a representative Podex config.
