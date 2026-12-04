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
    *)
        if [ -z "$level" ]; then
            level=$1
        elif [ -z "$cpu" ]; then
            cpu=$1
        fi
        ;;
    esac
    shift
done
[ -z "$check" ] || level=${level:-x86-64}
[ -n "$level" ] || { echo "usage: make.sh [--boot] LEVEL [CPU] | make.sh --check OUT [LEVEL [CPU]]" >&2; exit 2; }
cpu_arg=${cpu:-$level}

src=$(cd "$(dirname "$0")" && pwd)
b=$(mktemp -d)
trap 'rm -rf "$b"' EXIT

detect_cpu() {
    cand=$(gcc -march=native -Q --help=target 2>/dev/null | sed -n 's/^[[:space:]]*-march=[[:space:]]*\([^[:space:]]*\).*/\1/p' | head -n 1)
    [ -n "$cand" ] && [ "$cand" != "native" ] || { printf '%s\n' "$1"; return; }
    if ! printf 'int f(void){return 0;}\n' | gcc -O2 -march="$cand" -x c - -c -o "$b/cpu-probe.o" 2>/dev/null; then
        printf '%s\n' "$1"
        return
    fi
    gcc -march="$cand" -dM -E -x c /dev/null 2>/dev/null | sed -n 's/^#define \(__[A-Za-z0-9_]*\).*/\1/p' | sort -u >"$b/cpu-cand"
    gcc -march=native -dM -E -x c /dev/null 2>/dev/null | sed -n 's/^#define \(__[A-Za-z0-9_]*\).*/\1/p' | sort -u >"$b/cpu-nat"
    if [ -s "$b/cpu-cand" ] && [ -s "$b/cpu-nat" ] && [ -z "$(comm -23 "$b/cpu-cand" "$b/cpu-nat")" ]; then
        printf '%s\n' "$cand"
    elif printf 'int f(void){return 0;}\n' | gcc -O2 -march=native -x c - -c -o "$b/cpu-probe.o" 2>/dev/null; then
        printf '%s\n' native
    else
        printf '%s\n' "$1"
    fi
}

if [ "$cpu_arg" = auto ]; then
    cpu=$(detect_cpu "$level")
else
    cpu=$cpu_arg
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
# The kernel's UAPI headers, as installed with the C library (linux-api-
# headers), without the C library's own headers: musl brings its own.
mkdir -p "$b/uapi"
for d in linux asm asm-generic drm sound; do
    ln -s "/usr/include/$d" "$b/uapi/$d"
done
base_build "$b" gcc -O2 -march="$cpu" -Wall -Wextra $werror -D_GNU_SOURCE -I"$src/base/include" -I"$src/base"
base_build_musl "$b" musl-gcc -static -O2 -march="$cpu" -Wall -Wextra $werror \
    -I"$src/base/include" -I"$src/base" -isystem "$b/uapi"
