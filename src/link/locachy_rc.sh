#!/bin/bash
# The shared shell library of LOCachy's link scripts (network-client,
# tor-client, clash-client, tor-enforce, timezone-client, tailscale-client,
# ntp-client, locachy-net, locachy-app, locachy-boot, locachy-tpm): the network
# layers' numbers, the startup file's values as every program reads them,
# locachy-net, and process 1's boot target file.
# Sourced from the script's own directory (a source checkout) or from
# /usr/local/lib/locachy.

# The network namespace and the network layers' numbers: the one place
# clash-client, tor-client, tor-enforce, locachy-app and locachy_network.py
# (which reads this file) take them from.
LOCACHY_NETNS_DEFAULT="locachy-net"
LOCACHY_CLASH_DEVICE="mihomo"
LOCACHY_CLASH_TABLE="2022"
LOCACHY_CLASH_GID="2022"
LOCACHY_CLASH_RULE="9000"
LOCACHY_CLASH_PORT="7890"
LOCACHY_CLASH_TOR_PORT="7891"
LOCACHY_CLASH_FRONT_MARK="2023"
LOCACHY_CLASH_OVER_TOR_MARK="2024"
LOCACHY_CLASH_OVER_TOR_RULE="8999"
LOCACHY_TOR_TRANS_PORT="9040"
LOCACHY_TOR_DNS_PORT="5353"
LOCACHY_TOR_SOCKS_PORT="9050"
LOCACHY_TIMEZONE_URL="https://ipinfo.io/timezone"
LOCACHY_TIMEZONE_HOST="ipinfo.io"
# Tailscale's node address ranges (CGNAT IPv4 and its IPv6 ULA prefix).
LOCACHY_TAILNET_V4="100.64.0.0/10"
LOCACHY_TAILNET_V6="fd7a:115c:a1e0::/48"
# The compute HTTPS API's port when rc.conf's compute_port (its written
# default) is not a port: what locachy-compute listens on then, and what
# network-client opens.
LOCACHY_COMPUTE_DEFAULT_PORT="27184"
# Likewise for the cross-machine peripheral service.
LOCACHY_PERIPH_DEFAULT_PORT="27185"

# The startup file is read by locachy-config rc get, which is base/rc.c's
# rc_read (the machine profile first, rc.conf over it, an explicit KEY=""
# included): no reader of its own here. One exec per batch of names.
LOCACHY_CONFIG_TOOL=${LOCACHY_CONFIG_TOOL:-/usr/local/lib/locachy/locachy-config}

# locachy_rc_values KEY...: one read; each KEY's value into the variable
# rc_KEY (empty when it is not set; KEY="" is empty too, and both mean off for
# a service line or a switch). Status 1, said, and the variables left as they
# were when the reader cannot run: callers keep what they had.
locachy_rc_values() {
    local out line
    out=$("$LOCACHY_CONFIG_TOOL" rc get --default '' "$@") || {
        echo "locachy_rc: $LOCACHY_CONFIG_TOOL rc get $* failed (status $?)" >&2
        return 1
    }
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        printf -v "rc_${line%%=*}" '%s' "${line#*=}"
    done <<<"$out"
}

# The network layers, as locachy_network.py configured() reads them, in one
# read: rc_tor_on, rc_clash_on (0|1), rc_tor_front (none|mihomo|bridges),
# rc_clash_mode (tun|proxy). When the reader cannot run, status 1 and the
# variables are left as they were.
locachy_read_network_rc() {
    local rc_service_tor rc_service_clash
    locachy_rc_values service_tor service_clash tor_front clash_mode || return 1
    [ -n "$rc_service_tor" ] && rc_tor_on=1 || rc_tor_on=0
    [ -n "$rc_service_clash" ] && rc_clash_on=1 || rc_clash_on=0
    case $rc_tor_front in mihomo | bridges) ;; *) rc_tor_front=none ;; esac
    [ "$rc_clash_mode" = proxy ] || rc_clash_mode=tun
}

# Running clients retain the last snapshot on a reported read failure.
locachy_read_rc_state() {
    locachy_read_network_rc || return 0
    [ "${1:-}" != active-front ] || [ "$rc_tor_on" = 1 ] || rc_tor_front=none
}

locachy_epoch_now() {
    printf -v "$1" '%(%s)T' -1 2>/dev/null || printf -v "$1" '%s' "$(date +%s)"
}

