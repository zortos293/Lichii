#!/bin/bash
# Throwaway: repeats the teardown test alone, then the shard that holds it, and counts the failures.
cd build/src/tests || exit 1
out=$(cygpath -m "$GITHUB_WORKSPACE/measure"); mkdir -p "$out"
t=${TESTS:-../../bin/tests.exe}
alone=${ALONE_SECONDS:-600}; whole=${SHARD_SECONDS:-1500}
name="A section's teardown waits for a fault handler that accepted it"
echo "variant $VARIANT"
timeout 60 $t "A write that still faults after the vectored handler is caught" > "$out/new-test.log" 2>&1 < /dev/null
echo "new test alone: exit $?"; tail -n 5 "$out/new-test.log"
shard=
for i in $(seq 0 15); do
    $t --order rand --rng-seed 1 --shard-count 16 --shard-index $i --list-tests 2>/dev/null | grep -qF "${FIND:-teardown waits for a fault handler}" && shard=$i
done
echo "the teardown test is in shard '$shard'"
[ -n "$shard" ] || exit 1
loop() { # label, worker, seconds, args...
    label=$1; w=$2; end=$(( $(date +%s) + $3 )); shift 3; n=0; bad=0; hung=0; retried=0
    while [ "$(date +%s)" -lt $end ]; do
        n=$((n + 1)); log="$out/$label-$w-$n.log"
        timeout 200 $t "$@" > "$log" 2>&1 < /dev/null; c=$?
        grep -q "retried write ran after" "$log" && retried=$((retried + 1))
        if [ $c = 124 ]; then hung=$((hung + 1)); mv "$log" "$log.hung"
        elif [ $c != 0 ] && [ $c != 4 ]; then bad=$((bad + 1)); [ $bad -gt 5 ] && rm "$log" || mv "$log" "$log.exit$c"
        else rm "$log"; fi
    done
    echo "$label worker $w: runs $n crashed-or-failed $bad hung $hung retried-after-unmap $retried"
}
for w in 1 2 3 4 5 6 7 8; do loop alone $w $alone "$name" & done; wait
for w in 1 2 3 4 5 6 7 8; do loop shard $w $whole --order rand --rng-seed 1 --durations yes --shard-count 16 --shard-index $shard & done; wait
ls "$out" | sed 's/.*log//' | sort | uniq -c
exit 0
