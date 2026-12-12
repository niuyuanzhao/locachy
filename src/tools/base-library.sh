# base-library.sh: the base library, one per C library (ABI). Every base/*.c
# (and, with Wayland, the client code of every base/protocols/*.xml) is
# compiled once with -flto -ffunction-sections -fdata-sections into a static
# archive; every C program and every C test links it with -flto
# -Wl,--gc-sections, so each binary keeps only the base functions it uses.
# Code that needs an optional library is guarded by its CONFIG_* inside base/;
# the archive is compiled with the CONFIG_* of the libraries installed.
#
# Sourced (POSIX sh) by make.sh, installer/make-live.sh and
# tools/test-interaction-regressions.sh, with $src the source tree. It only
# defines functions and variables:
#   base_features FEATURE... | all   the CONFIG_* and pkg-config flags of the
#                                    optional libraries installed: BASE_CFLAGS,
#                                    BASE_LIBS (and IME_CFLAGS, IME_LIBS for ime)
#   base_build OUT CC...             OUT/liblocachy.a (glibc), position-
#                                    independent so the PAM modules and the
#                                    cryptsetup token link it too; OUT/proto has
#                                    the Wayland protocols' headers
#   base_build_musl OUT CC...        OUT/liblocachy-musl.a, for the static
#                                    binaries (process 1, app-init, xdg-open)
#   base_for_tests OUT               the library a test script links
#                                    (BASE_TEST_LINK, BASE_TEST_PROTO)
#   base_musl_for_tests OUT          the musl library a static test binary
#                                    links (BASE_TEST_MUSL_CC, BASE_TEST_MUSL_LINK)
#   BASE_LINK                        the link flags every program has
#   HOOK_*                           the features a program anchors (see below)

[ -n "${src:-}" ] || { echo "base-library.sh: \$src is not set" >&2; exit 2; }

# gcc's archiver with the LTO plugin: an archive of LTO objects made by plain
# ar has no symbol index, and nothing links from it.
command -v gcc-ar >/dev/null 2>&1 || { echo "base-library.sh: gcc-ar (gcc's LTO archiver) is not installed" >&2; exit 1; }
BASE_SEC="-ffunction-sections -fdata-sections"
BASE_LTO="-flto=auto"
BASE_LINK="-Wl,--gc-sections -Wl,--as-needed"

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
    [ "$*" != all ] || set -- freetype networkmanager libinput tty zlib gio jsonc png wayland pipewire canberra ime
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
        wayland)
            if command -v wayland-scanner >/dev/null 2>&1; then
                _base_pkg CONFIG_WAYLAND wayland-client wayland-cursor xkbcommon
            fi
            ;;
        pipewire) _base_pkg CONFIG_PIPEWIRE libpipewire-0.3 ;;
        canberra) _base_pkg CONFIG_CANBERRA libcanberra ;;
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
}

