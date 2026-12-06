# Only isolated makepkg sources the pinned upstream recipe
# (packaging/arch/PKGBUILD of the commit locachy_upstream fetched). Keep its
# packages, sources, checksums and functions. Upstream builds the working tree
# it lives in (snapshot.sh); here its first source is the pinned commit of the
# upstream repository instead, and prepare() adds the PCI IDs of
# extra-pci-ids.tsv that upstream's recipe table does not list yet.
# The snapshot step runs the checkout's script while the recipe is read: left
# out, the commit is the pinned one. A recipe without that line needs review.
_locachy_pinned_recipe="$startdir/.locachy-pinned.PKGBUILD"
rm -f -- "$_locachy_pinned_recipe"
grep -q '^_commit=\$("\$_root/packaging/snapshot.sh")$' "$_locachy_recipe" || {
    _locachy_recipe_error 'the upstream recipe no longer takes its commit from snapshot.sh; review it'
    return 1
}
sed '/^_commit=\$("\$_root\/packaging\/snapshot.sh")$/d' "$_locachy_recipe" \
    >"$_locachy_pinned_recipe" || return
source "$_locachy_pinned_recipe" || return

[[ "${pkgname[*]}" == "${_locachy_packages[*]}" && -n ${pkgbase:-} ]] || {
    _locachy_recipe_error "upstream packages (${pkgname[*]}) differ from upstream.json (${_locachy_packages[*]})"
    return 1
}
_locachy_forbid pkgver && _locachy_layout "${_locachy_packages[@]}" || return
[[ ${source[0]:-} == "$pkgbase::git+file://"* ]] || {
    _locachy_recipe_error 'the first upstream source is no longer the checkout; review it'
    return 1
}
source[0]="$pkgbase::git+$_locachy_git_url#commit=$_locachy_git_commit"

_locachy_append_sources && _locachy_alias prepare || return

_locachy_add_pci_ids() {
    local table="$srcdir/$pkgbase/kernel/gpu_unlock/recipes.c" macro id anchor
    [[ -f $table ]] || { _locachy_recipe_error "upstream has no kernel/gpu_unlock/recipes.c"; return 1; }
    while IFS=$'\t' read -r macro id anchor; do
        [[ -z $macro || $macro == \#* ]] && continue
        [[ $macro =~ ^[A-Z0-9_]+$ && $id =~ ^0x[0-9a-fA-F]{4}$ && -n $anchor ]] || {
            _locachy_recipe_error "invalid line in extra-pci-ids.tsv: $macro $id $anchor"
            return 1
        }
        if grep -qiw -- "$id" "$table"; then
            printf 'LOCachy gpu-unlock: upstream lists %s already\n' "$id"
            continue
        fi
        grep -qF -- "$anchor" "$table" || {
            _locachy_recipe_error "anchor $anchor not found in recipes.c"
            return 1
        }
        awk -v a="$anchor" -v e="	$macro(${id,,})," \
            'index($0, a) && !done { print; print e; done = 1; next } { print }' "$table" >"$table.locachy" &&
            mv -- "$table.locachy" "$table" || return
        printf 'LOCachy gpu-unlock: added %s(%s) after %s\n' "$macro" "${id,,}" "$anchor"
    done <"$srcdir/extra-pci-ids.tsv"
}

prepare() {
    _locachy_add_pci_ids || return
    if declare -F _locachy_upstream_prepare >/dev/null; then
        _locachy_upstream_prepare
    fi
}
