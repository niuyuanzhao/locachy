#!/bin/bash
# test-network-root.sh: sourced by the network suites (test-network-handoff,
# test-network-policy, test-tor, test-clash, test-timezone-client) as root of
# their own user and mount namespace. The scripts read the startup file as
# installed: locachy-config rc get, which is base/rc.c's rc_read on
# /etc/locachy/rc.conf and /usr/local/share/locachy/machines. Here those are
# the test's, on overlays of /etc and /usr/local/share (their upper layers on
# a tmpfs) that end with the namespace; the host's files are never written.
#   network_root SRC OUT RC: build locachy-config into OUT (as make.sh
#   builds it, with the base library of tools/base-library.sh, whose
#   BASE_TEST_LINK the suite's own C stand-ins link too), export
#   LOCACHY_CONFIG_TOOL, make /etc/locachy/rc.conf RC (a link: the writers'
#   renames follow) and the machine profiles OUT/machines. Before any bind
#   mount under /etc (an overlay would hide it).
network_root() {
    local src=$1 out=$2 rc=$3 d upper
    mkdir -p "$out/machines" "$out/overlay"
    mount -t tmpfs tmpfs "$out/overlay" || return 1
    . "$src/tools/base-library.sh"
    base_for_tests "$out/base-lib" || return 1
    # shellcheck disable=SC2086
    command cc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
        -o "$out/locachy-config" "$src/progs/locachy-config.c" $BASE_TEST_LINK || return 1
    # shellcheck disable=SC2086
    command cc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
        -o "$out/locachy-net-udev" "$src/progs/net-udev.c" $BASE_TEST_LINK || return 1
    for d in /etc /usr/local/share; do
        upper=$out/overlay/${d//\//_}
        mkdir -p "$upper/upper" "$upper/work"
        mount -t overlay overlay -o "lowerdir=$d,upperdir=$upper/upper,workdir=$upper/work" "$d" 2>/dev/null && continue
        # Where d is itself on an overlay (a container's root), the kernel
        # refuses another overlay from a user namespace: a copy on the same
        # tmpfs, bound over d, ends with the namespace just the same.
        echo "network_root: no overlay on $d here; a tmpfs copy of it instead"
        cp -a "$d/." "$upper/upper/" 2>/dev/null
        [ -d "$upper/upper" ] && mount --bind "$upper/upper" "$d" || return 1
    done
    mkdir -p /etc/locachy /usr/local/share/locachy || return 1
    ln -sfnT "$rc" /etc/locachy/rc.conf || return 1
    # An installed system already has this directory. Bind over it in this
    # mount namespace instead of creating a symlink inside it.
    d=/usr/local/share/locachy/machines
    if [ -L "$d" ]; then rm -- "$d" || return 1; fi
    mkdir -p "$d" && mount --bind "$out/machines" "$d" || return 1
    export LOCACHY_CONFIG_TOOL=$out/locachy-config
    export LOCACHY_NET_UDEV=$out/locachy-net-udev
}
