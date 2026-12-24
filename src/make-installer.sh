#!/bin/bash
# make-installer.sh [--profile-only] WORK_DIRECTORY OUTPUT_DIRECTORY
# One generic installation medium for this machine's architecture (ARCH_TABLE in
# link/locachy_sys.py), composed from packaged archiso.
# Target CPU/repository choices belong to locachy-install, never this image.
# MKARCHISO and ARCHISO_BASELINE name archiso's program and its baseline profile
# where no package brings them (Arch Linux ARM: tools/ARCHITECTURES.md).
# Its app presets come from LOCACHY_APPS_SRC (a checkout or export of
# locachy-apps), validated by link/locachy_apps.py. LOCACHY_APPS_REPO and
# LOCACHY_APPS_BRANCH override the update source, LOCACHY_APPS_COMMIT names
# the checkout's expected HEAD or the export's declared base.
# LOCACHY_TRUSTED_SIGNERS names an SSH allowed-signers file: the medium's own
# /etc/locachy/trusted-signers, which its installer checks fetched source and
# app preset commits against. Unset, the medium carries none, and says so.
# UEFI Secure Boot: the medium starts through a chain its distribution signs
# (installer/sb-chain.py: the newest Fedora's Microsoft-signed shim, signed
# GRUB and signed kernel), with no prompt and no key of LOCachy's own. Without
# network access to Fedora's repository the medium is built without it, and
# says so. LOCACHY_ISO_SB=0 leaves it out. The chain is x86-64's only.
# ARM64: the medium also has the kernels that boards' own distribution makes for
# them, and its GRUB takes the right one by the board's name (installer/medium-boards).
# They come from a signed repository, whose key a person has accepted on this
# machine (link/locachy_board.py trust-key); without all of them no medium is
# made. LOCACHY_BOARD_KERNELS=0 makes one with the generic kernel alone.
set -euo pipefail
export LC_ALL=C.UTF-8

profile_only=0
if [ "${1:-}" = --profile-only ]; then
    profile_only=1
    shift
fi
[ "$#" = 2 ] || {
    echo "usage: make-installer.sh [--profile-only] WORK_DIRECTORY OUTPUT_DIRECTORY" >&2
    exit 2
}
src=$(cd "$(dirname "$0")" && pwd -P)
baseline=${ARCHISO_BASELINE:-/usr/share/archiso/configs/baseline}
mkarchiso=${MKARCHISO:-mkarchiso}

die() {
    echo "make-installer: $*" >&2
    exit 1
}

# Reject both destinations before creating either. Resolving the existing
# parent also catches aliases; neither a previous build nor its output is lost.
new_path() {
    local parent name
    [ ! -e "$1" ] && [ ! -L "$1" ] || die "destination exists: $1"
    parent=$(dirname "$1")
    name=$(basename "$1")
    [ -d "$parent" ] && [ "$name" != . ] && [ "$name" != .. ] || die "destination needs an existing parent: $1"
    printf '%s/%s\n' "$(cd "$parent" && pwd -P)" "$name"
}
work=$(new_path "$1")
out=$(new_path "$2")
[ "$work" != "$out" ] || die "work and output directories must differ"
for path in "$work" "$out"; do
    case "$path/" in "$src/"*) die "build destinations must be outside the source tree" ;; esac
done
case "$out/" in "$work/"*) die "output must not be inside work" ;; esac
case "$work/" in "$out/"*) die "work must not be inside output" ;; esac
[ -f "$baseline/profiledef.sh" ] && [ -f "$baseline/packages.x86_64" ] || die "packaged archiso baseline is missing: $baseline"
[ -f "$src/link/locachy-install" ] || die "source installer entry is missing: $src/link/locachy-install"
arch_fact() { python3 -I "$src/link/locachy_sys.py" arch "$1"; }
arch=$(arch_fact arch) && level=$(arch_fact default_level) || die "no installation medium for this machine's architecture"
apps_src=${LOCACHY_APPS_SRC:-}
[ -n "$apps_src" ] && [ -d "$apps_src" ] ||
    die "the app presets are missing: LOCACHY_APPS_SRC must be a checkout or export of their repository (locachy-apps)"
