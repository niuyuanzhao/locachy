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

_locachy_upstream_pkgname=labwc
_locachy_restore_upstream_version=1

prepare() {
    _locachy_call_upstream prepare || return
    _locachy_apply_patches "$srcdir/labwc" clipboard-guard.patch inner-edge-hold.patch \
        corner-edge-hold.patch drop-gate.patch touch-interactive.patch keyboard-locks.patch \
        floating-usable-area.patch backend-lifetime.patch virtual-output-ipc.patch window-owner.patch \
        xwayland-native-scale.patch || return
    cp -- "$srcdir/locachy-window-owner-v1.xml" "$srcdir/labwc/protocols/" || return
    cp -- "$srcdir/locachy-clipboard.c" "$srcdir/labwc/src/locachy-clipboard.c" || return
    cp -- "$srcdir/locachy-clipboard.h" "$srcdir/labwc/include/locachy-clipboard.h" || return
    cp -- "$srcdir/locachy-drop.c" "$srcdir/labwc/src/locachy-drop.c" || return
    cp -- "$srcdir/locachy-drop.h" "$srcdir/labwc/include/locachy-drop.h" || return
    cp -- "$srcdir/locachy-vout.c" "$srcdir/labwc/src/locachy-vout.c" || return
    cp -- "$srcdir/locachy-vout.h" "$srcdir/labwc/include/locachy-vout.h" || return
    cp -- "$srcdir/locachy-xscale.c" "$srcdir/labwc/src/locachy-xscale.c" || return
    cp -- "$srcdir/locachy-xscale.h" "$srcdir/labwc/include/locachy-xscale.h"
}
build() { _locachy_call_upstream build; }
check() { _locachy_call_upstream check; }
package() { _locachy_call_upstream package; }
