#!/bin/sh
# make.sh [--boot] LEVEL [CPU]: build our part of the system on the system
# itself, with its own compiler and C library (musl), for CPU (gcc's -march:
# the CPU model the installer found, else the CPU level LEVEL: x86-64,
# x86-64-v2, ...; LEVEL is the packages', for locachy-repos). make-root.sh runs it chrooted in a
# new root; the system can run it again on itself (its sources are next to it).
# make.sh --check OUT [LEVEL [CPU]]: the same build, process 1 included, with
# -Werror, into the directory OUT and nowhere else: no file of the system
# changes (tools/build-check.sh). LEVEL and CPU default to x86-64.
# Every C program links the base library, built here for the C library of
# the root (glibc) and for musl (the static binaries): tools/base-library.sh.
# Installs, into the root file system (takes effect when a program next starts):
#   /usr/local/bin/home, term, settings, search  the programs
#   /usr/local/bin/locachy-docscan             sandboxed document text extractor for search
#   /usr/local/bin/lock                        the lock screen (a PAM client)
#   /etc/pam.d/locachy-lock                    its password: a local login
#   /etc/pam.d/locachy-lock-fingerprint        its fingerprint (pam_fprintd)
#   /etc/pam.d/locachy-lock-face               its face (howdy, the IR emitter)
#   /etc/pam.d/locachy-tailnet-ssh             the SSH server's (sshd's stack; its sessions' cgroup)
#   /usr/lib/security/pam_locachy_any.so       those for sudo beside the password
#   /usr/local/bin/packages                    installs and updates (locachy-pkg)
#   /usr/local/bin/locachy-seat, locachy-bar   the shared compositor's seat and bar
#   /usr/local/bin/locachy-overview            its windows' overview (the top left corner, Super+W)
#   /usr/local/lib/locachy/gestures            its gestures (libinput-gestures, lisgd: swipes for home, the next and previous task, the overview)
#   /etc/locachy/libinput-gestures.conf        the touchpad's
#   /usr/local/lib/locachy/labwc-control       its trusted client (containers' display)
#   /usr/local/lib/locachy/xdg-open            containers' xdg-open (to locachy-bar)
#   /etc/locachy/labwc/rc.xml                  its configuration
#   /etc/locachy/labwc/xinitrc                 its Xwayland's start (XWAYLAND.md)
#   /usr/local/lib/locachy/link-client         the cable debug link (a service)
#   /usr/local/lib/locachy/user-shell          term's shell, as the user (program_term)
#   /usr/local/lib/locachy/link-connect        its connection, with keepalive
#   /usr/local/lib/locachy/network-client      isolated NetworkManager service
#   /usr/local/lib/locachy/drives              USB drives in ~/Drives (a service)
#   /usr/local/lib/locachy/orientation         the accelerometer's turn of the computer's own
#                                              screen, in MONITOR_RUNTIME_CONF (a service)
#   /usr/local/lib/locachy/locachy-docs        private files dragged into a container (a service)
#   /usr/local/lib/locachy/locachy-jobs        the system jobs' queue: package transactions, the
#                                              boot image, firmware, one at a time (a service)
#   /usr/local/lib/locachy/locachy-searchd     global search index and query daemon (a service)
#   /usr/local/lib/locachy/power-supply-ac     the system's AC state, for scripts (base/power-supply.c)
#   /usr/local/lib/locachy/gpu-route           the hybrid display route, for scripts (base/screen.c)
#   /usr/local/lib/locachy/udev-client         the devices: systemd-udevd as packaged (a service)
#   /usr/local/lib/udev/rules.d/               LOCachy's preset udev rules
#   /usr/local/lib/modprobe.d/                 LOCachy's preset module power options
#   /usr/local/lib/locachy/ntp-client          network time (a service)
#   /usr/local/lib/locachy/timezone-client     the time zone from the network (a service)
#   /usr/local/share/locachy/font.psf          the font when no other can be read (Terminus 16 bold)
#   /usr/local/lib/locachy/keytable            the key table of a keymap (libxkbcommon)
#   /usr/local/share/locachy/keymap.table      rc.conf keymap's: what each key types
#   /usr/local/share/locachy/gpu-drivers.json  each GPU's packages and CDI generators (locachy-pkg)
#   /usr/local/share/locachy/terminus/         Terminus 12..32: the text at each scale, and the bar's
#   /etc/fonts/conf.d/64-locachy-cjk-prefer.conf  Han text's Noto CJK variant (tools/FONTS.md)
#   /etc/ssh/ssh_config.d/50-locachy-foot-term.conf  foot's TERM over ssh (tools/FOOT-SSH.md)
#   /etc/locachy/rc.conf                       the startup file (when missing), and the
#                                              defaults it has not been offered yet
#   /etc/os-release                            the system's name: LOCachy
#   /etc/sudoers.d/10-locachy-user             sudo for the user (uid 1000), with its password
#   /usr/local/share/locachy/containers/       presets of the host programs (NAME.conf); the
#                                              app presets are a catalog of their own
#                                              (/var/lib/locachy/apps, link/locachy_apps.py)
#   /usr/local/bin/locachy-boot                the boot files, put on the ESP; run
#   /etc/pacman.d/hooks/90-locachy-boot.hook   by pacman for a new kernel or microcode
#   /etc/pacman.d/hooks/91-locachy-rebuild.hook  all of this again (locachy-pkg rebuild),
#                                              by pacman after any package changes
#   /etc/pacman.d/hooks/92-locachy-runtime.hook  udev and system D-Bus reload their
#                                              configuration after a package changes it
#   /etc/pacman.d/hooks/93-locachy-ime-deploy.hook  Rime input method data deployed
#                                              atomically after Rime/word-list changes
#   /etc/pacman.d/hooks/10-locachy-modules-pre.hook, 10-locachy-modules-post.hook
#                                              the running kernel's modules kept until it
#                                              is replaced (locachy-modules-preserve)
# With --boot, also process 1, and then the boot files (locachy-boot: in
# /usr/local/lib/locachy/boot/, and on the ESP if it is mounted; only needed
# when init/ or base/ as linked into process 1 change; they take effect at
# the next boot):
#   /usr/local/lib/locachy/init                process 1, replaced in one rename; the one
#                                              before it stays as init.prev
# A file whose bytes, mode and owner are already installed is left as it is
# (install_file): an unchanged program or script keeps its inode.
# At the end, on the running system, process 1 is asked to look at what was
# replaced (update-scan on its power socket).
set -eu
# What it installs is read and run by others too (the user, the containers:
# xdg-open, app-init), whatever its caller's umask; a private file gets its
# mode explicitly.
umask 022

level= cpu= check= force_mode=
boot_mode=0
while [ $# -gt 0 ]; do
    case $1 in
    --boot) boot_mode=1 ;;
    --force) force_mode=1 ;;
    --check)
        [ $# -ge 2 ] || { echo "usage: make.sh --check OUT [LEVEL [CPU]]" >&2; exit 2; }
        check=$2
        shift
        ;;
    # The first word is LEVEL, the second CPU; any further one is ignored.
    *) [ -n "$level" ] && cpu=${cpu:-$1} || level=$1 ;;
    esac
    shift
done
[ -z "$check" ] || level=${level:-x86-64}
[ -n "$level" ] || { echo "usage: make.sh [--boot] [--force] LEVEL [CPU] | make.sh --check OUT [LEVEL [CPU]]" >&2; exit 2; }
cpu=${cpu:-$level}