why=$(python3 -I "$src/link/locachy_apps.py" validate "$apps_src" 2>&1) || die "the app presets in $apps_src: $why"
apps_repo=${LOCACHY_APPS_REPO:-} apps_branch=${LOCACHY_APPS_BRANCH:-}
apps_base_commit=${LOCACHY_APPS_COMMIT:-}
apps_source_kind=export
if [ -e "$apps_src/.git" ] || [ -L "$apps_src/.git" ]; then
    prefix=$(git -C "$apps_src" rev-parse --show-prefix 2>/dev/null) && [ -z "$prefix" ] ||
        die "invalid app presets checkout: $apps_src"
    apps_source_kind=checkout
    apps_repo=${apps_repo:-$(git -C "$apps_src" remote get-url origin 2>/dev/null || true)}
    apps_branch=${apps_branch:-$(git -C "$apps_src" symbolic-ref --short HEAD 2>/dev/null || true)}
    head=$(git -C "$apps_src" rev-parse --verify HEAD 2>/dev/null || true)
    [ -z "$apps_base_commit" ] || [ "$apps_base_commit" = "$head" ] ||
        die "LOCACHY_APPS_COMMIT does not match the app presets checkout HEAD"
    apps_base_commit=$head
fi
[[ -z "$apps_base_commit" || "$apps_base_commit" =~ ^[0-9a-f]{40}$ ]] || die "invalid app presets commit"
apps_branch=${apps_branch:-main}
# The signers are the medium's alone: nothing copies them into an installed
# system, whose trust stays the person's decision. Checked from one read, and
# those same bytes are carried.
signers_from=${LOCACHY_TRUSTED_SIGNERS:-}
signers= signers_note=
if [ -n "$signers_from" ]; then
    command -v ssh-keygen >/dev/null || die "ssh-keygen (openssh) is needed to check LOCACHY_TRUSTED_SIGNERS"
    signers_check=$(mktemp -d) || die "no scratch directory to check LOCACHY_TRUSTED_SIGNERS"
    trap 'rm -rf -- "$signers_check"' EXIT
    [ -f "$signers_from" ] && cp -- "$signers_from" "$signers_check/trusted-signers" ||
        die "LOCACHY_TRUSTED_SIGNERS: not a readable file: $signers_from"
    signers=$signers_check/trusted-signers
    # git verify-commit (ssh-keygen -Y find-principals) silently skips a line
    # it cannot parse. Each entry goes alone through ssh-keygen's parser
    # instead: matched by its first principal, its options and key are read.
    entries=0
    while IFS= read -r entry; do
        number=${entry%%:*} line=${entry#*:}
        read -r principal _ <<<"$line"
        principal=${principal#\"} && principal=${principal%%,*} && principal=${principal%\"}
        printf '%s\n' "$line" >"$signers_check/entry"
        ssh-keygen -Y match-principals -I "$principal" -f "$signers_check/entry" \
            </dev/null >/dev/null 2>"$signers_check/why" || {
            why=$(head -n 1 "$signers_check/why")
            die "LOCACHY_TRUSTED_SIGNERS: $signers_from:$number is not an SSH allowed-signers entry: ${why#"$signers_check/entry:1: "}"
        }
        entries=$((entries + 1))
    done < <(grep -nvE '^[[:space:]]*(#|$)' "$signers")
    [ "$entries" -gt 0 ] || die "LOCACHY_TRUSTED_SIGNERS: $signers_from has no signer entry"
    printf "make-installer: trusted signers: %s entries from %s (checked by ssh-keygen), carried as the medium's %s\n" \
        "$entries" "$signers_from" /etc/locachy/trusted-signers
else
    signers_note="make-installer: LOCACHY_TRUSTED_SIGNERS is not set: this medium carries no trusted signers, so its installer cannot check the signatures of the source and app presets it fetches (it warns at each fetch)"
    printf '%s\n' "$signers_note" >&2
fi
sb_want=${LOCACHY_ISO_SB:-1}
case "$sb_want" in 0|1) ;; *) die "LOCACHY_ISO_SB must be 0 or 1 (got: $sb_want)" ;; esac
sb_note=
if [ "$arch" != x86_64 ]; then
    [ "${LOCACHY_ISO_SB:-0}" = 0 ] || die "LOCACHY_ISO_SB=1: the signed boot chain (installer/sb-chain.py) is x86-64's only"
    sb_want=0
    sb_note="make-installer: there is no signed boot chain for $level: this medium starts only with Secure Boot off"
