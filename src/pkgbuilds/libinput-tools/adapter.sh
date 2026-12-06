# Only isolated makepkg sources the locked Arch recipe. Keep its build,
# tests and split staging; cli.patch disables only the documented debug GUI.
_locachy_patch_recipe cli.patch && source "$_locachy_recipe" || return
_locachy_identity libinput 'libinput libinput-tools' &&
    _locachy_forbid pkgver package && _locachy_layout libinput libinput-tools &&
    _locachy_require build check package_libinput package_libinput-tools && _locachy_append_sources || return

# makepkg runs package_libinput-tools() even with this one selected output.
# Its first step uses package_libinput() only to stage files, never emitting
# a library archive or changing the installed distribution library.
pkgname=(libinput-tools)
pkgbase=libinput-tools
epoch=$((_locachy_upstream_epoch + 1))
# The library is LOCachy's of the same locked recipe (pkgbuilds/libinput), in
# the same transaction; the contract checks the pair. A versioned dependency on
# it could not be met while building, against the repositories' library.
# --printsrcinfo and makepkg dependency resolution see the tools' dependency
# array, not the source package's separate library-only dependencies.
unset depends
extract_function_variable package_libinput-tools depends 1 depends || {
    _locachy_recipe_error 'upstream tools dependencies are missing'
    return 1
}
