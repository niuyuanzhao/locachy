#!/bin/bash
# locachy-app readiness and exit, with ordinary files standing in for cgroups.
# The same FIFO, handshake, and failure diagnostics run for either launch kind.
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-app-ready.sh NEW_OUTPUT_DIRECTORY}
[[ "$out" = /* && ! -e "$out" ]] || { echo 'Output must be a new absolute directory' >&2; exit 2; }
mkdir -p "$out"
# Use the same private FIFO and handshake as a real launch.
source "$src/link/locachy_rc.sh"
sed -n -e '/^finish_launch() {/,/^}$/p' -e '/^read_nul_stream() {/,/^}$/p' \
    -e '/^cleanup_runtime_files() {/,/^}$/p' "$src/link/locachy-app" >"$out/launch.sh"
source "$out/launch.sh"
declare -F finish_launch read_nul_stream cleanup_runtime_files >/dev/null
APP_RUNTIME=$out VM_STATE=$out/vms name=probe cg=$out caller_cg=$out/outer host=0 want_tor=0 _is_vm=0
mkdir "$caller_cg" "$out/$name"
touch "$caller_cg/cgroup.procs"
conf_value() { :; }
unlock_app() { [ -f "$APP_RUNTIME/$name.ready" ] && touch "$out/unlocked"; }
wait_event() {
    [ "$(<"$cg/cgroup.kill")" = 1 ] && [ "$(<"$caller_cg/cgroup.procs")" = "$$" ] || exit 1
    kill "$launcher" 2>/dev/null || true
    wait "$launcher" 2>/dev/null || true
}
check() { # MODE STATUS DIAGNOSTIC MIN_SECONDS MAX_SECONDS
    rm -f "$out/unlocked" "$cg/cgroup.kill"
    local status=0 start=$SECONDS elapsed
    (
        locachy_idle_fd "$out/.start" 8
        case $1 in
        split) ( printf rea >&8; sleep 0.12; printf 'dy\n' >&8 ) & ;;
        ended) ( sleep 0.2; exit 3 ) & ;;
        tail) ( printf 'ready\n' >&8 ) & ;;
        malformed) ( printf 'nope\n' >&8; sleep 2 ) & ;;
        silent) sleep 8 & ;;
        esac
        launcher=$!
        [ "$1" != tail ] || wait "$launcher"
        finish_launch "$launcher"
    ) >"$out/launch.log" 2>&1 || status=$?
    elapsed=$((SECONDS - start))
    if [ "$status" != "$2" ] || { [ -n "$3" ] && ! grep -Fq -- "$3" "$out/launch.log"; }; then
        printf 'FAIL %s: status %s (expected %s)\n' "$1" "$status" "$2"
        exit 1
    fi
    (( elapsed >= $4 && elapsed <= $5 )) || { printf 'FAIL %s: %s seconds\n' "$1" "$elapsed"; exit 1; }
    if [ "$2" = 0 ]; then
        [ -f "$out/unlocked" ] && [ ! -e "$cg/cgroup.kill" ] || exit 1
    else
        [ ! -e "$out/unlocked" ] && [ "$(<"$cg/cgroup.kill")" = 1 ] || exit 1
    fi
    [ ! -e "$APP_RUNTIME/$name.ready" ] || exit 1
}
check split 0 '' 0 1
check ended 125 'ended before it was ready (status 3)' 0 1
check tail 0 '' 0 1
check malformed 125 'wrote a malformed readiness line' 0 1
check silent 125 'failed to initialize within six seconds' 5 8
echo 'PASS launch readiness: split/tail lines, early exit status, malformed and silent launches, ready marker and lock sequence'

read_nul_stream argv 1 printf 'first\0\0last\0'
[[ ${#argv[@]} = 3 && ${argv[0]} = first && -z ${argv[1]} && ${argv[2]} = last ]]
declare -A snapshot=([old]=value)
for stream in 'key\0' 'key\0value' '\0value\0'; do
    ! read_nul_stream snapshot 2 printf "$stream" || exit 1
    [[ ${#snapshot[@]} = 1 && ${snapshot[old]} = value ]]
done
! read_nul_stream snapshot 2 bash -c 'printf "key\0value\0"; exit 7' || exit 1
[[ ${#snapshot[@]} = 1 && ${snapshot[old]} = value ]]
read_nul_stream snapshot 2 printf 'key\0\0'
[[ ${#snapshot[@]} = 1 && ${snapshot[key]+set} = set && -z ${snapshot[key]} ]]
echo 'PASS read_nul_stream: empty arguments and values survive; incomplete or failed pairs cannot replace the snapshot'

# A VM app's QEMU runs as the user under real host root, also when the uid map cannot be judged.
sed -n '/^vm_set_drop() {/,/^}$/p' "$src/link/locachy-app" >"$out/drop.sh"
source "$out/drop.sh"
APP_UID=1000
id() { echo 0; }
app_user() { gid=1000; }
for judged in 0:0 1:1 127:1; do # AWK_STATUS:DROPPED (0: the map gives no real host root)
    vm_drop=()
    awk() { return "${judged%:*}"; }
    vm_set_drop
    [[ $((${#vm_drop[@]} > 0)) = "${judged#*:}" ]] || { printf 'FAIL VM privileges: awk status %s\n' "${judged%:*}"; exit 1; }
done
unset -f awk id
echo 'PASS VM privileges: dropped under real host root and when the uid map cannot be read, kept in a user namespace'