# True when /run/netns/NS exists and this process is already in that netns
# (comparing device and inode against /proc/self/ns/net).
locachy_in_netns() {
    local ns=${1:-$LOCACHY_NETNS_DEFAULT}
    local self_id ns_id
    [ -e "/run/netns/$ns" ] || return 1
    self_id=$(stat -L -c '%d:%i' /proc/self/ns/net 2>/dev/null) || return 1
    ns_id=$(stat -L -c '%d:%i' "/run/netns/$ns" 2>/dev/null) || return 1
    [ -n "$self_id" ] && [ "$self_id" = "$ns_id" ]
}

# A FIFO held open by this shell lets the read builtin do bounded waits
# without a sleep process. Discard its name after opening it.
locachy_idle_fd() { # TEMP_PREFIX FD
    local wait_dir status=0
    wait_dir=$(mktemp -d "$1.XXXXXXXX") || return 1
    case "$2" in
    4) mkfifo -m 0600 "$wait_dir/fifo" && exec 4<>"$wait_dir/fifo" || status=1 ;;
    8) mkfifo -m 0600 "$wait_dir/fifo" && exec 8<>"$wait_dir/fifo" || status=1 ;;
    *) status=1 ;;
    esac
    rm -f "$wait_dir/fifo"
    rmdir "$wait_dir"
    return "$status"
}

idle_wait() { IFS= read -r -t "$1" -u "${2:-8}" _ || true; }

# Wait up to TENTHS * 0.1 s (default 50 = 5 s) for /run/netns/NS to exist.
locachy_wait_netns() {
    local ns=${1:-$LOCACHY_NETNS_DEFAULT} limit=${2:-50} i=0 fifo=0
    [ -e "/run/netns/$ns" ] && return 0
    locachy_idle_fd "${TMPDIR:-/tmp}/locachy-netns-wait" 4 2>/dev/null && fifo=1
    while [ ! -e "/run/netns/$ns" ] && [ "$i" -lt "$limit" ]; do
        if [ "$fifo" = 1 ]; then idle_wait 0.1 4; else sleep 0.1; fi
        i=$((i + 1))
    done
    [ "$fifo" = 0 ] || exec 4<&-
    [ -e "/run/netns/$ns" ]
}

# Run CMD inside netns NS (directly if already in NS, else via ip netns exec,
# which fails when NS is absent: never the host's network).
locachy_netns_run() {
    local ns=$1
    shift
    if locachy_in_netns "$ns"; then
        "$@"
    else
        ip netns exec "$ns" "$@"
    fi
}

layer_policy() { python3 "${LOCACHY_NETWORK_HELPER:-$SELF_DIR/locachy_network.py}" "$@"; }

# fd 9 stays open in the daemon for its whole lifetime. The short Python
# policy lock is never held while a daemon is started or stopped.
layer_claim() { # LAYER EXIT_HANDLER
    layer=$1
    export LOCACHY_NETWORK_NETNS=${LOCACHY_NETWORK_NETNS:-$NS}
    POLICY_STATE=${LOCACHY_NETWORK_STATE:-/run/locachy/network}
    mkdir -p "$POLICY_STATE" && exec 9>"$POLICY_STATE/$layer.lifecycle.lock" &&
        flock -x 9 && TOKEN=$(layer_policy daemon claim "$layer") || return 1
    idle_open=0
    trap "$2" EXIT
    trap 'exit 0' TERM INT
    locachy_idle_fd "$POLICY_STATE/.$layer-idle" 8 && idle_open=1
}

layer_stop_child() {
    [ -z "$1" ] || { kill "$1" 2>/dev/null; wait "$1" 2>/dev/null; }
}

layer_watch_file() { # PATH STAMP
    [ -z "${layer_stamp:-}" ] || rm -f "$layer_stamp"
    layer_stamp= layer_body= layer_present=0 layer_file=$1
    [ -r "$layer_file" ] || return 0
    layer_present=1
    IFS= read -r -d '' layer_body <"$layer_file" || true
    if touch -r "$layer_file" "$2"; then
        layer_stamp=$2
    fi
}

