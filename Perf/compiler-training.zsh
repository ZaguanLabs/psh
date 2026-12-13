# Offline compiler training. No personal startup files, services or terminal UI.
emulate -R zsh
setopt extendedglob
zmodload zsh/mathfunc zsh/parameter zsh/datetime || exit 1
typeset -a psh_values=() psh_copy=()
typeset -A psh_map=()
typeset psh_text='plain café 界 text * ? []'
integer psh_i psh_j psh_sum=0 psh_counter=0
typeset -F psh_float=0
psh-training-scope() {
  emulate -L zsh
  local -i value=$1
  local -a items=(alpha beta gamma)
  ((psh_counter++, value+=${#items}))
  [[ $items[2] == beta && $value -gt 3 ]]
}
for ((psh_i=1;psh_i<=5000;psh_i++)); do
  psh_values+=("value:$psh_i:$psh_text")
  psh_map[$psh_i]=$psh_i
  ((psh_sum+=psh_i, psh_float+=sqrt(psh_i)+sin(psh_i/7.0)))
  psh-training-scope $psh_i || exit 1
  [[ $psh_values[psh_i] == value:* ]] || exit 1
  [[ ${psh_text//plain/inert} == inert* ]] || exit 1
  [[ ${psh_text[(i)界]} -gt 1 ]] || exit 1
done
((psh_sum==12502500 && psh_counter==5000 && ${#psh_map}==5000)) || exit 1
psh_copy=("${psh_values[@]}")
[[ $psh_copy[-1] == "value:5000:$psh_text" && $psh_map[4999] == 4999 ]] || exit 1
for psh_i in {1..500}; do unset "psh_map[$psh_i]"; done
(( ${#psh_map}==4500 )) || exit 1
# Exercise scalar append, tail slicing, char indexing, array revsearch, (j::) join, and float formatting
typeset psh_buf='' psh_ch='' psh_joined=''
typeset -a psh_chars=(a b c d e f 界 x y z)
for ((psh_i=1;psh_i<=2000;psh_i++)); do
  psh_buf+='x'
  [[ ${#psh_buf} -gt 6 && ${psh_buf[-6,-1]} == 'xxxxxx' ]] && psh_ch=${psh_buf[1]}
done
for ((psh_i=1;psh_i<=500;psh_i++)); do
  (( psh_j = ${psh_chars[(i)[x-z]]} ))
  psh_joined="${(j::)psh_chars[1,6]}"
  [[ -n $psh_joined && $psh_joined == abcdef ]] || exit 1
done
typeset psh_fstr="$psh_float"
[[ -n $psh_fstr && ${#psh_buf} -eq 2000 && $psh_j -eq 8 ]] || exit 1
# Exercise rc10 hot paths: IEEE-754 convfloat, composite associative keys, pattern matchers, posix_spawn, and Phase E loop VM
typeset -A psh_grid=()
typeset psh_pat='*needle*' psh_sample='alpha needle omega' psh_out=''
integer psh_x psh_y psh_vm_sum=0
for ((psh_x=1; psh_x<=30; psh_x++)); do
  for ((psh_y=1; psh_y<=30; psh_y++)); do
    psh_grid[$psh_x,$psh_y]="$psh_x:$psh_y"
    [[ ${psh_grid[$psh_x,$psh_y]:-x} == *:* ]] || exit 1
    [[ $psh_sample == ${~psh_pat} ]] || exit 1
  done
done
for ((psh_i=1; psh_i<=2000; psh_i++)); do
  (( psh_float = psh_i * 0.125 ))
  psh_fstr="$psh_float"
done
psh-training-vm() {
  emulate -L zsh
  integer a b s=0
  for ((a=0; a<120; a++)); do
    for ((b=0; b<120; b++)); do
      if (( (a + b) % 3 == 0 )); then
        (( s += a * 5 + b ))
      else
        (( s ^= (a << 1) + b ))
      fi
    done
  done
  psh_vm_sum=$s
}
psh-training-vm
for ((psh_i=1; psh_i<=15; psh_i++)); do
  psh_out=$(/bin/echo "spawn-$psh_i")
  [[ $psh_out == "spawn-$psh_i" ]] || exit 1
done
(( ${#psh_grid} == 900 && psh_vm_sum != 0 )) || exit 1
print -r -- "checked:$psh_sum:$psh_counter:${#psh_copy}:${#psh_map}:${#psh_buf}:$psh_j:$psh_vm_sum"
