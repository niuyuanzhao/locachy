#!/bin/sh
# make-live.sh [--check] SOURCE ROOT: the live medium's own programs, built on
# the ISO's build host (the same Arch packages as the medium's) for any x86-64,
# into its root file system ROOT (archiso's airootfs), as make.sh builds and
# installs them on a system (every one linking the base library,
# tools/base-library.sh); --check adds -Werror (tools/build-check.sh):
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

# The base library for the CPU level every x86-64 runs, with the optional
# libraries the medium has (installer/packages.x86_64): FreeType and
# fontconfig, NetworkManager and GIO (status.c's BlueZ client uses GDBus),
# libinput, and Wayland (the clipboard's protocol; libwayland and libxkbcommon
# are on the medium for it and for keytable). No input method here.
. "$src/tools/base-library.sh"
base_features freetype networkmanager libinput gio wayland
base_build "$b" gcc -O2 -march=x86-64 -mtune=generic -Wall -Wextra $werror -D_GNU_SOURCE \
    -I"$src/base/include" -I"$src/base"
cc="gcc -O2 -march=x86-64 -mtune=generic $BASE_SEC $BASE_LTO -Wall -Wextra $werror -D_GNU_SOURCE
    -I$src/base/include -I$src/base -I$b/proto $BASE_CFLAGS"
lib="$BASE_LINK $b/liblocachy.a $BASE_LIBS"
# The base features they have, as make.sh's direct programs.
live_hooks="$HOOK_THEME $HOOK_RAW $HOOK_BAR"
mkdir -p "$root/usr/local/bin" "$root/usr/local/lib/locachy" "$root/usr/local/share/locachy/terminus"
$cc $(pkg-config --cflags json-c) -o "$root/usr/local/bin/installer" "$src/progs/installer.c" \
    $live_hooks $lib $(pkg-config --libs json-c)
$cc -o "$root/usr/local/bin/term" "$src/progs/term.c" $live_hooks $lib
$cc $(pkg-config --cflags json-c) -o "$root/usr/local/bin/rescue" "$src/progs/rescue.c" \
    $live_hooks $lib $(pkg-config --libs json-c)
$cc $(pkg-config --cflags xkbcommon) -o "$root/usr/local/lib/locachy/keytable" "$src/progs/keytable.c" \
    $lib $(pkg-config --libs xkbcommon)
$cc -o "$root/usr/local/lib/locachy/clipboard" "$src/progs/clipboard.c" $lib

gzip -dc /usr/share/kbd/consolefonts/ter-u16b.psf.gz >"$root/usr/local/share/locachy/font.psf"
# Han text's Noto CJK variant, as on an installed system (make.sh, tools/FONTS.md).
install -D -m 644 "$src/link/64-locachy-cjk-prefer.conf" "$root/etc/fonts/conf.d/64-locachy-cjk-prefer.conf"
for size in 12 14 16 18 20 22 24 28 32; do
    for style in n b; do
        f=/usr/share/kbd/consolefonts/ter-u$size$style.psf.gz
        [ ! -e "$f" ] || gzip -dc "$f" >"$root/usr/local/share/locachy/terminus/ter-u$size$style.psf"
    done
done

# The translations, and their locales: the interface's language is chosen
# by LC_MESSAGES (base/i18n.c), which needs the locale generated. Each is a
# directory, as glibc's own C.utf8: glibc's pacman hook (10-glibc-locale-
# gen.hook) runs locale-gen while the medium is made, which removes the
# archive (locale-archive) and makes what locale.gen asks for (nothing); a
# directory stays. The live system's glibc is this host's (the same
# packages): its format.
mkdir -p "$root/usr/lib/locale"
localedef -i en_US -f UTF-8 "$root/usr/lib/locale/en_US.utf8"
for lang in $(cat "$src/po/LINGUAS"); do
    install -d "$root/usr/local/share/locale/$lang/LC_MESSAGES"
    msgfmt --check -o "$root/usr/local/share/locale/$lang/LC_MESSAGES/locachy.mo" "$src/po/$lang.po"
    localedef -i "$lang" -f UTF-8 "$root/usr/lib/locale/$lang.utf8"
done