src=$(cd "$(dirname "$0")" && pwd)
b=$(mktemp -d)
trap 'rm -rf "$b"' EXIT

# CPU auto: the CPU gcc names for -march=native, where code for it compiles:
# that name where it predefines nothing native does not, else native (where
# code for native compiles); else (no name, or no code for it) LEVEL.
if [ "$cpu" = auto ]; then
    cpu=$level
    cand=$(gcc -march=native -Q --help=target 2>/dev/null | sed -n 's/^[[:space:]]*-march=[[:space:]]*\([^[:space:]]*\).*/\1/p' | head -n 1)
    if [ -n "$cand" ] && [ "$cand" != "native" ] &&
        printf 'int f(void){return 0;}\n' | gcc -O2 -march="$cand" -x c - -c -o "$b/cpu-probe.o" 2>/dev/null; then
        for probe in candidate native; do
            [ "$probe" = native ] && march=native || march=$cand
            gcc -march="$march" -dM -E -x c /dev/null 2>/dev/null |
                sed -n 's/^#define \(__[A-Za-z0-9_]*\).*/\1/p' | sort -u >"$b/cpu-$probe"
        done
        if [ -s "$b/cpu-candidate" ] && [ -s "$b/cpu-native" ] && [ -z "$(comm -23 "$b/cpu-candidate" "$b/cpu-native")" ]; then
            cpu=$cand
        elif printf 'int f(void){return 0;}\n' | gcc -O2 -march=native -x c - -c -o "$b/cpu-probe.o" 2>/dev/null; then
            cpu=native
        fi
    fi
fi

# Where the build puts what it makes: the system's directories, or, with
# --check, OUT alone (every file in that one directory, as the callers of
# tools/build-check.sh read them).
if [ -n "$check" ]; then
    mkdir -p "$check"
    check=$(cd "$check" && pwd)
    bin=$check lib=$check security=$check cryptsetup=$check
    werror=-Werror
else
    bin=/usr/local/bin lib=/usr/local/lib/locachy security=/usr/lib/security cryptsetup=/usr/lib/cryptsetup
    werror=
    mkdir -p "$bin" "$lib" /usr/local/share/locachy
fi

# The base library (tools/base-library.sh): every base/*.c, with the CONFIG_*
# of the libraries installed (FreeType for what Terminus lacks, base/fontmatch.c;
# libinput for the framebuffer programs' pointer, as the shared compositor has
# it; NetworkManager and BlueZ for the bar; GIO for opening files; Wayland for
# windows on the shared display; Rime for the input method). Process 1 and the
# other static binaries link the musl build of the same sources, which has
# none of those libraries. Every file below is installed with its
# install_file or install_tree (an unchanged file keeps its inode).
. "$src/tools/base-library.sh"
base_features all
base_build "$b" gcc -O2 -march="$cpu" -Wall -Wextra $werror -D_GNU_SOURCE -I"$src/base/include" -I"$src/base"
base_build_musl "$b" musl-gcc -static -O2 -march="$cpu" -Wall -Wextra $werror \
    -I"$src/base/include" -I"$src/base" -isystem "$b/uapi"
