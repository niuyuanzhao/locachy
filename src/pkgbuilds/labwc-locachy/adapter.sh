# LOCachy's package-specific labwc overlay. This file is sourced only by
# makepkg as the isolated build user, never by the host's update checker.
# The generated PKGBUILD supplies expected versions and immutable local
# checksums, then sources this adapter. Unsupported recipe shapes fail.

source "$_locachy_recipe" || return
_locachy_identity labwc labwc && _locachy_forbid pkgver && _locachy_layout &&
    _locachy_require package && _locachy_alias prepare build check package && _locachy_append_sources || return

pkgname=labwc-locachy
pkgbase=labwc-locachy
# A local epoch keeps the first tracked 0.20.2-1 above the old bootstrap
# 0.20.2-3; subsequent upstream pkgver/pkgrel retain pacman's ordering.
epoch=$((_locachy_upstream_epoch + 1))
if [[ $_locachy_upstream_epoch == 0 ]]; then
    provides+=("labwc=$pkgver-$pkgrel")
else
    provides+=("labwc=$_locachy_upstream_epoch:$pkgver-$pkgrel")
fi
conflicts+=(labwc)

# Upstream functions still see their own package identity: many use
# $pkgname as their source directory or install-file prefix. The subshell
# confines function-side metadata changes to their normal build invocation.
_locachy_call_upstream() (
    pkgname=labwc
    pkgbase=labwc
    epoch=$_locachy_upstream_epoch
    pkgver=$_locachy_upstream_pkgver
    pkgrel=$_locachy_upstream_pkgrel
    if declare -F "_locachy_upstream_$1" >/dev/null; then
        "_locachy_upstream_$1"
    fi
)

prepare() {
    _locachy_call_upstream prepare || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/clipboard-guard.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/inner-edge-hold.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/corner-edge-hold.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/drop-gate.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/touch-interactive.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/keyboard-locks.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/floating-usable-area.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/backend-lifetime.patch" || return
    patch --batch --forward --fuzz=0 -d "$srcdir/labwc" -Np1 -i "$srcdir/virtual-output-ipc.patch" || return
    cp -- "$srcdir/locachy-clipboard.c" "$srcdir/labwc/src/locachy-clipboard.c" || return
    cp -- "$srcdir/locachy-clipboard.h" "$srcdir/labwc/include/locachy-clipboard.h" || return
    cp -- "$srcdir/locachy-drop.c" "$srcdir/labwc/src/locachy-drop.c" || return
    cp -- "$srcdir/locachy-drop.h" "$srcdir/labwc/include/locachy-drop.h" || return
    cp -- "$srcdir/locachy-vout.c" "$srcdir/labwc/src/locachy-vout.c" || return
    cp -- "$srcdir/locachy-vout.h" "$srcdir/labwc/include/locachy-vout.h"
}
build() { _locachy_call_upstream build; }
check() { _locachy_call_upstream check; }
package() { _locachy_call_upstream package; }
