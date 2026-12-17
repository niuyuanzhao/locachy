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
# With --boot, also process 1, and then the boot files (locachy-boot: in
# /usr/local/lib/locachy/boot/, and on the ESP if it is mounted; only needed
# when init/ or base/ as linked into process 1 change; they take effect at
# the next boot):
#   /usr/local/lib/locachy/init                process 1
set -eu
# What it installs is read and run by others too (the user, the containers:
# xdg-open, app-init), whatever its caller's umask; a private file gets its
# mode explicitly.
umask 022

level= cpu= check=
boot_mode=0
while [ $# -gt 0 ]; do
    case $1 in
    --boot) boot_mode=1 ;;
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
[ -n "$level" ] || { echo "usage: make.sh [--boot] LEVEL [CPU] | make.sh --check OUT [LEVEL [CPU]]" >&2; exit 2; }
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
# none of those libraries.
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
# every failure.
failed=
build() {
    [ -n "$check" ] || [ -z "$POOL_FAILED" ] || build_wait
    _out= _prev=
    for _arg in "$@"; do
        [ "$_prev" != -o ] || _out=${_arg##*/}
        _prev=$_arg
    done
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
# mounted: linked statically (musl). It is only used through the initramfs.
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
if pkg-config --exists $EXTDISPLAY_PKGS openssl; then
    build $CC $(pkg-config --cflags avahi-core) -o "$lib/extdisplay-advertise" "$src/progs/extdisplay-advertise.c" \
        $LIB $(pkg-config --libs avahi-core)
    build $CC $(pkg-config --cflags openssl) -o "$lib/extdisplay-broker" "$src/progs/extdisplay-broker.c" "$src/progs/extdisplay-broker-net.c" \
        "$src/progs/extdisplay-broker-pump.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-discovery.c" \
        $LIB $(pkg-config --libs openssl)
else
    rm -f "$lib/extdisplay-broker" "$lib/extdisplay-advertise"
fi

# Static musl container helpers: app-init (foreign distro PID 1) and xdg-open.
[ ! -f "$src/progs/app-init.c" ] || build $MUSL_CC -o "$lib/app-init" "$src/progs/app-init.c" $MUSL_LIB
build $MUSL_CC -o "$lib/xdg-open" "$src/progs/xdg-open.c" $MUSL_LIB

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
case " $failed " in *" poweroff "*) ;; *) ln -sfn poweroff "$bin/reboot" ;; esac

if [ -n "$check" ]; then
    if [ -n "$failed" ]; then
        echo "FAIL make.sh --check: not built:$failed"
        exit 1
    fi
    echo "PASS make.sh --check: the base library (glibc, musl), every program and process 1 built in $check with -Werror; the system is unchanged"
    exit 0
fi

# For locachy-pkg, which builds it again after updates, and locachy-repos.
echo "$level" >"$lib/level"
echo "$cpu" >"$lib/cpu"
# Files of programs no longer built (an earlier name of the extended display's
# receiver, note): removed, so nothing stale stays.
rm -f /usr/local/bin/kvm "$lib/kvm-worker" "$lib/kvm-broker" /usr/local/bin/note
# The text editor's data, where it is built: the queries the grammar packages
# leave out (edit/queries, their upstream files) and its language catalog.
rm -rf /usr/local/share/locachy/edit
if [ -x /usr/local/bin/edit ]; then
    install -d /usr/local/share/locachy/edit/queries
    cp -R "$src/edit/queries/." /usr/local/share/locachy/edit/queries/
    install -m 644 "$src/progs/edit-languages.json" /usr/local/share/locachy/edit/languages.json
fi

