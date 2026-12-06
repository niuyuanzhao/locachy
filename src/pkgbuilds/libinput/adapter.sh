# Only isolated makepkg sources the locked Arch recipe. Keep its build, tests
# and checksums. library.patch builds without the debug GUI (upstream's
# documented -Ddebug-gui=false, as libinput-tools); prepare() applies
# circular-scroll.patch, libinput's unreleased circular scrolling fixes and
# Panasonic quirks, to the source.
_locachy_patch_recipe library.patch && source "$_locachy_recipe" || return
_locachy_identity libinput 'libinput libinput-tools' &&
    _locachy_forbid pkgver package prepare && _locachy_layout libinput libinput-tools &&
    _locachy_require build check package_libinput && _locachy_append_sources || return

# Emit only the library, under its own name: labwc, the direct programs and
# everything else that depends on libinput resolve to it. The raised epoch
# keeps this build above the repositories' libinput of the same release;
# libinput-tools requires it.
pkgname=(libinput)
epoch=$((_locachy_upstream_epoch + 1))

prepare() {
    patch --batch --forward --fuzz=0 -d "$srcdir/libinput" -Np1 -i "$srcdir/circular-scroll.patch"
}
