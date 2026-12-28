# base-library.sh: the base library, one per C library (ABI). Every base/*.c
# (and, with Wayland, the client code of every base/protocols/*.xml) is
# compiled once with -flto -ffunction-sections -fdata-sections into a static
# archive; every C program and every C test links it with -flto
# -Wl,--gc-sections, so each binary keeps only the base functions it uses.
# Code that needs an optional library is guarded by its CONFIG_* inside base/;
# the archive is compiled with the CONFIG_* of the libraries installed.
#
# Sourced (POSIX sh) by make.sh, installer/make-live.sh,
# tools/test-interaction-regressions.sh and link/install-pkg-tools, with $src
# the source tree. It only defines functions and variables:
#   install_file [--keep-prev] MODE SOURCE DEST
#                                    DEST a copy of SOURCE in one rename,
#                                    left as it is when it has those bytes,
#                                    mode and owner already (see below)
#   install_tree [--keep] SOURCE DEST
#                                    the folder DEST a copy of SOURCE, each
#                                    file through install_file
#   base_features FEATURE... | all   the CONFIG_* and pkg-config flags of the
#                                    optional libraries installed: BASE_CFLAGS,
#                                    BASE_LIBS (and IME_CFLAGS, IME_LIBS for ime)
#   base_build OUT CC...             OUT/liblocachy.a (glibc), position-
#                                    independent so the PAM modules and the
#                                    cryptsetup token link it too; OUT/proto has
#                                    the Wayland protocols' headers
#   base_build_musl OUT CC...        OUT/liblocachy-musl.a, for the static
#                                    binaries (process 1, app-init, xdg-open);
#                                    OUT/uapi has the kernel's UAPI headers
#   base_for_tests OUT               the library a test script links
#                                    (BASE_TEST_LINK, BASE_TEST_PROTO)
#   base_musl_for_tests OUT          the musl library a static test binary
#                                    links (BASE_TEST_MUSL_CC, BASE_TEST_MUSL_LINK)
#   BASE_LINK                        the link flags every program has
#   HOOK_*                           the features a program anchors (see below)
#   pool_run, pool_wait              compiles in the build pool (see below)

[ -n "${src:-}" ] || { echo "base-library.sh: \$src is not set" >&2; exit 2; }

# install_file [--keep-prev] MODE SOURCE DEST: DEST becomes a copy of SOURCE
# with MODE, owned by whoever installs, in one rename (DEST.new beside it, then
# mv -f), its folder made when missing. A DEST that has those bytes, that mode
# and that owner already is left as it is, its inode and ctime too: process 1's
# update scan takes a replaced file for a changed one (a program, a script, a
# module a running service imported). --keep-prev keeps the DEST it replaces
# as DEST.prev (a hard link). Every file make.sh and install-pkg-tools install
# goes through here (install_tree for a whole folder).
install_owner="$(id -u):$(id -g)"
install_file() {
    _keep=
    [ "$1" != --keep-prev ] || { _keep=1; shift; }
    if [ -f "$3" ] && [ ! -L "$3" ] && [ "$(stat -c '%a %u:%g' "$3")" = "${1#0} $install_owner" ] &&
        cmp -s "$2" "$3"; then
        return 0
    fi
    mkdir -p "$(dirname "$3")"
    install -m "$1" "$2" "$3.new"
    if [ -n "$_keep" ] && [ -f "$3" ] && ! [ "$3" -ef "$3.prev" ]; then
        ln -f "$3" "$3.prev"
    fi
    mv -f "$3.new" "$3"
}
# install_tree [--keep] SOURCE DEST: the folder DEST becomes a copy of SOURCE:
# folders 755, each file through install_file with its mode in SOURCE, and
# what SOURCE does not have removed (with --keep, left: DEST has files of
# others too).
install_tree() {
    _prune=1
    [ "$1" != --keep ] || { _prune=; shift; }
    _to=${2%/}
    (cd "$1" && find . -type d) | while IFS= read -r _p; do
        [ -d "$_to/${_p#./}" ] || install -d -m 755 "$_to/${_p#./}"
    done
    (cd "$1" && find . -type f) | while IFS= read -r _p; do
        install_file "$(stat -c %a "$1/$_p")" "$1/$_p" "$_to/${_p#./}"
    done
    [ -n "$_prune" ] || return 0
    (cd "$_to" && find . -depth ! -name .) | while IFS= read -r _p; do
        if [ -d "$_to/$_p" ] && [ ! -L "$_to/$_p" ]; then
            [ -d "$1/$_p" ] || rm -rf "$_to/$_p"
        elif [ ! -f "$1/$_p" ] || [ -L "$_to/$_p" ]; then
            rm -f "$_to/$_p"
        fi
    done
}

