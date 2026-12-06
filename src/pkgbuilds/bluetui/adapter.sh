# Isolated makepkg sources the locked official recipe, not a copied recipe.
# Preserve the upstream recipe except for the rfkill fix and toolchain choice.
source "$_locachy_recipe" || return
_locachy_identity bluetui bluetui && _locachy_forbid pkgver && _locachy_require prepare build package || return

# Edition 2024 needs Rust 1.85 or later. The unversioned cargo dependency
# can select rustup, whose shims have no toolchain in the build user's home.
_locachy_cargo=0
for _locachy_dep in "${!makedepends[@]}"; do
    [[ ${makedepends[_locachy_dep]} == cargo ]] || continue
    makedepends[_locachy_dep]='rust>=1.85'
    _locachy_cargo=1
done
(( _locachy_cargo )) || {
    _locachy_recipe_error 'upstream cargo build dependency changed; review toolchain selection'
    return 1
}
_locachy_alias prepare && _locachy_append_sources || return
epoch=$((_locachy_upstream_epoch + 1))
prepare() {
    _locachy_upstream_prepare || return
    patch --batch --forward --fuzz=0 -d "$srcdir/bluetui-$pkgver" -Np1 -i "$srcdir/rfkill-skip-unreadable.patch"
}
