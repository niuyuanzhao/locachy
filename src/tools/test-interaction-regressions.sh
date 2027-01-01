#!/bin/bash
# Device-free Linux regression suite; real KMS and libinput run in separate VMs.
# Every C test links the base library (tools/base-library.sh), built here once
# and exported to the test scripts (LOCACHY_BASE_LIB). Every step runs: a
# failed one prints a FAIL line and the suite goes on; the last line is PASS
# only when no step failed.
#
# usage: test-interaction-regressions.sh [--jobs N] NEW_OUTPUT_DIRECTORY
# At most N steps run at once (default: the CPUs nproc counts): the two base
# libraries; then every other build; then the run and check steps; then the
# steps marked SERIAL (a shared fixed resource), one at a time and never while
# another pass runs one. --jobs 1 runs every step alone, in the order written
# here. A step has its own TMPDIR, no standard input and its own log
# (OUT/step-logs), printed whole when it ends and followed by its result line
# with its wall time; the 15 slowest steps are listed at the end. A step that
# fails while others run runs again alone (a build at once, before the steps
# that need it; the others at the end): passing alone, it is still a FAIL,
# marked as interference (a defect to fix).
set -uo pipefail
# No step writes Python bytecode into the source tree (python3 -I ignores this; such a step must pass -B).
export PYTHONDONTWRITEBYTECODE=1
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
usage='usage: test-interaction-regressions.sh [--jobs N] NEW_OUTPUT_DIRECTORY'
jobs=$(nproc) || exit 2
if [[ ${1-} = --jobs ]]; then
    jobs=${2-}
    shift 2 || shift