# Every program alike: its sources and the anchors of the base features it has
# (HOOK_*), then $LIB (the base library, then the shared libraries, of which
# --as-needed keeps those it uses), then the libraries of its own.
CC="gcc -O2 -march=$cpu $BASE_SEC $BASE_LTO -Wall -Wextra $werror -D_GNU_SOURCE -I$src/base/include -I$src/base -I$b/proto $BASE_CFLAGS"
LIB="$BASE_LINK $b/liblocachy.a $BASE_LIBS"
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
# build COMMAND...: one compile or link. A failure ends the build; with
# --check it is a FAIL line naming the output, and the build goes on, so that
# one run shows every failure.
failed=
build() {
    if "$@"; then
        return 0
    fi
    [ -n "$check" ] || exit 1
    _out= _prev=
    for _arg in "$@"; do
        [ "$_prev" != -o ] || _out=${_arg##*/}
        _prev=$_arg
    done
    echo "FAIL build $_out"
    failed="$failed $_out"
}

# Process 1 (the switcher) runs in our initramfs before the root partition is
# mounted: linked statically (musl). It is only used through the initramfs.
if [ "$boot_mode" -eq 1 ] || [ -n "$check" ]; then
    build $MUSL_CC -o "$lib/init" "$src/init/init.c" "$src/init/apps.c" $HOOK_THEME $MUSL_LIB
fi

build $CC -c -o "$b/files-prog.o" "$src/progs/files.c"

build $CC -o "$bin/home" "$src/progs/home.c" "$b/files-prog.o" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
build $CC $IME_CFLAGS -o "$bin/term" "$src/progs/term.c" $WIN $HOOK_BASE $HOOK_BAR $LIB_IME
# settings reads JSON with json-c (always installed: systemd needs cryptsetup, which needs it).
build $CC $(pkg-config --cflags json-c) -o "$bin/settings" "$src/progs/settings.c" "$b/files-prog.o" "$src/progs/auth.c" \
    $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB $(pkg-config --libs json-c) -lpam
# The file manager on its own (home calls files_view itself), for a window.
build $CC -o "$bin/files" "$src/progs/files-main.c" "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
build $CC -o "$bin/lock" "$src/progs/lock.c" "$src/progs/auth.c" "$src/progs/duress-shadow.c" \
    $HOOK_THEME $HOOK_BASE $HOOK_BAR $LIB -lpam -lcrypt
# The PAM modules: shared objects, of which the base library's symbols stay
# their own (--exclude-libs), never visible to the program loading them.
build $CC -shared -fPIC -Wl,--exclude-libs,ALL -o "$security/pam_locachy_any.so" \
    "$src/progs/pam_locachy_any.c" "$src/progs/auth.c" $LIB -lpam
# The duress password (tools/DURESS.md): sudo's PAM module, the wipe and the
# verifier (base/duress.c), locachy-duress.
build $CC -shared -fPIC -Wl,--exclude-libs,ALL -o "$security/pam_locachy_duress.so" \
    "$src/progs/pam_locachy_duress.c" "$src/progs/duress-shadow.c" $LIB -lpam -lcrypt
build $CC -o "$bin/locachy-duress" "$src/progs/locachy-duress.c" "$src/progs/duress-shadow.c" $LIB -lcrypt
build $CC -o "$bin/locachy-seat" "$src/progs/seat.c" $LIB
build $CC -o "$bin/packages" "$src/progs/packages.c" "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
build $CC -o "$bin/firmware" "$src/progs/firmware.c" "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
# The archive manager: archive on the screen, archive-worker reading and
# writing the archives as the user in a sandbox (progs/archive-proto.h), with
# libarchive and OpenSSL, which pacman itself needs.
build $CC $(pkg-config --cflags libarchive libcrypto) -o "$lib/archive-worker" "$src/progs/archive-worker.c" \
    $LIB $(pkg-config --libs libarchive libcrypto)
build $CC -o "$bin/archive" "$src/progs/archive.c" "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB
build $CC -o "$lib/drives" "$src/progs/drives.c" $LIB
build $CC $(pkg-config --cflags libcrypto) -o "$lib/battery-history" "$src/progs/battery-history.c" \
    "$src/progs/battery-controller.c" "$src/progs/battery-tflite.c" $LIB $(pkg-config --libs libcrypto)
build $CC -o "$lib/power-supply-ac" "$src/progs/power-supply-ac.c" $LIB
# The hybrid display route (base/screen.c), for locachy-gpu-graphics.
build $CC -o "$lib/gpu-route" "$src/progs/gpu-route.c" $LIB
# The system jobs' queue (tools/JOBS.md): long root operations, one at a time.
build $CC $(pkg-config --cflags libcrypto) -o "$lib/locachy-jobs" "$src/progs/locachy-jobs.c" \
    $LIB $(pkg-config --libs libcrypto)
# Global search (tools/SEARCH.md): SQLite/FTS5 daemon, sandboxed document text
# extractor (PDF via libmupdf when installed, else libarchive-only for
# DOCX/ODT/EPUB/text), and the search UI (framebuffer and Wayland window).
if pkg-config --exists sqlite3; then
    build $CC $(pkg-config --cflags sqlite3) -o "$lib/locachy-searchd" \
        "$src/progs/locachy-searchd.c" "$src/progs/search-index.c" \
        $LIB $(pkg-config --libs sqlite3)
else
    rm -f "$lib/locachy-searchd"
    echo "make: locachy-searchd not built: sqlite3 is not installed" >&2
fi
if pkg-config --exists libarchive; then
    DOCSCAN_MUPDF_CFLAGS=""
    DOCSCAN_MUPDF_LIBS=""
    if pkg-config --exists mupdf; then
        DOCSCAN_MUPDF_CFLAGS=$(pkg-config --cflags mupdf)
        DOCSCAN_MUPDF_LIBS="$(pkg-config --libs mupdf)"
    elif [ -f /usr/include/mupdf/fitz.h ]; then
        DOCSCAN_MUPDF_LIBS="-lmupdf"
    else
        DOCSCAN_MUPDF_CFLAGS="-DDOCSCAN_NO_MUPDF"
    fi
    build $CC $(pkg-config --cflags libarchive) $DOCSCAN_MUPDF_CFLAGS -o "$bin/locachy-docscan" \
        "$src/progs/locachy-docscan.c" $LIB $(pkg-config --libs libarchive) $DOCSCAN_MUPDF_LIBS
else
    rm -f "$bin/locachy-docscan"
    echo "make: locachy-docscan not built: libarchive is not installed" >&2
fi
if [ -f "$src/progs/search.c" ]; then
    build $CC $IME_CFLAGS -o "$bin/search" "$src/progs/search.c" \
        $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN -Wl,-u,clipboard_get $LIB_IME
fi
# Shared configuration writes from shell (base/include/config.h): rc.conf or one
# container's configuration, under the same lock as the C and Python writers.
build $CC -o "$lib/locachy-config" "$src/progs/locachy-config.c" $LIB
# Cloud folders' metadata, read as the user so files never waits on the network.
build $CC -o "$lib/files-cloud-list" "$src/progs/files-cloud-list.c" $LIB
# Container session-bus document-portal owner so xdg-desktop-portal stays up without FUSE.
build $CC -o "$lib/container-documents" "$src/progs/container-documents.c" $LIB
# The host's document service: private files of the home dragged into one
# container (tools/DOCUMENTS.md), with the desktop module's document portal.
build $CC $(pkg-config --cflags gio-unix-2.0 libcrypto) -o "$lib/locachy-docs" "$src/progs/locachy-docs.c" \
    $LIB $(pkg-config --libs gio-unix-2.0 libcrypto)
# The document viewer: view on the screen, view-render reading the documents
# as the user in a sandbox of its own (progs/view-proto.h). Their libraries
# are the manifest's (a system from before it: locachy-pkg install them).
VIEW_PKGS="libspectre libheif libjxl libwebp libwebpdemux libarchive ddjvuapi MagickWand libraw"
if pkg-config --exists $VIEW_PKGS && [ -f /usr/include/mupdf/fitz.h ] && [ -f /usr/include/chm_lib.h ]; then
    build $CC $(pkg-config --cflags $VIEW_PKGS) -o "$lib/view-render" "$src/progs/view-render.c" "$src/progs/view-image.c" \
        $LIB $(pkg-config --libs $VIEW_PKGS) -lmupdf -lchm
    build $CC $IME_CFLAGS -o "$bin/view" "$src/progs/view.c" "$src/progs/view-layout.c" "$src/progs/view-client.c" \
        "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB_IME
else
    rm -f "$bin/view" "$lib/view-render"
    echo "make: view not built: libmupdf, djvulibre, libspectre, libheif, libjxl, libwebp, imagemagick, libarchive, libraw, chmlib are not all installed" >&2
fi
# The text editor, with tree-sitter's grammars (dlopen'ed); its data is
# installed with the rest below.
if pkg-config --exists tree-sitter libpcre2-8 json-glib-1.0; then
    build $CC $IME_CFLAGS $(pkg-config --cflags json-glib-1.0) -o "$bin/edit" "$src/progs/edit.c" "$src/progs/edit-buffer.c" \
        "$src/progs/edit-doc.c" "$src/progs/edit-file.c" "$src/progs/edit-search.c" "$src/progs/edit-syntax.c" \
        "$src/progs/edit-tree.c" "$src/progs/edit-layout.c" "$src/progs/edit-lsp.c" "$src/progs/edit-session.c" \
        "$src/progs/edit-filesearch.c" "$b/files-prog.o" $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN \
        $LIB_IME -ltree-sitter -lpcre2-8 $(pkg-config --libs json-glib-1.0)
else
    rm -f "$bin/edit"
    echo "make: edit not built: tree-sitter, pcre2 and json-glib are not all installed" >&2
fi
# The extended display's receiver (tools/EXTDISPLAY.md): extdisplay on the direct screen (no
# compositor), extdisplay-worker parsing the stream and decoding it with the
# distribution's FFmpeg, as nobody in a sandbox of its own (progs/extdisplay-ipc.h).
EXTDISPLAY_PKGS="json-c libavcodec libavutil libswscale avahi-core"
if pkg-config --exists $EXTDISPLAY_PKGS; then
    VA_CFLAGS=""
    VA_LIBS=""
    if pkg-config --exists libva libva-drm; then
        VA_CFLAGS="-DCONFIG_EXTDISPLAY_VAAPI $(pkg-config --cflags libva libva-drm)"
        VA_LIBS="$(pkg-config --libs libva libva-drm)"
        if pkg-config --exists gbm; then
            VA_CFLAGS="$VA_CFLAGS -DCONFIG_EXTDISPLAY_GBM $(pkg-config --cflags gbm)"
            VA_LIBS="$VA_LIBS $(pkg-config --libs gbm)"
        fi
    fi
    build $CC -O3 -DCONFIG_EXTDISPLAY_FFMPEG $VA_CFLAGS $(pkg-config --cflags $EXTDISPLAY_PKGS) -c "$src/progs/extdisplay-decode.c" -o "$b/extdisplay-decode.o"
    build $CC -DCONFIG_EXTDISPLAY_FFMPEG $VA_CFLAGS $(pkg-config --cflags $EXTDISPLAY_PKGS) -o "$lib/extdisplay-worker" "$src/progs/extdisplay-worker.c" \
        "$src/progs/extdisplay-protocol.c" "$b/extdisplay-decode.o" $LIB $(pkg-config --libs $EXTDISPLAY_PKGS) $VA_LIBS
    build $CC $(pkg-config --cflags json-c) -o "$bin/extdisplay" "$src/progs/extdisplay.c" "$src/progs/extdisplay-setup.c" \
        "$src/progs/extdisplay-client.c" "$src/progs/extdisplay-protocol.c" \
        $HOOK_THEME $HOOK_BASE $HOOK_BAR -Wl,-u,base_raw_emit $LIB $(pkg-config --libs json-c)
else
    rm -f "$bin/extdisplay" "$lib/extdisplay-worker"
    echo "make: extdisplay not built: json-c, Avahi and FFmpeg (libavcodec, libavutil, libswscale) are not all installed" >&2
fi
# The extended display's broker (tools/EXTDISPLAY.md): the root helper that leases the
# cable interface, runs the TLS pump and hands the paired stream to extdisplay, which
# starts it from this path. Discovery is a separate keyless child, not a host service.
if pkg-config --exists $EXTDISPLAY_PKGS openssl; then
    build $CC $(pkg-config --cflags avahi-core) -o "$lib/extdisplay-advertise" "$src/progs/extdisplay-advertise.c" \
        $LIB $(pkg-config --libs avahi-core)
    build $CC $(pkg-config --cflags openssl json-c) -o "$lib/extdisplay-broker" "$src/progs/extdisplay-broker.c" "$src/progs/extdisplay-broker-net.c" \
        "$src/progs/extdisplay-broker-pump.c" "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-discovery.c" \
        $LIB $(pkg-config --libs openssl json-c)
else
    rm -f "$lib/extdisplay-broker" "$lib/extdisplay-advertise"
fi
if [ -f "$src/progs/app-init.c" ]; then
    # Static so foreign distro rootfs (compute containers) can run it as PID 1 too.
    build $MUSL_CC -o "$lib/app-init" "$src/progs/app-init.c" $MUSL_LIB
fi
# Mounted into every container as /usr/local/bin/xdg-open: static, so that it
# runs whatever the container's C library.
build $MUSL_CC -o "$lib/xdg-open" "$src/progs/xdg-open.c" $MUSL_LIB

# The shared compositor's host clients: labwc-control (the containers'
# display, window control, screens), locachy-bar (status bar, input method),
# the overview and the screenshot tool, with the Wayland protocols they speak
# (in the base library; built when the desktop module's Wayland libraries are
# installed).
if [ -n "$BASE_WAYLAND" ]; then
    build $CC -o "$lib/clipboard" "$src/progs/clipboard.c" $LIB
    build $CC -o "$lib/labwc-control" "$src/progs/labwc-control.c" $LIB
    build $CC -o "$lib/appearance-portal" "$src/progs/appearance-portal.c" $LIB
    build $CC -o "$lib/locachy-foot" "$src/progs/locachy-foot.c" -Wl,-u,theme_get $LIB
    build $CC $IME_CFLAGS -o "$bin/locachy-bar" "$src/progs/bar.c" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $LIB_IME
    build $CC -o "$bin/locachy-overview" "$src/progs/overview.c" $HOOK_THEME_WATCH $HOOK_BASE $LIB
    if pkg-config --exists libpng; then
        build $CC $(pkg-config --cflags libpng) -o "$bin/locachy-shot" "$src/progs/shot.c" \
            $HOOK_THEME_WATCH $HOOK_BASE $HOOK_OPEN $LIB $(pkg-config --libs libpng)
    else
        rm -f "$bin/locachy-shot"
        echo "make: locachy-shot not built: libpng is not installed" >&2
    fi
else
    rm -f "$lib/clipboard" "$lib/labwc-control" "$lib/appearance-portal" "$lib/locachy-foot" \
        "$bin/locachy-bar" "$bin/locachy-overview" "$bin/locachy-shot"
    echo "make: Wayland clients not built (desktop module not installed)" >&2
fi
if pkg-config --exists libcryptsetup json-c openssl; then
    install -d -m 755 "$cryptsetup"
    build $CC -shared -fPIC -Wl,--exclude-libs,ALL $(pkg-config --cflags libcryptsetup json-c openssl) \
        "$src/progs/token-tpm12.c" -Wl,--version-script="$src/progs/token-tpm12.sym" \
        $LIB $(pkg-config --libs libcryptsetup json-c openssl) \
        -o "$cryptsetup/libcryptsetup-token-locachy-tpm12.so"
fi
# The cable debug link's connection (link-connect), the initramfs's archive
# maker (locachy-boot), and the key table of a keymap (libxkbcommon).
build $CC -o "$lib/link-connect" "$src/link/link-connect.c" $LIB
# gen_init_cpio.c is the kernel's own (usr/), with the warnings the kernel
# builds it with (no -Wextra) and its own _GNU_SOURCE.
build $CC -Wno-sign-compare -U_GNU_SOURCE -o "$lib/gen_init_cpio" "$src/tools/gen_init_cpio.c" $LIB
build $CC $(pkg-config --cflags xkbcommon) -o "$lib/keytable" "$src/progs/keytable.c" $LIB $(pkg-config --libs xkbcommon)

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
if [ -n "$IME_CFLAGS" ]; then
    if [ -x /usr/bin/rime_deployer ]; then
        mkdir -p /var/lib/locachy/rime
        rime_changed=0
        for rf in "$src/base/rime/default.custom.yaml" "$src/base/rime/easy_en.schema.yaml"; do
            dest="/var/lib/locachy/rime/$(basename "$rf")"
            cmp -s "$rf" "$dest" 2>/dev/null || { cp "$rf" "$dest"; rime_changed=1; }
        done
        if [ -f /usr/share/rime-data/rime_frost.schema.yaml ]; then
            dest="/var/lib/locachy/rime/rime_frost.custom.yaml"
            cmp -s "$src/base/rime/rime_frost.custom.yaml" "$dest" 2>/dev/null ||
                { cp "$src/base/rime/rime_frost.custom.yaml" "$dest"; rime_changed=1; }
        elif [ -f /var/lib/locachy/rime/rime_frost.custom.yaml ]; then
            rm -f /var/lib/locachy/rime/rime_frost.custom.yaml
            rime_changed=1
        fi
        if [ ! -f /var/lib/locachy/rime/easy_en.dict.yaml ] && [ -f /usr/share/dict/words ]; then
            python3 "$src/base/rime/build_dict.py" /usr/share/dict/words /var/lib/locachy/rime/easy_en.dict.yaml
        fi
        # Redeploy whenever our configuration changed, a compiled output is
        # missing, /usr/share/rime-data (e.g. rime-frost-git) was updated, OR
        # librime itself (or its plugins) changed: librime loads prism.bin from
        # user_data_dir before shared_data_dir, so both a stale prism paired
        # with an upgraded shared table.bin (shifted syllable IDs) and a prism
        # built by an older librime format (e.g. Prism/4.0 under librime 1.18's
        # Prism/5.0) leave Chinese and English modes with zero candidates.
        rime_shared_stamp=$({
            rime_so=$(readlink -f /usr/lib/librime.so 2>/dev/null || true)
            if [ -n "$rime_so" ] && [ -f "$rime_so" ]; then
                stat -c 'engine:%n %s %Y' "$rime_so" 2>/dev/null || true
            fi
            stat -L -c 'deployer:%s %Y' /usr/bin/rime_deployer 2>/dev/null || true
            if [ -d /usr/lib/rime-plugins ]; then
                find -L /usr/lib/rime-plugins -maxdepth 1 -type f -name '*.so' \
                    -printf 'plugin:%f %s %T@\n' 2>/dev/null || true
            fi
            if [ -d /usr/share/rime-data ]; then
                find /usr/share/rime-data -type f \
                    \( -name '*.bin' -o -name '*.yaml' -o -name '*.gram' -o -name '*.lua' \) \
                    -printf 'data:%P %s %T@\n' 2>/dev/null || true
            fi
        } | LC_ALL=C sort | sha256sum | cut -d ' ' -f 1)
        rime_prev_stamp=$(cat /var/lib/locachy/rime/build/.shared-stamp 2>/dev/null || true)
        if [ -n "$rime_shared_stamp" ] && [ "$rime_shared_stamp" != "$rime_prev_stamp" ]; then
            rime_changed=1
        fi
        rime_need_frost=0
        if [ -f /usr/share/rime-data/rime_frost.schema.yaml ] &&
           [ ! -f /var/lib/locachy/rime/build/rime_frost.prism.bin ]; then
            rime_need_frost=1
        fi
        if [ "$rime_changed" = 1 ] || [ "$rime_need_frost" = 1 ] ||
           [ ! -f /var/lib/locachy/rime/build/default.yaml ] ||
           [ ! -f /var/lib/locachy/rime/build/easy_en.prism.bin ]; then
            # Drop stale user-dir compiled tables/prisms so librime rebuilds
            # them cleanly against the current engine and shared_data_dir
            # (preserves userdb).
            rm -rf /var/lib/locachy/rime/build
            # Its errors stay on the build's output; the outputs are checked below.
            rime_deployer --build /var/lib/locachy/rime /usr/share/rime-data >/dev/null || true
            rime_deployer --compile /var/lib/locachy/rime/easy_en.schema.yaml /var/lib/locachy/rime /usr/share/rime-data >/dev/null || true
            rime_ok=1
            [ -f /var/lib/locachy/rime/build/default.yaml ] ||
                { rime_ok=0; echo "make: Rime: build/default.yaml was not made" >&2; }
            if [ -f /var/lib/locachy/rime/easy_en.dict.yaml ] &&
               [ ! -f /var/lib/locachy/rime/build/easy_en.prism.bin ]; then
                rime_ok=0
                echo "make: Rime: build/easy_en.prism.bin was not made" >&2
            fi
            if [ -f /usr/share/rime-data/rime_frost.schema.yaml ] &&
               [ ! -f /var/lib/locachy/rime/build/rime_frost.prism.bin ]; then
                rime_ok=0
                echo "make: Rime: build/rime_frost.prism.bin was not made" >&2
            fi
            [ "$rime_ok" = 1 ] ||
                echo "make: Rime's deployment is incomplete: the input method may offer no candidates until the next build" >&2
            if [ "$rime_ok" = 1 ]; then
                if [ -n "$rime_shared_stamp" ]; then
                    printf '%s\n' "$rime_shared_stamp" >/var/lib/locachy/rime/build/.shared-stamp
                fi
                rime_ver=$(sed -n 's/^Version:[[:space:]]*//p' /usr/lib/pkgconfig/rime.pc 2>/dev/null | head -n 1)
                if [ -n "$rime_ver" ]; then
                    printf '%s\n' "$rime_ver" >/var/lib/locachy/rime/build/.librime-version
                fi
            fi
            rime_redeployed=1
        fi
    fi
fi


# The system's name, in place of the (unowned) symlink to Arch's.
rm -f /etc/os-release
install -m 644 "$src/link/os-release" /etc/os-release
# Process 1 reads rc.conf's services again on SIGHUP. Only the running system's
# own process 1: not when this runs in a chroot or a build root, whose / is not
# process 1's root. stat -L: /proc/1/root is a link, and stat without -L gives
# the link's own device and inode, never the root's.
reload_init() {
    [ "$(stat -L -c %d:%i / 2>/dev/null)" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null)" ] || return 0
    p1=$(readlink /proc/1/exe 2>/dev/null || true)
    if [ "$p1" = /init ] || [ "$p1" = "$lib/init" ]; then
        kill -HUP 1
    fi
}
if [ "$rime_redeployed" = 1 ] &&
   [ "$(stat -L -c %d:%i / 2>/dev/null)" = "$(stat -L -c %d:%i /proc/1/root 2>/dev/null)" ]; then
    # Running locachy-bar keeps the previous Rime deployment mapped until SIGHUP.
    for _proc in /proc/[0-9]*; do
        [ -r "$_proc/comm" ] || continue
        if [ "$(cat "$_proc/comm" 2>/dev/null || true)" = "locachy-bar" ]; then
            kill -HUP "${_proc#/proc/}" 2>/dev/null || true
        fi
    done
fi
# The framebuffer programs that open files (open.c's program:NAME): the
# .desktop file of each that is built (its Exec). rc.conf's program_NAME
# entries for them are offered with its defaults below.
rm -rf /usr/local/share/applications/locachy
install -d /usr/local/share/applications/locachy
for desktop in "$src"/link/applications/*.desktop; do
    program=$(sed -n 's/^Exec=\([^ ]*\).*/\1/p' "$desktop" | head -n 1)
    [ -x "$program" ] || continue
    install -m 644 "$desktop" /usr/local/share/applications/locachy/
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
# ChatGPT is a store recipe now. Keep the old preset as its merge base for
# an existing configuration; neither that configuration nor its data moves.
legacy_chatgpt=/usr/local/share/locachy/containers/chatgpt.conf
chatgpt_base=/var/lib/locachy/apps/baseline/chatgpt.conf
if [ -f "$legacy_chatgpt" ] && [ -f /etc/locachy/containers/chatgpt.conf ] && [ ! -e "$chatgpt_base" ]; then
    install -d /var/lib/locachy/apps/baseline
    install -m 644 "$legacy_chatgpt" "$chatgpt_base"
fi
rm -f "$legacy_chatgpt"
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
# Machine profiles, and their driver packages: each subdirectory with its own
# dkms.conf (an out-of-tree module in DKMS form, tools/GPU-HARDWARE.md), as
# it is: folders 755, regular files 644, nothing else.
machines=/usr/local/share/locachy/machines
if [ -d "$src/machines" ]; then
    rm -rf "$machines"
    install -d -m 755 "$machines"
    install -m 644 "$src"/machines/*.conf "$machines"/
    for pkg in "$src"/machines/*/; do
        pkg=${pkg%/}
        [ -d "$pkg" ] || continue
        if [ -L "$pkg" ] || [ ! -f "$pkg/dkms.conf" ]; then
            echo "make: machines/${pkg##*/}: not a driver package (a folder with a dkms.conf); skipped" >&2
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
install -d -m 0700 /var/lib/locachy/containers
# A container made before its configuration had a file of its own: its cmd,
# net and packages (in /var/lib/locachy/containers/NAME) become NAME.conf.
for d in /var/lib/locachy/containers/*; do
    name=${d##*/}
    conf=/etc/locachy/containers/$name.conf
    if [ ! -f "$d/cmd" ] || [ -e "$conf" ]; then
        continue
    fi
    {
        printf '# %s: made from its cmd, net and packages\n' "$name"
        printf 'command="%s"\n' "$(head -n 1 "$d/cmd")"
        if [ "$(cat "$d/net" 2>/dev/null)" = 1 ]; then
            printf 'network="1"\n'
        fi
        if [ -f "$d/packages" ]; then
            printf 'packages="%s"\n' "$(tr '\n' ' ' <"$d/packages" | sed 's/ *$//')"
        fi
    } >"$conf.new"
    mv "$conf.new" "$conf"
    rm -f "$d/cmd" "$d/net" "$d/packages"
    echo "make: container $name: its configuration is now $conf"