fi
boards_want=${LOCACHY_BOARD_KERNELS:-1}
case "$boards_want" in 0|1) ;; *) die "LOCACHY_BOARD_KERNELS must be 0 or 1 (got: $boards_want)" ;; esac
[ "$arch" != x86_64 ] || boards_want=0

if [ "$profile_only" = 0 ]; then
    command -v "$mkarchiso" >/dev/null || die "mkarchiso is not available"
    if [ "$arch" != x86_64 ]; then
        grep -q '^Server' /etc/pacman.d/mirrorlist || die "/etc/pacman.d/mirrorlist has no mirror"
        command -v grub-mkstandalone >/dev/null || die "grub is needed for the medium's boot loader"
        python3 -I -c 'import libfdt' || die "libfdt (dtc) is needed for the boards' DeviceTrees (installer/medium-boards)"
    fi
    if [ "$sb_want" = 1 ]; then
        for tool in curl bsdtar zstd depmod; do
            command -v "$tool" >/dev/null || die "$tool is needed for the Secure Boot chain (sb-chain.py)"
        done
    fi
fi

mkdir -m 755 "$work" "$out"
mkdir -m 755 "$work/cache"
cache=${PACMAN_CACHE:-$work/cache}
[ -d "$cache" ] && [ ! -L "$cache" ] || die "package cache is missing: $cache"
profile=$work/profile
mkdir "$profile"
cp -a "$baseline/." "$profile/"
root=$profile/airootfs
payload=$root/usr/local/src/locachy
mkdir -p "$payload" "$root/usr/local/bin" "$root/usr/local/lib/locachy" "$root/etc/locachy" "$root/etc/pacman.d/hooks" \
    "$root/etc/NetworkManager/conf.d" "$root/etc/systemd/system/multi-user.target.wants"
cp -a "$src"/{base,init,progs,edit,link,tools,po,machines,pkgbuilds,aur-patches,containers,installer} \
    "$src"/{make-root.sh,make.sh,make-installer.sh,packages,rc.conf} "$payload/"
# The upstream profile remains the template. These are only image metadata
# overrides, not a copied archiso implementation or a replacement initramfs.
sed "s/x86_64/$arch/; s/x86-64/$level/" "$payload/installer/profiledef.append" >>"$profile/profiledef.sh"
# Every initramfs finds the medium with our hook instead of archiso's own search.
cp -r "$payload/installer/initcpio" "$root/etc/"
hooks=etc/mkinitcpio.conf.d/archiso.conf
sed 's/^\(HOOKS=(.* archiso\) /\1 locachy_medium /' "$baseline/airootfs/$hooks" >"$root/$hooks"
grep -q ' locachy_medium ' "$root/$hooks" || die "archiso's hooks changed: $baseline/airootfs/$hooks"
if [ "$arch" = x86_64 ]; then
    python3 -I "$payload/installer/rescue-boot-entries.py" "$profile"
else
    # GRUB, which can choose the kernel by the board (systemd-boot cannot).
    printf "bootmodes=('uefi.grub')\n" >>"$profile/profiledef.sh"
    rm -rf "$profile/grub"
    cp -r "$payload/installer/grub" "$payload/installer/grub-embed.cfg" "$profile/"
