# Isolated makepkg sources the locked official recipe, not a copied recipe.
# Preserve its package, dependencies, sources and build/package functions.
source "$_locachy_recipe" || return
_locachy_identity libva-intel-driver libva-intel-driver && _locachy_forbid pkgver && _locachy_require build package || return
_locachy_alias prepare && _locachy_append_sources || return
epoch=$((_locachy_upstream_epoch + 1))
prepare() {
    if declare -F _locachy_upstream_prepare >/dev/null; then
        _locachy_upstream_prepare || return
    fi
    patch --batch --forward --fuzz=0 -d "$srcdir/intel-vaapi-driver-irql" -Np1 -i "$srcdir/vpp-bt709.patch"
}
