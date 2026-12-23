#!/bin/sh
# The build pool of tools/base-library.sh (pool_run, pool_wait), which
# make.sh's and the base library's compiles share: test-build-pool.sh SCRATCH
#   - a caller's GNU make jobserver (MAKEFLAGS --jobserver-auth=fifo:) is
#     joined: no more jobs run at once than it has tokens, and every token
#     goes back
#   - a job's output is printed whole, in the order the jobs started; a
#     failed job is named in POOL_FAILED
#   - with no jobserver, one is made with locachy_transaction.py
#     build-slots's size and handed on in MAKEFLAGS
set -u
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
scratch=${1:?usage: test-build-pool.sh SCRATCH}
rm -rf "$scratch" && mkdir -p "$scratch"
dir=$(CDPATH= cd -- "$scratch" && pwd)
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
. "$src/tools/base-library.sh"

# A jobserver with two tokens, as GNU make passes one down.
mkfifo -m 600 "$dir/js"
exec 8<>"$dir/js"
printf ++ >&8
MAKEFLAGS="-j3 --jobserver-auth=fifo:$dir/js"
export MAKEFLAGS
job() { # N: records when it ran, prints two lines a while apart
    date +%s%N >"$dir/start.$1"
    echo "job $1 begins"
    sleep 0.4
    echo "job $1 ends"
    date +%s%N >"$dir/end.$1"
}
pool_open "$dir/pool"
{
    for n in 1 2 3 4 5 6; do
        pool_run "job$n" job "$n"
    done
    pool_run bad sh -c 'echo "bad says why"; exit 3'
    pool_wait
} 2>"$dir/out"
# At most two at once (and two did run at once): count the jobs running at
# each job's start.
most=0
for s in "$dir"/start.*; do
    at=$(cat "$s") running=0
    for n in 1 2 3 4 5 6; do
        [ "$(cat "$dir/start.$n")" -le "$at" ] && [ "$(cat "$dir/end.$n")" -gt "$at" ] && running=$((running + 1))
    done
    [ "$running" -le "$most" ] || most=$running
done
check "no more jobs at once than the jobserver's tokens (most at once: $most)" "[ $most -eq 2 ]"
expected=$(for n in 1 2 3 4 5 6; do printf 'job %s begins\njob %s ends\n' "$n" "$n"; done; echo "bad says why")
check "each job's output whole, in the order the jobs started" "[ \"\$(cat '$dir/out')\" = \"\$expected\" ]"
check "the failed job named (POOL_FAILED:$POOL_FAILED)" "[ \"$POOL_FAILED\" = ' bad' ]"
tokens=$(timeout 2 dd bs=1 count=2 <&8 2>/dev/null)
check "both tokens back in the jobserver ($tokens)" "[ \"$tokens\" = ++ ]"
check "none more than it had" "! timeout 1 dd bs=1 count=1 <&8 2>/dev/null | grep -q ."
printf %s "$tokens" >&8
check "a new batch starts with no failure named" "pool_run ok true && pool_wait 2>/dev/null && [ -z \"\$POOL_FAILED\" ]"
exec 8>&-

# No jobserver: one is made here, as large as the update's build pool.
slots=$(python3 -I "$src/link/locachy_transaction.py" build-slots "$dir")
(
    unset MAKEFLAGS _pool_dir
    pool_open "$dir/own"
    pool_run probe sh -c 'echo "$MAKEFLAGS"'
    pool_wait 2>"$dir/own.out"
    # The size follows the memory free at that moment: between the two asked here.
    after=$(python3 -I "$src/link/locachy_transaction.py" build-slots "$dir")
    made=$(sed -n "s|^-j\([0-9]*\) --jobserver-auth=fifo:$dir/own/jobserver\$|\1|p" "$dir/own.out")
    [ -n "$made" ] && [ "$made" -ge "$((slots < after ? slots : after))" ] && [ "$made" -le "$((slots > after ? slots : after))" ]
)
check "with none given, a jobserver of build-slots's size ($slots) is made and handed on" "[ $? = 0 ]"

# arch-chroot (an installation, a repair) mounts no cgroup tree: not a limit of one job.
blind='mount -t tmpfs none /sys/fs/cgroup && exec python3 -I "$0" build-slots "$1"'
if unshare --user --map-root-user --mount true 2>/dev/null; then
    hidden=$(unshare --user --map-root-user --mount sh -c "$blind" "$src/link/locachy_transaction.py" "$dir")
    check "without a cgroup tree the CPUs and the memory still count ($hidden of $slots)" "[ \"$hidden\" -gt 1 ] || [ $slots -le 1 ]"
else
    echo "SKIP no user namespace here: the pool without a cgroup tree is not tried"
fi

[ $fail = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; exit 1; }