fi
{ cat "$baseline/packages.x86_64"; printf '\n'; cat "$payload/installer/packages.x86_64"; } |
    awk 'NF && $1 !~ /^#/ && !seen[$1]++ {print $1}' |
    python3 -IB -c 'import sys; sys.path.insert(0, sys.argv[1]); import locachy_sys
print(*locachy_sys.filter_base_packages(sys.stdin.read().split()), sep="\n")' "$payload/link" >"$work/packages"
pacman_conf=$payload/installer/pacman.conf
if [ "$arch" = x86_64 ]; then
    install -m 644 "$payload/installer/mirrorlist" "$root/etc/pacman.d/mirrorlist"
else
    # The architecture's own repositories, through a mirror list: this machine's
    # while the medium is made (as make-root.sh), its mirror list package's on it.
    # No CheckSpace: a chroot does not see the mounts it needs.
    pacman_conf=$work/pacman.conf
    python3 -IB "$payload/link/locachy-repos" config --level "$level" --rc /dev/null |
        sed '/^CheckSpace$/d' >"$pacman_conf" || die "locachy-repos failed"
    # apk-tools: the installer fetches the board's own kernel with it. (mkarchiso
    # misses stubble, its own way to add DeviceTrees, which is for one vendor's.)
    printf '%s\n' $(arch_fact bootstrap_packages) apk-tools >>"$work/packages"
fi
install -m 644 "$work/packages" "$profile/packages.$arch"
# archiso honors a nondefault profile CacheDir. Do not reuse a host cache
# which may contain a differently built package with the same name/version.
awk -v cache="$cache" '{print; if ($0 == "[options]") print "CacheDir = " cache}' \
    "$pacman_conf" >"$profile/pacman.conf"
install -m 644 "$pacman_conf" "$root/etc/pacman.conf"
# Where locachy-install reads them by default (LOCACHY_TRUSTED_SIGNERS).
[ -z "$signers" ] || install -m 644 -- "$signers" "$root/etc/locachy/trusted-signers"

