# Only isolated makepkg sources the locked Arch recipe. Keep its build and
# checksums; bundled-cmark-gfm.patch builds libmupdf with MuPDF's own
# cmark-gfm, whose autoheaderid extension Markdown documents need.
_locachy_patch_recipe bundled-cmark-gfm.patch && source "$_locachy_recipe" || return
_locachy_identity mupdf 'libmupdf mupdf mupdf-gl mupdf-tools python-mupdf' &&
    _locachy_forbid pkgver package && _locachy_layout libmupdf mupdf mupdf-gl mupdf-tools python-mupdf &&
    _locachy_require prepare build package_libmupdf && _locachy_append_sources || return

# Emit only the library, under its own name: everything that depends on
# libmupdf still resolves to it. pkgbase stays mupdf, as upstream's
# prepare() and package_libmupdf() use it for their paths. The raised epoch
# keeps this build above the repositories' libmupdf of the same release.
pkgname=(libmupdf)
epoch=$((_locachy_upstream_epoch + 1))