# Every program alike: its sources and the anchors of the base features it has
# (HOOK_*), then $LIB (the base library, then the shared libraries, of which
# --as-needed keeps those it uses), then the libraries of its own.
base_program_flags "$b"
CC="gcc -O2 -march=$cpu -Wall -Wextra $werror -D_GNU_SOURCE $BASE_PROGRAM_CFLAGS"
LIB=$BASE_PROGRAM_LIBS
# The input method's programs (compiled with $IME_CFLAGS): Rime before the rest.
LIB_IME="$BASE_LINK $b/liblocachy.a $IME_LIBS $BASE_LIBS"
MUSL_CC="musl-gcc -static -O2 -march=$cpu $BASE_SEC $BASE_MUSL_LTO -Wall -Wextra $werror -I$src/base/include -I$src/base -isystem $b/uapi"
MUSL_LIB="-Wl,--gc-sections $b/liblocachy-musl.a"
# The programs that also open as windows on the shared display (term,
# settings, view, files, search, ...; LOCACHY_BACKEND=wayland, set only by the
# trusted window launcher): their data device and the theme's watch. Without
# the desktop module's Wayland libraries the base has no window backend, and
# they refuse a window request.
WIN="$HOOK_THEME"
[ -z "$BASE_WAYLAND" ] || WIN="$HOOK_THEME_WATCH $HOOK_WIN"
# build COMMAND...: one compile or link, run in the build pool (pool_run,
# tools/base-library.sh); build_wait: every build started has ended. A failure
# is a FAIL line naming the output and ends the build there (no build starts
# after one has failed); with --check the build goes on, so that one run shows
# every failure. An output outside the build directory (a program) is linked
# into $b/stage under its own path and put in its place once every build has
# ended (install_file): one that comes out the same leaves the installed file
# as it is.
failed=
: >"$b/staged"
build() {
    [ -n "$check" ] || [ -z "$POOL_FAILED" ] || build_wait
    _out= _prev= _n=$#
    for _arg in "$@"; do
        if [ "$_prev" = -o ]; then
            _out=${_arg##*/}
            case $_arg in
            "$b"/*) ;;
            *)
                mkdir -p "$b/stage${_arg%/*}"
                printf '%s\n' "$_arg" >>"$b/staged"
                _arg=$b/stage$_arg
                ;;
            esac
        fi
        _prev=$_arg
        set -- "$@" "$_arg"
    done
    shift "$_n"
    pool_run "$_out" "$@"
}
build_wait() {
    pool_wait
    [ -z "$POOL_FAILED" ] || printf 'FAIL build %s\n' $POOL_FAILED
    failed="$failed$POOL_FAILED"
    [ -n "$check" ] || [ -z "$failed" ] || exit 1
}

# Standard desktop window apps sharing files-prog.o and the full window hook set.
WIN_FULL="$WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN"
# opt_drop PATHS MESSAGE: a program not built: its stale files removed, and why.
opt_drop() { rm -f $1; echo "make: $2" >&2; }

# The objects programs link, first, in a batch of their own: files.c for the
# programs sharing files-prog.o, and the extended display's decoder, at -O3.
build $CC -c -o "$b/files-prog.o" "$src/progs/files.c"
EXTDISPLAY_PKGS="json-c libavcodec libavutil libswscale avahi-core"
if pkg-config --exists $EXTDISPLAY_PKGS; then
    VA_CFLAGS="" VA_LIBS=""
    if pkg-config --exists libva libva-drm; then
        VA_CFLAGS="-DCONFIG_EXTDISPLAY_VAAPI $(pkg-config --cflags libva libva-drm)"
        VA_LIBS=$(pkg-config --libs libva libva-drm)
        if pkg-config --exists gbm; then
            VA_CFLAGS="$VA_CFLAGS -DCONFIG_EXTDISPLAY_GBM $(pkg-config --cflags gbm)"
            VA_LIBS="$VA_LIBS $(pkg-config --libs gbm)"
        fi
    fi
    build $CC -O3 $VA_CFLAGS $(pkg-config --cflags $EXTDISPLAY_PKGS) -c "$src/progs/extdisplay-decode.c" -o "$b/extdisplay-decode.o"
fi
build_wait

# Then every program, in one batch: nothing below reads what another build
# of it makes.
# Process 1 (the switcher) runs in our initramfs before the root partition is
# mounted: linked statically (musl). It takes its place below like every
# program, the one before kept as init.prev.
if [ "$boot_mode" -eq 1 ] || [ -n "$check" ]; then
    build $MUSL_CC -o "$lib/init" "$src/init/init.c" "$src/init/apps.c" $HOOK_THEME $MUSL_LIB
fi

# Standard programs sharing files-prog.o + WIN_FULL + $LIB.
for spec in "files:files-main" "packages:packages" "firmware:firmware" "archive:archive"; do
    build $CC -o "$bin/${spec%%:*}" "$src/progs/${spec#*:}.c" "$b/files-prog.o" $WIN_FULL $LIB
done
build $CC -o "$bin/home" "$src/progs/home.c" "$b/files-prog.o" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
build $CC $IME_CFLAGS -o "$bin/term" "$src/progs/term.c" $WIN $HOOK_BASE $HOOK_BAR $LIB_IME
# settings reads JSON with json-c (always installed: systemd needs cryptsetup, which needs it).
build $CC -o "$bin/settings" "$src/progs/settings.c" "$b/files-prog.o" "$src/progs/auth.c" $WIN_FULL $LIB -lpam
build $CC -o "$bin/lock" "$src/progs/lock.c" "$src/progs/auth.c" "$src/progs/duress-shadow.c" \
    $HOOK_THEME $HOOK_BASE $HOOK_BAR $LIB -lpam -lcrypt
# PAM modules: shared objects whose base library symbols stay private (--exclude-libs).
PAM_FLAGS="-shared -fPIC -Wl,--exclude-libs,ALL"
build $CC $PAM_FLAGS -o "$security/pam_locachy_any.so" "$src/progs/pam_locachy_any.c" "$src/progs/auth.c" $LIB -lpam
build $CC $PAM_FLAGS -o "$security/pam_locachy_duress.so" "$src/progs/pam_locachy_duress.c" "$src/progs/duress-shadow.c" $LIB -lpam -lcrypt
build $CC -o "$bin/locachy-duress" "$src/progs/locachy-duress.c" "$src/progs/duress-shadow.c" $LIB -lcrypt

# Single-source helpers: $LIB, and the pkg-config packages they need, if any
# (out:src:pkgs).
for spec in \
    "$bin/locachy-seat:progs/seat.c:" \
    "$bin/poweroff:progs/poweroff.c:" \
    "$lib/power-supply-ac:progs/power-supply-ac.c:" \
    "$lib/gpu-route:progs/gpu-route.c:" \
    "$lib/orientation:progs/orientation.c:" \
    "$lib/locachy-config:progs/locachy-config.c:" \
    "$lib/files-cloud-list:progs/files-cloud-list.c:" \
    "$lib/container-documents:progs/container-documents.c:" \
    "$lib/link-connect:link/link-connect.c:" \
    "$lib/archive-worker:progs/archive-worker.c:libarchive libcrypto" \
    "$lib/locachy-jobs:progs/locachy-jobs.c:libcrypto" \
    "$lib/locachy-docs:progs/locachy-docs.c:gio-unix-2.0 libcrypto" \
    "$lib/keytable:progs/keytable.c:xkbcommon"; do
    _out=${spec%%:*}; _rest=${spec#*:}; _c=${_rest%%:*}; _pkgs=${_rest#*:}
    build $CC ${_pkgs:+$(pkg-config --cflags $_pkgs)} -o "$_out" "$src/$_c" $LIB ${_pkgs:+$(pkg-config --libs $_pkgs)}
done
build $CC -o "$lib/drives" "$src/progs/drives.c" $LIB -lblkid
build $CC -Wno-sign-compare -U_GNU_SOURCE -o "$lib/gen_init_cpio" "$src/tools/gen_init_cpio.c" $LIB
build $CC $(pkg-config --cflags libcrypto) -o "$lib/battery-history" "$src/progs/battery-history.c" \
    "$src/progs/battery-controller.c" "$src/progs/battery-tflite.c" $LIB $(pkg-config --libs libcrypto)

# Global search (tools/SEARCH.md): SQLite/FTS5 daemon, sandboxed docscan, and search UI.
if pkg-config --exists sqlite3; then
    build $CC $(pkg-config --cflags sqlite3) -o "$lib/locachy-searchd" \
        "$src/progs/locachy-searchd.c" "$src/progs/search-index.c" $LIB $(pkg-config --libs sqlite3)
else
    opt_drop "$lib/locachy-searchd" "locachy-searchd not built: sqlite3 is not installed"
fi
if pkg-config --exists libarchive; then
    DOCSCAN_MUPDF_CFLAGS="" DOCSCAN_MUPDF_LIBS=""
    if pkg-config --exists mupdf; then
        DOCSCAN_MUPDF_CFLAGS=$(pkg-config --cflags mupdf) DOCSCAN_MUPDF_LIBS=$(pkg-config --libs mupdf)
    elif [ -f /usr/include/mupdf/fitz.h ]; then
        DOCSCAN_MUPDF_LIBS="-lmupdf"
    else
        DOCSCAN_MUPDF_CFLAGS="-DDOCSCAN_NO_MUPDF"
    fi
    build $CC $(pkg-config --cflags libarchive) $DOCSCAN_MUPDF_CFLAGS -o "$bin/locachy-docscan" \
        "$src/progs/locachy-docscan.c" $LIB $(pkg-config --libs libarchive) $DOCSCAN_MUPDF_LIBS
else
    opt_drop "$bin/locachy-docscan" "locachy-docscan not built: libarchive is not installed"
fi
[ ! -f "$src/progs/search.c" ] || \
    build $CC $IME_CFLAGS -o "$bin/search" "$src/progs/search.c" $WIN_FULL -Wl,-u,clipboard_get $LIB_IME

# The document viewer: view on the screen, view-render in a sandbox of its own.
VIEW_PKGS="libspectre libheif libjxl libwebp libwebpdemux libarchive ddjvuapi MagickWand libraw"
if pkg-config --exists libpng $VIEW_PKGS && [ -f /usr/include/mupdf/fitz.h ] && [ -f /usr/include/chm_lib.h ]; then
    build $CC $(pkg-config --cflags $VIEW_PKGS) -o "$lib/view-render" "$src/progs/view-render.c" "$src/progs/view-image.c" \
        $LIB $(pkg-config --libs $VIEW_PKGS) -lmupdf -lchm
    build $CC $IME_CFLAGS -o "$bin/view" "$src/progs/view.c" "$src/progs/view-layout.c" "$src/progs/view-client.c" \
        "$b/files-prog.o" $WIN_FULL $LIB_IME
else
    opt_drop "$bin/view $lib/view-render" "view not built: libpng, libmupdf, djvulibre, libspectre, libheif, libjxl, libwebp, imagemagick, libarchive, libraw, chmlib are not all installed"
fi

# The text editor, with tree-sitter grammars (dlopen'ed).
if pkg-config --exists tree-sitter libpcre2-8 json-glib-1.0; then
    build $CC $IME_CFLAGS $(pkg-config --cflags json-glib-1.0) -o "$bin/edit" \
        "$src"/progs/edit.c "$src"/progs/edit-buffer.c "$src"/progs/edit-doc.c "$src"/progs/edit-file.c \
        "$src"/progs/edit-search.c "$src"/progs/edit-syntax.c "$src"/progs/edit-tree.c "$src"/progs/edit-layout.c \
        "$src"/progs/edit-lsp.c "$src"/progs/edit-session.c "$src"/progs/edit-filesearch.c \
        "$b/files-prog.o" $WIN_FULL $LIB_IME -ltree-sitter -lpcre2-8 $(pkg-config --libs json-glib-1.0)
else
    opt_drop "$bin/edit" "edit not built: tree-sitter, pcre2 and json-glib are not all installed"
fi

# Native PipeWire audio mixer (tools/AUDIO.md).
case " $BASE_HAVE " in
*" CONFIG_PIPEWIRE "*) build $CC -o "$bin/mixer" "$src/progs/mixer.c" $WIN $HOOK_BASE $HOOK_BAR $LIB ;;
*) opt_drop "$bin/mixer" "mixer not built: libpipewire-0.3 is not installed" ;;
esac

# Extended display receiver and broker (tools/EXTDISPLAY.md); its decoder
# (VA_CFLAGS, VA_LIBS) is built above.
if pkg-config --exists $EXTDISPLAY_PKGS; then
    build $CC $VA_CFLAGS $(pkg-config --cflags $EXTDISPLAY_PKGS) -o "$lib/extdisplay-worker" "$src/progs/extdisplay-worker.c" \
        "$src/progs/extdisplay-protocol.c" "$b/extdisplay-decode.o" $LIB $(pkg-config --libs $EXTDISPLAY_PKGS) $VA_LIBS
    build $CC -o "$bin/extdisplay" "$src/progs/extdisplay.c" "$src/progs/extdisplay-setup.c" \
        "$src/progs/extdisplay-client.c" "$src/progs/extdisplay-protocol.c" \
        $HOOK_THEME $HOOK_BASE $HOOK_BAR -Wl,-u,base_raw_emit $LIB
else
    opt_drop "$bin/extdisplay $lib/extdisplay-worker" "extdisplay not built: json-c, Avahi and FFmpeg (libavcodec, libavutil, libswscale) are not all installed"
fi
# Pairing by code (SPAKE2+) uses Botan's C FFI (extdisplay-pair.c) in both the
# broker and the sender.
if pkg-config --exists $EXTDISPLAY_PKGS openssl botan-3; then
    build $CC $(pkg-config --cflags avahi-core) -o "$lib/extdisplay-advertise" "$src/progs/extdisplay-advertise.c" \
        $LIB $(pkg-config --libs avahi-core)
    build $CC $(pkg-config --cflags openssl botan-3) -o "$lib/extdisplay-broker" "$src/progs/extdisplay-broker.c" "$src/progs/extdisplay-broker-net.c" \
        "$src/progs/extdisplay-broker-pump.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-discovery.c" \
        "$src/progs/extdisplay-pair.c" "$src/progs/extdisplay-protocol.c" $LIB $(pkg-config --libs openssl botan-3)
    if [ -n "$BASE_WAYLAND" ]; then
        build $CC $VA_CFLAGS $(pkg-config --cflags $EXTDISPLAY_PKGS openssl botan-3 xkbcommon wayland-client) \
            -o "$bin/locachy-extdisplay-send" "$src/progs/extdisplay-sender.c" "$src/progs/extdisplay-encode.c" "$src/progs/extdisplay-broker-tls.c" \
            "$src/progs/extdisplay-protocol.c" "$src/progs/extdisplay-pair.c" $LIB \
            $(pkg-config --libs $EXTDISPLAY_PKGS openssl botan-3 xkbcommon wayland-client) $VA_LIBS
    else
        opt_drop "$bin/locachy-extdisplay-send" "locachy-extdisplay-send not built: desktop module not installed"
    fi
else
    opt_drop "$lib/extdisplay-broker $lib/extdisplay-advertise $bin/locachy-extdisplay-send" \
        "extdisplay-broker not built: json-c, Avahi, FFmpeg, OpenSSL and Botan 3 are not all installed"
fi

# Cross-machine peripheral exchange daemon and CLI (tools/PERIPHERALS.md).
if pkg-config --exists json-c openssl; then
    PERIPH_CFLAGS=$(pkg-config --cflags json-c openssl)
    PERIPH_LIBS=$(pkg-config --libs json-c openssl)
    if pkg-config --exists libpipewire-0.3; then
        PERIPH_CFLAGS="$PERIPH_CFLAGS -DCONFIG_PERIPH_PIPEWIRE $(pkg-config --cflags libpipewire-0.3)"
        PERIPH_LIBS="$PERIPH_LIBS $(pkg-config --libs libpipewire-0.3)"
    fi
    if pkg-config --exists libavcodec libavutil libswscale; then
        PERIPH_CFLAGS="$PERIPH_CFLAGS -DCONFIG_PERIPH_FFMPEG $(pkg-config --cflags libavcodec libavutil libswscale)"
        PERIPH_LIBS="$PERIPH_LIBS $(pkg-config --libs libavcodec libavutil libswscale)"
    fi
    build $CC $PERIPH_CFLAGS -o "$lib/periphd" "$src/progs/periphd.c" "$src/progs/periph-hid.c" \
        "$src/progs/periph-cam.c" $LIB $PERIPH_LIBS
else
    opt_drop "$lib/periphd $bin/locachy-periph" "periphd not built: json-c and openssl are not both installed"
fi

# Static musl container helpers: app-init (foreign distro PID 1) and xdg-open.
[ ! -f "$src/progs/app-init.c" ] || build $MUSL_CC -o "$lib/app-init" "$src/progs/app-init.c" $MUSL_LIB
build $MUSL_CC -o "$lib/xdg-open" "$src/progs/xdg-open.c" $MUSL_LIB
build $CC -o "$lib/locachy-net-udev" "$src/progs/net-udev.c" $LIB

# The shared compositor's host clients (Wayland).
if [ -n "$BASE_WAYLAND" ]; then
    build $CC -o "$lib/clipboard" "$src/progs/clipboard.c" $LIB
    build $CC -o "$lib/labwc-control" "$src/progs/labwc-control.c" $LIB
    build $CC -o "$lib/appearance-portal" "$src/progs/appearance-portal.c" $LIB
    build $CC -o "$lib/locachy-foot" "$src/progs/locachy-foot.c" -Wl,-u,theme_get $LIB
    build $CC $IME_CFLAGS -o "$bin/locachy-bar" "$src/progs/bar.c" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB_IME
    build $CC -o "$bin/locachy-overview" "$src/progs/overview.c" $HOOK_THEME_WATCH $HOOK_BASE $LIB
    case " $BASE_HAVE " in
    *" CONFIG_PNG "*) build $CC -o "$bin/locachy-shot" "$src/progs/shot.c" $HOOK_THEME_WATCH $HOOK_BASE $HOOK_OPEN $LIB ;;
    *) opt_drop "$bin/locachy-shot" "locachy-shot not built: libpng is not installed" ;;
    esac
else
    opt_drop "$lib/clipboard $lib/labwc-control $lib/appearance-portal $lib/locachy-foot $bin/locachy-bar $bin/locachy-overview $bin/locachy-shot" \
        "Wayland clients not built (desktop module not installed)"
fi
case " $BASE_HAVE " in
*" CONFIG_GIO "*)
    build $CC -o "$lib/gaming-dbus" "$src/progs/gaming-dbus.c" $LIB
    build $CC -o "$lib/power-dbus" "$src/progs/power-dbus.c" $LIB
    ;;
*)
    opt_drop "$lib/gaming-dbus $lib/power-dbus" "gaming-dbus/power-dbus not built: gio-2.0 is not installed"
    ;;
esac
if pkg-config --exists libcryptsetup json-c openssl; then
    install -d -m 755 "$cryptsetup"
    build $CC $PAM_FLAGS $(pkg-config --cflags libcryptsetup openssl) \
        "$src/progs/token-tpm12.c" -Wl,--version-script="$src/progs/token-tpm12.sym" \
        $LIB $(pkg-config --libs libcryptsetup openssl) -o "$cryptsetup/libcryptsetup-token-locachy-tpm12.so"
fi
# Every build has ended before anything is installed or run.
build_wait
# The programs, each into its place. Process 1 too: it may be running from
# that file and replace itself from it, so never written over (init.new, then
# one rename); the prior binary is also kept as init.prev for diagnostics
# while live re-exec fallback uses the running binary's own open fd.
while IFS= read -r _dest; do
    case " $failed " in *" ${_dest##*/} "*) continue ;; esac
    if [ "$_dest" = "$lib/init" ]; then
        install_file --keep-prev 755 "$b/stage$_dest" "$_dest"
    else
        install_file 755 "$b/stage$_dest" "$_dest"
    fi
done <"$b/staged"
case " $failed " in *" poweroff "*) ;; *) ln -sfn poweroff "$bin/reboot" ;; esac
case " $failed " in *" periphd "*) ;; *) [ ! -x "$lib/periphd" ] || ln -sfn /usr/local/lib/locachy/periphd "$bin/locachy-periph" ;; esac