# Populate the catalog from one validated read and label those same bytes.
catalog=$root/usr/local/share/locachy/apps-catalog
origin=$root/etc/locachy/source-origin.json
mkdir -p "$(dirname "$catalog")"
why=$(python3 -IB - "$payload/link/locachy_apps.py" "$apps_src" "$catalog" "$apps_repo" \
      "$apps_branch" "$apps_base_commit" "$apps_source_kind" "$src" "$origin" 2>&1 <<'PY'
import importlib.util, json, os, subprocess, sys
helper, source, catalog, apps_repo, apps_branch, base, kind, src, origin = sys.argv[1:]
spec = importlib.util.spec_from_file_location("locachy_apps", helper)
apps = importlib.util.module_from_spec(spec)
spec.loader.exec_module(apps)


def git(directory, *args):
    return subprocess.check_output(["git", "--no-replace-objects", "-C", directory, *args],
                                   stderr=subprocess.DEVNULL, timeout=5)


def matches_commit(fmt, presets):
    # git status is not evidence of which bytes are in this snapshot (e.g.
    # ignored or assume-unchanged files). Compare with the commit's blobs.
    expected = {b"FORMAT": fmt.encode(),
                **{f"apps/{name}.conf".encode(): data for name, data in presets.items()}}
    for entry in git(source, "ls-tree", "-rz", base, "--", "FORMAT", "apps").split(b"\0"):
        if not entry:
            continue
        header, path = entry.split(b"\t", 1)
        mode, _, oid = header.split()
        data = expected.pop(path, None)
        if data is None or mode not in (b"100644", b"100755"):
            return False
        blob = git(source, "cat-file", "blob", oid.decode())
        if (blob.removesuffix(b"\n") if path == b"FORMAT" else blob) != data:
            return False
    return not expected


try:
    fmt, presets = apps.validate_tree(source)
    apps_commit = ""
    if kind == "checkout":
        dirty = bool(git(source, "status", "--porcelain", "--untracked-files=all"))
        if base and matches_commit(fmt, presets) and not dirty:
            apps_commit = base
        else:
            kind = "dirty-checkout" if base else "uncommitted-checkout"
    # A false match on commit would make the normal catalog updater skip it.
    apps.write_catalog(presets, catalog, apps.new_meta(fmt, "medium", apps_repo, apps_branch, apps_commit))
except (apps.CatalogError, OSError, subprocess.SubprocessError) as error:
    sys.exit(str(error))


def git_out(*args):
    try:
        return git(src, *args).decode(errors="replace").strip()
    except (OSError, subprocess.SubprocessError):
        return ""


repo = os.environ.get("LOCACHY_REPO") or git_out("remote", "get-url", "origin")
branch = os.environ.get("LOCACHY_BRANCH") or git_out("symbolic-ref", "--short", "HEAD")
commit = os.environ.get("LOCACHY_COMMIT") or git_out("rev-parse", "HEAD")
# Exported build snapshots can declare the same fact without carrying .git.
changed = os.environ.get("LOCACHY_SOURCE_CHANGED") == "1" or bool(git_out("status", "--porcelain", "--", src))
with open(origin, "w", encoding="utf-8") as f:
    json.dump({"repo": repo, "branch": branch or "main", "commit": commit, "source_changed": changed,
               "apps_repo": apps_repo, "apps_branch": apps_branch, "apps_commit": apps_commit,
               "apps_base_commit": base, "apps_source_kind": kind}, f)
    f.write("\n")
PY
) || die "the app presets in $apps_src: $why"
install -m 755 "$payload/installer/locachy-install" "$root/usr/local/bin/locachy-install"
install -m 755 "$payload/installer/locachy-rescue" "$root/usr/local/bin/locachy-rescue"
install -m 755 "$payload/installer/locachy-rescue-storage" "$root/usr/local/lib/locachy/rescue-storage"
install -m 755 "$payload/installer/rescue-link.py" "$root/usr/local/lib/locachy/rescue-link.py"
install -m 644 "$payload/installer/locachy-rescue.service" "$root/etc/systemd/system/locachy-rescue.service"
install -m 644 "$payload/installer/locachy-rescue-link.service" "$root/etc/systemd/system/locachy-rescue-link.service"
sed "s/x86-64/$level/" "$payload/installer/issue" | install -m 644 /dev/stdin "$root/etc/issue"
install -m 644 "$payload/installer/NetworkManager.conf" "$root/etc/NetworkManager/conf.d/20-locachy-installer.conf"
# The live programs are built from this source in the medium's own root, once
# its packages are there: by the compiler and for the libraries they run with,
# whatever this host has. The medium then starts them without a build
# (installer/live-update.py). pacman goes on after a hook that failed, and
# mkarchiso shows no hook's output: both are checked below.
cat >"$root/etc/pacman.d/hooks/95-locachy-medium-programs.hook" <<'EOF'
[Trigger]
Type = Package
Operation = Install
Target = base

[Action]
Description = Building the live medium's programs...
When = PostTransaction
Exec = /bin/sh -c "exec python3 -I /usr/local/src/locachy/installer/live-update.py --source /usr/local/src/locachy --mode medium >/usr/local/lib/locachy/live.log 2>&1"
EOF
mkdir -p "$root/etc/systemd/system/getty@tty1.service.d" "$root/root"
install -m 644 "$payload/installer/autologin.conf" "$root/etc/systemd/system/getty@tty1.service.d/autologin.conf"
install -m 644 "$payload/installer/bash_profile" "$root/root/.bash_profile"
install -m 644 "$payload/installer/locachy-clipboard.service" "$root/etc/systemd/system/locachy-clipboard.service"
ln -sfn ../locachy-clipboard.service "$root/etc/systemd/system/multi-user.target.wants/locachy-clipboard.service"
ln -sfn ../locachy-rescue.service "$root/etc/systemd/system/multi-user.target.wants/locachy-rescue.service"
# The rescue boot entry runs its own UI service on tty1, not an autologin shell.
printf '[Unit]\nConditionKernelCommandLine=!locachy.mode=rescue\n' \
    >"$root/etc/systemd/system/getty@tty1.service.d/rescue.conf"

