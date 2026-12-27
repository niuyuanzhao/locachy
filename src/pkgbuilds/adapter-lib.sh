# Shared machinery for overlays, sourced by the generated PKGBUILD.
_locachy_adapter_name=${pkgname:-${_locachy_packages[0]:-package}}
_locachy_recipe_error() {
    printf 'LOCachy %s adapter: %s\n' "$_locachy_adapter_name" "$*" >&2
    return 1
}

unset epoch pkgbase
_locachy_existing_functions=" $(declare -F | awk '{print $3}' | tr '\n' ' ') "
_locachy_recipe="$startdir/.locachy-upstream.PKGBUILD"
_locachy_patch_recipe() {
    local output="$startdir/.locachy-patched.PKGBUILD"
    rm -f -- "$output" || return
    patch --batch --forward --fuzz=0 -o "$output" "$_locachy_recipe" "$startdir/$1" >&2 || return
    _locachy_recipe=$output
}

_locachy_identity() {
    local base=$1 names=$2 actual=${pkgbase:-}
    [[ $names == *' '* ]] || actual=${actual:-$base}
    [[ ${pkgname[*]} == "$names" && $actual == "$base" &&
       $pkgver == "$_locachy_upstream_pkgver" && $pkgrel == "$_locachy_upstream_pkgrel" &&
       ${epoch:-0} == "$_locachy_upstream_epoch" ]] ||
        _locachy_recipe_error 'upstream metadata differs from the locked .SRCINFO'
}

_locachy_layout() {
    local function allowed want
    for function in $(declare -F | awk '{print $3}'); do
        [[ $function == package_* && $_locachy_existing_functions != *" $function "* ]] || continue
        allowed=0
        for want; do
            [[ $function != "package_$want" ]] || allowed=1
        done
        (( allowed )) || { _locachy_recipe_error 'an unexpected split package requires review'; return 1; }
    done
}

_locachy_require() {
    local hook
    for hook; do
        declare -F "$hook" >/dev/null || { _locachy_recipe_error "upstream $hook() is missing"; return 1; }
    done
}

_locachy_forbid() {
    local hook
    for hook; do
        if declare -F "$hook" >/dev/null; then
            _locachy_recipe_error "unexpected upstream $hook() requires review"
            return 1
        fi
    done
}

_locachy_alias() {
    local hook definition
    for hook; do
        definition=$(declare -f "$hook") || continue
        [[ $definition == "$hook ()"* ]] || {
            _locachy_recipe_error 'unexpected bash function declaration'
            return 1
        }
        eval "${definition/#$hook /_locachy_upstream_$hook }" || return
    done
}

_locachy_apply_patches() {
    local directory=$1 file
    shift
    for file; do
        patch --batch --forward --fuzz=0 -d "$directory" -Np1 -i "$srcdir/$file" || return
    done
}

# Invoke an aliased hook in its original context, confining its side effects.
_locachy_upstream_env=()
_locachy_call_upstream() ( # HOOK [WORKDIR [PKGDIR]]
    local hook=_locachy_upstream_$1
    declare -F "$hook" >/dev/null || return 0
    pkgname=$_locachy_upstream_pkgname pkgbase=$_locachy_upstream_pkgname
    # Adapters which change the package version restore the upstream values here.
    if [[ ${_locachy_restore_upstream_version:-} == 1 ]]; then
        epoch=$_locachy_upstream_epoch pkgver=$_locachy_upstream_pkgver pkgrel=$_locachy_upstream_pkgrel
    fi
    [[ -z ${2:-} ]] || cd -- "$2" || exit 1
    [[ $# -lt 3 ]] || pkgdir=$3
    [[ ${#_locachy_upstream_env[@]} -eq 0 ]] || export "${_locachy_upstream_env[@]}"
    "$hook"
)

_locachy_append_sources() {
    local original=${#source[@]} checksums=0 algorithm sumvar count
    source+=("${_locachy_extra_sources[@]}")
    for algorithm in md5 sha1 sha224 sha256 sha384 sha512 b2; do
        sumvar=${algorithm}sums
        declare -p "$sumvar" >/dev/null 2>&1 || continue
        eval "count=\${#${sumvar}[@]}"
        [[ $count == "$original" ]] || {
            _locachy_recipe_error 'upstream source/checksum count mismatch'
            return 1
        }
        eval "${sumvar}+=(\"\${_locachy_extra_${sumvar}[@]}\")"
        checksums=1
    done
    (( checksums )) || _locachy_recipe_error 'upstream source checksums are missing'
}