if [ -n "$check" ]; then
    if [ -n "$failed" ]; then
        echo "FAIL make.sh --check: not built:$failed"
        exit 1
    fi
    echo "PASS make.sh --check: the base library (glibc, musl), every program and process 1 built in $check with -Werror; the system is unchanged"
    exit 0
fi

# For locachy-pkg, which builds it again after updates, and locachy-repos.
echo "$level" >"$b/level"
echo "$cpu" >"$b/cpu"
install_file 644 "$b/level" "$lib/level"
install_file 644 "$b/cpu" "$lib/cpu"
# Files of programs no longer built (an earlier name of the extended display's
# receiver, note): removed, so nothing stale stays.
rm -f /usr/local/bin/kvm "$lib/kvm-worker" "$lib/kvm-broker" /usr/local/bin/note
# The text editor's data, where it is built: the queries the grammar packages
# leave out (edit/queries, their upstream files) and its language catalog.
if [ -x /usr/local/bin/edit ]; then
    mkdir -p "$b/tree/edit/queries"
    cp -R "$src/edit/queries/." "$b/tree/edit/queries/"
    install -m 644 "$src/progs/edit-languages.json" "$b/tree/edit/languages.json"
    install_tree "$b/tree/edit" /usr/local/share/locachy/edit
else
    rm -rf /usr/local/share/locachy/edit