# Only local console access is enabled by the live image. Do not carry the
# baseline's passwordless-root SSH service or cloud-config provisioning path.
rm -f "$root/etc/systemd/system/multi-user.target.wants/sshd.service"
rm -f "$root/etc/ssh/sshd_config.d/10-archiso.conf"
ln -sfn /dev/null "$root/etc/systemd/system/sshd.service"
ln -sfn /dev/null "$root/etc/systemd/system/cloud-init.target"
# NetworkManager manages wired and Wi-Fi links; resolved provides DNS.
rm -f "$root/etc/systemd/system/multi-user.target.wants/systemd-networkd.service"
rm -f "$root/etc/systemd/system/network-online.target.wants/systemd-networkd-wait-online.service"
rm -f "$root/etc/systemd/system/sockets.target.wants/systemd-networkd.socket"
ln -sfn /dev/null "$root/etc/systemd/system/systemd-networkd.service"
ln -sfn /dev/null "$root/etc/systemd/system/systemd-networkd.socket"
ln -sfn /usr/lib/systemd/system/NetworkManager.service "$root/etc/systemd/system/multi-user.target.wants/NetworkManager.service"
ln -sfn /usr/lib/systemd/system/systemd-resolved.service "$root/etc/systemd/system/multi-user.target.wants/systemd-resolved.service"
ln -sfn /run/systemd/resolve/stub-resolv.conf "$root/etc/resolv.conf"

# archiso copies overlay files as 0644 unless its profile specifies otherwise.
# Preserve executable source entry points without granting execute to data/code.
printf '\nfile_permissions+=(\n' >>"$profile/profiledef.sh"
printf '  ["/usr/local/%s"]="0:0:755"\n' bin/locachy-install bin/locachy-rescue \
    lib/locachy/rescue-storage lib/locachy/rescue-link.py >>"$profile/profiledef.sh"