layer_file_changed() {
    local body=
    if [ "$layer_present" = 0 ]; then
        [ -r "$layer_file" ]
        return
    fi
    [ -r "$layer_file" ] || return 0
    if [ -n "$layer_stamp" ] && { [ "$layer_file" -nt "$layer_stamp" ] || [ "$layer_file" -ot "$layer_stamp" ]; }; then
        return 0
    fi
    IFS= read -r -d '' body <"$layer_file" || true
    [ "$body" != "$layer_body" ]
}

layer_exit() { # PID [--failed REASON]
    trap - EXIT
    layer_stop_child "$1"
    shift
    [ -z "${layer_stamp:-}" ] || rm -f "$layer_stamp"
    [ "${idle_open:-0}" = 0 ] || exec 8<&-
    layer_policy daemon release "$layer" "$TOKEN" "$@"
}

# Bind to a file placeholder, not the surrounding directory. Extra arguments
# are mount options, for example -o ro.
locachy_bind_file() { # SOURCE TARGET [OPTIONS...]
    touch "$2" && mount --bind "$@"
}

locachy_bind_devices() { # TARGET_DIR [EXTRA_DEV...]
    local dest=$1 d
    shift
    for d in null zero full random urandom "$@"; do
        [ -e "/dev/$d" ] || continue
        locachy_bind_file "/dev/$d" "$dest/$d" || return
    done
}

# Mount a minimal private /dev under ROOT/dev: basic char nodes bound from the
# host, optional pts+shm+fd symlinks (--full), optional nodev omission
# (--allow-dev, for containers creating camera nodes), and extra host nodes.
locachy_mount_dev() { # [--full] [--allow-dev] ROOT [EXTRA_DEV...]
    local full=0 opts="mode=0755,nosuid,nodev" root
    while [ $# -gt 0 ]; do
        case $1 in
        --full) full=1; shift ;;
        --allow-dev) opts="mode=0755,nosuid"; shift ;;
        *) break ;;
        esac
    done
    root=$1; shift
    mount -t tmpfs dev "$root/dev" -o "$opts" || return
    locachy_bind_devices "$root/dev" tty "$@" || return
    [ "$full" = 1 ] || return 0
    mkdir -p "$root/dev/pts" "$root/dev/shm"
    mount -t devpts devpts "$root/dev/pts" -o mode=0620,gid=5,ptmxmode=0666
    mount -t tmpfs shm "$root/dev/shm" -o mode=1777,nosuid,nodev
    ln -sf pts/ptmx "$root/dev/ptmx"
    ln -sf /proc/self/fd "$root/dev/fd"
    ln -sf /proc/self/fd/0 "$root/dev/stdin"
    ln -sf /proc/self/fd/1 "$root/dev/stdout"
    ln -sf /proc/self/fd/2 "$root/dev/stderr"
}

# Ensure PATH is a regular file (never following a symlink); with --truncate,
# empty an existing regular file too.
locachy_ensure_regular_file() { # [--truncate] PATH
    local trunc=0 path
    [ "${1:-}" != --truncate ] || { trunc=1; shift; }
    path=$1
    [ ! -L "$path" ] || rm -f "$path"
    if [ ! -e "$path" ]; then
        ( umask 022; set -C; : >"$path" )
    elif [ -f "$path" ] && [ ! -L "$path" ]; then
        [ "$trunc" = 0 ] || : >"$path"
    else
        return 1
    fi
}

# Poll D-Bus BUS (--system|--session) for NAME owner; optional PID check and delay.
locachy_wait_dbus_name() { # BUS NAME TRIES SLEEP [PID]
    local bus=$1 name=$2 tries=$3 delay=$4 pid=${5:-} i own
    for ((i = 1; i <= tries; i++)); do
        [ -z "$pid" ] || kill -0 "$pid" 2>/dev/null || return 1
        own=$(dbus-send "$bus" --print-reply=literal --reply-timeout=1000 \
            --dest=org.freedesktop.DBus /org/freedesktop/DBus \
            org.freedesktop.DBus.NameHasOwner "string:$name" 2>/dev/null || true)
        [[ "$own" == *true* ]] && return 0
        sleep "$delay"
    done
    return 1
}

# The boot target file, process 1's: base/stale.c compares the running
# kernel's release with its release=, and a kernel swap boots its uki= by
# kexec unless kexec=0 (kexec_reason= says why). locachy_boot_target is its one
# writer; the disks' TPM bindings come from locachy-tpm status.
LOCACHY_BOOT_TARGET="/var/lib/locachy/boot-target"
LOCACHY_TPM_TOOL="/usr/local/bin/locachy-tpm"