fi

# The system's name, in place of the (unowned) symlink to Arch's.
install_file 644 "$src/link/os-release" /etc/os-release
# The framebuffer programs that open files (open.c's program:NAME): the
# .desktop file of each that is built (its Exec). rc.conf's program_NAME
# entries for them are offered with its defaults below.
mkdir -p "$b/tree/applications"
for desktop in "$src"/link/applications/*.desktop; do
    program=$(sed -n 's/^Exec=\([^ ]*\).*/\1/p' "$desktop" | head -n 1)
    [ ! -x "$program" ] || install -m 644 "$desktop" "$b/tree/applications/"
done
# view's types are its renderer's one table (progs/view-proto.h's
# VIEW_MIMETYPES, which view-render --mimetypes prints).
if [ -f "$b/tree/applications/view.desktop" ]; then
    types=$("$lib/view-render" --mimetypes) && [ -n "$types" ] ||
        { echo "make: $lib/view-render --mimetypes gave no types: view.desktop cannot say what view opens" >&2; exit 1; }
    sed -i '/^MimeType=/d' "$b/tree/applications/view.desktop"
    printf 'MimeType=%s\n' "$types" >>"$b/tree/applications/view.desktop"
fi
install_tree "$b/tree/applications" /usr/local/share/applications/locachy
[ -e /etc/locachy/packages ] || install -D -m 644 "$src/packages" /etc/locachy/packages
python3 -I "$src/link/migrate-audio-packages" /etc/locachy/packages
python3 -I "$src/link/declare-packages" "$src" /etc/locachy/packages
# Containers: their configurations (/etc/locachy/containers/NAME.conf, the
# user's) and the presets to choose from: the host programs' (ours, replaced
# each time) and the app presets' catalog (from their own repository, which
# a system update never replaces). A system from before that catalog keeps
# the app presets it had in it until the first from there.
mkdir -p /etc/locachy/containers
# Retired shipped presets (no longer a host="1" preset in this source): keep
# each old installed preset as the merge base for an existing configuration so
# a move to the app catalog preserves user config and data cleanly.
for old in /usr/local/share/locachy/containers/*.conf; do
    [ -f "$old" ] || continue
    base=${old##*/}
    if [ -f "$src/containers/$base" ] && grep -q '^host="1"' "$src/containers/$base"; then
        continue
    fi
    if [ -f "/etc/locachy/containers/$base" ] && [ ! -e "/var/lib/locachy/apps/baseline/$base" ]; then
        install -d /var/lib/locachy/apps/baseline
        install -m 644 "$old" "/var/lib/locachy/apps/baseline/$base"
    fi
    ! grep -q '^host="1"' "$old" || rm -f "$old"
done
if python3 -I "$src/link/locachy_apps.py" bootstrap /usr/local/share/locachy/containers; then
    rm -rf /usr/local/share/locachy/containers
else
    # Kept, not lost: the next run tries again.
    echo "make: app presets: no catalog made from the presets before; they stay in /usr/local/share/locachy/containers until one is" >&2