# The build pool: compiles run beside each other, each holding a slot of the
# GNU make jobserver (the POSIX one, a named pipe of one-byte tokens:
# https://www.gnu.org/software/make/manual/html_node/POSIX-Jobserver.html).
# gcc's -flto=auto takes its link-time jobs from the same jobserver, so
# compiles and LTO partitions together never use more slots than it has.
# A caller's jobserver (MAKEFLAGS=... --jobserver-auth=fifo:PATH: a build
# inside a build) is joined; else one is made with as many slots as the
# update's build pool (locachy_transaction.py build-slots: the CPUs and
# memory this process may use).
#   pool_run NAME CMD...  CMD in the background, once it has a slot; its
#                         output (stdout and stderr) is printed whole, on
#                         stderr, once it and those started before it ended
#   pool_wait             every job started has ended; POOL_FAILED
#                         (" NAME...") names those of this batch that failed
pool_open() { # DIR: the jobs' output files (and the pool's pipe, if made here)
    [ "${_pool_dir:-}" != "$1" ] || return 0
    mkdir -p "$1" || return 1
    _pool_dir=$1 _pool_jobs= _pool_seq=0 _pool_shown=0 POOL_FAILED=
    case " ${MAKEFLAGS:-} " in
    *" --jobserver-auth=fifo:"*)
        _pool_fifo=${MAKEFLAGS##*--jobserver-auth=fifo:}
        _pool_fifo=${_pool_fifo%% *}
        exec 9<>"$_pool_fifo" || return 1
        ;;
    *)
        if ! _pool_slots=$(python3 -I "$src/link/locachy_transaction.py" build-slots "$1"); then
            echo "base-library.sh: the build pool's size is unknown; one job at a time" >&2
            _pool_slots=1
        fi
        _pool_fifo=$1/jobserver
        rm -f "$_pool_fifo" && mkfifo -m 600 "$_pool_fifo" && exec 9<>"$_pool_fifo" || return 1
        # Every slot is a token: this shell itself only waits.
        printf "%${_pool_slots}s" "" | tr ' ' + >&9
        MAKEFLAGS="-j$_pool_slots --jobserver-auth=fifo:$_pool_fifo"
        export MAKEFLAGS
        ;;
    esac
}

_pool_show() { # the output of the jobs that ended, in the order they started
    while [ "$_pool_shown" -lt "$_pool_seq" ]; do
        _pool_i=$((_pool_shown + 1))
        [ -f "$_pool_dir/$_pool_i.rc" ] || return 0
        cat "$_pool_dir/$_pool_i.log" >&2
        [ "$(cat "$_pool_dir/$_pool_i.rc")" = 0 ] || POOL_FAILED="$POOL_FAILED $(cat "$_pool_dir/$_pool_i.name")"
        rm -f "$_pool_dir/$_pool_i".*
        _pool_shown=$_pool_i
    done
}

pool_run() { # NAME COMMAND...
    [ -n "${_pool_dir:-}" ] || pool_open "${b:-${TMPDIR:-/tmp}}/pool" || return 1
    [ "$_pool_seq" -gt 0 ] || POOL_FAILED=
    _pool_show
    # A slot: one token from the pipe (it blocks until one is free).
    _pool_token=$(dd bs=1 count=1 <&9 2>/dev/null | od -An -to1 | tr -d ' ')
    [ -n "$_pool_token" ] || return 1
    _pool_seq=$((_pool_seq + 1))
    printf '%s\n' "$1" >"$_pool_dir/$_pool_seq.name"
    shift
    (
        if "$@" >"$_pool_dir/$_pool_seq.log" 2>&1; then echo 0; else echo 1; fi >"$_pool_dir/$_pool_seq.rc.new"
        mv "$_pool_dir/$_pool_seq.rc.new" "$_pool_dir/$_pool_seq.rc"
        printf "\\$_pool_token" >&9
    ) &
    _pool_jobs="$_pool_jobs $!"
}