# The input method's data (Rime), deployed again when it or Rime changed.
rime_redeployed=0
if [ -n "$IME_CFLAGS" ] && [ -x /usr/bin/rime_deployer ]; then
    rime_dir=/var/lib/locachy/rime rime_data=/usr/share/rime-data rime_changed=0
    mkdir -p "$rime_dir"
    for rf in default.custom.yaml easy_en.schema.yaml; do
        cmp -s "$src/base/rime/$rf" "$rime_dir/$rf" 2>/dev/null || { cp "$src/base/rime/$rf" "$rime_dir/$rf"; rime_changed=1; }
    done
    if [ -f "$rime_data/rime_frost.schema.yaml" ]; then
        cmp -s "$src/base/rime/rime_frost.custom.yaml" "$rime_dir/rime_frost.custom.yaml" 2>/dev/null ||
            { cp "$src/base/rime/rime_frost.custom.yaml" "$rime_dir/rime_frost.custom.yaml"; rime_changed=1; }
    elif [ -f "$rime_dir/rime_frost.custom.yaml" ]; then
        rm -f "$rime_dir/rime_frost.custom.yaml"
        rime_changed=1
    fi
    if [ ! -f "$rime_dir/easy_en.dict.yaml" ] && [ -f /usr/share/dict/words ]; then
        python3 "$src/base/rime/build_dict.py" /usr/share/dict/words "$rime_dir/easy_en.dict.yaml"
    fi
    # Redeploy whenever our config, /usr/share/rime-data, or librime/plugins changed.
    rime_shared_stamp=$({
        rime_so=$(readlink -f /usr/lib/librime.so 2>/dev/null || true)
        [ -z "$rime_so" ] || [ ! -f "$rime_so" ] || stat -c 'engine:%n %s %Y' "$rime_so" 2>/dev/null || true
        stat -L -c 'deployer:%s %Y' /usr/bin/rime_deployer 2>/dev/null || true
        [ ! -d /usr/lib/rime-plugins ] || find -L /usr/lib/rime-plugins -maxdepth 1 -type f -name '*.so' -printf 'plugin:%f %s %T@\n' 2>/dev/null || true
        [ ! -d "$rime_data" ] || find "$rime_data" -type f \( -name '*.bin' -o -name '*.yaml' -o -name '*.gram' -o -name '*.lua' \) -printf 'data:%P %s %T@\n' 2>/dev/null || true
    } | LC_ALL=C sort | sha256sum | cut -d ' ' -f 1)
    [ -z "$rime_shared_stamp" ] || [ "$rime_shared_stamp" = "$(cat "$rime_dir/build/.shared-stamp" 2>/dev/null || true)" ] || rime_changed=1
    [ ! -f "$rime_data/rime_frost.schema.yaml" ] || [ -f "$rime_dir/build/rime_frost.prism.bin" ] || rime_changed=1
    if [ "$rime_changed" = 1 ] || [ ! -f "$rime_dir/build/default.yaml" ] || [ ! -f "$rime_dir/build/easy_en.prism.bin" ]; then
        rm -rf "$rime_dir/build"
        rime_deployer --build "$rime_dir" "$rime_data" >/dev/null || true
        rime_deployer --compile "$rime_dir/easy_en.schema.yaml" "$rime_dir" "$rime_data" >/dev/null || true
        rime_ok=1
        for check_pair in "default.yaml:" "easy_en.prism.bin:$rime_dir/easy_en.dict.yaml" "rime_frost.prism.bin:$rime_data/rime_frost.schema.yaml"; do
            _out=${check_pair%%:*} _req=${check_pair#*:}
            if { [ -z "$_req" ] || [ -f "$_req" ]; } && [ ! -f "$rime_dir/build/$_out" ]; then
                rime_ok=0; echo "make: Rime: build/$_out was not made" >&2
            fi
        done
        if [ "$rime_ok" = 1 ]; then
            [ -z "$rime_shared_stamp" ] || printf '%s\n' "$rime_shared_stamp" >"$rime_dir/build/.shared-stamp"
            rime_ver=$(sed -n 's/^Version:[[:space:]]*//p' /usr/lib/pkgconfig/rime.pc 2>/dev/null | head -n 1)
            [ -z "$rime_ver" ] || printf '%s\n' "$rime_ver" >"$rime_dir/build/.librime-version"
        else
            echo "make: Rime's deployment is incomplete: the input method may offer no candidates until the next build" >&2
        fi
        rime_redeployed=1
    fi
fi

# The system's name, in place of the (unowned) symlink to Arch's.
rm -f /etc/os-release
install -m 644 "$src/link/os-release" /etc/os-release
same_root() { [ "$(stat -L -c %d:%i / 2>/dev/null)" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null)" ]; }
if [ "$rime_redeployed" = 1 ] && same_root; then
    for _proc in /proc/[0-9]*; do
        [ -r "$_proc/comm" ] && [ "$(cat "$_proc/comm" 2>/dev/null || true)" = locachy-bar ] && kill -HUP "${_proc#/proc/}" 2>/dev/null || true
    done
fi
# The framebuffer programs that open files (open.c's program:NAME): the
# .desktop file of each that is built (its Exec). rc.conf's program_NAME
# entries for them are offered with its defaults below.
rm -rf /usr/local/share/applications/locachy
install -d /usr/local/share/applications/locachy
for desktop in "$src"/link/applications/*.desktop; do
    program=$(sed -n 's/^Exec=\([^ ]*\).*/\1/p' "$desktop" | head -n 1)
    [ ! -x "$program" ] || install -m 644 "$desktop" /usr/local/share/applications/locachy/
done
# view's types are its renderer's one table (progs/view-proto.h's
# VIEW_MIMETYPES, which view-render --mimetypes prints).
if [ -f /usr/local/share/applications/locachy/view.desktop ]; then
    types=$("$lib/view-render" --mimetypes) && [ -n "$types" ] ||
        { echo "make: $lib/view-render --mimetypes gave no types: view.desktop cannot say what view opens" >&2; exit 1; }
    sed -i '/^MimeType=/d' /usr/local/share/applications/locachy/view.desktop
    printf 'MimeType=%s\n' "$types" >>/usr/local/share/applications/locachy/view.desktop
fi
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
    rm -rf "$machines"
    install -d -m 755 "$machines"
    install -m 644 "$src"/machines/*.conf "$machines"/
    for pkg in "$src"/machines/*/; do
        pkg=${pkg%/}
        [ -d "$pkg" ] || continue
        if [ -L "$pkg" ] || { [ ! -f "$pkg/dkms.conf" ] && [ ! -f "$pkg/firmware.conf" ]; }; then
            echo "make: machines/${pkg##*/}: not a driver package or firmware package (a folder with dkms.conf or firmware.conf); skipped" >&2
            continue
        fi
        dest=$machines/${pkg##*/}
        find "$pkg" -type d | while IFS= read -r d; do install -d -m 755 "$dest${d#"$pkg"}"; done
        find "$pkg" -type f | while IFS= read -r f; do install -m 644 "$f" "$dest${f#"$pkg"}"; done
        find "$pkg" ! -type d ! -type f | while IFS= read -r o; do
            echo "make: machines/${pkg##*/}${o#"$pkg"}: not a regular file; skipped" >&2
        done
    done
fi
# Host programs (host="1"): their packages are the host's (the manifest), so
# their configurations come with the system once the package is there, unless
# the user has one.
for preset in "$src"/containers/*.conf; do
    grep -q '^host="1"' "$preset" || continue
    package=$(sed -n 's/^package="\(.*\)"$/\1/p' "$preset")
    if [ ! -e "/etc/locachy/containers/${preset##*/}" ] && pacman -Q "$package" >/dev/null 2>&1; then
        install -m 644 "$preset" /etc/locachy/containers/
        echo "make: host program ${preset##*/}"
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
install -m 644 "$src/base/rime/mode-labels.conf" /usr/local/share/locachy/ime-mode-labels.conf
# The interface's translations: each catalog of po/LINGUAS,
# checked and compiled, and its locale generated as the Arch Wiki's Locale
# page does it (locale.gen, locale-gen): the programs choose the language by
# LC_MESSAGES, which glibc's gettext needs to be a locale that is there.
rm -rf /usr/local/share/locachy/locale
host_locale() {
    local lang=$1
    if ! locale -a | grep -qix "$lang\.utf-\?8"; then
        sed -i "s/^#[[:space:]]*\($lang\.UTF-8 UTF-8\)/\1/" /etc/locale.gen
        grep -q "^$lang\.UTF-8 UTF-8" /etc/locale.gen || echo "$lang.UTF-8 UTF-8" >>/etc/locale.gen
        locale-gen
    fi
}
base_translations "" host_locale
# No shell script is installed that bash cannot read (a quote in a comment
# of an inner script would leave locachy-app unable to start containers).
for script in "$src"/link/*; do
    [ -f "$script" ] || continue # link/pam.d
    if head -n 1 "$script" | grep -q '^#!.*\(ba\)\?sh'; then
        bash -n "$script" || { echo "make: $script: syntax error; nothing of link/ installed" >&2; exit 1; }
    fi
done
# Scripts installed into $lib (same basename) and /usr/local/bin (same basename).
for f in link-client user-shell network-client audio-client bluetooth-client \
    tailscale-client tailnet-ssh-client clash-client tor-client tor-enforce rclone-client \
    udev-client bus-client ntp-client timezone-client code-oss compute-client \
    locachy-pacman-guard locachy-runtime-hook gestures gaming-session; do
    install -m 755 "$src/link/$f" "$lib/$f"
done
for f in locachy-tpm locachy-security locachy-firmware locachy-app locachy-net \
    locachy-setup locachy-boot locachy-efi locachy-storage locachy-pair locachy-compute \
    locachy-winmaint locachy-winiso locachy-gpu-unlock locachy-gpu-power \
    locachy-gpu-graphics locachy-nvidia locachy-battery-model; do
    install -m 755 "$src/link/$f" "/usr/local/bin/$f"
done
install -m 755 "$src/link/locachy-face-camera" /usr/local/bin/locachy-face-camera
install -D -m 644 "$src/link/modules.json" /usr/local/share/locachy/modules.json
install -D -m 644 "$src/link/gpu-drivers.json" /usr/local/share/locachy/gpu-drivers.json
install -D -m 644 "$src/link/labwc-xinitrc" /etc/locachy/labwc/xinitrc
# Configs, hooks, udev/PAM/portal files, and renamed executables (mode:src_rel:dest).
for spec in \
    "644:50-locachy-bluetooth.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-bluetooth.conf" \
    "644:50-locachy-access.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-access.conf" \
    "644:50-locachy-cameras.conf:/etc/wireplumber/wireplumber.conf.d/50-locachy-cameras.conf" \
    "644:50-locachy-sockets.conf:/etc/pipewire/pipewire.conf.d/50-locachy-sockets.conf" \
    "644:50-locachy-pulse.conf:/etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf" \
    "644:locachy-audio.sysusers:/usr/local/lib/sysusers.d/locachy-audio.conf" \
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
    "644:92-locachy-runtime.hook:/etc/pacman.d/hooks/92-locachy-runtime.hook" \
    "644:89-locachy-pacman-guard.hook:/etc/pacman.d/hooks/89-locachy-pacman-guard.hook" \
    "644:pam.d/locachy-lock:/etc/pam.d/locachy-lock" \
    "644:pam.d/locachy-lock-fingerprint:/etc/pam.d/locachy-lock-fingerprint" \
    "644:pam.d/locachy-lock-face:/etc/pam.d/locachy-lock-face" \
    "644:libinput-gestures.conf:/etc/locachy/libinput-gestures.conf" \
    "644:labwc-rc.xml:/etc/locachy/labwc/rc.xml" \
    "644:container-bus.conf:/usr/local/share/locachy/container-bus.conf" \
    "644:docs-bus.conf:/usr/local/share/locachy/docs-bus.conf"; do
    _mode=${spec%%:*}; _rest=${spec#*:}; _src=${_rest%%:*}; _dst=${_rest#*:}
    install -D -m "$_mode" "$src/link/$_src" "$_dst"
done
# The package helpers and Python helper modules (link/locachy_*.py).
sh "$src/link/install-pkg-tools" "$src"
# sudo for the user (uid 1000), with its own password (by name: app-init drops supplementary groups).
user=$(getent passwd 1000 | cut -d: -f1 || true)
if [ -n "$user" ]; then
    printf 'Defaults env_keep += "COLORTERM LOCACHY_TTY_MODE"\n%s ALL=(ALL:ALL) ALL\n' "$user" >/etc/sudoers.d/10-locachy-user.new
    chmod 0440 /etc/sudoers.d/10-locachy-user.new
    if visudo -cqf /etc/sudoers.d/10-locachy-user.new; then
        mv /etc/sudoers.d/10-locachy-user.new /etc/sudoers.d/10-locachy-user
    else
        rm -f /etc/sudoers.d/10-locachy-user.new
        echo "make: sudo for $user not set (visudo refused it)" >&2
    fi
fi
# Clean up legacy builder overlays and rootless-HOME leftovers.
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
# rc.conf and its defaults: what rc.conf of this source sets, the rc of each
# module of link/modules.json whose anchor (its first package) is installed,
# and program_NAME for each program of link/applications that is built (its
# Exec). One transaction under rc.conf's lock (locachy_config), each default
# offered once: one missing that was never offered is added; one the user or
# settings removed stays removed (/var/lib/locachy/offered-rc.json keeps what
# was offered, as declare-packages keeps what it declared). A default whose
# value names programs or files (absolute paths) that are not installed is not
# offered, and where rc.conf still has it as offered it is taken out, to be
# offered again once they are there. A default whose value changed in this
# source, and whose new target is installed, updates rc.conf where it still
# holds the previous offered default (a person's own value stays). A default
# this source no longer has is taken out where rc.conf still has it exactly as
# offered (a person's own value stays), so that the machine profile's applies.
# A system without rc.conf gets this source's. debug_link_mac: the debug cable link's port by its card's
# permanent address (network-client), for a link turned on before that key,
# from the card of its name on the host (process 1's network namespace: this
# may run in locachy-net, from pacman).
mkdir -p /etc/locachy /var/lib/locachy
python3 -I - "$src" >"$b/rc-changes" <<'PY'
import json
import os
import subprocess
import sys
from pathlib import Path

import locachy_config as config

src = Path(sys.argv[1])
rc = Path(config.RC_CONF)
RECORD = Path("/var/lib/locachy/offered-rc.json")
# What make.sh added on every run before the record existed: on the first run
# each is offered once more where missing, as that make.sh would have done;
# every other default counts as offered already, there or not (one missing
# then may be one the user removed).
BEFORE = {"service_session_bus", "service_system_bus", "service_clipboard", "service_documents",
          "program_firmware", "service_battery", "service_jobs", "service_search", "search_docs",
          "key_search", "power_profile", "zram", "program_view", "program_edit", "program_archive",
          "program_bluetooth", "gpu_graphics_policy", "repos_rank_days", "service_repos_rank"}
# Defaults this source shipped before the record existed and no longer has,
# with the exact value it shipped (later ones the record itself keeps).
RETIRED = {"key_home": "Super+Esc Ctrl+Alt+Esc Ctrl+Alt+Super ThinkVantage"}


def installed(value):
    """The programs and files the value names (its absolute paths) are there."""
    words = value.split()
    if words and words[0].startswith("/") and not os.access(words[0], os.X_OK):
        return False
    return all(os.path.exists(word) for word in words if word.startswith("/"))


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
        pass  # another writer made it first: its rc.conf is the one
try:
    known = json.loads(RECORD.read_text(encoding="utf-8"))["offered"]
except FileNotFoundError:
    current = config.read_conf_file(rc)
    known = {key: value for key, value in offers.items()
             if key in current or (installed(value) and key not in BEFORE)}
except (ValueError, KeyError) as exc:
    sys.exit(f"make: {RECORD} cannot be read ({exc}); remove it to have every default offered once more")

mac = None
values = config.read_conf_file(rc)
if "service_link" in values and "debug_link_mac" not in values:
    dev = config.read_rc(rc).get("debug_link_interface", "")
    if dev:
        found = subprocess.run(["nsenter", "-t", "1", "-n", str(src / "link/network-client"), "--address", dev],
                               capture_output=True, text=True)
        mac = found.stdout.strip() if found.returncode == 0 else None

for attempt in range(20):
    original = rc.read_bytes()
    current = config.parse_conf_text(original.decode("utf-8", "replace"))
    adds = [(key, value) for key, value in offers.items()
            if installed(value) and key not in current and key not in known]
    updates = [(key, value) for key, value in offers.items()
               if installed(value) and key in known and known[key] != value
               and current.get(key) == known[key]]
    removes = [key for key, value in offers.items()
               if not installed(value) and key in known and current.get(key) in (value, known[key])]
    # A default this source no longer has, still exactly as it was offered
    # (a person's own value stays): taken out, so the machine profile's or the
    # program's own default applies.
    retired = sorted({key for key, value in list(known.items()) + list(RETIRED.items())
                      if key not in offers and current.get(key) == value})
    if mac and "service_link" in current and "debug_link_mac" not in current:
        adds.append(("debug_link_mac", mac))
    if not adds and not updates and not removes and not retired:
        break
    try:
        config.update(rc, adds + updates + [(key, None) for key in removes + retired], expected=original)
        break
    except config.ConflictError:
        continue  # another writer changed rc.conf in between: read it again
else:
    sys.exit("make: rc.conf: changed by another writer 20 times in a row; its defaults were not applied")

for key, value in adds + updates:
    if key in offers:
        known[key] = value
for key in removes + retired:
    known.pop(key, None)
for key, value in offers.items():
    if key in known and known[key] != value and installed(value) and current.get(key) != known[key]:
        known[key] = value
    if key in current and key not in removes:
        known.setdefault(key, value)
config.atomic_write_bytes(RECORD, (json.dumps({"offered": dict(sorted(known.items()))}, indent=1) + "\n").encode())
for key, value in adds:
    print(f"make: rc.conf: {key} added")
for key, value in updates:
    print(f"make: rc.conf: {key} updated")
for key in removes:
    print(f"make: rc.conf: {key} taken out ({offers[key]}: not installed)")
for key in retired:
    print(f"make: rc.conf: {key} taken out (no longer a default of this source)")
if any(key.startswith("service_") for key in [k for k, _ in adds + updates] + removes + retired):
    print("services-changed")
PY
grep -v '^services-changed$' "$b/rc-changes" || true
# Changed services: process 1 of this root (ours) reads rc.conf again (SIGHUP).
if grep -qx services-changed "$b/rc-changes" && same_root; then
    p1=$(readlink /proc/1/exe 2>/dev/null || true)
    [ "$p1" != /init ] && [ "$p1" != "$lib/init" ] || kill -HUP 1
fi
# The framebuffer programs' text is Terminus of the screen's scale (screen.c);
# font.psf, the size at scale 1, is used when those cannot be read, as in the
# initramfs (its copy there belongs to --boot).
base_fonts ""
rm -f /usr/local/share/locachy/font-small.psf /usr/local/share/locachy/font-bar.psf
# The key table of rc.conf's keymap (keytable): what each key types in the
# direct programs, the lock and process 1's passphrase prompt (in the
# initramfs, as the font: its copy there belongs to --boot), and the layout
# locachy-seat gives the shared display. Its dead keys' sequences are the
# compose table of the system's locale, as the shared display's programs
# have them. A keymap it cannot read types US.
# rc get prints NAME=VALUE (as locachy_rc_values reads it): the value alone.
keymap=$("$lib/locachy-config" rc get --default us keymap)
keymap=${keymap#keymap=}
lang=$(sed -n 's/^LANG="\{0,1\}\([^"]*\)"\{0,1\}$/\1/p' /etc/locale.conf 2>/dev/null | tail -n 1)
if ! LC_ALL=${lang:-C} "$lib/keytable" "${keymap:-us}" /usr/local/share/locachy/keymap.table; then
    rm -f /usr/local/share/locachy/keymap.table
    echo "make: no key table for keymap ${keymap:-us}: keys type US" >&2
fi
# The tables of the keymaps keyboards have of their own (settings writes
# keyboards.conf; keys.c reads it), made again as the system's is. A keyboard
# whose table cannot be made types as the system's (keys.c says so).
mkdir -p /usr/local/share/locachy/keymaps
rm -f /usr/local/share/locachy/keymaps/*.table
if [ -f /etc/locachy/keyboards.conf ]; then
    for k in $(awk '!/^#/ && NF >= 2 { print $2 }' /etc/locachy/keyboards.conf | sort -u); do
        case $k in .*|*[!A-Za-z0-9._-]*) continue ;; esac
        LC_ALL=${lang:-C} "$lib/keytable" "$k" "/usr/local/share/locachy/keymaps/$k.table" ||
            echo "make: no key table for keymap $k (keyboards.conf)" >&2
    done
fi

if [ "$boot_mode" -eq 1 ]; then
    /usr/local/bin/locachy-boot
    # What all of it is built against: the packages as locachy-pkg hashes
    # them (host_hash), so that it builds again only when they change.
    pacman -Q | sha256sum | cut -c1-16 >"$lib/built-host"
    # source-unbuilt stays: locachy-pkg clears it under its own lock once the
    # built tree matches the recorded source (never before that check).
    echo "make: $level: init, home, term, settings; boot files made"
else
    echo "make: $level: home, term, settings and services (process 1 and boot files unchanged)"
fi
