#!/bin/bash
S=/private/tmp/claude-501/-Users-leo-Dev-TesserAPI/0bab9bff-3823-4ee8-929e-75d7d8cf7122/scratchpad
run() {  # label Mbit latency loss size totalKB queue
  for v in main proto; do
    tot=0; n=0; fails=0
    for seed in 1 2 3 4 5; do
      out=$(SEED=$seed $S/tp/$v/tp $2 $3 $4 $5 $6 $7 2>/dev/null | tail -1)
      kb=$(echo "$out" | awk '{print $1}'); f=$(echo "$out" | awk '{print $5}')
      tot=$(echo "$tot + ${kb:-0}" | bc -l); n=$((n+1)); fails=$((fails + ${f:-0}))
    done
    printf "%-34s %-5s %8.1f KB/s  failed calls %d\n" "$1" $v $(echo "$tot / $n" | bc -l) $fails
  done
}
for size in 256 1024 4096 12000; do
  run "wifi 8M 3ms 0% ${size}B"   8 3000 0 $size 512 16
  run "wifi 8M 3ms 1% ${size}B"   8 3000 1 $size 256 16
  run "wifi 8M 3ms 5% ${size}B"   8 3000 5 $size 128 16
  run "eth 100M 0.2ms 0% ${size}B" 100 200 0 $size 1024 16
done
run "wifi tight queue(4) 1% 12000B" 8 3000 1 12000 256 4
run "wifi tight queue(2) 0% 12000B" 8 3000 0 12000 256 2