fi
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { printf '%s (N: a whole number from 1)\n' "$usage" >&2; exit 2; }
out=${1:?$usage}
[[ "$out" = /* && ! -e "$out" ]] || {
    printf '%s\n' 'Output must be a new absolute directory' >&2
    exit 2
}
# Which step ended (wait -n -p) and its wall time (EPOCHREALTIME) need bash 5.1.
((BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 1))) || {
    printf 'This runner needs bash 5.1 or newer (wait -n -p, EPOCHREALTIME); this is bash %s\n' "$BASH_VERSION" >&2
    exit 2
}
mkdir -p "$out/step-logs"
# The steps' TMPDIRs: one directory of this run's own, on the file system of
# the usual TMPDIR, its path short: tests put sockets in TMPDIR and allow it
# 60 (container-documents) to 88 bytes (/tmp/lreg.XXXXXX/123-alone is 26).
tmp_root=$(mktemp -d "${TMPDIR:-/tmp}/lreg.XXXXXX") || exit 2
# Traversable by every uid: as root, container-documents runs its programs as uid 1000 in it.
chmod 0755 "$tmp_root" || exit 2
# The serial part holds this lock, shared by every pass on this system (the
# root and user passes run at once and share /run, /tmp, the network and the
# process IDs), so that no two passes run serial steps at the same time.
# Opened read only: under fs.protected_regular another uid's file in /tmp
# cannot be opened with O_CREAT, and flock needs no write access.
serial_lock=/tmp/locachy-interaction-regressions.serial.lock
[[ -e $serial_lock ]] || : >>"$serial_lock"
exec {serial_fd}<"$serial_lock" || {
    printf 'The serial steps lock %s cannot be opened (the error above says why)\n' "$serial_lock" >&2
    exit 2
}

# The steps, in the order written: a label, a kind (build, run, check or
# skip), the binary a run step needs, and the command (words quoted by
# printf %q; a skip step's reason).
labels=() kinds=() needs=() cmds=() serial_why=() tmpbase=()
declare -A built=() # every build step's output
# add KIND LABEL NEEDS COMMAND...: one step. SERIAL, set for the call only
# (SERIAL='RESOURCE' check ...), names the shared fixed resource for which the
# step runs in the serial part. TMPBASE, likewise, is the directory its TMPDIR
# is made in (default: the runner's own, under the system's TMPDIR).
add() {
    labels+=("$2") kinds+=("$1") needs+=("$3") serial_why+=("${SERIAL-}") tmpbase+=("${TMPBASE-}")
    shift 3
    cmds+=("$(printf '%q ' "$@")")
}
# check NAME COMMAND...: the step NAME. Exit 77 is a step that cannot run here
# and has said why in its own SKIP line: a SKIP, never a PASS.
check() { add check "$1" '' "${@:2}"; }
# build NAME ARGS...: the C test "$out/NAME" from ARGS (its sources, flags and
# own libraries), linked with the base library.
build() {
    built[$out/$1]=1
    add build "build $1" '' "${cc[@]}" "${@:2}" "${link[@]}" -o "$out/$1"
}
# run NAME COMMAND...: the step NAME, when "$out/NAME" was built.
run() { add run "$1" "$out/$1" "${@:2}"; }
# skip NAME REASON: the step NAME cannot run here, for REASON.
skip() { labels+=("$1") kinds+=(skip) needs+=('') cmds+=("$2") serial_why+=('') tmpbase+=(''); }

# Running them. Per step: its log, TMPDIR, start (µs), verdict and the wall
# time (µs) of its first run.
logs=() tmps=() started=() verdicts=() times=()
failed=()                     # the steps whose first run failed, as they ended
passed_alone=()               # the steps that failed among others and passed alone (still a FAIL)
declare -A running=()         # a running step's process -> the step
declare -A existed=()         # "STEP/PATH": an argument under OUT that was there before STEP ran
now() { printf -v "$1" '%s' "${EPOCHREALTIME//[!0-9]/}"; }
seconds() { printf -v "$1" '%d.%d s' $(($2 / 1000000)) $(($2 / 100000 % 10)); } # VAR MICROSECONDS
# start STEP [alone]: STEP in the background, with its own TMPDIR and log and no
# standard input. One that hangs ends after step_limit seconds (exit 124), several
# times what the longest step takes.
step_limit=1800
start() {
    local i=$1 tag=${2:+-$2} log tmp p
    local -a words
    printf -v log '%s/step-logs/%03d-%s%s.log' "$out" "$i" "${labels[i]//[^A-Za-z0-9._-]/-}" "$tag"
    tmp=${tmpbase[i]:-$tmp_root}/$i$tag
    mkdir "$tmp" || { printf 'FAIL runner: no TMPDIR for %s\n' "${labels[i]}"; exit 2; }
    eval "words=(${cmds[i]})"
    if [[ -z $tag ]]; then
        for p in "${words[@]}"; do
            [[ $p != "$out"/* || ! -e $p ]] || existed[$i/$p]=1
        done
    fi
    logs[i]=$log tmps[i]=$tmp
    now 'started[i]'
    (
        exec {serial_fd}<&- # the serial lock stays the runner's
        export TMPDIR=$tmp
        # A step that is a function here only compiles: timeout(1) runs programs.
        [[ $(type -t -- "${words[0]}") = function ]] || words=(timeout -k 30 "$step_limit" "${words[@]}")
        "${words[@]}"
        # Never ended by the step's signal itself (timeout raises it again): the
        # shell counts such a process as told about, and wait -n misses it.
        exit $?
    ) </dev/null >"$log" 2>&1 &
    running[$!]=$i
}
# finish STEP STATUS [alone]: print STEP's log whole, then its result line.
# Judged by its lines too: exit 0 with a FAIL line in its output is a FAIL.
finish() {
    local i=$1 status=$2 alone=${3-} end us secs verdict reason counts ran skipped
    now end
    us=$((end - started[i]))
    seconds secs "$us"
    cat -- "${logs[i]}"
    [[ ! -s ${logs[i]} || -z $(tail -c 1 -- "${logs[i]}") ]] || echo
    if ((status == 0)) && grep -q '^FAIL' -- "${logs[i]}"; then
        verdict=FAIL reason="exit 0, but its output above has FAIL lines; $secs"
    elif ((status == 0)); then
        verdict=PASS reason=$secs
        # Python unittest exits 0 when it skipped cases: its summaries ("Ran N tests",
        # "OK (skipped=K)") say how many ran, so the label states what was checked.
        counts=$(awk '/^Ran [0-9]+ tests? in /{n += $2}
            /^OK \(.*skipped=[0-9]+/{match($0, /skipped=[0-9]+/); k += substr($0, RSTART + 8, RLENGTH - 8)}
            END{print n + 0, k + 0}' "${logs[i]}")
        ran=${counts% *} skipped=${counts#* }
        # All skipped is a SKIP only when the step printed no PASS line of its own (winmaint runs suites too).
        if ((ran > 0 && skipped == ran)) && ! grep -q '^PASS' -- "${logs[i]}"; then
            verdict=SKIP reason="all $ran unittest cases skipped; $secs"
        elif ((skipped > 0)); then
            reason="$skipped of $ran skipped; $secs"
        fi
    elif ((status == 77)); then
        verdict=SKIP reason="exit 77: it cannot run here; its SKIP line above says why; $secs"
    else
        verdict=FAIL reason="exit $status; $secs"
    fi
    if [[ -n $alone ]]; then
        if [[ $verdict = PASS ]]; then
            passed_alone[i]=1
            reason="passes alone: fails only when run in parallel (interference); $secs"
        else
            reason="alone too: $reason"
        fi
        verdict=FAIL
    else
        verdicts[i]=$verdict times[i]=$us
        [[ $verdict != FAIL ]] || failed+=("$i")
    fi
    printf '%s %s (%s)\n' "$verdict" "${labels[i]}" "$reason"
    if [[ $verdict = FAIL ]]; then
        printf '    its TMPDIR is kept: %s\n' "${tmps[i]}"
    else
        rm -rf -- "${tmps[i]}" ||
            printf 'NOTE %s: its TMPDIR %s could not be removed (the rm errors above say why)\n' "${labels[i]}" "${tmps[i]}"
    fi
}
# run_steps LIMIT STEP...: the steps in the order given, at most LIMIT at once.
# A run step whose binary was not built, and a skip step, print their SKIP line
# without running (0.0 s).
run_steps() {
    local limit=$1 i pid status
    for i in "${@:2}"; do
        if [[ ${kinds[i]} = skip ]]; then
            printf 'SKIP %s: %s (not run; 0.0 s)\n' "${labels[i]}" "${cmds[i]}"
            verdicts[i]=SKIP
            continue
        elif [[ -n ${needs[i]} && ! -x ${needs[i]} ]]; then
            printf 'SKIP %s: not built (see FAIL build %s; 0.0 s)\n' "${labels[i]}" "${labels[i]}"
            verdicts[i]=SKIP
            continue
        fi
        while ((${#running[@]} >= limit)); do reap; done
        if [[ -n ${serial_why[i]} ]]; then
            # Alone in this pass, and no other pass in a serial step meanwhile.
            while ((${#running[@]})); do reap; done
            lock_serial
            start "$i"
            reap
            flock -u "$serial_fd"
        else
            start "$i"
        fi
    done
    while ((${#running[@]})); do reap; done
}
# lock_serial: this pass's turn for a serial step (see serial_lock).
lock_serial() {
    flock -n "$serial_fd" && return
    printf 'Waiting for another pass to end its serial step (%s)\n' "$serial_lock"
    flock "$serial_fd" || { printf 'FAIL runner: flock on %s failed (the error above says why)\n' "$serial_lock"; exit 2; }
}
# reap [alone]: wait for a running step to end; finish it. A process the
# shell also waits for that is not a step (a process substitution) is passed over.
reap() {
    local pid status
    while :; do
        wait -n -p pid # unset when there is none
        status=$?
        [[ -z ${pid-} || -z ${running[$pid]-} ]] || break
        [[ -n ${pid-} ]] || { printf 'FAIL runner: no step left to wait for (wait status %s)\n' "$status"; exit 2; }
    done
    local i=${running[$pid]}
    unset "running[$pid]"
    finish "$i" "$status" "${1-}"
}
# aside STEP: before STEP runs again alone, what its first run made among its
# arguments under OUT (not a build's output, nor a directory holding one) is
# renamed PATH.parallel, so that the second run starts as the first did.
aside() {
    local i=$1 p b keep
    local -a words
    eval "words=(${cmds[i]})"
    for p in "${words[@]}"; do
        [[ $p = "$out"/* && -e $p && -z ${existed[$i/$p]-} ]] || continue
        keep=
        for b in "${!built[@]}"; do [[ $b != "$p" && $b != "$p"/* ]] || keep=1; done
        [[ -n $keep ]] || mv -T -- "$p" "$p.parallel" ||
            printf 'NOTE %s: %s could not be renamed for its second run (the mv error above says why)\n' "${labels[i]}" "$p"
    done
}
# alone STEP...: each step again, by itself, in the order written: steps whose
# first run failed while other steps ran.
alone() {
    local i
    local -a list=()
    (($#)) || return 0
    mapfile -t list < <(printf '%s\n' "$@" | sort -n)
    for i in "${list[@]}"; do
        aside "$i"
        start "$i" alone
        reap alone
    done
}
# Interrupted: every running step's process tree ends too.
tree() { # PID: the process and its descendants
    local c
    printf '%s\n' "$1"
    for c in $(pgrep -P "$1"); do tree "$c"; done
}
stop() { # SIGNAL STATUS
    local pid
    local -a pids=()
    trap '' INT TERM HUP
    for pid in "${!running[@]}"; do mapfile -t -O "${#pids[@]}" pids < <(tree "$pid"); done
    ((${#pids[@]} == 0)) || kill -TERM "${pids[@]}" 2>/dev/null # some have ended meanwhile
    printf 'FAIL device-free interaction regressions: interrupted by SIG%s\n' "$1"
    exit "$2"
}
trap 'stop INT 130' INT
trap 'stop TERM 143' TERM
trap 'stop HUP 129' HUP
pkg() { # FLAGS PACKAGE...: pkg-config's words, one per line (read into arrays)
    pkg-config "$@" | tr ' ' '\n' | sed '/^$/d'
}

# shellcheck source=base-library.sh
. "$src/tools/base-library.sh"
base_features all
lib=$out/base-lib
add build "build base library" '' base_build "$lib" gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE \
    -I"$src/base/include" -I"$src/base"
# Its musl build, for the static test binaries (process 1, app-init, xdg-open), as make.sh builds it.
add build "build base library (musl)" '' base_musl_for_tests "$out/base-musl"
# Both before any other step: every C test and test script links them.
now suite_start
run_steps "$jobs" 0 1
((jobs == 1)) || alone "${failed[@]}"
# A library that failed beside the other and built alone is used (its step stays a FAIL).
[[ ${verdicts[0]} != PASS && -z ${passed_alone[0]-} ]] || export LOCACHY_BASE_LIB=$lib
[[ ${verdicts[1]} != PASS && -z ${passed_alone[1]-} ]] || export LOCACHY_BASE_MUSL_LIB=$out/base-musl
read -ra base_libs <<<"$BASE_LIBS"
read -ra ime_libs <<<"$IME_LIBS"
# The library's CONFIG_*, for tests that include a base file it also has.
read -ra base_cflags <<<"$BASE_CFLAGS"
cc=(gcc -O2 -g -flto=auto -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections
    -I"$src/base/include" -I"$src/base" -I"$lib/proto")
link=(-Wl,--gc-sections -Wl,--as-needed "$lib/liblocachy.a" "${ime_libs[@]}" "${base_libs[@]}")
mapfile -t json_cflags < <(pkg --cflags json-c)
mapfile -t json_libs < <(pkg --libs json-c)
mapfile -t gio_cflags < <(pkg --cflags gio-2.0)
mapfile -t gio_libs < <(pkg --libs gio-2.0)
mapfile -t crypto_cflags < <(pkg --cflags libcrypto)
mapfile -t crypto_libs < <(pkg --libs libcrypto)

# home reads its fixture rc.conf: base/rc.c with that path, ahead of the library.
build home -DRC_CONF="\"$out/home-fixtures/rc.conf\"" "$src/base/rc.c" "$src/tools/test-home.c"
run home "$out/home" "$out/home-fixtures"
build settings "${json_cflags[@]}" "$src/tools/test-settings-monitors.c" "${json_libs[@]}"
run settings "$out/settings" "$out/settings-fixtures"
build theme -DRC_CONF="\"$out/theme-rc.conf\"" "$src/base/rc.c" "$src/tools/test-theme.c"
run theme "$out/theme"
for test in settings-close settings-optional settings-storage; do
    build "$test" "${json_cflags[@]}" "$src/tools/test-$test.c" "${json_libs[@]}"
    run "$test" "$out/$test"
done
build settings-features "${json_cflags[@]}" "$src/tools/test-settings-features.c" "${json_libs[@]}"
run settings-features "$out/settings-features"
build settings-save -DRC_CONF="\"$out/settings-save-rc.conf\"" "${json_cflags[@]}" "$src/base/rc.c" \
    "$src/tools/test-settings-save.c" "${json_libs[@]}"
run settings-save "$out/settings-save" "$out/settings-save-rc.conf"
# open.c: a managed VM's windows by QEMU's title, plain containers' by app id (fixture configuration, rootless).
build open-vm -DCONFIG_GIO "${gio_cflags[@]}" -DFIXTURE_CONF="\"$out/open-vm-containers\"" "$src/tools/test-open-vm.c"
run open-vm "$out/open-vm"
build term-close "$src/tools/test-term-close.c"
run term-close timeout 30 "$out/term-close" "$out/term-close-fixtures"
build monitor-layout "$src/tools/test-monitor-layout.c"
run monitor-layout "$out/monitor-layout"
build packages "$src/tools/test-packages.c"
run packages timeout 180 "$out/packages" "$out/packages-fixtures"
build firmware "$src/tools/test-firmware.c"
run firmware timeout 60 "$out/firmware" "$out/firmware-fixtures"
if pkg-config --exists libpipewire-0.3; then
    build mixer "${base_cflags[@]}" "$src/tools/test-mixer.c"
    run mixer timeout 60 "$out/mixer" "$out/mixer-fixtures"
else
    skip mixer 'libpipewire-0.3 is not installed'
fi
build installer "${json_cflags[@]}" "$src/tools/test-installer.c" "${json_libs[@]}"
run installer timeout 60 "$out/installer" "$out/installer-fixtures"
build rescue "${json_cflags[@]}" "$src/tools/test-rescue.c" "${json_libs[@]}"
# -k: rescue's SIGTERM handler only sets a flag its loop reads, so a hang would outlive the deadline.
run rescue timeout -k 10 90 "$out/rescue" "$out/rescue-fixtures"
mapfile -t xkb_flags < <(pkg --cflags --libs xkbcommon)
build keytable "$src/progs/keytable.c" "${xkb_flags[@]}"
# keys.c's names both ways: from the key table, and (the library's CONFIG_*) through xkbcommon.
build keytable-test "$src/tools/test-keytable.c"
run keytable-test env LC_ALL=C.UTF-8 "$out/keytable-test" "$out/keytable" "$out/keytable-fixtures"
build keytable-test-xkb "${base_cflags[@]}" "$src/tools/test-keytable.c"
run keytable-test-xkb env LC_ALL=C.UTF-8 "$out/keytable-test-xkb" "$out/keytable" "$out/keytable-xkb-fixtures"
SERIAL='SIGTERM to process IDs read back from fixture cgroup.procs files (a reused ID is any step'"'"'s)' \
    check app-registry "$src/tools/test-app-registry.sh" "$out/app-registry"
# The input method's keys per mode (English, Chinese, direct, a window) with a double of Rime's session.
build ime-keys -DCONFIG_IME -I"$src/tools/rime-double" "$src/tools/test-ime-keys.c"
run ime-keys "$out/ime-keys"
for test in key-actions keys-name keyboard-devices term-clipboard screen-mirror modules-event monitor-modes lock-layout panel-hits bar-tablet tablet-input-match osk gamepad periph-proto; do
    build "$test" "$src/tools/test-$test.c"
    run "$test" "$out/$test"
done
# modload: modprobe.d precedence/options/blacklist, /proc/cmdline blacklist, softdep pre/post, modules-load.d.
build modload "$src/tools/test-modload.c"
run modload "$out/modload" "$out/modload-fixtures"
build modload-san -fsanitize=address,undefined "$src/tools/test-modload.c"
run modload-san "$out/modload-san" "$out/modload-san-fixtures"
# DRM card selection and pure-sysfs enumeration (never wakes discrete GPUs).
build drm-card "$src/tools/test-drm-card.c"
run drm-card "$out/drm-card"
build gpu-routing -DRC_CONF="\"$out/gpu-routing-rc.conf\"" "${base_cflags[@]}" "$src/base/rc.c" "$src/tools/test-gpu-routing.c"
run gpu-routing "$out/gpu-routing"
# Quit and the clipboard come from key_action in every program, never from raw key values.
# seat's fallback labwc configuration: Super+Esc stays a home key without the generated one.
build labwc-fallback "$src/tools/test-labwc-fallback.c"
mkdir -p "$out/labwc-fallback-fixtures"
run labwc-fallback "$out/labwc-fallback" "$out/labwc-fallback-fixtures"
check key-literals python3 -I "$src/tools/test-key-literals.py" "$src"
build tor-browser "$src/tools/test-tor-browser.c"
run tor-browser "$out/tor-browser"
# The duress password's user side (locachy-duress) and the TPM 1.2 token of cryptsetup.
build duress-user "$src/tools/test-duress-user.c"
run duress-user "$out/duress-user"
check duress sh "$src/tools/test-duress.sh" "$out/duress"
if pkg-config --exists libcryptsetup json-c openssl; then
    mapfile -t token_cflags < <(pkg --cflags libcryptsetup json-c openssl)
    mapfile -t token_libs < <(pkg --libs libcryptsetup json-c openssl)
    build token-tpm12 "${token_cflags[@]}" "$src/tools/test-token-tpm12.c" "${token_libs[@]}"
    run token-tpm12 "$out/token-tpm12" "$out/token-tpm12-fixtures"
else
    skip token-tpm12 'libcryptsetup, json-c and openssl are not all installed'
fi
# keyboard-locks: one Caps/Num Lock across process 1, a direct program and the shared display.
# input-hotplug and keyboard-locks include pointer.c: they are compiled with the library's CONFIG_*.
build pointer "$src/tools/test-pointer.c"
run pointer "$out/pointer"
for test in input-hotplug keyboard-locks; do
    build "$test" "${base_cflags[@]}" "$src/tools/test-$test.c"
    run "$test" "$out/$test"
done
# backlight: base/backlight.c over a fixture sysfs.
for test in rtc-alarm status-battery backlight; do
    build "$test" "$src/tools/test-$test.c"
    run "$test" "$out/$test" "$out/$test-fixtures"
done
# status-events: the bar's fields follow BlueZ (a stand-in on a private bus) and power_supply uevents at once.
# Its own user and network namespaces: the uevent it sends reaches no other step's listener (battery-history).
if pkg-config --exists libnm; then
    mapfile -t nm_cflags < <(pkg --cflags libnm)
    mapfile -t nm_libs < <(pkg --libs libnm)
    build status-events -DCONFIG_NETWORKMANAGER -DRC_CONF="\"$out/status-events-rc.conf\"" \
        -DBLUETOOTHD="\"$out/status-events-bluetoothd\"" -DSTATUS_TEST_RUN="\"$out/status-events-run\"" "${nm_cflags[@]}" "$src/tools/test-status-events.c" "${nm_libs[@]}"
    run status-events timeout 60 unshare --map-root-user --net dbus-run-session -- "$out/status-events" \
        "$out/status-events-fixtures"
else
    skip status-events 'libnm is not installed'
fi
# Process 1 with an rc.conf of its own: base/rc.c with a path in the test's directory, ahead of the library.
# init-shutdown: a power off waiting for a system job; the built poweroff CLI (also as reboot) in user and PID
# namespaces, found in $out.
# init-services: process 1's rc.conf reload (SIGHUP), its growth, restarts and a failed reload.
build poweroff "$src/progs/poweroff.c"
ln -sfn poweroff "$out/reboot"
for test in suspend-hibernate init-lid init-shutdown init-services; do
    build "$test" -DRC_CONF="\"$out/$test-fixtures/rc.conf\"" "$src/base/rc.c" "$src/tools/test-$test.c"
    why= extra=()
    # init-services: pgrep -x -f 'sleep 102' over the shared process IDs (another pass's copy matches); sethostname as root.
    [[ $test != init-services ]] || why="pgrep 'sleep 102' over all process IDs; sethostname as root"
    [[ $test != init-shutdown ]] || extra=("$out")
    SERIAL=$why run "$test" "$out/$test" "$out/$test-fixtures" "${extra[@]}"
done
# Adaptive charging and battery handoff: the controller, the TFLite engine, and the handoff and adaptive suites
# (normal + ASan/UBSan); the TFLite run needs LOCACHY_BATTERY_ARTIFACTS (the ChromiumOS model and preprocessor).
build battery-controller -I"$src/progs" "$src/tools/test-battery-controller.c" "$src/progs/battery-controller.c"
run battery-controller "$out/battery-controller"
build battery-controller-san -fsanitize=address,undefined -I"$src/progs" "$src/tools/test-battery-controller.c" \
    "$src/progs/battery-controller.c"
run battery-controller-san "$out/battery-controller-san"
build battery-tflite -I"$src/progs" "$src/tools/test-battery-tflite.c" "$src/progs/battery-tflite.c"
build battery-tflite-san -fsanitize=address,undefined -I"$src/progs" "$src/tools/test-battery-tflite.c" \
    "$src/progs/battery-tflite.c"
if [[ -n "${LOCACHY_BATTERY_ARTIFACTS:-}" ]]; then
    run battery-tflite "$out/battery-tflite" "$LOCACHY_BATTERY_ARTIFACTS"
    run battery-tflite-san "$out/battery-tflite-san" "$LOCACHY_BATTERY_ARTIFACTS"
else
    skip battery-tflite 'LOCACHY_BATTERY_ARTIFACTS unset (compiled normal + ASan/UBSan)'
fi
battery=("$src/progs/battery-controller.c" "$src/progs/battery-tflite.c")
build battery-handoff "${crypto_cflags[@]}" -I"$src/progs" "$src/tools/test-battery-handoff.c" "${battery[@]}" \
    "${crypto_libs[@]}"
run battery-handoff "$out/battery-handoff" "$out/battery-handoff-fixtures"
build battery-handoff-san -fsanitize=address,undefined "${crypto_cflags[@]}" -I"$src/progs" \
    "$src/tools/test-battery-handoff.c" "${battery[@]}" "${crypto_libs[@]}"
run battery-handoff-san "$out/battery-handoff-san" "$out/battery-handoff-san-fixtures"
build battery-adaptive "${crypto_cflags[@]}" -I"$src/progs" "$src/tools/test-battery-adaptive.c" "${battery[@]}" \
    "${crypto_libs[@]}"
run battery-adaptive "$out/battery-adaptive"
build battery-adaptive-san -fsanitize=address,undefined "${crypto_cflags[@]}" -I"$src/progs" \
    "$src/tools/test-battery-adaptive.c" "${battery[@]}" "${crypto_libs[@]}"
run battery-adaptive-san "$out/battery-adaptive-san"
check battery-model python3 -I "$src/tools/test-battery-model.py" "$out/battery-model"
# The battery history around a suspend: the real program and its system-sleep hook.
mkdir -p "$out/battery-sleep"
built[$out/battery-sleep/battery-history]=1
add build "build battery-sleep" '' "${cc[@]}" "${crypto_cflags[@]}" "$src/progs/battery-history.c" "${battery[@]}" \
    "${link[@]}" "${crypto_libs[@]}" -o "$out/battery-sleep/battery-history"
add run battery-sleep "$out/battery-sleep/battery-history" python3 -I "$src/tools/test-battery-sleep-hook.py" \
    "$out/battery-sleep/battery-history" "$out/battery-sleep"
build init-screen "$src/tools/test-init-screen.c"
# frame.cgroup models the short production cgroup path, not a long result path.
run init-screen bash -c 'cd "$1" && ./init-screen init-fixtures' init-screen "$out"
build init-power "$src/tools/test-init-power.c"
run init-power bash -c 'mkdir -p "$2" && exec "$1" "$2"' init-power "$out/init-power" "$out/init-power-fixtures"
build init-boot-failed "$src/tools/test-init-boot-failed.c"
run init-boot-failed "$out/init-boot-failed" "$out/init-boot-failed-fixtures"
build init-lock "$src/tools/test-init-lock.c"
# Process 1's lock screen: start()'s cgroups on a tmpfs over /sys/fs/cgroup, in user and mount namespaces.
run init-lock bash -c 'cd "$1" && unshare --user --map-root-user --mount --propagation private \
    sh -c "mount -t tmpfs tmpfs /sys/fs/cgroup && exec ./init-lock"' init-lock "$out"
# Process 1's resume of a frozen container: always locachy-app resume (which continues a paused VM).
build init-apps -I"$src/init" -DFX="\"$out/init-apps-fixtures\"" "$src/tools/test-init-apps.c"
run init-apps "$out/init-apps"
# Process 1 replacing itself: the sealed re-exec record, the update state file and blockers.
build init-reexec -DAPP_CONF="\"$out/init-reexec-fixtures/no-containers\"" "$src/tools/test-init-reexec.c" "$src/init/apps.c"
run init-reexec "$out/init-reexec" "$out/init-reexec-fixtures"
build compute-activity "$src/tools/test-compute-activity.c"
run compute-activity "$out/compute-activity" "$out/compute-activity-fixtures"
# Which running programs use replaced files (a fake /proc; the fixture is not on tmpfs).
build stale "$src/tools/test-stale.c"
run stale "$out/stale" "$out/stale-fixtures"
# The bar's keyboard and host notifications (the real bar server on a private
# session bus); the Wayland protocols' code is in the base library.
mapfile -t bar_libs < <(pkg --libs gio-2.0 xkbcommon wayland-client wayland-cursor)
# The bar never reads this host's rc.conf: base/rc.c with a fixture path, ahead of the library.
: >"$out/bar-keyboard-rc.conf"
build bar-keyboard -DRC_CONF="\"$out/bar-keyboard-rc.conf\"" -DWIDTH_CONFIG_FIXTURE -DCONFIG_GIO "${gio_cflags[@]}" \
    "$src/base/rc.c" "$src/tools/test-bar-keyboard.c" "${bar_libs[@]}"
run bar-keyboard "$out/bar-keyboard"
build bar-osk -DCONFIG_GIO "${gio_cflags[@]}" "$src/tools/test-bar-osk.c" "${bar_libs[@]}"
run bar-osk "$out/bar-osk"
build control-center "$src/tools/test-control-center.c"
run control-center "$out/control-center"
check bar-corner bash "$src/tools/test-bar-corner.sh" "$out/bar-corner"
build host-notify -DCONFIG_GIO "${gio_cflags[@]}" "$src/tools/test-host-notify.c" "${bar_libs[@]}"
run host-notify timeout 30 dbus-run-session -- "$out/host-notify"
build power-dbus-bridge -DCONFIG_GIO "${gio_cflags[@]}" "$src/progs/power-dbus.c" "${gio_libs[@]}"
build power-dbus -DCONFIG_GIO "${gio_cflags[@]}" "$src/tools/test-power-dbus.c" "${gio_libs[@]}"
run power-dbus timeout 30 "$out/power-dbus" "$out/power-dbus-bridge"
if pkg-config --exists json-c openssl; then
    mapfile -t ssl_cflags < <(pkg --cflags openssl)
    mapfile -t ssl_libs < <(pkg --libs openssl)
    periph_cflags=("${json_cflags[@]}" "${ssl_cflags[@]}")
    periph_libs=("${json_libs[@]}" "${ssl_libs[@]}")
    if pkg-config --exists libpipewire-0.3; then
        mapfile -t pw_cflags < <(pkg --cflags libpipewire-0.3)
        mapfile -t pw_libs < <(pkg --libs libpipewire-0.3)
        periph_cflags+=(-DCONFIG_PERIPH_PIPEWIRE "${pw_cflags[@]}")
        periph_libs+=("${pw_libs[@]}")
    fi
    if pkg-config --exists libavcodec libavutil libswscale; then
        mapfile -t ff_cflags < <(pkg --cflags libavcodec libavutil libswscale)
        mapfile -t ff_libs < <(pkg --libs libavcodec libavutil libswscale)
        periph_cflags+=(-DCONFIG_PERIPH_FFMPEG "${ff_cflags[@]}")
        periph_libs+=("${ff_libs[@]}")
    fi
    build periphd-bin "${periph_cflags[@]}" "$src/progs/periphd.c" "$src/progs/periph-hid.c" \
        "$src/progs/periph-cam.c" "${periph_libs[@]}"
    build periphd "${json_cflags[@]}" "${ssl_cflags[@]}" "$src/tools/test-periphd.c" "${json_libs[@]}" "${ssl_libs[@]}"
    run periphd timeout 30 "$out/periphd" "$out/periphd-bin"
else
    skip periphd 'json-c and openssl are not both installed'
fi
build drives-state "$src/tools/test-drives-state.c" -lblkid
run drives-state "$out/drives-state" "$out/drives-fixtures"
build drives-eject -fsanitize=address,undefined "$src/tools/test-drives-eject.c" -lblkid
run drives-eject "$out/drives-eject" "$out/drives-eject-fixtures" "$src/link/locachy-storage"
for test in gestures libinput audio-packages audio-client audio-isolation face-camera kernel-choice \
            boot-kernel update-boot root-boot-unit install installer-profile installer-state apps-catalog host-app-build declare-packages efi init-unlock init-storage libpaper libva-intel-driver rclone \
            local-packages local-build repos stack-merge firmware pkg-sync libinput-tools upstream gate-errors vm target-root build-matrix; do
    # firmware (python): the C test above is the step firmware.
    check "${test/#firmware/firmware (python)}" python3 -B "$src/tools/test-$test.py" "$out"
done
for test in last-release xwayland tpm jobs-routing rescue-dispatch rescue-storage rescue-link prepared-builder gaming-session runtime-hook ime-deploy board-kernel medium-boards; do # no scratch directory
    # prepared-builder: locachy-build refuses regression inputs below a group- or world-writable
    # directory (/tmp among them), so without XDG_RUNTIME_DIR its scratch (TMPDIR) is under OUT.
    base=
    [[ $test != prepared-builder ]] || { base=$out/private-tmp; mkdir -p "$base"; }
    TMPBASE=$base check "$test" python3 -B "$src/tools/test-$test.py"
done
check timezone bash "$src/tools/test-timezone-client.sh" "$out/timezone"
check machine-hwdb bash "$src/tools/test-machine-hwdb.sh" "$out/machine-hwdb"
check monitor-profiles bash "$src/tools/test-monitor-profiles.sh" "$out/monitor-profiles"
build orientation -DRC_CONF="\"$out/orientation-fixtures/etc/rc.conf\"" "$src/base/rc.c" "$src/tools/test-orientation.c"
run orientation "$out/orientation" "$out/orientation-fixtures"
build tablet-state -DRC_CONF="\"$out/tablet-state-fixtures/rc.conf\"" "$src/base/rc.c" "$src/tools/test-tablet-state.c"
run tablet-state "$out/tablet-state" "$out/tablet-state-fixtures"
# The screens' arrangement end to end: settings' saved file -> labwc-control -> a private headless
# labwc's actual output state (places, scales, turns), in private mount and PID namespaces.
check screens env LOCACHY_SCREENS_TEST_OUT="$out/screens" bash "$src/tools/test-screens.sh"
check xwayland-scale bash "$src/tools/test-xwayland-scale.sh" "$out/xwayland-scale" "${LOCACHY_TEST_LABWC:-/usr/bin/labwc}"
check files sh "$src/tools/test-files.sh" "$out/files"
check fonts sh "$src/tools/test-fonts.sh" "$out/fonts" # fontconfig's fonts in fixture configurations
check app-init sh "$src/tools/test-app-init.sh" "$out/app-init"
check build-pool sh "$src/tools/test-build-pool.sh" "$out/build-pool"
# Process 1's application start, stop and cleanup generations: real processes and fixture cgroups.
SERIAL='SIGKILL to every process ID in its event log, reaped ones too (a reused ID is any step'"'"'s)' \
    check apps-lifecycle sh "$src/tools/test-apps-lifecycle.sh" "$out/apps-lifecycle"
check seat-release sh "$src/tools/test-seat-release.sh" "$out/seat-release"
build seat-master "$src/tools/test-seat-master.c"
run seat-master "$out/seat-master"
check window-routing bash "$src/tools/test-window-routing.sh" "$out/window-routing"
SERIAL='broadwayd :17, TCP port 8097 in the shared network (where the GTK portal is installed)' \
    check container-documents sh "$src/tools/test-container-documents.sh" "$out/container-documents"
check docs sh "$src/tools/test-docs.sh" "$out/docs" # the document service: user namespaces, a stand-in portal
check jobs bash "$src/tools/test-jobs.sh" "$out/jobs" # the system jobs' queue: user namespaces, fixture cgroups
check docs-portal bash "$src/tools/test-docs-portal.sh" "$out/docs-portal" # the packaged document portal (FUSE) in a user namespace
check camera-nodes bash "$src/tools/test-camera-nodes.sh" "$out/camera-nodes"
# Touchpad Clicks: the real libinput through pointer.c, devices described in user and mount namespaces.
check touchpad-clicks bash "$src/tools/test-touchpad-clicks.sh" "$out/touchpad-clicks"
check app-ready bash "$src/tools/test-app-ready.sh" "$out/app-ready"
check network-handoff bash "$src/tools/test-network-handoff.sh" "$out/network-handoff" # unprivileged user and network namespaces
# The network layers' fail-closed transitions, Tor's firewall and clash-client: packets counted in user and
# network namespaces (subordinate ids give nobody, tor and mihomo's group); mihomo where installed.
check network-policy bash "$src/tools/test-network-policy.sh" "$out/network-policy"
mihomo=$(command -v mihomo || true)
SERIAL='cgroups host_scope, app_tor-browser and app_tor-only under the pass'"'"'s cgroup (part 3b; the root pass writes cgroupfs)' \
    check tor bash "$src/tools/test-tor.sh" "$mihomo" "$out/tor"
[ -z "$mihomo" ] || check clash bash "$src/tools/test-clash.sh" "$mihomo" "$out/clash"
check settings-tor bash "$src/tools/test-settings-tor.sh" "$out/settings-tor"
# The security policy job, shared configuration transactions and generated app files (no scratch directory);
# the external pacman guard and the update journal; the archive worker against its own build.
for test in security config-transactions app-generation; do
    if [[ $test = config-transactions ]]; then
        # Its workers can wait forever when one raises (its own code): a limit, so the run ends with a FAIL.
        check "$test" timeout -k 10 900 python3 -B "$src/tools/test-$test.py"
    else
        check "$test" python3 -B "$src/tools/test-$test.py"
    fi
done
for test in pacman-guard update-transaction network-wait updater-repair; do
    check "$test" python3 -B "$src/tools/test-$test.py" "$out"
done
mapfile -t archive_cflags < <(pkg --cflags libarchive libcrypto)
mapfile -t archive_libs < <(pkg --libs libarchive libcrypto)
# ARCHIVE_WORKER_TEST_HOME: their home is the scratch directory's, not the user's.
build archive-worker -DARCHIVE_WORKER_TEST_HOME "${archive_cflags[@]}" "$src/progs/archive-worker.c" "${archive_libs[@]}"
# A second worker whose 7-Zip is a stub (the password on its command line, its exit statuses).
build archive-worker-7z-stub -DARCHIVE_WORKER_TEST_HOME -DARCHIVE_7Z_TEST_PATH="\"$out/archive-worker-run/archive-7z-stub\"" "${archive_cflags[@]}" \
    "$src/progs/archive-worker.c" "${archive_libs[@]}"
if [[ "$(id -u)" = 0 ]]; then
    # archive-worker refuses root by design: assert refusal as root, then run the
    # full worker test suite under nobody in a nobody-owned scratch directory.
    run archive-worker bash -euo pipefail -c '
        out=$1 src=$2
        if "$out/archive-worker" list /dev/null >/dev/null 2>&1; then
            echo "FAIL archive-worker ran as root"; exit 1
        fi
        echo "PASS archive-worker refuses root (uid/euid 0)"
        mkdir -p "$out/archive-worker-run"
        chmod a+rx "$out" "$out/archive-worker" "$out/archive-worker-7z-stub"
        chown 65534:65534 "$out/archive-worker-run"
        exec setpriv --reuid=65534 --regid=65534 --clear-groups --no-new-privs -- \
            python3 -B "$src/tools/test-archive-worker.py" "$out/archive-worker" "$out/archive-worker-run" \
            --stub-7z "$out/archive-worker-7z-stub" "$out/archive-worker-run/archive-7z-stub"
    ' _ "$out" "$src"
else
    run archive-worker bash -euo pipefail -c '
        mkdir -p "$1/archive-worker-run"
        exec setpriv --no-new-privs -- \
            python3 -B "$2/tools/test-archive-worker.py" "$1/archive-worker" "$1/archive-worker-run" \
            --stub-7z "$1/archive-worker-7z-stub" "$1/archive-worker-run/archive-7z-stub"
    ' _ "$out" "$src"
fi
# The archive manager by its keys, over that worker (as the user, not root): the screen, the keys and the file chooser are doubles.
build archive -DARCHIVE_WORKER_TEST_PATH="\"$out/archive-worker\"" "$src/tools/test-archive.c"
# It refuses root by design (its own check: geteuid() != 0), so the root pass prints a SKIP line.
if [[ "$(id -u)" = 0 ]]; then
    skip archive 'the archive manager refuses root by design; the user pass runs it'
else
    run archive "$out/archive" "$out/archive-fixtures"
fi
# Gaming mode as a window of the shared display: the real gamescope and labwc, a stand-in for Steam (root and a GPU).
check gaming-window bash "$src/tools/test-gaming-window.sh" "$out/gaming-window"
# The extended display's receiver and pairing client (FFmpeg, IPC, a stub broker) and the direct screen's power.
check extdisplay sh "$src/tools/test-extdisplay.sh"
# The broker: the pairing code, the cable TLS profile, and the lease in user and network namespaces.
SERIAL='TLS cases on loopback TCP ports 30000+PID%20000 and up, in the shared network' \
    check extdisplay-broker sh "$src/tools/test-extdisplay-broker.sh" "$out/extdisplay-broker"
check extdisplay-discovery sh "$src/tools/test-extdisplay-discovery.sh" "$out/extdisplay-discovery"
# Its touch and tablet input: capability negotiation, the JSON formatters, the droppable rules, the raw direct queue.
check extdisplay-input sh "$src/tools/test-extdisplay-input.sh"
# The sound of a view: its messages; and, on a PipeWire and WirePlumber of its own, both ways and after kill -9.
build extdisplay-audio "${base_cflags[@]}" "$src/tools/test-extdisplay-audio.c"
run extdisplay-audio timeout 180 "$out/extdisplay-audio"
if pkg-config --exists libavcodec libavfilter libavutil libswscale libva egl glesv2 json-c; then
    mapfile -t enc_cflags < <(pkg --cflags libavcodec libavfilter libavutil libswscale libva egl glesv2)
    mapfile -t enc_libs < <(pkg --libs libavcodec libavfilter libavutil libswscale libva egl glesv2)
    build extdisplay-encode -I"$src/progs" -I"$src/tools" "${base_cflags[@]}" "${enc_cflags[@]}" "${json_cflags[@]}" \
        "$src/tools/test-extdisplay-encode.c" "$src/progs/extdisplay-decode.c" "$src/progs/extdisplay-protocol.c" \
        "${enc_libs[@]}" "${json_libs[@]}"
    run extdisplay-encode timeout 180 "$out/extdisplay-encode"
    # The sender pairs by code (Botan 3's SPAKE2+) and finds a pairing offer by DNS-SD (Avahi-core).
    if pkg-config --exists openssl botan-3 avahi-core xkbcommon wayland-client; then
        mapfile -t snd_ssl_cflags < <(pkg --cflags openssl botan-3)
        mapfile -t snd_ssl_libs < <(pkg --libs openssl botan-3)
        mapfile -t snd_wl_cflags < <(pkg --cflags avahi-core xkbcommon wayland-client)
        mapfile -t snd_wl_libs < <(pkg --libs avahi-core xkbcommon wayland-client)
        build extdisplay-sender-bin -I"$src/progs" "${base_cflags[@]}" "${enc_cflags[@]}" "${json_cflags[@]}" "${snd_ssl_cflags[@]}" "${snd_wl_cflags[@]}" \
            "$src/progs/extdisplay-sender.c" "$src/progs/extdisplay-encode.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-protocol.c" \
            "$src/progs/extdisplay-audio.c" "$src/progs/extdisplay-pair.c" "${enc_libs[@]}" "${json_libs[@]}" "${snd_ssl_libs[@]}" "${snd_wl_libs[@]}"
        build extdisplay-sender -pthread -I"$src/progs" "${json_cflags[@]}" "${snd_ssl_cflags[@]}" \
            "$src/tools/test-extdisplay-sender.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-protocol.c" \
            "$src/progs/extdisplay-pair.c" "${json_libs[@]}" "${snd_ssl_libs[@]}"
        # The same sender with the encoder and the sound of the test file, which say what they were given.
        build extdisplay-sender-doubles -DEXTDISPLAY_SENDER_DOUBLES -I"$src/progs" "${base_cflags[@]}" "${json_cflags[@]}" "${snd_ssl_cflags[@]}" "${snd_wl_cflags[@]}" \
            "$src/progs/extdisplay-sender.c" "$src/tools/test-extdisplay-sender.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-protocol.c" \
            "$src/progs/extdisplay-pair.c" "${json_libs[@]}" "${snd_ssl_libs[@]}" "${snd_wl_libs[@]}"
        run extdisplay-sender timeout 180 "$out/extdisplay-sender" "$out/extdisplay-sender-bin" "$out/extdisplay-sender-doubles"
    else
        skip extdisplay-sender 'openssl, botan-3, avahi-core, xkbcommon and wayland-client are not all installed'
    fi
else
    skip extdisplay-encode 'FFmpeg (libavcodec, libavfilter, libavutil, libswscale), libva, libglvnd and json-c are not all installed'
    skip extdisplay-sender 'FFmpeg (libavcodec, libavfilter, libavutil, libswscale), libva, libglvnd and json-c are not all installed'
fi
# The compositor's pictures as the overlays and the sender take them: from memory and from the GPU (labwc, headless).
check wl-capture bash "$src/tools/test-wl-capture.sh" "$out/wl-capture"
# The overview and the edges and corners where screens meet, in labwc-locachy: real windows, pointer and bar
# (test-snapping.sh without an option, a quarter of an hour of window tiles, is run by hand).
if [[ "$(id -u)" = 0 ]] && grep -qs locachy_window_owner_v1 "$(command -v "${LOCACHY_TEST_LABWC:-labwc}")"; then
    check overview bash "$src/tools/test-overview.sh" "$out/overview"
    check corner-edge bash "$src/tools/test-snapping.sh" "$out/corner-edge" --corner
    check inner-edge bash "$src/tools/test-snapping.sh" "$out/inner-edge" --inner-edge
else
    for test in overview corner-edge inner-edge; do skip "$test" 'needs root and labwc-locachy (LOCACHY_TEST_LABWC)'; done
fi
SERIAL='the compute service cgroup /sys/fs/cgroup/locachy-compute/service (root pass; compute uses it too)' \
    check peers bash "$src/tools/test-peers.sh" "$out/peers"
SERIAL='the compute service cgroup /sys/fs/cgroup/locachy-compute/service (root pass; peers uses it too)' \
    check compute bash "$src/tools/test-compute.sh" "$out/compute"
check storage sh "$src/tools/test-storage.sh" "$out/storage" # volumes and in-place compute store mounts (rootless)
check sshd-config python3 -B "$src/tools/test-sshd-config.py" "$out/sshd-config"
check winmaint bash "$src/tools/test-winmaint.sh"
check gpu-hardware bash "$src/tools/test-gpu-hardware.sh" "$out/gpu-hardware"
check gpu-graphics python3 -B "$src/tools/test-gpu-graphics.py"
check screen-power sh "$src/tools/test-screen-power.sh" "$out/screen-power"
# Global search (tools/SEARCH.md): the index (SQLite/FTS5), the search UI over a mock daemon, and the
# sandboxed document text extractor.
if pkg-config --exists sqlite3; then
    mapfile -t sqlite_cflags < <(pkg --cflags sqlite3)
    mapfile -t sqlite_libs < <(pkg --libs sqlite3)
    build search-index -I"$src/progs" "${sqlite_cflags[@]}" "$src/tools/test-search-index.c" "$src/progs/search-index.c" \
        "${sqlite_libs[@]}"
    run search-index "$out/search-index"
else
    skip search-index 'sqlite3 is not installed'
fi
build search-ui -DRC_CONF="\"$out/search-ui-fixtures/rc.conf\"" "$src/base/rc.c" "$src/tools/test-search-ui.c"
run search-ui timeout 60 "$out/search-ui" "$out/search-ui-fixtures"
check docscan sh "$src/tools/test-docscan.sh"
# control.c's pointer requests, the screen's blits (FreeType), the lock's duress path and libinput hotplug.
build pointer-control "$src/tools/test-pointer-control.c"
run pointer-control "$out/pointer-control"
build screen-blit "${base_cflags[@]}" "$src/tools/test-screen-blit.c"
run screen-blit "$out/screen-blit"
build lock -DAUTH_TEST -DRC_CONF="\"$out/lock-rc.conf\"" "$src/base/rc.c" "$src/tools/test-lock.c" \
    "$src/progs/auth.c" "$src/progs/duress-shadow.c" -lpam -lcrypt
SERIAL='kill(-PGID) by process IDs read back from its scripts'"'"' files (a reused ID is any step'"'"'s)' \
    run lock "$out/lock" "$out/lock-scratch"
mapfile -t libinput_cflags < <(pkg --cflags libinput)
build input-libinput-hotplug "${libinput_cflags[@]}" "$src/tools/test-input-libinput-hotplug.c"
run input-libinput-hotplug "$out/input-libinput-hotplug"
# The base library's shared helpers (text, names, Unicode, transactions, events, line editor).
build base-helpers "${base_cflags[@]}" -Wl,--wrap=renameat2 -Wl,--wrap=linkat "$src/tools/test-base-helpers.c"
run base-helpers "$out/base-helpers" "$out/base-helpers-fixtures"
# The clipboard service's socket protocol, and the window data device (its live part only where labwc,
# foot and user namespaces are; SKIP lines say what is missing).
check clipboard-ipc bash "$src/tools/test-clipboard-ipc.sh" "$out/clipboard-ipc"
SERIAL='/tmp/locachy-dragged.txt and /tmp/locachy-dropped.1 (PID 1 of its namespace) in the shared /tmp' \
    check wayland-data bash "$src/tools/test-wayland-data.sh" "$out/wayland-data"
# The window backend for framebuffer programs: its input/cursor/SHM units, then a real window under labwc.
check window-backend bash "$src/tools/test-window-backend.sh" "$out/window-backend"
# The terminal backend (Kitty, Sixel, cell grid) over a PTY; given build-check.sh's candidates
# (LOCACHY_CANDIDATES, an output directory of tools/build-check.sh), also the real programs.
check tty-backend bash "$src/tools/test-tty-backend.sh" ${LOCACHY_CANDIDATES:+"$LOCACHY_CANDIDATES"}
# The interface's translation (gettext over a scratch catalog and locale) and every po/ catalog.
check i18n sh "$src/tools/test-i18n.sh" "$out/i18n"
# The text editor as make.sh builds it, its LSP client and its UI (where tree-sitter, pcre2, json-glib and clangd are).
check edit sh "$src/tools/test-edit.sh" "$out/edit"
# The viewer over its real renderer, the renderer's formats and the PDF editing, plain and sanitized. Parts of
# each run as uid 1000 beside root (what root alone may read, whose file is saved): the root pass runs them.
if [[ "$(id -u)" = 0 ]] && getent passwd 1000 >/dev/null; then
    check view sh "$src/tools/test-view.sh" "$src"
    check view-pdf sh "$src/tools/test-view-pdf.sh"
    SERIAL='/tmp/view-test, /tmp/view-test-out and other fixed names (test-view-render.c)' \
        check view-render sh "$src/tools/test-view-render.sh"
else
    skip view 'needs root and a user of uid 1000; the root pass runs view, view-pdf and view-render'
fi
# locachy-app: a container started from nothing and what a program in it sees, with build-check.sh's candidates.
if [[ "$(id -u)" = 0 && -n ${LOCACHY_CANDIDATES:-} ]] && getent passwd 1000 >/dev/null && command -v labwc >/dev/null; then
    check isolation bash "$src/tools/test-isolation.sh" "$LOCACHY_CANDIDATES"
else
    skip isolation 'needs root, a user of uid 1000, labwc and LOCACHY_CANDIDATES'
fi
# locachy-app: a frozen or stopped container's clipboard, and vm="1" applications (fake QEMU and QMP, real qemu-img).
check clipboard-freeze bash "$src/tools/test-clipboard-freeze.sh"
check app-vm bash "$src/tools/test-app-vm.sh" "$out/app-vm"
portal_wlr=${LOCACHY_TEST_PORTAL_WLR:-/usr/lib/xdg-desktop-portal-wlr}
if [[ -x "$portal_wlr" ]] && "$portal_wlr" --help 2>&1 | grep -q -- --no-restore && command -v labwc pipewire gdbus >/dev/null; then
    check xdg-desktop-portal-wlr bash "$src/tools/test-xdg-desktop-portal-wlr.sh" "$out/portal-wlr"
    if [[ "$(id -u)" = 0 && -x /usr/lib/xdg-desktop-portal ]] &&
        command -v wayland-info pipewire wireplumber pw-dump pw-cli >/dev/null &&
        pkg-config --exists libpipewire-0.3 && python3 -I -c 'from gi.repository import Gio' 2>/dev/null; then
        check screencast-session bash "$src/tools/test-screencast-session.sh" "$out/screencast-session"
    else
        skip screencast-session 'needs root, both packaged portals, PipeWire tools and headers, WirePlumber, wayland-info and Python Gio'
    fi
else
    skip xdg-desktop-portal-wlr 'needs the patched portal backend (--no-restore), labwc, pipewire and gdbus'
    skip screencast-session 'needs the patched portal backend (--no-restore), labwc, pipewire and gdbus'
fi
# Windows' download page and ISO from a local HTTPS server; the installer VM's own helpers.
check winiso python3 -B "$src/tools/test-winiso.py"
check installer-vm-unit python3 -B "$src/tools/test-installer-vm-unit.py" "$out"
# GNU make's and Ninja's side of the build pool's jobserver; a real pacman transaction in a throwaway root.
mkdir -p "$out/build-jobserver"
check build-jobserver python3 -B "$src/tools/test-build-jobserver.py" "$out/build-jobserver"
if [[ "$(id -u)" = 0 ]]; then
    check update-pacman bash "$src/tools/test-update-pacman.sh"
    check bus bash "$src/tools/test-bus.sh" # the host's session and system buses, in private namespaces
    check bluetooth-client bash "$src/tools/test-bluetooth-client.sh" # BlueZ's service, no controller
else
    skip update-pacman 'pacman --root and the bus and BlueZ services need root; the root pass runs update-pacman, bus and bluetooth-client'
fi
# The tailnet SSH client as process 1 of a KVM guest (tools/test-tailnet-ssh.py). It makes the guest's root
# with pacman (its package databases are synced from the network) and boots 2 vCPUs and 2 GB: minutes, and
# a large disk under its per-step TMPDIR (${TMPDIR:-/tmp}, set by this runner: raise TMPDIR before the run
# if /tmp is small). Root pass only: the user pass prints its SKIP line.
if [[ "$(id -u)" = 0 ]]; then
    SERIAL='a KVM guest of 2 vCPUs and 2 GB for minutes, from a pacman-made root (the root pass only)' \
        check tailnet-ssh-vm bash "$src/tools/test-tailnet-ssh-vm.sh"
else
    skip tailnet-ssh-vm 'needs namespace root (uid 0) to make the guest root and boot it; the root pass runs it'
fi

# The order. Dependencies, found by reading every step's test:
#   every build                 -> build base library ($out/base-lib, proto/)
#   test scripts that compile   -> LOCACHY_BASE_LIB; content-font (fonts, edit),
#                                  winmaint, screen-power -> LOCACHY_BASE_MUSL_LIB
#   run NAME                    -> build NAME (its binary)
#   keytable-test(-xkb)         -> build keytable ($out/keytable)
#   archive-worker              -> build archive-worker-7z-stub
#   archive                     -> build archive-worker (its compiled-in path)
#   battery-sleep               -> build battery-sleep ($out/battery-sleep/battery-history)
#   bar-keyboard, labwc-fallback -> files this script makes above, before any step
# No run or check step reads another one's output: the libraries first, the
# builds next, and the rest need no order among themselves.
all=("${!labels[@]}")
if ((jobs == 1)); then
    run_steps 1 "${all[@]:2}"
else
    builds=() others=() serial=()
    for i in "${all[@]:2}"; do
        if [[ ${kinds[i]} = build ]]; then
            builds+=("$i")
        elif [[ -n ${serial_why[i]} ]]; then
            serial+=("$i")
        else
            others+=("$i")
        fi
    done
    n=${#failed[@]}
    run_steps "$jobs" "${builds[@]}"
    # A build that failed among others runs alone at once, before the steps that need its binary.
    alone "${failed[@]:n}"
    n=${#failed[@]}
    run_steps "$jobs" "${others[@]}"
    m=${#failed[@]}
    run_steps 1 "${serial[@]}"
    # The run and check steps that failed among others, each alone, at the end.
    alone "${failed[@]:n:m-n}"
fi

now suite_end
seconds secs $((suite_end - suite_start))
printf 'The 15 slowest steps (wall time of the first run; the whole suite took %s with --jobs %s):\n' "$secs" "$jobs"
for i in "${!times[@]}"; do printf '%s %s\n' "${times[i]}" "$i"; done | sort -rn | head -n 15 |
    while read -r us i; do
        seconds secs "$us"
        printf '  %9s  %s\n' "$secs" "${labels[i]}"
    done
rmdir -- "$tmp_root" 2>/dev/null || printf 'TMPDIRs kept (failed steps, or not removable): %s\n' "$tmp_root"
[[ ! -d $out/private-tmp ]] || rmdir -- "$out/private-tmp" 2>/dev/null ||
    printf 'TMPDIRs kept (failed steps, or not removable): %s\n' "$out/private-tmp"
names=()
for i in "${!verdicts[@]}"; do [[ ${verdicts[i]} != FAIL ]] || names+=("${labels[i]}"); done
if ((${#names[@]})); then
    printf 'FAIL device-free interaction regressions: %d steps failed: %s\n' "${#names[@]}" "${names[*]}"
    exit 1
fi
printf '%s\n' 'PASS device-free interaction regressions; real KMS/libinput/IME hardware acceptance remains separate.'
