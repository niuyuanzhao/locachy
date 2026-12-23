#!/bin/sh
# make-live.sh [--check] SOURCE ROOT: the live medium's own programs, for any
# CPU of its architecture, into the folder ROOT, as make.sh builds and installs
# them on a system (every one linking the base library, tools/base-library.sh).
# live-update.py runs it, on the medium's own packages; --check adds -Werror
# (tools/build-check.sh):
#   /usr/local/bin/installer             the full-screen installation (progs/installer.c)
#   /usr/local/bin/rescue                the independent rescue interface (progs/rescue.c)
#   /usr/local/bin/term                  its terminal: a root shell, for repairs
#   /usr/local/lib/locachy/keytable      the key table of the layout chosen (libxkbcommon)
#   /usr/local/lib/locachy/clipboard     the clipboard they copy and paste with (its socket)
#   /usr/local/share/locachy/font.psf, terminus/   their text (Terminus)
#   /etc/fonts/conf.d/64-locachy-cjk-prefer.conf    Han text's CJK variant (tools/FONTS.md)
#   /usr/local/share/locale/LL_CC/       their translations (po/LINGUAS)
#   /usr/lib/locale/LL_CC.utf8/          the locales those need (localedef)
set -eu
werror=
if [ "${1:-}" = --check ]; then
    werror=-Werror
    shift
fi
src=$1
root=$2
b=$(mktemp -d)
trap 'rm -rf "$b"' EXIT

# The base library for the baseline every CPU of this architecture runs
# (locachy_sys.py), with the optional libraries the medium has
# (installer/packages.x86_64): FreeType and fontconfig, NetworkManager and GIO
# (status.c's BlueZ client uses GDBus), libinput, and Wayland (the clipboard's
# protocol; libwayland and libxkbcommon are on the medium for it and for
# keytable). No input method here.
march=$(python3 -I "$src/link/locachy_sys.py" arch baseline_march)
. "$src/tools/base-library.sh"
base_features freetype networkmanager libinput gio jsonc wayland
base_build "$b" gcc -O2 -march="$march" -mtune=generic -Wall -Wextra $werror -D_GNU_SOURCE \
    -I"$src/base/include" -I"$src/base"
base_program_flags "$b"
cc="gcc -O2 -march=$march -mtune=generic -Wall -Wextra $werror -D_GNU_SOURCE $BASE_PROGRAM_CFLAGS"
lib=$BASE_PROGRAM_LIBS
# The base features they have, as make.sh's direct programs.
live_hooks="$HOOK_THEME $HOOK_RAW $HOOK_BAR $HOOK_OSK"
mkdir -p "$root/usr/local/bin" "$root/usr/local/lib/locachy"
$cc -o "$root/usr/local/bin/installer" "$src/progs/installer.c" \
    $live_hooks $lib
$cc -o "$root/usr/local/bin/term" "$src/progs/term.c" $live_hooks $lib
$cc -o "$root/usr/local/bin/rescue" "$src/progs/rescue.c" \
    $live_hooks $lib
$cc $(pkg-config --cflags xkbcommon) -o "$root/usr/local/lib/locachy/keytable" "$src/progs/keytable.c" \
    $lib $(pkg-config --libs xkbcommon)
$cc -o "$root/usr/local/lib/locachy/clipboard" "$src/progs/clipboard.c" $lib

base_fonts "$root"
# Han text's Noto CJK variant, as on an installed system (make.sh, tools/FONTS.md).
install -D -m 644 "$src/link/64-locachy-cjk-prefer.conf" "$root/etc/fonts/conf.d/64-locachy-cjk-prefer.conf"

# The translations, and their locales: the interface's language is chosen
# by LC_MESSAGES (base/i18n.c), which needs the locale generated. Each is a
# directory, as glibc's own C.utf8: locale-gen, which glibc's pacman hook
# runs, removes the archive (locale-archive); a directory stays.
mkdir -p "$root/usr/lib/locale"
live_locale() { localedef -i "$1" -f UTF-8 "$root/usr/lib/locale/$1.utf8"; }
live_locale en_US
base_translations "$root" live_locale