fi
install -d /usr/local/share/locachy/containers
for preset in "$src"/containers/*.conf; do
    ! grep -q '^host="1"' "$preset" || install -m 644 "$preset" /usr/local/share/locachy/containers/
done
# Machine profiles, and their driver or device-firmware packages: each
# subdirectory with its own dkms.conf (an out-of-tree module in DKMS form,
# tools/GPU-HARDWARE.md) or firmware.conf (a declarative device-firmware
# package), as it is: folders 755, regular files 644, nothing else.
machines=/usr/local/share/locachy/machines
if [ -d "$src/machines" ]; then
    stage=$b/tree/machines
    install -d -m 755 "$stage"
    install -m 644 "$src"/machines/*.conf "$stage"/
    for pkg in "$src"/machines/*/; do
        pkg=${pkg%/}
        [ -d "$pkg" ] || continue
        if [ -L "$pkg" ] || { [ ! -f "$pkg/dkms.conf" ] && [ ! -f "$pkg/firmware.conf" ]; }; then
            echo "make: machines/${pkg##*/}: not a driver package or firmware package (a folder with dkms.conf or firmware.conf); skipped" >&2
            continue
        fi
        dest=$stage/${pkg##*/}
        find "$pkg" -type d | while IFS= read -r d; do install -d -m 755 "$dest${d#"$pkg"}"; done
        find "$pkg" -type f | while IFS= read -r f; do install -m 644 "$f" "$dest${f#"$pkg"}"; done
        find "$pkg" ! -type d ! -type f | while IFS= read -r o; do
            echo "make: machines/${pkg##*/}${o#"$pkg"}: not a regular file; skipped" >&2
        done
    done
    install_tree "$stage" "$machines"
fi
# Host programs (host="1"): their packages are the host's (the manifest), so
# their configurations come with the system once the package is there, unless
# the user has one.
for preset in "$src"/containers/*.conf; do
    grep -q '^host="1"' "$preset" || continue
    base=${preset##*/}
    package=$(sed -n 's/^package="\(.*\)"$/\1/p' "$preset")
    if pacman -Q "$package" >/dev/null 2>&1; then
        if [ ! -e "/etc/locachy/containers/$base" ]; then
            install -m 644 "$preset" /etc/locachy/containers/
            echo "make: host program $base"
        fi
    elif [ -f "/etc/locachy/containers/$base" ] && [ ! -L "/etc/locachy/containers/$base" ] &&
         cmp -s "$preset" "/etc/locachy/containers/$base"; then
        rm -f "/etc/locachy/containers/$base"
        echo "make: removed uninstalled host program $base"
    fi
done
install -d -m 0700 /var/lib/locachy/containers /var/lib/locachy/firmware
# A container made before its configuration had a file of its own: its cmd,
# net and packages (in /var/lib/locachy/containers/NAME) become NAME.conf.
for d in /var/lib/locachy/containers/*; do
    name=${d##*/}
    conf=/etc/locachy/containers/$name.conf
    [ -f "$d/cmd" ] && [ ! -e "$conf" ] || continue
    cmd_val=$(head -n 1 "$d/cmd")
    set -- "command=$cmd_val"
    [ "$(cat "$d/net" 2>/dev/null)" != 1 ] || set -- "$@" "network=1"
    [ ! -f "$d/packages" ] || set -- "$@" "packages=$(tr '\n' ' ' <"$d/packages" | sed 's/ *$//')"
    python3 -I "$src/link/locachy_config.py" change "$conf" -- "$@"
    rm -f "$d/cmd" "$d/net" "$d/packages"
    echo "make: container $name: its configuration is now $conf"
done
# A configuration from before package, extras and arguments: its packages
# become package (the first) and extras (the others), a command with
# arguments becomes command and arguments.
migrate_conf() { # CONF
    _cfg_helper=${LOCACHY_CONFIG:-$src/link/locachy_config.py}
    python3 -I -B - "$_cfg_helper" "$1" <<'PY'
import importlib.util, sys
from pathlib import Path

helper = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(helper.parent))
spec = importlib.util.spec_from_file_location("locachy_config", helper)
cfg = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cfg)

path = sys.argv[2]
changes = {}
def migrate(raw):
    changes.clear()
    values = cfg.parse_conf_text(raw.decode("utf-8", "surrogateescape")) if raw is not None else {}
    if "packages" in values and "package" not in values:
        package, _, extras = values["packages"].partition(" ")
        changes.update(
            packages=None,
            package=package.encode("utf-8", "surrogateescape"),
            extras=extras.encode("utf-8", "surrogateescape"),
        )
    command, sep, args = values.get("command", "").partition(" ")
    if sep and "arguments" not in values:
        changes.update(
            command=command.encode("utf-8", "surrogateescape"),
            arguments=args.encode("utf-8", "surrogateescape"),
        )
    return cfg.edit_conf_bytes(raw, changes) if changes else cfg.UNCHANGED

if cfg.transaction(path, migrate):
    print(f"make: {path}: migrated {', '.join(k for k, v in changes.items() if v is not None)}")