while IFS= read -r file; do
    IFS= read -r first <"$file" || true
    case "$first" in
    '#!'*)
        path=${file#"$root"}
        [[ "$path" != *'"'* && "$path" != *'$'* && "$path" != *'`'* && "$path" != *'\\'* ]] || die "unsupported executable source path: $path"
        printf '  ["%s"]="0:0:755"\n' "$path" >>"$profile/profiledef.sh"
        ;;
    esac
done < <(find "$payload" -type f | LC_ALL=C sort)
printf ')\n' >>"$profile/profiledef.sh"
printf 'make-installer: generic %s profile: %s\n' "$level" "$profile"
if [ "$profile_only" = 1 ]; then
    [ -z "$signers_note" ] || printf '%s\n' "$signers_note" >&2
    exit 0
fi
sb_hook=
sb_chain=
if [ "$sb_want" = 1 ]; then
    if python3 -I "$payload/installer/sb-chain.py" "$work/sb-chain"; then
        sb_chain=$work/sb-chain
        kver=$(python3 -I -c 'import json, sys; print(json.load(open(sys.argv[1]))["kernel_version"])' "$sb_chain/chain.json")
        # The chain's kernel and its modules in the live root. Its pkgbase
        # file names it to mkinitcpio as an Arch kernel package does: the
        # packages' mkinitcpio hook makes its preset from mkinitcpio's own
        # template and builds every preset (/boot/initramfs-locachy-sb.img,
        # with archiso's mkinitcpio.conf.d). mkarchiso then copies every
        # /boot/vmlinuz-* and initramfs-*.img onto the medium.
        mkdir -p "$root/usr/lib/modules" "$root/boot"
        cp -a "$sb_chain/root/usr/lib/modules/$kver" "$root/usr/lib/modules/$kver"
        printf 'locachy-sb\n' >"$root/usr/lib/modules/$kver/pkgbase"
        install -m 644 "$sb_chain/root/usr/lib/modules/$kver/vmlinuz" "$root/boot/vmlinuz-locachy-sb"
        sb_hook=$payload/installer/iso-secureboot.sh
    else
        sb_note="make-installer: Fedora's signed boot chain could not be fetched (the reason above): this medium starts only with Secure Boot off"
        printf '%s\n' "$sb_note" >&2
    fi
fi
echo '{}' >"$work/board-kernels.json"
[ "$boards_want" = 0 ] || python3 -I "$payload/installer/medium-boards" kernels "$root" "$work/board-kernels.json" ||
    { status=$?; echo "make-installer: the boards' own kernels are missing (the reason above); LOCACHY_BOARD_KERNELS=0 makes a medium without them" >&2; exit "$status"; }
boards_tool=
[ "$arch" = x86_64 ] || boards_tool=$payload/installer/medium-boards
# Keep the packaged builder intact. This tracked patch prevents random-seed writes
# on read-only optical media, provides the optional Secure Boot hook, prepares GRUB
# for the boards and gives each image an ID of its own; drift in upstream stops here.
cp "$(command -v "$mkarchiso")" "$work/mkarchiso"
patch --batch --fuzz=0 -p1 -d "$work" <"$payload/installer/archiso-readonly-seed.patch"
LOCACHY_ISO_SB_HOOK="$sb_hook" \
LOCACHY_ISO_SB_CHAIN="$sb_chain" \
LOCACHY_ISO_BOARDS="$boards_tool" \
LOCACHY_MEDIUM_ID="$(cat /proc/sys/kernel/random/uuid)" \
    "$work/mkarchiso" -w "$work/build" -o "$out" "$profile"
live=$work/build/$arch/airootfs/usr/local
[ -x "$live/bin/rescue" ] || {
    cat "$live/lib/locachy/live.log" >&2 || :
    die "the medium's own programs were not built in its root (the reason above); its image in $out is not usable"
}
python3 -I - "$profile" "$out" "$payload" "$catalog" "$origin" "$sb_chain" "$arch" "$level" "$work/board-kernels.json" <<'PY'
import json, pathlib, sys, time
profile, out, payload, catalog, origin, sb_chain, arch, level, boards = sys.argv[1:]
profile, out, payload, catalog, origin = map(pathlib.Path, (profile, out, payload, catalog, origin))
images = sorted(out.glob('*.iso'))
if len(images) != 1:
    raise RuntimeError('expected exactly one generic installer ISO')
sys.dont_write_bytecode = True
sys.path.insert(0, str(payload / 'link'))
from locachy_config import atomic_write_bytes, sha256_file, write_json_atomic
image = images[0]
checksum = sha256_file(image)
atomic_write_bytes(out / 'SHA256SUMS', f'{checksum}  {image.name}\n'.encode())
inputs = {str(path.relative_to(payload)): sha256_file(path) for path in sorted(payload.rglob('*')) if path.is_file()}
catalog_inputs = {path.name: sha256_file(path) for path in sorted(catalog.iterdir())}
if sb_chain:
    chain = json.loads((pathlib.Path(sb_chain) / 'chain.json').read_text())
    secure_boot = {'chain': 'fedora', 'release': chain['release'], 'kernel': chain['kernel_version'],
                   'packages': chain['packages']}
else:
    secure_boot = {'chain': ''}
record = {'cpu_baseline': level, 'target_built_on_install': True, 'iso': image.name,
          'sha256': checksum, 'created': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
          'packages': (profile / f'packages.{arch}').read_text().splitlines(), 'source_sha256': inputs,
          'source_origin': json.loads(origin.read_text(encoding='utf-8')), 'apps_catalog_sha256': catalog_inputs,
          'secure_boot': secure_boot, 'board_kernels': json.loads(pathlib.Path(boards).read_text())}
write_json_atomic(out / 'build.json', record, locked=False)
PY
printf 'make-installer: ISO output: %s\n' "$out"
[ -z "$signers_note" ] || printf '%s\n' "$signers_note" >&2
[ -z "$sb_note" ] || printf '%s\n' "$sb_note" >&2
