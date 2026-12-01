emulate -LR zsh
source "${0:A:h:h}/ztoml.zsh" || exit 1

function fail {
  print -ru2 -- "ztoml smoke: $1"
  exit 1
}

function expect_value {
  local kind=$1 expected=$2 REPLY ZTOML_TYPE
  shift 2
  ztoml_get "$@" && [[ $ZTOML_TYPE == "$kind" && $REPLY == "$expected" ]] ||
    fail "unexpected value at ${(j: :)@}"
}

ztoml_load "${0:A:h}/podex.toml" || fail "$ZTOML_ERROR"
expect_value string fixture-model model
expect_value integer 32_768 model_auto_compact_token_limit
expect_value string trusted projects /work/repo.with.dots trust_level
expect_value string untrusted projects '/work/[draft]*' trust_level
expect_value string workspace.toml project_root_markers 2
expect_value bool false skills config 1 enabled
expect_value string search skills config 2 name
expect_value string 'Review the changes.Include café.' tui presets 1 input
expect_value string approve mcp_servers example.tool tools lookup approval_mode
expect_value string 'read only' mcp_servers example.tool args 2

function check_keys {
  local IFS=':'
  local -a reply
  ztoml_keys projects && [[ $#reply == 2 && ${reply[1]} == '/work/repo.with.dots' &&
    ${reply[2]} == '/work/[draft]*' ]] || fail 'project keys'
  ztoml_keys skills config && [[ $#reply == 2 && ${reply[1]} == 1 && ${reply[2]} == 2 ]] ||
    fail 'skill indices'
}
check_keys

if ztoml_parse $'k="first"\r\nk \t= "second" # comment\r\n' fixture; then
  fail 'duplicate key accepted'
else
  [[ $? == 1 && $ZTOML_ERROR == 'fixture:2:6: key is already defined' ]] ||
    fail "wrong duplicate key position: $ZTOML_ERROR"
fi
if ztoml_parse $'x = "value" # comment\x1b' fixture; then
  fail 'control character in a trailing comment accepted'
else
  [[ $? == 1 && $ZTOML_ERROR == 'fixture:1:22: control character in comment' ]] ||
    fail "wrong comment error position: $ZTOML_ERROR"
fi
expect_value string fixture-model model
ztoml_get project_root_markers '1+1' && fail 'interpreted array index as arithmetic'
ztoml_get project_root_markers 01 && fail 'accepted a noncanonical array index'

ztoml_read 0 input <<'TOML' || fail "$ZTOML_ERROR"
'$(false)[x]' = '\literal'
"" = "\u0000"
flag = true
TOML
expect_value string '\literal' '$(false)[x]'
expect_value string $'\0' ''

# The shell options in the caller must neither affect nor be reset by parsing.
function check_options {
  emulate -LR zsh
  setopt ksharrays shwordsplit globsubst rematchpcre bashrematch nocaseglob
  ztoml_parse 'name = "café"' || fail "$ZTOML_ERROR"
  expect_value string café name
  ztoml_get NAME && fail 'key lookup was case-insensitive'
  [[ -o ksharrays && -o bashrematch && -o rematchpcre ]] || fail 'caller options changed'
}
check_options

# Exercise string delimiters, escape lookahead and UTF-8 across scanner buffers.
local prefix suffix n
for n in {2042..2052}; do
  prefix=${(l:$n::x:)''}
  suffix='é\U0001F680'
  ztoml_parse "x=\"$prefix$suffix\"" || fail "$ZTOML_ERROR"
  expect_value string "${prefix}é🚀" x
  ztoml_parse "#$prefix"$'\n[projects."repo.with.dots"]\ntrust_level="trusted"\n' ||
    fail "$ZTOML_ERROR"
  expect_value string trusted projects repo.with.dots trust_level
done

# A multiline value can cross a batch and contain lines that look like TOML.
prefix=${(l:16000::x:)''}
suffix=${(l:1200::y:)''}
local notes="$prefix"$'\n[projects."decoy"]\ntrust_level="untrusted"\n'"$suffix"$'\n'
ztoml_parse $'notes = """\n'"$notes"$'"""\n[projects."real"]\ntrust_level="trusted"\n' ||
  fail "$ZTOML_ERROR"
expect_value string "$notes" notes
expect_value string trusted projects real trust_level
ztoml_get projects decoy && fail 'parsed a header inside a multiline string'

# A batch with no newline must hand the long line to the byte scanner.
ztoml_parse "#$prefix$suffix"$'\nmessage="a:b"\n' || fail "$ZTOML_ERROR"
expect_value string 'a:b' message

if ztoml_parse $'x="\xc0\x80"' invalid; then
  fail 'overlong UTF-8 accepted'
else
  [[ $? == 1 && $ZTOML_ERROR == 'invalid:1:4: invalid UTF-8' ]] ||
    fail "wrong UTF-8 error position: $ZTOML_ERROR"
fi
print -r -- 'ztoml smoke passed'