done
# A configuration from before package, extras and arguments: its packages
# become package (the first) and extras (the others), a command with
# arguments becomes command and arguments.
migrate_conf() { # CONF
    if grep -q '^packages=' "$1" && ! grep -q '^package=' "$1"; then
        words=$(sed -n 's/^packages="\(.*\)"$/\1/p' "$1" | tail -n 1)
        first=${words%% *}
        rest=""
        [ "$first" = "$words" ] || rest=${words#* }
        { grep -v '^packages=' "$1"; printf 'package="%s"\nextras="%s"\n' "$first" "$rest"; } >"$1.new"
        mv "$1.new" "$1"
        echo "make: $1: packages are now package ($first) and extras ($rest)"
    fi
    if ! grep -q '^arguments=' "$1"; then
        words=$(sed -n 's/^command="\(.*\)"$/\1/p' "$1" | tail -n 1)
        first=${words%% *}
        if [ "$first" != "$words" ]; then
            { grep -v '^command=' "$1"; printf 'command="%s"\narguments="%s"\n' "$first" "${words#* }"; } >"$1.new"
            mv "$1.new" "$1"
            echo "make: $1: its command is now command ($first) and arguments (${words#* })"
        fi
    fi
    # Repair the shipped Edge default, never replace custom arguments.
    if grep -qx 'package="microsoft-edge-stable-bin"' "$1" &&
       grep -qx 'command="/usr/bin/microsoft-edge-stable"' "$1" &&
       { ! grep -q '^arguments=' "$1" || grep -qx 'arguments=""' "$1"; } &&
       ! grep '^arguments=' "$1" | grep -qv '^arguments=""$'; then
        { grep -v '^arguments=' "$1"; printf 'arguments="--ozone-platform=wayland"\n'; } >"$1.new"
        mv "$1.new" "$1"
        echo "make: $1: Edge uses the native Wayland platform"
    fi
}
for conf in /etc/locachy/containers/*.conf; do
    if [ -f "$conf" ]; then
        migrate_conf "$conf"
    fi
done
# fre:ac started without X11 (process 1 once started a program before
# Xwayland was there, and locachy-app started it anyway) saved its window
# size from a screen of none, negative, with which it never starts again:
# those values go, and it takes its defaults.
for conf in /etc/locachy/containers/*.conf; do
    [ -f "$conf" ] && grep -qx 'package="freac"' "$conf" || continue
    xml=/var/lib/locachy/containers/$(basename "$conf" .conf)/data/.config/freac/freac.xml
    if [ -f "$xml" ] && [ ! -L "$xml" ] && grep -Eq '<value name="Window(Size|Pos)[XY]">-' "$xml"; then
        sed -i -E '/<value name="Window(Size|Pos)[XY]">-/d' "$xml"
        echo "make: $xml: the window size a start without X11 saved is dropped"
    fi
done
install -m 644 "$src/base/rime/mode-labels.conf" /usr/local/share/locachy/ime-mode-labels.conf
# The interface's translations: each catalog of po/LINGUAS,
# checked and compiled, and its locale generated as the Arch Wiki's Locale
# page does it (locale.gen, locale-gen): the programs choose the language by
# LC_MESSAGES, which glibc's gettext needs to be a locale that is there.
rm -rf /usr/local/share/locachy/locale
if [ -f "$src/po/LINGUAS" ]; then
for lang in $(cat "$src/po/LINGUAS"); do
    install -d -m 755 "/usr/local/share/locale/$lang/LC_MESSAGES"
    msgfmt --check -o "/usr/local/share/locale/$lang/LC_MESSAGES/locachy.mo" "$src/po/$lang.po"
    if ! locale -a | grep -qix "$lang\.utf-\?8"; then
        sed -i "s/^#[[:space:]]*\($lang\.UTF-8 UTF-8\)/\1/" /etc/locale.gen
        grep -q "^$lang\.UTF-8 UTF-8" /etc/locale.gen || echo "$lang.UTF-8 UTF-8" >>/etc/locale.gen
        locale-gen
    fi
done
fi
# No shell script is installed that bash cannot read (a quote in a comment
# of an inner script would leave locachy-app unable to start containers).
for script in "$src"/link/*; do
    [ -f "$script" ] || continue # link/pam.d
    if head -n 1 "$script" | grep -q '^#!.*\(ba\)\?sh'; then
        bash -n "$script" || { echo "make: $script: syntax error; nothing of link/ installed" >&2; exit 1; }
    fi
done
install -m 755 "$src/link/link-client" "$lib/link-client"
install -m 755 "$src/link/user-shell" "$lib/user-shell"
install -m 755 "$src/link/network-client" "$lib/network-client"
install -m 755 "$src/link/audio-client" "$lib/audio-client"
install -m 755 "$src/link/bluetooth-client" "$lib/bluetooth-client"
install -D -m 644 "$src/link/50-locachy-bluetooth.conf" /etc/wireplumber/wireplumber.conf.d/50-locachy-bluetooth.conf
install -D -m 644 "$src/link/50-locachy-access.conf" /etc/wireplumber/wireplumber.conf.d/50-locachy-access.conf
install -D -m 644 "$src/link/50-locachy-cameras.conf" /etc/wireplumber/wireplumber.conf.d/50-locachy-cameras.conf
install -D -m 644 "$src/link/50-locachy-sockets.conf" /etc/pipewire/pipewire.conf.d/50-locachy-sockets.conf
install -D -m 644 "$src/link/50-locachy-pulse.conf" /etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf
install -D -m 644 "$src/link/locachy-audio.sysusers" /usr/local/lib/sysusers.d/locachy-audio.conf
install -D -m 644 "$src/link/50-locachy-sysctl.conf" /usr/local/lib/sysctl.d/50-locachy.conf
install -D -m 644 "$src/link/50-locachy-pm.conf" /usr/local/lib/modprobe.d/50-locachy-pm.conf
install -m 755 "$src/link/tailscale-client" "$lib/tailscale-client"
install -m 755 "$src/link/tailnet-ssh-client" "$lib/tailnet-ssh-client"
install -m 755 "$src/link/clash-client" "$lib/clash-client"
install -m 755 "$src/link/tor-client" "$lib/tor-client"
install -m 755 "$src/link/tor-enforce" "$lib/tor-enforce"
install -m 755 "$src/link/rclone-client" "$lib/rclone-client"
install -m 755 "$src/link/locachy-tpm" /usr/local/bin/locachy-tpm
# Boot lock, threat level, biometrics and duress: one queued policy job.
install -m 755 "$src/link/locachy-security" /usr/local/bin/locachy-security
install -m 755 "$src/link/locachy-face-camera" /usr/local/bin/locachy-face-camera
install -m 755 "$src/link/locachy-firmware" /usr/local/bin/locachy-firmware
install -m 755 "$src/link/reboot" /usr/local/bin/reboot
install -m 755 "$src/link/poweroff" /usr/local/bin/poweroff
install -m 755 "$src/link/udev-client" "$lib/udev-client"
# Run around a suspend (system-sleep): the network's and the battery
# history's own steps.
install -D -m 755 "$src/link/network-client-sleep" "$lib/system-sleep/network-client"
install -D -m 755 "$src/link/battery-sleep-hook" "$lib/system-sleep/battery-history"
install -m 755 "$src/link/bus-client" "$lib/bus-client"
install -D -m 644 "$src/link/85-locachy-pm.rules" /usr/local/lib/udev/rules.d/85-locachy-pm.rules
install -D -m 644 "$src/link/90-locachy-network.rules" /usr/local/lib/udev/rules.d/90-locachy-network.rules
install -D -m 644 "$src/link/91-locachy-cameras.rules" /usr/local/lib/udev/rules.d/91-locachy-cameras.rules
# Screen sharing (locachy-app starts its backend) and choosing files in the
# containers: which portal backend answers. These files are projected only
# into managed graphical launch namespaces, never installed host-wide.
install -D -m 644 "$src/link/portals.conf" /usr/local/share/locachy/container-config/xdg-desktop-portal/portals.conf
install -D -m 644 "$src/link/locachy.portal" /usr/local/share/locachy/container-data/xdg-desktop-portal/portals/locachy.portal
install -D -m 644 "$src/link/org.freedesktop.impl.portal.desktop.locachy.service" \
    /usr/local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.locachy.service

install -m 755 "$src/link/ntp-client" "$lib/ntp-client"
install -m 755 "$src/link/timezone-client" "$lib/timezone-client"
install -D -m 644 "$src/link/NetworkManager.conf" /etc/NetworkManager/conf.d/30-locachy-network.conf
# Which variant of the Noto CJK families Han text without a language gets:
# Simplified Chinese first (tools/FONTS.md); the user's fonts.conf comes first.
install -D -m 644 "$src/link/64-locachy-cjk-prefer.conf" /etc/fonts/conf.d/64-locachy-cjk-prefer.conf
# foot sends TERM=foot, which most remote hosts do not know: ssh sends
# xterm-256color for it instead (tools/FOOT-SSH.md). Arch's ssh_config includes
# this directory at its top level, so the file applies to every ssh client.
install -D -m 644 "$src/link/50-locachy-foot-term.conf" /etc/ssh/ssh_config.d/50-locachy-foot-term.conf
# The package helpers, and the Python helper modules (link/locachy_*.py, one
# importable package: install-pkg-tools puts them in $lib and $lib on every
# python3's path).
sh "$src/link/install-pkg-tools" "$src"
# sudo for the user (uid 1000), with its own password. By name: its programs
# run without supplementary groups (app-init), so %wheel would not match there.
user=$(getent passwd 1000 | cut -d: -f1 || true)
if [ -n "$user" ]; then
    {
        printf 'Defaults env_keep += "COLORTERM LOCACHY_TTY_MODE"\n'
        printf '%s ALL=(ALL:ALL) ALL\n' "$user"
    } >/etc/sudoers.d/10-locachy-user.new # a dot: not read yet
    chmod 0440 /etc/sudoers.d/10-locachy-user.new
    if visudo -cqf /etc/sudoers.d/10-locachy-user.new; then
        mv /etc/sudoers.d/10-locachy-user.new /etc/sudoers.d/10-locachy-user
    else
        rm -f /etc/sudoers.d/10-locachy-user.new
        echo "make: sudo for $user not set (visudo refused it)" >&2
    fi
fi
# Before it: one overlay kept from build to build, as nobody, whose home is /
# (pikaur's leaked onto the root).
rm -rf /var/lib/locachy/builder/upper /var/lib/locachy/builder/work /var/lib/locachy/builder/merged \
    /var/lib/locachy/builder/host
for d in /.cache/pikaur /root/.cache/pikaur; do
    if [ -d "$d" ] && [ "$(stat -c %U "$d")" = nobody ]; then
        rm -rf "$d"
    fi
done
# Before process 1 set HOME (/root): what root's programs kept in / as theirs.
rm -rf /.cache/mesa_shader_cache /.cache/dconf /.config/pikaur.conf /.config/pulse
rmdir /.cache /.config 2>/dev/null || true
install -m 755 "$src/link/locachy-app" /usr/local/bin/locachy-app
install -m 755 "$src/link/code-oss" "$lib/code-oss"
# What host programs find first on their PATH: the xdg-open that hands paths
# and URLs to locachy-bar.
install -d "$lib/host-bin"
ln -sfn ../xdg-open "$lib/host-bin/xdg-open"
install -m 755 "$src/link/locachy-net" /usr/local/bin/locachy-net
install -m 755 "$src/link/locachy-setup" /usr/local/bin/locachy-setup
install -m 755 "$src/link/locachy-boot" /usr/local/bin/locachy-boot
install -m 755 "$src/link/locachy-efi" /usr/local/bin/locachy-efi
install -m 755 "$src/link/locachy-storage" /usr/local/bin/locachy-storage
install -m 755 "$src/link/locachy-pair" /usr/local/bin/locachy-pair
install -m 755 "$src/link/locachy-compute" /usr/local/bin/locachy-compute
if [ -d /run/locachy/compute ] && [ ! -L /run/locachy/compute ] && [ ! -e /run/locachy/compute/migrate.lock ]; then
    python3 -I -c 'import os; fd = os.open("/run/locachy/compute/migrate.lock", os.O_RDONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644); os.fchmod(fd, 0o644); os.close(fd)'
fi
install -m 755 "$src/link/compute-client" "$lib/compute-client"
install -d -m 755 "$lib/shutdown.d"
install -m 755 "$src/link/compute-shutdown" "$lib/shutdown.d/compute"
install -m 755 "$src/link/locachy-winmaint" /usr/local/bin/locachy-winmaint
install -m 755 "$src/link/locachy-winiso" /usr/local/bin/locachy-winiso
install -m 755 "$src/link/locachy-gpu-unlock" /usr/local/bin/locachy-gpu-unlock
install -m 755 "$src/link/locachy-gpu-power" /usr/local/bin/locachy-gpu-power
install -m 755 "$src/link/locachy-gpu-graphics" /usr/local/bin/locachy-gpu-graphics
install -m 755 "$src/link/locachy-nvidia" /usr/local/bin/locachy-nvidia
install -D -m 644 "$src/link/modules.json" /usr/local/share/locachy/modules.json
# Each GPU's packages and CDI generators, where the installed locachy-pkg reads them.
install -D -m 644 "$src/link/gpu-drivers.json" /usr/local/share/locachy/gpu-drivers.json
# Adaptive charging model (tools/BATTERY-CHARGING.md): the downloader is run only
# on the user's explicit opt-in; its pinned manifest is the ChromiumOS artifacts' SHA-512.
install -m 755 "$src/link/locachy-battery-model" /usr/local/bin/locachy-battery-model
install -D -m 644 "$src/link/battery-adaptive-manifest.json" /usr/local/share/locachy/battery/manifest.json
install -D -m 644 "$src/link/90-locachy-boot.hook" /etc/pacman.d/hooks/90-locachy-boot.hook
install -D -m 644 "$src/link/pam.d/locachy-lock" /etc/pam.d/locachy-lock
install -D -m 644 "$src/link/pam.d/locachy-lock-fingerprint" /etc/pam.d/locachy-lock-fingerprint
install -D -m 644 "$src/link/pam.d/locachy-lock-face" /etc/pam.d/locachy-lock-face
install -D -m 644 "$src/link/91-locachy-rebuild.hook" /etc/pacman.d/hooks/91-locachy-rebuild.hook
# External pacman transactions take the host's change domain first (PreTransaction,
# AbortOnFail: refused while a LOCachy job holds it; held until pacman exits).
install -m 755 "$src/link/locachy-pacman-guard" "$lib/locachy-pacman-guard"
install -D -m 644 "$src/link/89-locachy-pacman-guard.hook" /etc/pacman.d/hooks/89-locachy-pacman-guard.hook
# The shared compositor's configuration (locachy-seat sets XDG_CONFIG_HOME).
# The shared display's gestures (libinput-gestures, lisgd), which locachy-seat
# runs while it is on the screen.
install -m 755 "$src/link/gestures" "$lib/gestures"
install -D -m 644 "$src/link/libinput-gestures.conf" /etc/locachy/libinput-gestures.conf
install -D -m 644 "$src/link/labwc-rc.xml" /etc/locachy/labwc/rc.xml
# Run by labwc whenever it starts Xwayland: the user admitted, the display published.
install -D -m 644 "$src/link/labwc-xinitrc" /etc/locachy/labwc/xinitrc
# Each container's own session bus (locachy-app), with locachy-bar its tray.
install -D -m 644 "$src/link/container-bus.conf" /usr/local/share/locachy/container-bus.conf
# The host's documents bus (locachy-docs), the user's, in no container.
install -D -m 644 "$src/link/docs-bus.conf" /usr/local/share/locachy/docs-bus.conf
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
# offered again once they are there. A default this source no longer has is
# taken out where rc.conf still has it exactly as offered (a person's own
# value stays), so that the machine profile's applies. A system without
# rc.conf gets this source's. debug_link_mac: the debug cable link's port by its card's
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
    removes = [key for key, value in offers.items()
               if not installed(value) and key in known and current.get(key) in (value, known[key])]
    # A default this source no longer has, still exactly as it was offered
    # (a person's own value stays): taken out, so the machine profile's or the
    # program's own default applies.
    retired = sorted({key for key, value in list(known.items()) + list(RETIRED.items())
                      if key not in offers and current.get(key) == value})
    if mac and "service_link" in current and "debug_link_mac" not in current:
        adds.append(("debug_link_mac", mac))
    if not adds and not removes and not retired:
        break
    try:
        config.update(rc, adds + [(key, None) for key in removes + retired], expected=original)
        break
    except config.ConflictError:
        continue  # another writer changed rc.conf in between: read it again
else:
    sys.exit("make: rc.conf: changed by another writer 20 times in a row; its defaults were not applied")

for key, value in adds:
    if key in offers:
        known[key] = value
for key in removes + retired:
    known.pop(key, None)
for key, value in offers.items():
    if key in current and key not in removes:
        known.setdefault(key, value)
config.atomic_write_bytes(RECORD, (json.dumps({"offered": dict(sorted(known.items()))}, indent=1) + "\n").encode())
for key, value in adds:
    print(f"make: rc.conf: {key} added")
for key in removes:
    print(f"make: rc.conf: {key} taken out ({offers[key]}: not installed)")
for key in retired:
    print(f"make: rc.conf: {key} taken out (no longer a default of this source)")
if any(key.startswith("service_") for key in [k for k, _ in adds] + removes + retired):
    print("services-changed")
PY
grep -v '^services-changed$' "$b/rc-changes" || true
if grep -qx services-changed "$b/rc-changes"; then
    reload_init
fi
# The framebuffer programs' text is Terminus of the screen's scale (screen.c);
# font.psf, the size at scale 1, is used when those cannot be read, as in the
# initramfs (its copy there belongs to --boot).
gzip -dc /usr/share/kbd/consolefonts/ter-u16b.psf.gz >/usr/local/share/locachy/font.psf
# Every size: the text at each scale, and what fits the bar (panel.c).
mkdir -p /usr/local/share/locachy/terminus
for size in 12 14 16 18 20 22 24 28 32; do
    for style in n b; do
        f=/usr/share/kbd/consolefonts/ter-u$size$style.psf.gz
        [ ! -e "$f" ] || gzip -dc "$f" >"/usr/local/share/locachy/terminus/ter-u$size$style.psf"
    done
done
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