# locachy_boot_target [RELEASE UKI CMDLINE]: write the boot target file in one
# locked transaction (locachy_config.transaction: a temporary renamed over it
# under its .lock; a new file 0644), its lines in this order: release, uki,
# cmdline, kexec, kexec_reason. locachy-boot gives RELEASE, the uname -r of the
# kernel in the image it has just put on the ESP, UKI, that image's path under
# /efi, and CMDLINE, the command line it gave ukify for it (kexec -s takes the
# image's kernel and initrd, not its .cmdline). locachy-tpm gives none, after
# an enrollment change: release=, uki= and cmdline= stay as they are, and
# without a file nothing is written (locachy-boot writes it with its next
# image). kexec=0 when a disk's TPM unlock is sealed to PCR 11, directly or by
# a signed policy: kexec leaves the TPM's PCRs as they are, so the new kernel
# could not unlock the disk by itself. Also kexec=0, with the reason, when the
# bindings cannot be read. Status 1, said, when the file cannot be written.
locachy_boot_target() {
    python3 -I - "$(dirname -- "${BASH_SOURCE[0]}")" "$LOCACHY_BOOT_TARGET" "$LOCACHY_TPM_TOOL" "$@" <<'PY'
import json
import os
import subprocess
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, sys.argv[1])
import locachy_config  # noqa: E402

NAMES = ("release", "uki", "cmdline", "kexec", "kexec_reason")
target, tool, given = sys.argv[2], sys.argv[3], sys.argv[4:]
if given and (len(given) != 3 or not given[0] or any(c.isspace() for c in given[0])
              or not os.path.isabs(given[1]) or any(c in value for value in given for c in "\r\n")):
    sys.exit("locachy_boot_target: give RELEASE (a kernel release), UKI (an absolute path) "
             "and CMDLINE (one line), or none")
if not given and not os.path.exists(target):
    print(f"locachy_boot_target: no {target} yet; locachy-boot writes it with its next image")
    sys.exit(0)


def kexec():
    """("1", "") or ("0", why kexec would not keep the disks' unlock)."""
    unread = "the disks' TPM unlock could not be read ({}); a firmware restart keeps any TPM unlock working"
    try:
        p = subprocess.run([tool, "status", "--json"], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
    except (OSError, subprocess.SubprocessError) as e:
        return "0", unread.format(f"{tool}: {e}")
    if p.returncode:
        lines = p.stderr.strip().splitlines()
        return "0", unread.format("locachy-tpm status: " + (lines[-1] if lines else f"status {p.returncode}"))
    try:
        tokens = [t for toks in json.loads(p.stdout)["enrolled"].values() for t in toks]
        sealed = any(11 in {int(x) for x in (t.get("pcrs") or []) + (t.get("signed_pcrs") or [])} for t in tokens)
    except (ValueError, KeyError, TypeError, AttributeError) as e:
        return "0", unread.format(f"locachy-tpm status gave no binding list: {e!r}")
    if sealed:
        return "0", ("a disk's TPM unlock is sealed to PCR 11, which kexec does not reset; "
                     "a firmware restart keeps that unlock working")
    return "1", ""


allowed, why = kexec()
why = " ".join(why.split())


def publish(original):
    """The whole file in its order (locachy-tpm's call keeps the first three
    lines as they are); nothing when locachy-tpm finds no file."""
    if original is None and not given:
        return locachy_config.UNCHANGED
    values = {} if given else locachy_config.read_kv_file(target)
    values.update(zip(NAMES, given))
    values.update(kexec=allowed, kexec_reason=why)
    return "".join(f"{name}={values[name]}\n" for name in NAMES if name in values).encode()


try:
    if given:
        os.makedirs(os.path.dirname(target), mode=0o755, exist_ok=True)
    written = locachy_config.transaction(target, publish, mode=0o644)
except (OSError, ValueError) as e:
    sys.exit(f"locachy_boot_target: {target} not written: {e}")
if not written:
    print(f"locachy_boot_target: no {target} yet; locachy-boot writes it with its next image")
else:
    print(f"locachy_boot_target: {target}: kexec={allowed}" + (f" ({why})" if why else "")
          + "".join(f" {name}={value}" for name, value in zip(NAMES, given) if name != "cmdline"))
PY
}
