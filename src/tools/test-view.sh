#!/bin/sh
# test-view.sh: build view (as make.sh builds the framebuffer programs) and
# run its tests, normally and under AddressSanitizer and UBSan: the layout's
# arithmetic (test-view-layout) and the program driven by its keys and
# pointer against the real view-render (test-view). Run it as root in a
# development root with the packages view-render needs and a user of uid
# 1000; the source tree is the current directory or $1. PASS lines; the exit
# status is not 0 on any failure.
set -eu
src=$(cd "${1:-.}" && pwd)
b=$(mktemp -d /tmp/test-view.XXXXXX)
chmod 755 "$b"
trap 'rm -rf "$b"' EXIT
cd "$src"

# The base library (tools/base-library.sh), as make.sh links every program.
. "$src/tools/base-library.sh"
base_for_tests "$b/base-lib"
pkg-config --exists libpng || { echo "FAIL test-view: libpng is not installed" >&2; exit 1; }
GCC="gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I$src/base/include -I$src/base -I$BASE_TEST_PROTO $BASE_CFLAGS"
# The input method's programs: Rime before the shared libraries (make.sh's LIB_IME).
IME_LINK="${BASE_TEST_LINK%"$BASE_LIBS"} $IME_LIBS $BASE_LIBS"
# A program that also opens as a window: its data device and the theme's watch.
WIN="$HOOK_THEME"
[ -z "$BASE_WAYLAND" ] || WIN="$HOOK_THEME_WATCH $HOOK_WIN"

# The program itself, as make.sh builds it (a build check).
$GCC $IME_CFLAGS -o "$b/view" progs/view.c progs/view-layout.c progs/view-client.c progs/files.c \
    $WIN $HOOK_BASE $HOOK_BAR $HOOK_OPEN $IME_LINK
echo "PASS view builds with -Werror"

# view-render, as make.sh builds it, where uid 1000 can run it.
VIEW_PKGS="libspectre libheif libjxl libwebp libwebpdemux libarchive ddjvuapi MagickWand libraw"
$GCC $(pkg-config --cflags $VIEW_PKGS) -o "$b/view-render" progs/view-render.c progs/view-image.c \
    $BASE_TEST_LINK $(pkg-config --libs $VIEW_PKGS) -lmupdf -lchm
sh tools/make-view-samples.sh "$b/samples" >/dev/null
# The PDF fixtures of test-view-pdf (forms, an encrypted copy, a signature
# placeholder) and, with OpenSSL, the generated CMS-signed copy.
gcc -std=c11 -O2 -Wall -Wextra -Werror -I"$src/base/include" progs/view-pdf.c tools/test-view-pdf.c \
    $BASE_TEST_LINK -lmupdf -o "$b/test-view-pdf"
mkdir -p "$b/pdf"
"$b/test-view-pdf" fixture "$b/pdf"
if command -v python3 >/dev/null && command -v openssl >/dev/null; then
    python3 tools/test-view-pdf-sign.py "$b/pdf" make >/dev/null
else
    echo "SKIP signed PDF fixture: python3 or openssl missing"
fi
chmod -R a+rX "$b"

status=0
for mode in normal sanitizer; do
    flags="-O1 -g"
    run_env=""
    if [ "$mode" = sanitizer ]; then
        flags="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"
        run_env="ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1"
    fi
    gcc $flags -Wall -Wextra -Werror -D_GNU_SOURCE -I"$src/base/include" -Iprogs -o "$b/test-view-layout-$mode" \
        tools/test-view-layout.c progs/view-layout.c $BASE_TEST_LINK
    if env $run_env "$b/test-view-layout-$mode"; then
        echo "PASS test-view-layout ($mode)"
    else
        echo "FAIL test-view-layout ($mode)"
        status=1
    fi
    gcc $flags -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I"$src/base/include" -I"$src/base" -Iprogs \
        -DVIEW_RENDER_TEST_PATH="\"$b/view-render\"" -o "$b/test-view-$mode" \
        tools/test-view.c progs/view-layout.c progs/view-client.c $BASE_TEST_LINK
    if env $run_env "$b/test-view-$mode" "$b/samples" "$b/work-$mode" "$b/pdf"; then
        echo "PASS test-view ($mode)"
    else
        echo "FAIL test-view ($mode)"
        status=1
    fi
done

# Exercise the same handle() path with the real Rime engine, not a commit
# stub. Its schema/user data are this disposable development root's only.
if [ -n "$IME_CFLAGS" ] && [ -e /etc/locachy/rc.conf ]; then
    echo "SKIP real Rime IME: the base library's rc_read reads this root's /etc/locachy/rc.conf; test-view.c's own startup file cannot replace it"
elif [ -n "$IME_CFLAGS" ]; then
    # The state file's locked writer is the library's conf_transaction, in
    # rc.c with rc_read: the input method reads this root's rc.conf (it has
    # none) with the library's rc_read, so test-view.c's own, kept for its
    # CONFIG_IME build, is renamed out of the way.
    gcc -O1 -g -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS $IME_CFLAGS -Drc_read=test_view_rc_read \
        -I"$src/base/include" -I"$src/base" -Iprogs \
        -DVIEW_RENDER_TEST_PATH="\"$b/view-render\"" -o "$b/test-view-ime" \
        tools/test-view.c progs/view-layout.c progs/view-client.c $IME_LINK
    if "$b/test-view-ime" "$b/samples" "$b/work-ime" "$b/pdf"; then
        echo "PASS test-view (real Rime IME)"
    else
        echo "FAIL test-view (real Rime IME)"
        status=1
    fi
else
    echo "SKIP real Rime IME: package not installed"
fi
exit $status
