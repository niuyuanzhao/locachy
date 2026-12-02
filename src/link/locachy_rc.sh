#!/bin/bash
# The shared shell library of LOCachy's link scripts (network-client,
# tor-client, clash-client, tor-enforce, timezone-client, tailscale-client,
# ntp-client, locachy-net, locachy-app): the network layers' numbers, the
# startup file's values as every program reads them, and locachy-net.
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

# The startup file is read by locachy-config rc get, which is base/rc.c's
# rc_read (the machine profile first, rc.conf over it, an explicit KEY=""
# included): no reader of its own here. One exec per batch of names.
LOCACHY_CONFIG_TOOL=${LOCACHY_CONFIG_TOOL:-/usr/local/lib/locachy/locachy-config}

# locachy_rc_values KEY...: one read; each KEY's value into the variable
# rc_KEY (empty when it is not set; KEY="" is empty too, and both mean off for
# a service line or a switch). Status 1, said, and the variables left as they
# were when the reader cannot run: callers keep what they had.
locachy_rc_values() {
    local out line key status=0
    out=$("$LOCACHY_CONFIG_TOOL" rc get "$@") || status=$?
    # One name asked and not set: exit 1 with nothing printed.
    if [ "$status" != 0 ] && ! { [ "$status" = 1 ] && [ $# = 1 ] && [ -z "$out" ]; }; then
        echo "locachy_rc: $LOCACHY_CONFIG_TOOL rc get $* failed (status $status)" >&2
        return 1
    fi
    for key in "$@"; do
        printf -v "rc_$key" '%s' ''
    done
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        key=${line%%=*}
        printf -v "rc_$key" '%s' "${line#*=}"
    done <<<"$out"
}

# The network layers, as locachy_network.py configured() reads them, in one
# read: rc_tor_on, rc_clash_on (0|1), rc_tor_front (none|mihomo|bridges),
# rc_clash_mode (tun|proxy). When the reader cannot run, status 1 and the
# variables are left as they were.
locachy_read_network_rc() {
    local rc_service_tor rc_service_clash rc_tor_front_value rc_clash_mode_value
    locachy_rc_values service_tor service_clash tor_front clash_mode || return 1
    rc_tor_front_value=$rc_tor_front
    rc_clash_mode_value=$rc_clash_mode
    [ -n "$rc_service_tor" ] && rc_tor_on=1 || rc_tor_on=0
    [ -n "$rc_service_clash" ] && rc_clash_on=1 || rc_clash_on=0
    case $rc_tor_front_value in mihomo | bridges) rc_tor_front=$rc_tor_front_value ;; *) rc_tor_front=none ;; esac
    [ "$rc_clash_mode_value" = proxy ] && rc_clash_mode=proxy || rc_clash_mode=tun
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

# Wait up to TENTHS * 0.1 s (default 50 = 5 s) for /run/netns/NS to exist.
locachy_wait_netns() {
    local ns=${1:-$LOCACHY_NETNS_DEFAULT} limit=${2:-50} i=0 wait_dir=
    [ -e "/run/netns/$ns" ] && return 0
    if wait_dir=$(mktemp -d "${TMPDIR:-/tmp}/locachy-netns-wait.XXXXXXXX" 2>/dev/null); then
        if mkfifo -m 0600 "$wait_dir/fifo" 2>/dev/null && exec 4<>"$wait_dir/fifo"; then
            rm -rf "$wait_dir"
            while [ ! -e "/run/netns/$ns" ] && [ "$i" -lt "$limit" ]; do
                IFS= read -r -t 0.1 -u 4 _ || true
                i=$((i + 1))
            done
            exec 4<&-
            [ -e "/run/netns/$ns" ]
            return
        fi
        rm -rf "$wait_dir"
    fi
    while [ ! -e "/run/netns/$ns" ] && [ "$i" -lt "$limit" ]; do
        sleep 0.1
        i=$((i + 1))
    done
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