# Supply only the Linux UAPI directories: musl provides the libc headers.
base_musl_uapi() {
    local d
    mkdir -p "$1/uapi" || return 1
    for d in linux asm asm-generic drm sound; do
        ln -sfn "/usr/include/$d" "$1/uapi/$d" || return 1
    done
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

base_build() { # OUT CC...
    _out=$1
    shift
    mkdir -p "$_out/obj" "$_out/proto"
    rm -f "$_out"/obj/*.o "$_out"/proto/* "$_out/liblocachy.a"
    if [ -n "$BASE_WAYLAND" ]; then
        for _xml in "$src"/base/protocols/*.xml; do
            _p=$(basename "$_xml" .xml)
            wayland-scanner client-header "$_xml" "$_out/proto/$_p-client-protocol.h"
            wayland-scanner private-code "$_xml" "$_out/proto/$_p-protocol.c"
        done
        for _xml in "$src"/base/protocols/*.xml; do
            _p=$(basename "$_xml" .xml)
            "$@" -fPIC $BASE_SEC $BASE_LTO -c "$_out/proto/$_p-protocol.c" -o "$_out/obj/protocol-$_p.o"
        done
    fi
    # Every file is compiled, so one run names every one that fails.
    _bad=
    for _c in "$src"/base/*.c; do
        "$@" -fPIC $BASE_SEC $BASE_LTO $BASE_CFLAGS $IME_CFLAGS -I"$_out/proto" \
            -c "$_c" -o "$_out/obj/$(basename "$_c" .c).o" || _bad="$_bad ${_c##*/}"
    done
    [ -z "$_bad" ] || { echo "FAIL base library (glibc): not compiled:$_bad"; return 1; }
    gcc-ar rcs "$_out/liblocachy.a" "$_out"/obj/*.o
}

# _base_musl_lto DIR CC...: BASE_MUSL_LTO, gcc's LTO where musl-gcc's specs
# link with its plugin; where they do not, the static binaries are built
# without LTO, and the build says so. DIR: a scratch directory.
_base_musl_lto() {
    _dir=$1
    shift
    mkdir -p "$_dir"
    BASE_MUSL_LTO=$BASE_LTO
    if ! printf 'int main(void){return 0;}\n' | "$@" $BASE_SEC $BASE_LTO -Wl,--gc-sections -x c - \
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
    _base_musl_lto "$_out/musl" "$@"
    _bad=
    for _c in "$src"/base/*.c; do
        "$@" $BASE_SEC $BASE_MUSL_LTO -c "$_c" -o "$_out/musl/$(basename "$_c" .c).o" || _bad="$_bad ${_c##*/}"
    done
    [ -z "$_bad" ] || { echo "FAIL base library (musl): not compiled:$_bad"; return 1; }
    if [ -n "$BASE_MUSL_LTO" ]; then
        gcc-ar rcs "$_out/liblocachy-musl.a" "$_out"/musl/*.o
    else
        ar rcs "$_out/liblocachy-musl.a" "$_out"/musl/*.o
    fi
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
    base_musl_uapi "$1" || return 1
    _musl="musl-gcc -static -O2 -Wall -Wextra -Werror -I$src/base/include -I$src/base -isystem $1/uapi"
    if [ -n "${LOCACHY_BASE_MUSL_LIB:-}" ]; then
        [ -f "$LOCACHY_BASE_MUSL_LIB/liblocachy-musl.a" ] ||
            { echo "base-library.sh: LOCACHY_BASE_MUSL_LIB=$LOCACHY_BASE_MUSL_LIB has no liblocachy-musl.a" >&2; return 1; }
        _base_musl_lto "$1" $_musl
        _musl_lib=$LOCACHY_BASE_MUSL_LIB
    else
        base_build_musl "$1" $_musl || return 1
        _musl_lib=$1
    fi
    BASE_TEST_MUSL=$_musl_lib/liblocachy-musl.a
    BASE_TEST_MUSL_CC="$_musl $BASE_SEC $BASE_MUSL_LTO"
    BASE_TEST_MUSL_LINK="-Wl,--gc-sections $BASE_TEST_MUSL"
}

# The features a program anchors. GNU ld does not take an archive member for
# a weak undefined reference alone, so the base's optional parts (called
# weakly from screen.c, keys.c, ui.c and others) are in a program only where
# it names one of their symbols; --gc-sections then drops what it does not use.
HOOK_THEME="-Wl,-u,theme_get -Wl,-u,theme_reload"
HOOK_THEME_WATCH="$HOOK_THEME -Wl,-u,theme_watch_open -Wl,-u,theme_watch_read"
HOOK_CC="-Wl,-u,cc_init -Wl,-u,cc_refresh -Wl,-u,cc_layout_size -Wl,-u,cc_paint -Wl,-u,cc_hover -Wl,-u,cc_press -Wl,-u,cc_drag -Wl,-u,cc_release -Wl,-u,cc_cancel -Wl,-u,screen_cc_key -Wl,-u,screen_cc_open -Wl,-u,screen_cc_poll_fd -Wl,-u,screen_cc_tick"
HOOK_BAR="-Wl,-u,base_status_fields $HOOK_CC"
HOOK_OPEN="-Wl,-u,open_request_publish"
HOOK_RAW="-Wl,-u,base_raw_cancel -Wl,-u,base_raw_emit -Wl,-u,base_raw_exclusive -Wl,-u,base_raw_pending"
HOOK_DATA="-Wl,-u,wl_data_active -Wl,-u,wl_data_clipboard_get -Wl,-u,wl_data_clipboard_set -Wl,-u,wl_data_clipboard_clear -Wl,-u,wl_data_drag_active -Wl,-u,wl_data_drag_start -Wl,-u,wl_data_drag_start_key -Wl,-u,wl_data_press_serial"
HOOK_TTY="-Wl,-u,tty_backend_wanted -Wl,-u,tty_backend_active -Wl,-u,tty_backend_run -Wl,-u,tty_backend_close -Wl,-u,tty_backend_clipboard_set"
HOOK_OSK="-Wl,-u,osk_init -Wl,-u,osk_set_dock -Wl,-u,osk_set_row_height -Wl,-u,osk_collapse -Wl,-u,osk_expand -Wl,-u,osk_hide -Wl,-u,osk_toggle -Wl,-u,osk_height -Wl,-u,osk_set_size -Wl,-u,osk_touch_down -Wl,-u,osk_touch_move -Wl,-u,osk_touch_up -Wl,-u,osk_touch_cancel -Wl,-u,osk_tick -Wl,-u,osk_next_deadline_ms -Wl,-u,osk_draw -Wl,-u,keys_inject -Wl,-u,panel_set_osk_state -Wl,-u,screen_osk_tick_ms -Wl,-u,screen_osk_pointer"
HOOK_BASE="$HOOK_RAW $HOOK_TTY $HOOK_OSK"
# A program that opens as a window on the shared display: window backend + data device.
HOOK_WIN="-Wl,-u,wl_backend_open $HOOK_DATA"
