# Compare the installed accelerator with the pinned shell implementation.
emulate -LR zsh
setopt errexit
path=()

typeset reference=$1 installed=$2
typeset pad=${(l:65520::x:)''}
typeset -a inputs=(
  $' \n{"":{},"$(false)/key":[-0.25E+7,true,false,null,"","x\\\"y","é😀"],"pad":"'"$pad"$'"}\r\n '
  '[{"pad":"'"$pad"'","same":0,"same":1}]'
  '{"pad":"'"$pad"'","\u0061":"\uD83D\uDE00"}'
  '{"pad":"'"$pad"'","bad":[1,]}'
  '{"pad":"'"$pad"$'","bad":"\xc0\x80"}'
  '{"pad":"'"$pad"'","bad":01}'
  '{"pad":"'"$pad"'"} false'
)

snapshot() (
  local source_file=$1
  local -i expected_fast=$2 framed=0 rc=0
  local data key
  source "$source_file"
  functions[_test_index_begin]=$functions[_zjson_index_begin]
  _zjson_index_begin() {
    (( ++framed ))
    _test_index_begin "$@"
  }

  for data in "${inputs[@]}"; do
    zjson_parse_document "$data" || rc=$?
    if (( expected_fast )); then
      (( framed == 0 )) || return 1
      zmodload -e psh/json || return 1
      expected_fast=0
    else
      (( framed == 1 )) || return 1
    fi
    printf '%d\n' "$rc"
    [[ $ZJSON_SOURCE == "$data" ]] || return 1
    typeset -p ZJSON_LEN ZJSON_POS ZJSON_TOKEN_START ZJSON_TOKEN_TYPE ZJSON_TOKEN_VALUE \
      ZJSON_ERROR ZJSON_ERROR_CODE ZJSON_ERROR_OFFSET ZJSON_ERROR_LINE ZJSON_ERROR_COLUMN
    for key in '' '$(false)/key' 'missing'; do
      rc=0
      zjson_document_get "$key" 1 || rc=$?
      printf '%d\n' "$rc"
      typeset -p REPLY ZJSON_TYPE ZJSON_DOCUMENT_SIZE ZJSON_ERROR_CODE \
        ZJSON_ERROR_OFFSET ZJSON_ERROR_LINE ZJSON_ERROR_COLUMN
    done
    framed=0 rc=0
  done
)

typeset original accelerated
original=$(snapshot "$reference" 0)
accelerated=$(snapshot "$installed" 1)
[[ $original == "$accelerated" ]]
print -r -- 'Installed JSON index and fallback match the pinned parser'
