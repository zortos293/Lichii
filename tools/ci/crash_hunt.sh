#!/bin/bash
# Throwaway: repeats one shard on Windows until it crashes or hangs, and prints every thread's stack.
minutes=$1
cd build/src/tests || exit 1
out=$(cygpath -m "$GITHUB_WORKSPACE/measure"); mkdir -p "$out/dumps"
cdb="/c/Program Files (x86)/Windows Kits/10/Debuggers/x64/cdb.exe"; ls -la "$cdb"
export _NO_DEBUG_HEAP=1
worker() {
    end=$(( $(date +%s) + minutes * 60 )); n=0
    while [ "$(date +%s)" -lt $end ]; do
        n=$((n + 1)); log="$out/w$1-$n.log"
        timeout 200 "$cdb" -g -G -c "sxd av; sxd eh; g; .echo STOPPED; .lastevent; lm m tests; r; kn 60; ~*kn 40; q" \
            ../../bin/tests.exe --order rand --rng-seed 1 --shard-count 16 --shard-index 14 > "$log" 2>&1 < /dev/null
        if grep -q STOPPED "$log" && ! grep -q 'Exit process' "$log"; then echo "worker $1 run $n crashed"; touch "$out/found-$1-$n"; else [ $n = 1 ] || rm "$log"; fi
        [ "$(ls "$out"/found-* 2>/dev/null | wc -l)" -ge 6 ] && break
    done
    echo "worker $1: $n runs"
}
for w in $(seq 8); do worker "$w" & done
wait
cp ../../bin/tests.map "$out/"
tail -n 40 "$out"/w1-1.log