pool_wait() {
    for _pool_pid in $_pool_jobs; do
        wait "$_pool_pid"
    done
    _pool_jobs=
    _pool_show
    _pool_seq=0 _pool_shown=0
}

BASE_SEC="-ffunction-sections -fdata-sections"
BASE_LTO="-flto=auto"
BASE_LINK="-Wl,--gc-sections -Wl,--as-needed"
# Extra compiler flags found by _base_musl_env for musl-gcc (e.g.
# -fno-link-libatomic on GCC 16+ where musl-gcc.specs does not search the
# directory holding libatomic_asneeded.a; set empty when not needed), and LTO.
BASE_MUSL_FLAGS= BASE_MUSL_LTO=

_base_pkg() { # DEFINE PKG...: DEFINE and the packages' flags, where all are installed
    _def=$1
    shift
    pkg-config --exists "$@" 2>/dev/null || return 0
    BASE_CFLAGS="$BASE_CFLAGS -D$_def $(pkg-config --cflags "$@")"
    BASE_LIBS="$BASE_LIBS $(pkg-config --libs "$@")"
    BASE_HAVE="$BASE_HAVE $_def"
}

base_features() {
    BASE_CFLAGS= BASE_LIBS= BASE_HAVE= IME_CFLAGS= IME_LIBS=
    [ "$*" != all ] || set -- freetype networkmanager libinput tty zlib gio jsonc png wayland gbm pipewire canberra openssl ime
    for _feature in "$@"; do
        case $_feature in
        freetype) _base_pkg CONFIG_FREETYPE freetype2 fontconfig ;;
        networkmanager) _base_pkg CONFIG_NETWORKMANAGER libnm ;;
        libinput) _base_pkg CONFIG_LIBINPUT libinput ;;
        tty) BASE_CFLAGS="$BASE_CFLAGS -DCONFIG_TTY" BASE_HAVE="$BASE_HAVE CONFIG_TTY" ;;
        zlib) _base_pkg CONFIG_ZLIB zlib ;;
        gio) _base_pkg CONFIG_GIO gio-2.0 ;;
        jsonc) _base_pkg CONFIG_JSONC json-c ;;
        png) _base_pkg CONFIG_PNG libpng ;;
        wayland) ! command -v wayland-scanner >/dev/null 2>&1 || _base_pkg CONFIG_WAYLAND wayland-client wayland-cursor xkbcommon ;;
        gbm) _base_pkg CONFIG_GBM gbm ;;
        pipewire) _base_pkg CONFIG_PIPEWIRE libpipewire-0.3 ;;
        canberra) _base_pkg CONFIG_CANBERRA libcanberra ;;
        openssl) _base_pkg CONFIG_OPENSSL openssl ;;
        ime)
            # Rime's Lua plugin and libinput link different Lua versions, whose
            # functions have the same names: the plugin's comes first, or the
            # schema's Lua scripts get the other one and Rime aborts in a Lua
            # panic. (libinput runs Lua only for plugins, which these programs
            # do not load.) IME_LIBS go before BASE_LIBS on a link line.
            if [ "${IME:-1}" != 0 ] && [ -f /usr/include/rime_api.h ] && [ -f /usr/lib/librime.so ]; then
                _lua=$(ldd /usr/lib/rime-plugins/librime-lua.so 2>/dev/null | sed -n 's/^[[:space:]]*\(liblua[^ ]*\) => .*/\1/p' | head -n 1)
                IME_CFLAGS="-DCONFIG_IME"
                IME_LIBS="-lrime${_lua:+ -Wl,--push-state,--no-as-needed -l:$_lua -Wl,--pop-state}"
                BASE_HAVE="$BASE_HAVE CONFIG_IME"
            fi
            ;;
        *) echo "base-library.sh: unknown feature $_feature" >&2; exit 2 ;;
        esac
    done
    BASE_LIBS="$BASE_LIBS -lm"
    case " $BASE_HAVE " in *" CONFIG_WAYLAND "*) BASE_WAYLAND=1 ;; *) BASE_WAYLAND= ;; esac
    case " $BASE_HAVE " in
        *" CONFIG_PNG "*) HOOK_CC="$HOOK_CC_BASE -Wl,-u,base_screenshot_save_rgb -Wl,-u,base_screenshot_copy_rgb" ;;
        *) HOOK_CC=$HOOK_CC_BASE ;;
    esac
    HOOK_BAR="$HOOK_BAR_BASE $HOOK_CC"
}

