# Public entry points are ztoml_parse, ztoml_load, ztoml_read, ztoml_get
# and ztoml_keys. See README.md for their output parameters.

typeset -g ZTOML_VERSION=0.1.1

function ztoml_parse {
  emulate -LR zsh
  if (( $# < 1 || $# > 2 )); then
    ZTOML_ERROR='usage: ztoml_parse text [source]'
    return 2
  fi
  _ztoml_parse "$1" "${2:-<string>}"
}

function ztoml_load {
  emulate -LR zsh
  if (( $# != 1 )); then
    ZTOML_ERROR='usage: ztoml_load path'
    return 2
  fi
  local fd open_opts=cloexec,nonblock
  # sysopen gained nonblock in Zsh 5.9.
  case $ZSH_VERSION in 5.8|5.8.*) open_opts=cloexec ;; esac
  if [[ ! -f $1 ]]; then
    ZTOML_ERROR="${(V)1}: expected a regular file"
    return 2
  fi
  if ! zmodload zsh/system 2>/dev/null || ! sysopen -r -u fd -o "$open_opts" -- "$1" 2>/dev/null; then
    ZTOML_ERROR="${(V)1}: could not open file"
    return 2
  fi
  {
    _ztoml_read "$fd" "$1"
  } always {
    exec {fd}<&-
  }
}

function ztoml_read {
  emulate -LR zsh
  if ! (( $# >= 1 && $# <= 2 )) || [[ $1 != <0-2147483647> ]]; then
    ZTOML_ERROR='usage: ztoml_read fd [source]'
    return 2
  fi
  _ztoml_read "$1" "${2:-<descriptor>}"
}

function _ztoml_read {
  unsetopt multibyte
  local content='' chunk
  local -i read_status
  if ! zmodload zsh/system 2>/dev/null; then
    ZTOML_ERROR="${(V)2}: could not load zsh/system"
    return 2
  fi
  while true; do
    sysread -i "$1" -s 65536 chunk 2>/dev/null
    read_status=$?
    case $read_status in
      0) content+=$chunk ;;
      5) break ;;
      *) ZTOML_ERROR="${(V)2}: could not read input"; return 2 ;;
    esac
    if (( ${#content} > 4194304 )); then
      ZTOML_ERROR="${(V)2}: input exceeds 4 MiB"
      return 2
    fi
  done
  _ztoml_parse "$content" "$2"
}

function _ztoml_parse {
  setopt extendedglob
  unsetopt multibyte
  local LC_ALL=C
  local source_text=$1 input source_name=$2 token node_type scanned
  local -i pos=1 offset=0 total current=1 node node_count=1 depth=0 window=2048
  local -a segments match mbegin mend
  local -A types=(1 table) definitions=(1 header)
  local -A values names edges first_child last_child next_sibling counts

  # Patterns for complete, unescaped tokens within the current buffer.
  local key_chars='a-zA-Z0-9_-' gap=$'[ \t]#'
  local string_controls=$'\x01-\x08\x0b-\x1f\x7f'
  local single_line_controls=$string_controls$'\n'
  local bare_key="[$key_chars]##"
  local basic_body="[^$single_line_controls\"\\\\]#"
  local literal_body="[^$single_line_controls']#"
  local plain_string="\"$basic_body\"|'$literal_body'"
  local plain_segment="$gap($bare_key|$plain_string)$gap"
  local plain_path="(#b)($plain_segment(|.$plain_segment))"'[=\]]*'
  local plain_assignment="(#b)(($bare_key)$gap=$gap($plain_string)$gap)"$'[\n#]*'

  if (( ${#source_text} > 4194304 )); then
    ZTOML_ERROR="${(V)source_name}: input exceeds 4 MiB"
    return 2
  fi
  source_text=${source_text//$'\r\n'/$'\n'}
  total=${#source_text}
  _ztoml_validate_encoding || return 1
  input=${source_text[1,window+8]}

  while (( offset + pos <= total )); do
    _ztoml_hspace
    case ${input[pos]} in
      '') break ;;
      $'\n')
        (( ++pos <= window )) || _ztoml_refill
        continue
        ;;
      '#') ;;
      '[') _ztoml_header || return 1 ;;
      *) _ztoml_assign "$current" || return 1 ;;
    esac
    _ztoml_hspace
    if [[ ${input[pos]} == '#' ]]; then
      _ztoml_comment || return 1
    fi
    if (( offset + pos <= total )); then
      [[ ${input[pos]} == $'\n' ]] || { _ztoml_error 'expected end of line'; return 1; }
      (( ++pos <= window )) || _ztoml_refill
    fi
  done

  # Publish only a complete document. All parser state above is local.
  typeset -gA _ztoml_types=("${(@kv)types}") _ztoml_values=("${(@kv)values}")
  typeset -gA _ztoml_names=("${(@kv)names}") _ztoml_first_child=("${(@kv)first_child}")
  typeset -gA _ztoml_next_sibling=("${(@kv)next_sibling}")
  typeset -gA _ztoml_edges=("${(@kv)edges}")
  ZTOML_ERROR=''
}

function _ztoml_error {
  local -i location=${2:-$(( offset + pos ))}
  local prefix=${source_text[1,location-1]}
  local lines=${prefix//[^$'\n']/} last=${prefix##*$'\n'}
  ZTOML_ERROR="${(V)source_name}:$(( ${#lines} + 1 )):$(( ${#last} + 1 )): $1"
  return 1
}

function _ztoml_validate_encoding {
  # Check bytes in the C locale. NUL is only legal escaped.
  if [[ $source_text == *$'\0'* ]]; then
    local prefix=${source_text%%$'\0'*}
    _ztoml_error 'unexpected NUL byte' "$(( ${#prefix} + 1 ))"
    return 1
  fi
  [[ $source_text == *[$'\x80'-$'\xff']* ]] || return 0
  local ascii=$'[\x01-\x7f]' follow=$'[\x80-\xbf]'
  local utf8=$'[\xc2-\xdf]'"$follow|"$'\xe0[\xa0-\xbf]'"$follow|"
  utf8+=$'[\xe1-\xec\xee-\xef]'"$follow$follow|"$'\xed[\x80-\x9f]'"$follow|"
  utf8+=$'\xf0[\x90-\xbf]'"$follow$follow|"$'[\xf1-\xf3]'"$follow$follow$follow|"$'\xf4[\x80-\x8f]'"$follow$follow"
  local MATCH
  local -a match mbegin mend
  local MBEGIN MEND
  local block
  local -i first=1 last matched
  while (( first <= total )); do
    last=$(( first + window - 1 ))
    block=${source_text[first,last]}
    [[ $block =~ "^($ascii|$utf8)*" ]]
    matched=${#MATCH}
    # A partial scalar at a block boundary is tested again in the next block.
    if (( matched != ${#block} && (last >= total || ${#block} - matched > 3) )); then
      _ztoml_error 'invalid UTF-8' "$(( first + matched ))"
      return 1
    fi
    (( first += matched ))
  done
  return 0
}

function _ztoml_advance {
  (( (pos += $1) <= window )) || _ztoml_refill
  return 0
}

# Called after the cursor passes the window's refill threshold.
function _ztoml_refill {
  if (( offset + pos <= total )); then
    (( offset += pos - 1 ))
    input=${source_text[offset+1,offset+window+8]}
    pos=1
  fi
}

# Keep scalar slicing within a small window. Its extra eight bytes cover
# lookahead through the end of a Unicode escape or a string delimiter.
function _ztoml_scan {
  local rest run
  scanned=''
  while (( offset + pos <= total )); do
    rest=${input[pos,-1]}
    run=${rest%%${~1}*}
    [[ -n $run ]] || break
    [[ $2 == keep ]] && scanned+=$run
    _ztoml_advance "${#run}"
    [[ ${#run} == ${#rest} ]] || break
  done
  return 0
}

function _ztoml_hspace {
  [[ ${input[pos]} == [\ $'\t'] ]] || return 0
  _ztoml_scan $'[^ \t]'
}

function _ztoml_comment {
  _ztoml_advance 1
  _ztoml_scan $'[\x01-\x08\x0a-\x1f\x7f]'
  [[ -z ${input[pos]} || ${input[pos]} == $'\n' ]] ||
    { _ztoml_error 'control character in comment'; return 1; }
  return 0
}

function _ztoml_array_space {
  while true; do
    _ztoml_hspace
    case ${input[pos]} in
      '#') _ztoml_comment || return 1 ;;
      $'\n') _ztoml_advance 1 ;;
      *) return 0 ;;
    esac
  done
}

function _ztoml_key {
  segments=()
  # Capture the whole path and its segments for the common one- and
  # two-segment forms. A terminator proves the entire path is buffered.
  if [[ ${input[pos,-1]} == ${~plain_path} ]]; then
    for token in "$match[2]" "$match[4]"; do
      [[ -n $token ]] || break
      [[ $token == [\"\']* ]] && token=${token[2,-2]}
      segments+=("$token")
    done
    (( (pos += mend[1]) <= window )) || _ztoml_refill
    return 0
  fi
  while true; do
    _ztoml_hspace
    case ${input[pos]} in
      \"|\') _ztoml_string key || return 1 ;;
      *)
        _ztoml_scan "[^$key_chars]" keep
        [[ -n $scanned ]] || { _ztoml_error 'expected a key'; return 1; }
        token=$scanned
        ;;
    esac
    segments+=("$token")
    _ztoml_hspace
    [[ ${input[pos]} == '.' ]] || return 0
    _ztoml_advance 1
  done
}

# One slot per node ID in each map. Edges use a decimal parent ID and
# a colon before the exact key bytes or array index. Siblings preserve order.
function _ztoml_add {
  local -i owner=$1
  local key=$2 previous=${last_child[$1]}
  (( node = ++node_count ))
  types[$node]=$3
  definitions[$node]=$4
  if [[ ${types[$owner]} == array ]]; then
    key=$(( ${counts[$owner]:-0} + 1 ))
    counts[$owner]=$key
  else
    names[$node]=$key
  fi
  edges[$owner:$key]=$node
  if [[ -n $previous ]]; then
    next_sibling[$previous]=$node
  else
    first_child[$owner]=$node
  fi
  last_child[$owner]=$node
}

function _ztoml_header {
  local -i is_array=0 container=1 i last
  local key edge
  _ztoml_advance 1
  if [[ ${input[pos]} == '[' ]]; then
    is_array=1
    _ztoml_advance 1
  fi
  _ztoml_key || return 1
  [[ ${input[pos]} == ']' ]] || { _ztoml_error 'expected closing bracket'; return 1; }
  _ztoml_advance 1
  if (( is_array )); then
    [[ ${input[pos]} == ']' ]] || { _ztoml_error 'expected second closing bracket'; return 1; }
    _ztoml_advance 1
  fi

  last=$#segments
  for (( i = 1; i < last; ++i )); do
    key=${segments[i]}
    edge=$container:$key
    node=${edges[$edge]:-0}
    if (( ! node )); then
      _ztoml_add "$container" "$key" table implicit
    elif [[ ${definitions[$node]} == array-tables ]]; then
      node=${last_child[$node]}
    elif [[ ${types[$node]} != table || ${definitions[$node]} == inline ]]; then
      _ztoml_error 'table path conflicts with an existing value'
      return 1
    fi
    container=$node
  done
  key=${segments[last]}
  edge=$container:$key
  node=${edges[$edge]:-0}
  if (( is_array )); then
    if (( ! node )); then
      _ztoml_add "$container" "$key" array array-tables
    elif [[ ${definitions[$node]} != array-tables ]]; then
      _ztoml_error 'array of tables conflicts with an existing value'
      return 1
    fi
    _ztoml_add "$node" '' table header
  elif (( ! node )); then
    _ztoml_add "$container" "$key" table header
  elif [[ ${definitions[$node]} == implicit ]]; then
    definitions[$node]=header
  else
    _ztoml_error 'table is already defined'
    return 1
  fi
  current=$node
}

function _ztoml_assign {
  local -i container=$1 i last value_start=0
  local key edge
  # Match a bare key and plain string together when the line terminator
  # is in the buffer. Leave any comment for the document parser to check.
  if [[ ${input[pos,-1]} == ${~plain_assignment} ]]; then
    segments=("$match[2]")
    token=${match[3][2,-2]}
    value_start=$(( offset + pos + mbegin[3] - 1 ))
    (( (pos += mend[1]) <= window )) || _ztoml_refill
  else
    _ztoml_key || return 1
    [[ ${input[pos]} == '=' ]] || { _ztoml_error 'expected equals sign'; return 1; }
    _ztoml_advance 1
    _ztoml_hspace
  fi

  last=$#segments
  for (( i = 1; i < last; ++i )); do
    key=${segments[i]}
    edge=$container:$key
    node=${edges[$edge]:-0}
    if (( ! node )); then
      _ztoml_add "$container" "$key" table dotted
    else
      case ${definitions[$node]} in
        implicit) definitions[$node]=dotted ;;
        dotted) ;;
        *) _ztoml_error 'dotted key conflicts with an existing value'; return 1 ;;
      esac
    fi
    container=$node
  done
  key=${segments[last]}
  edge=$container:$key
  if [[ -n ${edges[$edge]} ]]; then
    _ztoml_error 'key is already defined' "$(( value_start ? value_start : offset + pos ))"
    return 1
  fi
  if (( value_start )); then
    _ztoml_add "$container" "$key" string value
    values[$node]=$token
  else
    _ztoml_value "$container" "$key"
  fi
}

function _ztoml_value {
  local -i owner=$1
  local key=$2
  case ${input[pos]} in
    \"|\')
      _ztoml_string value || return 1
      _ztoml_add "$owner" "$key" string value
      values[$node]=$token
      ;;
    '['|'{')
      local -i depth=$(( depth + 1 ))
      (( depth <= 128 )) || { _ztoml_error 'value nesting exceeds 128 levels'; return 1; }
      if [[ ${input[pos]} == '[' ]]; then
        _ztoml_add "$owner" "$key" array value
        _ztoml_array "$node" || return 1
      else
        _ztoml_add "$owner" "$key" table inline
        _ztoml_inline "$node" || return 1
      fi
      ;;
    *)
      _ztoml_scalar || return 1
      _ztoml_add "$owner" "$key" "$node_type" value
      values[$node]=$token
      ;;
  esac
}

function _ztoml_array {
  local -i id=$1
  _ztoml_advance 1
  _ztoml_array_space || return 1
  until [[ ${input[pos]} == ']' ]]; do
    _ztoml_value "$id" '' || return 1
    _ztoml_array_space || return 1
    [[ ${input[pos]} == ']' ]] && break
    [[ ${input[pos]} == ',' ]] || { _ztoml_error 'expected comma or closing bracket'; return 1; }
    _ztoml_advance 1
    _ztoml_array_space || return 1
  done
  _ztoml_advance 1
}

function _ztoml_inline {
  local -i id=$1
  _ztoml_advance 1
  _ztoml_hspace
  if [[ ${input[pos]} != '}' ]]; then
    while true; do
      _ztoml_assign "$id" || return 1
      _ztoml_hspace
      [[ ${input[pos]} == '}' ]] && break
      [[ ${input[pos]} == ',' ]] || { _ztoml_error 'expected comma or closing brace'; return 1; }
      _ztoml_advance 1
    done
  fi
  _ztoml_advance 1
}

function _ztoml_string {
  local quote=${input[pos]} char stop=$string_controls
  local -i multiline=0 run
  token=''
  if [[ $1 == value && ${input[pos,pos+2]} == "$quote$quote$quote" ]]; then
    multiline=1
    _ztoml_advance 3
    [[ ${input[pos]} == $'\n' ]] && _ztoml_advance 1
  else
    stop+=$'\n'
  fi
  stop+=$quote
  [[ $quote == '"' ]] && stop+='\\'
  if (( ! multiline )); then
    if [[ ${input[pos+1,-1]} == (#b)([^${~stop}]#)"$quote"* ]]; then
      token=$match[1]
      _ztoml_advance "$(( ${#token} + 2 ))"
      return 0
    fi
    _ztoml_advance 1
  fi
  while true; do
    _ztoml_scan "[$stop]" keep
    token+=$scanned
    char=${input[pos]}
    if [[ $char == "$quote" ]]; then
      if (( ! multiline )); then
        _ztoml_advance 1
        return 0
      fi
      if [[ ${input[pos,pos+2]} == "$quote$quote$quote" ]]; then
        _ztoml_advance 3
        for run in 1 2; do
          [[ ${input[pos]} == "$quote" ]] || break
          token+=$quote
          _ztoml_advance 1
        done
        return 0
      fi
      token+=$quote
      _ztoml_advance 1
    elif [[ $char == '\' && $quote == '"' ]]; then
      _ztoml_advance 1
      _ztoml_escape "$multiline" || return 1
    elif [[ -z $char ]]; then
      _ztoml_error 'unterminated string'
      return 1
    elif [[ $char == $'\n' ]]; then
      _ztoml_error 'newline in single-line string'
      return 1
    else
      _ztoml_error 'control character in string'
      return 1
    fi
  done
}

function _ztoml_escape {
  local char=${input[pos]} hex bytes
  local -i digits code
  case $char in
    '"'|'\' ) token+=$char ;;
    b) token+=$'\b' ;;
    t) token+=$'\t' ;;
    n) token+=$'\n' ;;
    f) token+=$'\f' ;;
    r) token+=$'\r' ;;
    u|U)
      if [[ $char == u ]]; then digits=4; else digits=8; fi
      hex=${input[pos+1,pos+digits]}
      if (( ${#hex} != digits )) || [[ $hex != [0-9a-fA-F]## ]]; then
        _ztoml_error 'invalid Unicode escape'
        return 1
      fi
      code=$(( 16#$hex ))
      if (( code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff) )); then
        _ztoml_error 'invalid Unicode scalar value'
        return 1
      fi
      # Encode directly so escapes also work under LC_ALL=C.
      if (( code < 0x80 )); then
        printf -v bytes '\\x%02x' "$code"
      elif (( code < 0x800 )); then
        printf -v bytes '\\x%02x\\x%02x' "$(( 0xc0 | (code >> 6) ))" "$(( 0x80 | (code & 63) ))"
      elif (( code < 0x10000 )); then
        printf -v bytes '\\x%02x\\x%02x\\x%02x' \
          "$(( 0xe0 | (code >> 12) ))" "$(( 0x80 | ((code >> 6) & 63) ))" "$(( 0x80 | (code & 63) ))"
      else
        printf -v bytes '\\x%02x\\x%02x\\x%02x\\x%02x' \
          "$(( 0xf0 | (code >> 18) ))" "$(( 0x80 | ((code >> 12) & 63) ))" \
          "$(( 0x80 | ((code >> 6) & 63) ))" "$(( 0x80 | (code & 63) ))"
      fi
      printf -v char '%b' "$bytes"
      token+=$char
      _ztoml_advance "$digits"
      ;;
    [\ $'\t\n'])
      if (( $1 )); then
        _ztoml_hspace
        if [[ ${input[pos]} == $'\n' ]]; then
          _ztoml_scan $'[^ \t\n]'
          return 0
        fi
      fi
      _ztoml_error 'expected a newline after line continuation'
      return 1
      ;;
    *) _ztoml_error 'invalid string escape'; return 1 ;;
  esac
  _ztoml_advance 1
}

function _ztoml_scalar {
  local -i start=$(( offset + pos ))
  local day_pattern='[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]'
  local digits='[0-9](_[0-9]|[0-9])#' decimal value_end=$'[ \t\n\r,\\]}#]'
  # The underscore part is optional between digits and must be singular.
  decimal="(0|[1-9](_[0-9]|[0-9])#)"
  _ztoml_scan "$value_end" keep
  token=$scanned
  if [[ $token == ${~day_pattern} && ${input[pos,pos+2]} == ' '[0-9][0-9] ]]; then
    _ztoml_advance 1
    _ztoml_scan "$value_end" keep
    token+=" $scanned"
  fi
  case $token in
    true|false) node_type=bool ;;
    (|[+-])(inf|nan)) node_type=float ;;
    (|[+-])${~decimal}|0x[0-9a-fA-F](_[0-9a-fA-F]|[0-9a-fA-F])#|0o[0-7](_[0-7]|[0-7])#|0b[01](_[01]|[01])#)
      if ! _ztoml_integer_range; then
        _ztoml_error 'integer outside signed 64-bit range' "$start"
        return 1
      fi
      node_type=integer
      ;;
    (|[+-])${~decimal}.${~digits}(|[eE](|[+-])${~digits})|(|[+-])${~decimal}[eE](|[+-])${~digits})
      node_type=float
      ;;
    ${~day_pattern}*|[0-9][0-9]:*)
      if ! _ztoml_datetime "$day_pattern"; then
        _ztoml_error 'invalid date or time' "$start"
        return 1
      fi
      ;;
    *) _ztoml_error 'expected a TOML value' "$start"; return 1 ;;
  esac
  return 0
}

function _ztoml_integer_range {
  local magnitude=${token//_/} limit=9223372036854775807
  case $magnitude in
    -*) magnitude=${magnitude[2,-1]}; limit=9223372036854775808 ;;
    +*) magnitude=${magnitude[2,-1]} ;;
    0x*) magnitude=${(U)magnitude[3,-1]}; limit=7FFFFFFFFFFFFFFF ;;
    0o*) magnitude=${magnitude[3,-1]}; limit=777777777777777777777 ;;
    0b*) magnitude=${magnitude[3,-1]}; limit=${(l:63::1:)''} ;;
  esac
  magnitude=${magnitude##0#}
  (( ${#magnitude} < ${#limit} )) ||
    { (( ${#magnitude} == ${#limit} )) && [[ $magnitude == "$limit" || $magnitude < $limit ]]; }
}

function _ztoml_datetime {
  local day_pattern=$1
  local clock_pattern='[0-9][0-9]:[0-9][0-9]:[0-9][0-9](|.[0-9]##)'
  local zone_pattern='[+-][0-9][0-9]:[0-9][0-9]'
  local date='' clock='' offset='' year month day hour minute second
  local -a month_days=(31 28 31 30 31 30 31 31 30 31 30 31)
  if [[ $token == ${~day_pattern} ]]; then
    date=$token
    node_type=date-local
  elif [[ $token == ${~day_pattern}[tT\ ]${~clock_pattern}(|[zZ]|${~zone_pattern}) ]]; then
    date=${token[1,10]}
    clock=${token[12,-1]}
    case $clock in
      *[zZ]) clock=${clock[1,-2]}; offset=Z ;;
      *${~zone_pattern}) offset=${clock[-6,-1]}; clock=${clock[1,-7]} ;;
    esac
    if [[ -n $offset ]]; then node_type=datetime; else node_type=datetime-local; fi
  elif [[ $token == ${~clock_pattern} ]]; then
    clock=$token
    node_type=time-local
  else
    return 1
  fi
  if [[ -n $date ]]; then
    year=${date[1,4]} month=${date[6,7]} day=${date[9,10]}
    (( year = 10#$year, month = 10#$month, day = 10#$day, month >= 1 && month <= 12 && day >= 1 )) || return 1
    if (( year % 4 == 0 && (year % 100 != 0 || year % 400 == 0) )); then month_days[2]=29; fi
    (( day <= month_days[month] )) || return 1
  fi
  if [[ -n $clock ]]; then
    hour=${clock[1,2]} minute=${clock[4,5]} second=${clock[7,8]}
    (( 10#$hour <= 23 && 10#$minute <= 59 && 10#$second <= 59 )) || return 1
  fi
  if [[ $offset == [+-]* ]]; then
    hour=${offset[2,3]} minute=${offset[5,6]}
    (( 10#$hour <= 23 && 10#$minute <= 59 )) || return 1
  fi
  return 0
}

function _ztoml_find {
  local part edge
  (( ${#_ztoml_types} )) || return 1
  node=1
  for part in "$@"; do
    if [[ ${_ztoml_types[$node]} == array && $part != [1-9][0-9]# ]]; then
      return 1
    fi
    edge=$node:$part
    node=${_ztoml_edges[$edge]:-0}
    (( node )) || return 1
  done
  return 0
}

function ztoml_get {
  emulate -LR zsh
  setopt extendedglob
  local -i node
  _ztoml_find "$@" || return 1
  ZTOML_TYPE=${_ztoml_types[$node]}
  REPLY=${_ztoml_values[$node]}
}

function ztoml_keys {
  emulate -LR zsh
  setopt extendedglob
  local -i node id index=0
  local -a keys
  _ztoml_find "$@" || return 1
  local kind=${_ztoml_types[$node]}
  [[ $kind == array || $kind == table ]] || return 1
  id=${_ztoml_first_child[$node]:-0}
  while (( id )); do
    if [[ $kind == array ]]; then
      keys+=("$(( ++index ))")
    else
      keys+=("${_ztoml_names[$id]}")
    fi
    id=${_ztoml_next_sibling[$id]:-0}
  done
  reply=("${keys[@]}")
}
