#!/bin/sh
# test-app-init.sh OUT: the container's process 1 (progs/app-init.c) in a
# PID namespace of a user namespace: a stop (TERM) reaches the main
# application alone, and its helpers (one in a session of its own) only once
# it has exited; the main application's status is app-init's. No root.
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-app-init.sh OUT}
rm -rf "$out"
mkdir -p "$out"
# It links the base library (tools/base-library.sh), as every program does.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" || { echo "FAIL the base library does not build"; exit 1; }
# shellcheck disable=SC2086
gcc -O2 -Wall -Wextra -Werror -flto=auto -I"$src/base/include" -I"$src/base" -o "$out/app-init" \
    "$src/progs/app-init.c" $BASE_TEST_LINK || { echo "FAIL app-init does not build"; exit 1; }
log=$out/log
cat >"$out/app" <<'EOF'
#!/bin/sh
setsid sh -c 'trap "echo helper-term >>$LOG; exit 0" TERM; while :; do sleep 0.05; done' &
trap 'echo main-term >>$LOG; sleep 0.5; echo main-exit >>$LOG; exit 7' TERM
echo ready >>$LOG
while :; do sleep 0.05; done
EOF
chmod 755 "$out/app"
fail=0
LOG=$log unshare --map-root-user --pid --fork --mount-proc "$out/app-init" "$out/app" &
outer=$!
for _ in $(seq 100); do
    grep -q ready "$log" 2>/dev/null && break
    sleep 0.05
done
sleep 0.2 # the helper's trap is set
init=$(pgrep -P "$outer" | head -n 1)
[ -n "$init" ] && kill -TERM "$init"
status=0
wait "$outer" || status=$?
order=$(tr '\n' ' ' <"$log")
if [ "$order" = "ready main-term main-exit helper-term " ]; then
    echo "PASS a stop reaches the main application first, its helpers once it has exited"
else
    echo "FAIL the order was: $order"
    fail=1
fi
if [ "$status" = 7 ]; then
    echo "PASS app-init exits with the main application's status"
else
    echo "FAIL app-init exited $status, not 7"
    fail=1
fi
cat >"$out/env-check" <<'EOF'
#!/bin/sh
printf 'gids=%s groups=%s\n' "${LOCACHY_APP_GIDS-UNSET}" "$(id -G)"
EOF
chmod 755 "$out/env-check"
env_out=$(LOCACHY_APP_GIDS=42 unshare --map-root-user --pid --fork --mount-proc "$out/app-init" "$out/env-check" 2>&1) || status=$?
if printf '%s\n' "$env_out" | grep -q '^gids=UNSET '; then
    echo "PASS app-init strips LOCACHY_APP_GIDS before exec when UID drop is unset"
else
    echo "FAIL LOCACHY_APP_GIDS leaked: $env_out"
    fail=1
fi
bad_rc=0
LOCACHY_APP_UID=1000 LOCACHY_APP_GID=1000 LOCACHY_APP_GIDS=notanumber \
    unshare --map-root-user --pid --fork --mount-proc "$out/app-init" "$out/env-check" >/dev/null 2>&1 || bad_rc=$?
bad_rc2=0
LOCACHY_APP_UID=1000 LOCACHY_APP_GID=1000 LOCACHY_APP_GIDS=42, \
    unshare --map-root-user --pid --fork --mount-proc "$out/app-init" "$out/env-check" >/dev/null 2>&1 || bad_rc2=$?
if [ "$bad_rc" = 126 ] && [ "$bad_rc2" = 126 ]; then
    echo "PASS app-init rejects malformed LOCACHY_APP_GIDS (exit 126)"
else
    echo "FAIL malformed LOCACHY_APP_GIDS exited $bad_rc / $bad_rc2, not 126"
    fail=1
fi
if [ "$(id -u)" = 0 ]; then
    root_out=$(LOCACHY_APP_UID=1000 LOCACHY_APP_GID=1000 LOCACHY_APP_GIDS=44,108 \
        unshare --pid --fork --mount-proc "$out/app-init" /bin/sh -c 'printf "gids=%s groups=%s\n" "${LOCACHY_APP_GIDS-UNSET}" "$(id -G)"' 2>&1) || status=$?
    case "$root_out" in
    *"gids=UNSET "*44*108*|*"gids=UNSET "*108*44*)
        echo "PASS app-init applies supplementary LOCACHY_APP_GIDS and strips the variable" ;;
    *)
        echo "FAIL app-init root LOCACHY_APP_GIDS output: $root_out"
        fail=1 ;;
    esac
fi
[ "$fail" = 0 ] && echo "ALL PASSED"
exit "$fail"