base_fonts() { # ROOT (empty on the host)
    local dest="$1/usr/local/share/locachy" size style font
    mkdir -p "$dest/terminus"
    gzip -dc /usr/share/kbd/consolefonts/ter-u16b.psf.gz >"$dest/font.psf"
    for size in 12 14 16 18 20 22 24 28 32; do
        for style in n b; do
            font=ter-u$size$style.psf
            [ ! -e "/usr/share/kbd/consolefonts/$font.gz" ] ||
                gzip -dc "/usr/share/kbd/consolefonts/$font.gz" >"$dest/terminus/$font"
        done
    done
}

base_translations() { # ROOT [LOCALE_CALLBACK]
    local root=$1 lang dest
    [ -f "$src/po/LINGUAS" ] || return 0
    for lang in $(cat "$src/po/LINGUAS"); do
        dest="$root/usr/local/share/locale/$lang/LC_MESSAGES"
        install -d -m 755 "$dest"
        msgfmt --check -o "$dest/locachy.mo" "$src/po/$lang.po"
        "${2:-:}" "$lang"
    done
}

# Common compiler/link fragments; call after base_build has prepared protocols.
base_program_flags() { # OUT
    BASE_PROGRAM_CFLAGS="$BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$1/proto $BASE_CFLAGS"
    BASE_PROGRAM_LIBS="$BASE_LINK $1/liblocachy.a $BASE_LIBS"
}

