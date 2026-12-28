# Keep the official build, sources and package functions; add only the patch.
source "$_locachy_recipe" || return
_locachy_identity xdg-desktop-portal-wlr xdg-desktop-portal-wlr && _locachy_forbid pkgver &&
    _locachy_require build package && _locachy_append_sources || return
# Run upstream prepare first if it has gained one.
if declare -F prepare >/dev/null; then _locachy_alias prepare || return; fi
epoch=$((_locachy_upstream_epoch + 1))
prepare() {
    if declare -F _locachy_upstream_prepare >/dev/null; then _locachy_upstream_prepare || return; fi
    _locachy_apply_patches "$srcdir/$pkgname-$pkgver" no-restore.patch
}
