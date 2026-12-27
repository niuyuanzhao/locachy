# Isolated makepkg sources the locked official recipe, not a copied recipe.
# Preserve its package, dependencies, sources and build/test functions.
source "$_locachy_recipe" || return
_locachy_identity libpaper libpaper && _locachy_forbid pkgver && _locachy_require prepare build package || return
_locachy_alias prepare && _locachy_append_sources || return
epoch=$((_locachy_upstream_epoch + 1))
prepare() {
    _locachy_upstream_prepare || return
    _locachy_apply_patches "$srcdir/libpaper-$pkgver" lifecycle.patch
}