# _base_archive NAME OBJ AR ARCHIVE CC...: every base/*.c compiled (CC... -c)
# in the build pool into OBJ, then archived with AR (gcc-ar for LTO objects:
# gcc's archiver with the LTO plugin; an archive of LTO objects made by plain
# ar has no symbol index, and nothing links from it). Checked here, where a
# build needs it, not when this file is sourced: install-pkg-tools sources it
# too, and builds nothing.
_base_archive() {
    _name=$1 _obj=$2 _ar=$3 _lib=$4
    shift 4
    command -v "$_ar" >/dev/null 2>&1 ||
        { echo "base-library.sh: $_ar (the archiver of the base library, $_name) is not installed" >&2; return 1; }
    # Every file is compiled, so one run names every one that fails.
    for _c in "$src"/base/*.c; do
        pool_run "${_c##*/}" "$@" -c "$_c" -o "$_obj/$(basename "$_c" .c).o"
    done
    pool_wait
    [ -z "$POOL_FAILED" ] || { echo "FAIL base library ($_name): not compiled:$POOL_FAILED"; return 1; }
    "$_ar" rcs "$_lib" "$_obj"/*.o
}

base_build() { # OUT CC...
    _out=$1
    shift
    mkdir -p "$_out/obj" "$_out/proto"
    rm -f "$_out"/obj/*.o "$_out"/proto/* "$_out/liblocachy.a"
    pool_open "$_out/pool" || return 1
    if [ -n "$BASE_WAYLAND" ]; then
        # A protocol's code needs no header: it compiles while the next is made.
        for _xml in "$src"/base/protocols/*.xml "$src/pkgbuilds/labwc-locachy/locachy-window-owner-v1.xml"; do
            _p=$(basename "$_xml" .xml)
            wayland-scanner client-header "$_xml" "$_out/proto/$_p-client-protocol.h"
            wayland-scanner private-code "$_xml" "$_out/proto/$_p-protocol.c"
            pool_run "$_p-protocol.c" "$@" -fPIC $BASE_SEC $BASE_LTO -c "$_out/proto/$_p-protocol.c" -o "$_out/obj/protocol-$_p.o"
        done
    fi
    _base_archive glibc "$_out/obj" gcc-ar "$_out/liblocachy.a" \
        "$@" -fPIC $BASE_SEC $BASE_LTO $BASE_CFLAGS $IME_CFLAGS -I"$_out/proto"
}

# _base_musl_env OUT CC...: OUT/uapi, the kernel's UAPI directories alone (musl
# has the C library's headers), and BASE_MUSL_LTO, gcc's LTO where musl-gcc's
# specs link with its plugin; where they do not, the static binaries are built
# without LTO, and the build says so.
_base_musl_env() {
    _dir=$1
    shift
    mkdir -p "$_dir/uapi" || return 1
    for _d in linux asm asm-generic drm sound; do
        ln -sfn "/usr/include/$_d" "$_dir/uapi/$_d" || return 1
    done
    BASE_MUSL_FLAGS=
    if ! printf 'int main(void){return 0;}\n' | "$@" -x c - -o "$_dir/lto-probe" >/dev/null 2>&1 &&
        printf 'int main(void){return 0;}\n' | "$@" -fno-link-libatomic -x c - -o "$_dir/lto-probe" >/dev/null 2>&1; then
        BASE_MUSL_FLAGS=-fno-link-libatomic
    fi
    BASE_MUSL_LTO=$BASE_LTO
    if ! printf 'int main(void){return 0;}\n' | "$@" $BASE_MUSL_FLAGS $BASE_SEC $BASE_LTO -Wl,--gc-sections -x c - \
        -o "$_dir/lto-probe" >"$_dir/lto-probe.log" 2>&1; then
        BASE_MUSL_LTO=
        echo "base-library.sh: musl-gcc does not link with LTO; the static binaries are built without it:" >&2
        head -n 5 "$_dir/lto-probe.log" >&2
    fi
    rm -f "$_dir/lto-probe" "$_dir/lto-probe.log"
}

base_build_musl() { # OUT CC...
    _out=$1
    shift
    mkdir -p "$_out/musl"
    rm -f "$_out"/musl/*.o "$_out/liblocachy-musl.a"
    _base_musl_env "$_out" "$@" || return 1
    pool_open "$_out/pool" || return 1
    _base_archive musl "$_out/musl" "${BASE_MUSL_LTO:+gcc-}ar" "$_out/liblocachy-musl.a" "$@" $BASE_MUSL_FLAGS $BASE_SEC $BASE_MUSL_LTO
}

# base_for_tests OUT: the glibc base library a test program links: the one
# tools/test-interaction-regressions.sh built and exported as LOCACHY_BASE_LIB,
# else one built into OUT as the runner builds it. Sets BASE_TEST_LINK (put it
# after the test's sources and before its own libraries) and BASE_TEST_PROTO
# (the Wayland protocols' headers).
base_for_tests() {
    base_features all
    if [ -n "${LOCACHY_BASE_LIB:-}" ]; then
        [ -f "$LOCACHY_BASE_LIB/liblocachy.a" ] ||
            { echo "base-library.sh: LOCACHY_BASE_LIB=$LOCACHY_BASE_LIB has no liblocachy.a" >&2; return 1; }
        _test_lib=$LOCACHY_BASE_LIB
    else
        base_build "$1" gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -I"$src/base/include" -I"$src/base" ||
            return 1
        _test_lib=$1
    fi
    BASE_TEST_LINK="$BASE_LTO $BASE_LINK $_test_lib/liblocachy.a $BASE_LIBS"
    BASE_TEST_PROTO=$_test_lib/proto
}

# base_musl_for_tests OUT: the musl base library a static test binary links:
# the one tools/test-interaction-regressions.sh built and exported as
# LOCACHY_BASE_MUSL_LIB, else one built into OUT as make.sh builds it. Sets
# BASE_TEST_MUSL_CC (musl-gcc with make.sh's flags; the kernel's UAPI headers
# from OUT/uapi) and BASE_TEST_MUSL_LINK (put it after the sources).
base_musl_for_tests() {
    _musl="musl-gcc -static -O2 -Wall -Wextra -Werror -I$src/base/include -I$src/base -isystem $1/uapi"
    if [ -n "${LOCACHY_BASE_MUSL_LIB:-}" ]; then
        [ -f "$LOCACHY_BASE_MUSL_LIB/liblocachy-musl.a" ] ||
            { echo "base-library.sh: LOCACHY_BASE_MUSL_LIB=$LOCACHY_BASE_MUSL_LIB has no liblocachy-musl.a" >&2; return 1; }
        _base_musl_env "$1" $_musl || return 1
        _musl_lib=$LOCACHY_BASE_MUSL_LIB
    else
        base_build_musl "$1" $_musl || return 1
        _musl_lib=$1
    fi
    BASE_TEST_MUSL=$_musl_lib/liblocachy-musl.a
    BASE_TEST_MUSL_CC="$_musl $BASE_MUSL_FLAGS $BASE_SEC $BASE_MUSL_LTO"
    BASE_TEST_MUSL_LINK="-Wl,--gc-sections $BASE_TEST_MUSL"
}

# The features a program anchors. GNU ld does not take an archive member for
# a weak undefined reference alone, so the base's optional parts (called
# weakly from screen.c, keys.c, ui.c and others) are in a program only where
# it names one of their symbols; --gc-sections then drops what it does not use.
HOOK_THEME="-Wl,-u,theme_get -Wl,-u,theme_reload"
HOOK_THEME_WATCH="$HOOK_THEME -Wl,-u,theme_watch_open -Wl,-u,theme_watch_read"
HOOK_CC_BASE="-Wl,-u,cc_init -Wl,-u,cc_refresh -Wl,-u,cc_layout_size -Wl,-u,cc_paint -Wl,-u,cc_pointer -Wl,-u,cc_rotation -Wl,-u,screen_cc_key -Wl,-u,screen_bar_poll_prepare -Wl,-u,screen_bar_poll_dispatch"
HOOK_BAR_BASE="-Wl,-u,base_status_fields -Wl,-u,base_status_poll_prepare -Wl,-u,base_status_poll_dispatch -Wl,-u,base_audio_set_persistent"
HOOK_CC=$HOOK_CC_BASE
HOOK_BAR="$HOOK_BAR_BASE $HOOK_CC"
HOOK_OPEN="-Wl,-u,open_request_publish"
HOOK_RAW="-Wl,-u,base_raw_cancel -Wl,-u,base_raw_emit -Wl,-u,base_raw_exclusive -Wl,-u,base_raw_pending"
HOOK_DATA="-Wl,-u,wl_data_active -Wl,-u,wl_data_clipboard_get -Wl,-u,wl_data_clipboard_set -Wl,-u,wl_data_clipboard_clear -Wl,-u,wl_data_drag_active -Wl,-u,wl_data_drag_start -Wl,-u,wl_data_press_serial"
HOOK_TTY="-Wl,-u,tty_backend_wanted -Wl,-u,tty_backend_active -Wl,-u,tty_backend_run -Wl,-u,tty_backend_close -Wl,-u,tty_backend_clipboard_set"
HOOK_OSK="-Wl,-u,osk_init -Wl,-u,osk_set_dock -Wl,-u,osk_set_row_height -Wl,-u,osk_set_visibility -Wl,-u,osk_nav -Wl,-u,osk_height -Wl,-u,osk_set_size -Wl,-u,osk_touch -Wl,-u,osk_tick -Wl,-u,osk_next_deadline_ms -Wl,-u,osk_draw -Wl,-u,keys_inject -Wl,-u,panel_set_osk_state -Wl,-u,screen_osk_tick_ms -Wl,-u,screen_osk_pointer -Wl,-u,screen_cc_key"
HOOK_BASE="$HOOK_RAW $HOOK_TTY $HOOK_OSK"
# A program that opens as a window on the shared display: window backend + data device.
HOOK_WIN="-Wl,-u,wl_backend_open $HOOK_DATA"