PY
}
for conf in /etc/locachy/containers/*.conf; do
    [ ! -f "$conf" ] || migrate_conf "$conf"
done
install_file 644 "$src/base/rime/mode-labels.conf" /usr/local/share/locachy/ime-mode-labels.conf
# The interface's translations: each catalog of po/LINGUAS,
# checked and compiled (into the build directory, then each into its place:
# programs map their catalog), and its locale generated (locale.gen, locale-gen).
rm -rf /usr/local/share/locachy/locale
host_locale() {
    local lang=$1
    if ! locale -a | grep -qix "$lang\.utf-\?8"; then
        sed -i "s/^#[[:space:]]*\($lang\.UTF-8 UTF-8\)/\1/" /etc/locale.gen
        grep -q "^$lang\.UTF-8 UTF-8" /etc/locale.gen || echo "$lang.UTF-8 UTF-8" >>/etc/locale.gen
        locale-gen
    fi
}
base_translations "$b/tree/locale" host_locale
[ ! -d "$b/tree/locale" ] || install_tree --keep "$b/tree/locale" /
for script in "$src"/link/*; do
    [ -f "$script" ] || continue
    if head -n 1 "$script" | grep -q '^#!.*\(ba\)\?sh'; then
        bash -n "$script" || { echo "make: $script: syntax error; nothing of link/ installed" >&2; exit 1; }
    fi
done
# Scripts installed into $lib (same basename) and /usr/local/bin (same basename).
# (The package and input method hooks' scripts and the hooks: install-pkg-tools.)
for f in link-client user-shell network-client audio-client bluetooth-client \
    tailscale-client tailnet-ssh-client clash-client tor-client tor-enforce rclone-client \
    udev-client bus-client ntp-client timezone-client code-oss locachy-steam compute-client \
    locachy-pacman-guard locachy-modules-preserve gestures gaming-session; do
    install_file 755 "$src/link/$f" "$lib/$f"
done
for f in locachy-tpm locachy-security locachy-firmware locachy-app locachy-net \
    locachy-setup locachy-boot locachy-efi locachy-storage locachy-pair locachy-compute \
    locachy-winmaint locachy-winiso locachy-gpu-unlock locachy-gpu-power \
    locachy-gpu-graphics locachy-nvidia locachy-battery-model; do
    install_file 755 "$src/link/$f" "/usr/local/bin/$f"
done
install_file 755 "$src/link/locachy-face-camera" /usr/local/bin/locachy-face-camera
install_file 644 "$src/link/modules.json" /usr/local/share/locachy/modules.json
install_file 644 "$src/link/gpu-drivers.json" /usr/local/share/locachy/gpu-drivers.json
install_file 644 "$src/link/labwc-xinitrc" /etc/locachy/labwc/xinitrc
# Configs, hooks, udev/PAM/portal files, and renamed executables (mode:src_rel:dest).
for spec in \
    "644:50-locachy-bluetooth.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-bluetooth.conf" \
    "644:50-locachy-access.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-access.conf" \
    "644:50-locachy-cameras.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-cameras.conf" \
    "644:50-locachy-sockets.conf:/etc/pipewire/pipewire.conf.d/50-locachy-sockets.conf" \
    "644:50-locachy-pulse.conf:/etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf" \
    "644:locachy-audio.sysusers:/usr/local/lib/sysusers.d/locachy-audio.conf" \
    "644:locachy-gamepad.sysusers:/usr/local/lib/sysusers.d/locachy-gamepad.conf" \
    "644:50-locachy-sysctl.conf:/usr/local/lib/sysctl.d/50-locachy.conf" \
    "644:50-locachy-pm.conf:/usr/local/lib/modprobe.d/50-locachy-pm.conf" \
    "755:network-client-sleep:$lib/system-sleep/network-client" \
    "755:battery-sleep-hook:$lib/system-sleep/battery-history" \
    "755:compute-shutdown:$lib/shutdown.d/compute" \
    "644:85-locachy-pm.rules:/usr/local/lib/udev/rules.d/85-locachy-pm.rules" \
    "644:90-locachy-network.rules:/usr/local/lib/udev/rules.d/90-locachy-network.rules" \
    "644:91-locachy-cameras.rules:/usr/local/lib/udev/rules.d/91-locachy-cameras.rules" \
    "644:93-locachy-gamepads.rules:/usr/local/lib/udev/rules.d/93-locachy-gamepads.rules" \
    "644:94-locachy-backlight.rules:/usr/local/lib/udev/rules.d/94-locachy-backlight.rules" \
    "644:portals.conf:/usr/local/share/locachy/container-config/xdg-desktop-portal/portals.conf" \
    "644:locachy.portal:/usr/local/share/locachy/container-data/xdg-desktop-portal/portals/locachy.portal" \
    "644:org.freedesktop.impl.portal.desktop.locachy.service:/usr/local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.locachy.service" \
    "644:org.freedesktop.login1.locachy.conf:/etc/dbus-1/system.d/org.freedesktop.login1.locachy.conf" \
    "644:NetworkManager.conf:/etc/NetworkManager/conf.d/30-locachy-network.conf" \
    "644:64-locachy-cjk-prefer.conf:/etc/fonts/conf.d/64-locachy-cjk-prefer.conf" \
    "644:50-locachy-foot-term.conf:/etc/ssh/ssh_config.d/50-locachy-foot-term.conf" \
    "644:battery-adaptive-manifest.json:/usr/local/share/locachy/battery/manifest.json" \
    "644:90-locachy-boot.hook:/etc/pacman.d/hooks/90-locachy-boot.hook" \
    "644:91-locachy-rebuild.hook:/etc/pacman.d/hooks/91-locachy-rebuild.hook" \
    "644:89-locachy-pacman-guard.hook:/etc/pacman.d/hooks/89-locachy-pacman-guard.hook" \
    "644:10-locachy-modules-pre.hook:/etc/pacman.d/hooks/10-locachy-modules-pre.hook" \
    "644:10-locachy-modules-post.hook:/etc/pacman.d/hooks/10-locachy-modules-post.hook" \
    "644:pam.d/locachy-lock:/etc/pam.d/locachy-lock" \
    "644:pam.d/locachy-lock-fingerprint:/etc/pam.d/locachy-lock-fingerprint" \
    "644:pam.d/locachy-lock-face:/etc/pam.d/locachy-lock-face" \
    "644:pam.d/locachy-tailnet-ssh:/etc/pam.d/locachy-tailnet-ssh" \
    "644:libinput-gestures.conf:/etc/locachy/libinput-gestures.conf" \
    "644:labwc-rc.xml:/etc/locachy/labwc/rc.xml" \
    "644:container-bus.conf:/usr/local/share/locachy/container-bus.conf" \
    "644:docs-bus.conf:/usr/local/share/locachy/docs-bus.conf"; do
    _mode=${spec%%:*}; _rest=${spec#*:}; _src=${_rest%%:*}; _dst=${_rest#*:}
    install_file "$_mode" "$src/link/$_src" "$_dst"
done
if [ -r /usr/local/lib/sysusers.d/locachy-gamepad.conf ] && command -v systemd-sysusers >/dev/null 2>&1; then
    systemd-sysusers /usr/local/lib/sysusers.d/locachy-gamepad.conf || true
fi
sh "$src/link/install-pkg-tools" "$src"
user=$(getent passwd 1000 | cut -d: -f1 || true)
if [ -n "$user" ]; then
    printf 'Defaults env_keep += "COLORTERM LOCACHY_TTY_MODE"\n%s ALL=(ALL:ALL) ALL\n' "$user" >"$b/10-locachy-user"
    chmod 0440 "$b/10-locachy-user"
    if visudo -cqf "$b/10-locachy-user"; then
        install_file 440 "$b/10-locachy-user" /etc/sudoers.d/10-locachy-user
    else
        echo "make: sudo for $user not set (visudo refused it)" >&2
    fi
fi
rm -rf /var/lib/locachy/builder/upper /var/lib/locachy/builder/work /var/lib/locachy/builder/merged \
    /var/lib/locachy/builder/host /.cache/mesa_shader_cache /.cache/dconf /.config/pikaur.conf /.config/pulse
for d in /.cache/pikaur /root/.cache/pikaur; do
    [ ! -d "$d" ] || [ "$(stat -c %U "$d")" != nobody ] || rm -rf "$d"
done
rmdir /.cache /.config 2>/dev/null || true
install -d "$lib/host-bin"
ln -sfn ../xdg-open "$lib/host-bin/xdg-open"
if [ -d /run/locachy/compute ] && [ ! -L /run/locachy/compute ] && [ ! -e /run/locachy/compute/migrate.lock ]; then
    python3 -I -c 'import os; fd = os.open("/run/locachy/compute/migrate.lock", os.O_RDONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644); os.fchmod(fd, 0o644); os.close(fd)'
fi
rm -f /etc/locachy/labwc/menu.xml
# Reconcile rc.conf defaults once per key (/var/lib/locachy/offered-rc.json).
mkdir -p /etc/locachy /var/lib/locachy
python3 -I - "$src" >"$b/rc-changes" <<'PY'
import json, os, subprocess, sys
from pathlib import Path
import locachy_config as config

src, rc, RECORD = Path(sys.argv[1]), Path(config.RC_CONF), Path("/var/lib/locachy/offered-rc.json")
BEFORE = {"service_session_bus", "service_system_bus", "service_clipboard", "service_documents",
          "program_firmware", "service_battery", "service_jobs", "service_search", "search_docs",
          "key_search", "power_profile", "zram", "program_view", "program_edit", "program_archive",
          "program_bluetooth", "gpu_graphics_policy", "repos_rank_days", "service_repos_rank"}
RETIRED = {"key_home": "Super+Esc Ctrl+Alt+Esc Ctrl+Alt+Super ThinkVantage"}

installed = lambda val: (not (words := val.split()) or not words[0].startswith("/") or os.access(words[0], os.X_OK)) and all(
    os.path.exists(word) for word in words if word.startswith("/"))

shipped = (src / "rc.conf").read_bytes()
offers = dict(config.parse_conf_text(shipped.decode("utf-8")))
packages = set(subprocess.run(["pacman", "-Qq"], check=True, capture_output=True, text=True).stdout.split())
for module in json.loads((src / "link/modules.json").read_text(encoding="utf-8")).values():
    if (module.get("packages") or [None])[0] in packages:
        for key, value in (module.get("rc") or {}).items():
            offers.setdefault(key, value)
for desktop in sorted((src / "link/applications").glob("*.desktop")):
    for line in desktop.read_text(encoding="utf-8").splitlines():
        if line.startswith("Exec="):
            offers.setdefault("program_" + desktop.stem, line[5:].split()[0])
            break
if not rc.exists():
    try:
        config.compare_exchange(rc, None, shipped)
        print("make: rc.conf: made from this source's")
    except config.ConflictError:
        pass
try:
    known = json.loads(RECORD.read_text(encoding="utf-8"))["offered"]
except FileNotFoundError:
    current = config.read_conf_file(rc)
    known = {key: value for key, value in offers.items() if key in current or (installed(value) and key not in BEFORE)}
except (ValueError, KeyError) as exc:
    sys.exit(f"make: {RECORD} cannot be read ({exc}); remove it to have every default offered once more")

mac, values = None, config.read_conf_file(rc)
if "service_link" in values and "debug_link_mac" not in values and (dev := config.read_rc(rc).get("debug_link_interface", "")):
    found = subprocess.run(["nsenter", "-t", "1", "-n", str(src / "link/network-client"), "--address", dev], capture_output=True, text=True)
    mac = found.stdout.strip() if found.returncode == 0 else None

for _ in range(20):
    original = rc.read_bytes()
    current = config.parse_conf_text(original.decode("utf-8", "replace"))
    adds = [(k, v) for k, v in offers.items() if installed(v) and k not in current and k not in known]
    updates = [(k, v) for k, v in offers.items() if installed(v) and k in known and known[k] != v and current.get(k) == known[k]]
    removes = [k for k, v in offers.items() if not installed(v) and k in known and current.get(k) in (v, known[k])]
    retired = sorted({k for k, v in [*known.items(), *RETIRED.items()] if k not in offers and current.get(k) == v})
    if mac and "service_link" in current and "debug_link_mac" not in current:
        adds.append(("debug_link_mac", mac))
    if not (adds or updates or removes or retired):
        break
    try:
        config.update(rc, adds + updates + [(k, None) for k in removes + retired], expected=original)
        break
    except config.ConflictError:
        continue
else:
    sys.exit("make: rc.conf: changed by another writer 20 times in a row; its defaults were not applied")

for k, v in adds + updates:
    if k in offers:
        known[k] = v
for k in removes + retired:
    known.pop(k, None)
for k, v in offers.items():
    if k in known and known[k] != v and installed(v) and current.get(k) != known[k]:
        known[k] = v
    if k in current and k not in removes:
        known.setdefault(k, v)
config.atomic_write_bytes(RECORD, (json.dumps({"offered": dict(sorted(known.items()))}, indent=1) + "\n").encode())
for k, _ in adds: print(f"make: rc.conf: {k} added")
for k, _ in updates: print(f"make: rc.conf: {k} updated")
for k in removes: print(f"make: rc.conf: {k} taken out ({offers[k]}: not installed)")
for k in retired: print(f"make: rc.conf: {k} taken out (no longer a default of this source)")
if any(k.startswith("service_") for k in [k for k, _ in adds + updates] + removes + retired):
    print("services-changed")
PY
grep -v '^services-changed$' "$b/rc-changes" || true
if grep -qx services-changed "$b/rc-changes" && [ "$(stat -L -c %d:%i / 2>/dev/null)" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null)" ]; then
    p1=$(readlink /proc/1/exe 2>/dev/null || true)
    [ "$p1" != /init ] && [ "$p1" != "$lib/init" ] || kill -HUP 1
fi
# The fonts and key tables, made in the build directory, then each into its
# place (programs map them).
base_fonts "$b/tree/fonts"
install_tree --keep "$b/tree/fonts" /
rm -f /usr/local/share/locachy/font-small.psf /usr/local/share/locachy/font-bar.psf
keymap=$("$lib/locachy-config" rc get --default us keymap)
keymap=${keymap#keymap=}
lang=$(sed -n 's/^LANG="\{0,1\}\([^"]*\)"\{0,1\}$/\1/p' /etc/locale.conf 2>/dev/null | tail -n 1)
if LC_ALL=${lang:-C} "$lib/keytable" "${keymap:-us}" "$b/keymap.table"; then
    install_file 644 "$b/keymap.table" /usr/local/share/locachy/keymap.table
else
    rm -f /usr/local/share/locachy/keymap.table
    echo "make: no key table for keymap ${keymap:-us}: keys type US" >&2
fi
mkdir -p "$b/tree/keymaps"
if [ -f /etc/locachy/keyboards.conf ]; then
    for k in $(awk '!/^#/ && NF >= 2 { print $2 }' /etc/locachy/keyboards.conf | sort -u); do
        case $k in .*|*[!A-Za-z0-9._-]*) continue ;; esac
        LC_ALL=${lang:-C} "$lib/keytable" "$k" "$b/tree/keymaps/$k.table" ||
            echo "make: no key table for keymap $k (keyboards.conf)" >&2
    done
fi
install_tree "$b/tree/keymaps" /usr/local/share/locachy/keymaps
# The input method's data (Rime), deployed atomically via the shared helper.
# Its failure is said, not fatal: LOCachy itself is built, and an input method
# problem must not hold every later install, update or rebuild.
if [ -n "$IME_CFLAGS" ] && [ -x /usr/bin/rime_deployer ] &&
    ! python3 -I "$src/link/locachy-ime-deploy" ${force_mode:+--force} --source "$src" --no-signal; then
    echo "make: the input method data was not deployed (the reason is above); the last good build stays in use." \
        "After fixing the reason: sudo locachy-pkg ime-deploy" >&2
fi
root_id=$(stat -L -c %d:%i / 2>/dev/null || true)
if [ -x /usr/local/bin/locachy-bar ] && [ -n "$root_id" ] && [ "$root_id" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null || true)" ]; then
    for _proc in /proc/[0-9]*; do
        [ -r "$_proc/comm" ] && [ "$(cat "$_proc/comm" 2>/dev/null || true)" = locachy-bar ] &&
            [ "$(stat -L -c %d:%i "$_proc/root" 2>/dev/null || true)" = "$root_id" ] &&
            kill -HUP "${_proc#/proc/}" 2>/dev/null || true
    done
fi
if [ "$boot_mode" -eq 1 ]; then
    /usr/local/bin/locachy-boot
    pacman -Q | sha256sum | cut -c1-16 >"$b/built-host"
    install_file 644 "$b/built-host" "$lib/built-host"
    echo "make: $level: init, home, term, settings; boot files made"
else
    echo "make: $level: home, term, settings and services (process 1 and boot files unchanged)"
fi
# On the running system, process 1 looks at what this install replaced
# (services restart, process 1 replaces itself, a new kernel waits for a full
# restart): update-scan on its root-only power socket, answered "ok" at once,
# the outcome in /run/locachy/update-state. A refusal is said, not fatal: the
# install itself is complete.
if [ -n "$root_id" ] && [ "$root_id" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null || true)" ] &&
    [ -S /run/locachy/power.sock ]; then
    python3 -I - <<'PY' || true
import socket
import sys

try:
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC) as s:
        s.settimeout(5)
        s.connect("/run/locachy/power.sock")
        s.send(b"update-scan")
        reply = s.recv(128).decode("utf-8", "replace") or "connection closed"
except OSError as e:
    reply = str(e)
if reply != "ok":
    sys.exit(f"make: process 1 was not asked to look at what this install replaced ({reply}); "
             "it takes effect at the latest with the next restart")
print("make: process 1 looks at what this install replaced (/run/locachy/update-state)")
PY
fi
