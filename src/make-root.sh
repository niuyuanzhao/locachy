#!/bin/bash
# make-root.sh [--target-root DIR] [--work-dir DIR] [--cache-dir DIR] [--cpu CPU] [LEVEL]:
# make our system's root on this machine, for another:
# an Arch-family root installed by pacman (the distributions' packages as
# they are: kernel, all drivers and firmware, toolchain). A minimal base
# runs locachy-pkg to reconcile the complete manifest before our part is
# compiled there (make.sh). From this
# machine it takes only pacman, its Arch (and CachyOS, if any) keyring (the
# trust anchor, as pacstrap does), its mirror lists, and its package cache,
# read only.
# With --target-root, DIR is an empty mounted ext4 root labelled locachy-root;
# no disk is formatted, no root/ESP is selected, and no archive is made. Boot
# files stay in DIR/usr/local/lib/locachy/boot for the installer to commit.
# --install-id ID marks the target in TARGET_ROOT/.locachy-installer/install-id,
# independent of the work directory. --resume requires the matching marker:
# what is there stays (packages, builds), and successful software stages
# are reused only for identical content inputs.
# A root caller uses private mount/PID/cgroup namespaces; an unprivileged
# caller maps their /etc/subuid range, as pacstrap -N does.
#
# LEVEL, the CPU level the system's packages are for (x86-64, the default,
# x86-64-v2, -v3, -v4): link/locachy-repos stacks the repositories for it,
# the most optimised first, each falling back to the next: CachyOS's
# optimised builds (v3 and up; znver4 for a Zen 4/5 CPU), ALHP's (v2 and up),
# [cachyos] (the kernel), Arch's. WITH_REPOS (core,extra,multilib by
# default) chooses the sections.
# CPU, what the system's own builds are for (gcc's -march: the CPU model, as
# the installer finds it on the machine itself; LEVEL by default): makepkg's
# local and AUR packages, and LOCachy's programs.
# The packages' install scripts and the builds' tests run here, chrooted:
# this machine's CPU must run LEVEL's and CPU's code.
#
# Output, in out/LEVEL/:
#   root.tar.zst  the root (numeric owners, ACLs and file capabilities kept)
#   esp/          the ESP's EFI/locachy/: the unified kernel image locachy.efi,
#                 which the firmware starts as EFI/BOOT/BOOTX64.EFI (locachy-boot)
#   packages.txt  name, version and packager of every package
set -euo pipefail
export LC_ALL=C.UTF-8

die() {
    echo "make-root: $*" >&2
    exit 1
}

arguments=("$@")
target= work_arg= cache_arg= level= cpu= install_id= resume=
while [ "$#" -gt 0 ]; do
    case $1 in
    --install-id)
        [ "$#" -ge 2 ] || die "--install-id needs an ID"
        install_id=$2; shift 2 ;;
    --resume) resume=1; shift ;;
    --target-root|--work-dir|--cache-dir)
        [ "$#" -ge 2 ] || die "$1 needs an absolute directory"
        case $1 in
        --target-root) [ -z "$target" ] || die "--target-root was given twice"; target=$2 ;;
        --work-dir) [ -z "$work_arg" ] || die "--work-dir was given twice"; work_arg=$2 ;;
        --cache-dir) [ -z "$cache_arg" ] || die "--cache-dir was given twice"; cache_arg=$2 ;;
        esac
        shift 2 ;;
    --cpu)
        [ "$#" -ge 2 ] || die "--cpu needs a CPU name (gcc's -march)"
        [ -z "$cpu" ] || die "--cpu was given twice"; cpu=$2; shift 2 ;;
    --) shift; break ;;
    -*) die "unknown option $1" ;;
    *) [ -z "$level" ] || die "only one CPU level is accepted"; level=$1; shift ;;
    esac
done
[ "$#" -eq 0 ] || die "unexpected arguments"
level=${level:-x86-64}
case $level in
x86-64|x86-64-v2|x86-64-v3|x86-64-v4) ;;
*) die "LEVEL is x86-64, x86-64-v2, x86-64-v3 or x86-64-v4" ;;
esac
cpu=${cpu:-$level}
[[ $cpu =~ ^[a-z0-9][a-z0-9._+-]*$ ]] || die "--cpu: not a CPU name: $cpu"
[ -z "$install_id" ] || [[ $install_id =~ ^[0-9a-f]{32}$ ]] || die "--install-id: not an installation ID"
[ -z "$resume" ] || { [ -n "$target" ] && [ -n "$install_id" ]; } || die "--resume needs --target-root and --install-id"
[ -z "$install_id" ] || [ -n "$target" ] || die "--install-id needs --target-root"
# Package scripts execute target code too. Refuse unsupported hardware before
# creating namespaces, touching output directories or downloading packages.
if [ "$level" != x86-64 ] && ! /usr/lib/ld-linux-x86-64.so.2 --help | grep -q "$level (supported"; then
    die "this machine's CPU cannot run $level code, which the packages' scripts need"
fi

# Canonical absolute paths reject symlinks in parents as well as the final
# component. realpath -m validates a not-yet-created work/cache directory.
canonical_directory() {
    [[ "$1" = /* && "$1" != / && "$1" != *$'\n'* ]] || die "directory must be absolute and not /: $1"
    [ "$(realpath -m -- "$1")" = "$1" ] || die "directory must be canonical without symlinks: $1"
    [ ! -e "$1" ] || [ -d "$1" ] || die "not a directory: $1"
}
for path in "$target" "$work_arg" "$cache_arg"; do
    [ -z "$path" ] || canonical_directory "$path"
done

here=$(cd "$(dirname "$0")" && pwd)
if [ -n "$target" ]; then
    [ "$(id -u)" = 0 ] || die "--target-root requires root"
    [ -d "$target" ] && mountpoint -q -- "$target" || die "target root must already be mounted"
    [ "$(findmnt -rn --mountpoint "$target" -o FSTYPE)" = ext4 ] || die "target root must be ext4"
    [ "$(findmnt -rn --mountpoint "$target" -o LABEL)" = locachy-root ] || die "target root must be labelled locachy-root"
    [ "$(stat -c %d "$target")" != "$(stat -c %d /)" ] || die "target is the running root filesystem"
    if [ -n "${MAKE_ROOT_NS:-}" ]; then
        # Lock the target inode, not a file in the changeable work directory.
        # Take it in the final namespace before checking mutable target state.
        exec {target_lock}<"$target" || die "cannot open target for locking: $target"
        flock -n "$target_lock" || die "cannot lock target (another build may be running): $target"
        # Do not pass the directory descriptor into the chroot or GPG agents.
        chroot() { command chroot "$@" {target_lock}<&-; }
        pacman() { command pacman "$@" {target_lock}<&-; }
        pacman-key() { command pacman-key "$@" {target_lock}<&-; }
        gpgconf() { command gpgconf "$@" {target_lock}<&-; }
    fi
    marker_dir=$target/.locachy-installer
    canonical_directory "$marker_dir"
    marker=$marker_dir/install-id
    if [ -n "$resume" ]; then
        [ ! -L "$marker" ] && [ -f "$marker" ] || die "resume needs a regular target installation marker: $marker"
        cmp -s -- "$marker" <(printf '%s\n' "$install_id") ||
            die "the target is another installation's or its marker is damaged; it is not built on"
    fi
    for entry in "$target"/* "$target"/.[!.]* "$target"/..?*; do
        [ -z "$resume" ] || break
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        case ${entry##*/} in
        lost+found) [ -d "$entry" ] && [ ! -L "$entry" ] || die "invalid lost+found in target"
                    [ -z "$(find "$entry" -mindepth 1 -maxdepth 1 -print -quit)" ] || die "target lost+found is not empty" ;;
        efi) [ -d "$entry" ] && [ ! -L "$entry" ] || die "invalid efi mountpoint in target"
             # The installer masks its confirmed ESP before invoking us.
             [ -z "$(find "$entry" -mindepth 1 -maxdepth 1 -print -quit)" ] || die "target efi must be masked and empty" ;;
        *) die "target root is not empty: $entry" ;;
        esac
    done
    root=$target
    # Build on the target disk, not the live environment's RAM filesystem.
    # Only these two reserved locations may be nested beneath the target.
    work=${work_arg:-$root/.locachy-installer}
    cache=${cache_arg:-$root/var/cache/pacman/pkg}
    out=$work/output
else
    work=${work_arg:-$here/build/$level}
    root=$work/root
    cache=${cache_arg:-$here/cache}
    out=$here/out/$level
fi
# The repositories' keys: locachy_install_keys.py's bootstrap-keyring makes
# them here (its gnupg home and ALHP's keyring files), afresh on every run.
repo_keys=$work/repo-keys
for path in "$work" "$cache"; do canonical_directory "$path"; done
case "$work/" in "$cache/"*) die "work directory must be outside cache" ;; esac
case "$cache/" in "$work/"*) die "cache directory must be outside work" ;; esac
case "$here/" in "$work/"*) die "work directory must not contain the source tree" ;; esac
if [ -n "$target" ]; then
    case "$root/" in "$work/"*|"$cache/"*) die "target root must be outside work and cache" ;; esac
    case "$work/" in
    "$root/.locachy-installer/") ;;
    "$root/"*) die "target work must use the reserved .locachy-installer directory" ;;
    esac
    case "$cache/" in
    "$root/var/cache/pacman/pkg/") ;;
    "$root/"*) die "target cache must use the reserved var/cache/pacman/pkg directory" ;;
    esac
    # Never reset an existing work directory. The empty-root check happens
    # before either reserved directory is created, including namespace reexec.
    [ -n "$resume" ] || [ ! -e "$work" ] || [ -z "$(find "$work" -mindepth 1 -maxdepth 1 -print -quit)" ] ||
        die "target work directory must be empty"
else
    case "$cache/" in "$root/"*) die "cache directory must be outside target root" ;; esac
    canonical_directory "$out"
    case "$cache/" in "$out/"*) die "cache directory must be outside output" ;; esac
    case "$out/" in "$cache/"*|"$work/"*) die "output directory must be outside cache and work" ;; esac
    case "$work/" in "$out/"*) die "work directory must be outside output" ;; esac
fi

if [ -z "${MAKE_ROOT_NS:-}" ]; then
    if [ "$(id -u)" = 0 ]; then
        # A live installer needs no subuid mapping or systemd. Refresh proc
        # and the cgroup mount together before using namespace-relative paths;
        # never replace a mount in the caller's original mount namespace.
        if [ -z "${MAKE_ROOT_CGROUP_MOUNT:-}" ]; then
            exec unshare --mount --propagation private --mount-proc \
                env MAKE_ROOT_CGROUP_MOUNT=1 "$0" "${arguments[@]}"
        fi
        mount -t cgroup2 cgroup2 /sys/fs/cgroup
        parent=$(cut -d: -f3 </proc/self/cgroup)
        group=$(mktemp -d "/sys/fs/cgroup$parent/locachy-build.XXXXXX")
        # Zero means the writing process, independent of inherited PID views.
        echo 0 >"$group/cgroup.procs"
        cleanup_group() {
            echo 0 >"/sys/fs/cgroup$parent/cgroup.procs" 2>/dev/null || true
            rmdir "$group" 2>/dev/null || true
        }
        trap cleanup_group EXIT
        unshare --fork --pid --kill-child --mount --mount-proc --cgroup \
            env MAKE_ROOT_NS=1 "$0" "${arguments[@]}"
        exit $?
    fi
    # The clipboard contract uses real freezer cgroups. A rootless build
    # receives its own delegated scope, never write access to global groups.
    group=$(cut -d: -f3 </proc/self/cgroup)
    if [ ! -w "/sys/fs/cgroup$group/cgroup.procs" ]; then
        [ -z "${MAKE_ROOT_DELEGATED:-}" ] || die "no writable delegated cgroup for the package tests"
        exec systemd-run --user --scope --quiet -p Delegate=yes \
            env MAKE_ROOT_DELEGATED=1 "$0" "${arguments[@]}"
    fi
    exec unshare --fork --pid --kill-child --mount --cgroup --map-auto --map-root-user \
        --setuid 0 --setgid 0 env MAKE_ROOT_NS=1 "$0" "${arguments[@]}"
fi
if [ -n "$target" ]; then
    # Pacman and older installers do not take our target lock. The database
    # lock may belong to a live transaction in another PID namespace.
    for lock in "$root/var/lib/pacman/db.lck" "$work/raw-db/db.lck"; do
        [ ! -e "$lock" ] && [ ! -L "$lock" ] || die "pacman database is locked: $lock (left untouched)"
    done
    if [ -n "$install_id" ]; then
        if [ -n "$resume" ]; then
            # Older callers could pass a marker they had not synced yet.
            sync -- "$marker" || die "could not sync the target installation marker: $marker"
        else
            # Flush a complete file before publishing it without replacement.
            (
                mkdir -m 700 -- "$marker_dir" || exit 1
                tmp=$(mktemp -- "$marker_dir/.install-id.XXXXXX") || exit 1
                trap 'rm -f -- "$tmp"' EXIT
                printf '%s\n' "$install_id" >"$tmp" && sync -- "$tmp" && ln -T -- "$tmp" "$marker"
            ) || die "could not publish the target installation marker: $marker"
        fi
        sync -- "$marker_dir" "$root" || die "could not sync the target installation marker directories: $marker_dir"
    fi
fi
# Root this mount at the build scope, excluding all other cgroups. Package
# builds see it read-only; only trusted contract tests receive freezer access.
mount -t cgroup2 cgroup2 /sys/fs/cgroup

repos=$here/link/locachy-repos
cachy=$(python3 -I "$repos" cachyos-levels --level "$level" --cpu "$cpu") || die "locachy-repos failed"
alhp=
[ "$level" = x86-64 ] || alhp=1
# The sections chosen (rc.conf's repo_core, repo_extra, repo_multilib).
repo_choice() {
    local s
    for s in core extra multilib; do
        case ",${WITH_REPOS:-core,extra,multilib}," in
        *",$s,"*) ;;
        *) printf 'repo_%s="0"\n' "$s" ;;
        esac
    done
}
# Only enough to run the normal package tools. The complete leaf manifest
# is reconciled by locachy-pkg inside the new root, never classified here.
packages=(base base-devel git python curl pacman-contrib cachyos-keyring cachyos-mirrorlist)
for lv in $cachy; do packages+=("cachyos-$lv-mirrorlist"); done

grep -q '^Server' /etc/pacman.d/mirrorlist || die "/etc/pacman.d/mirrorlist has no Arch mirror"

if [ -n "$resume" ]; then
    echo "== $level: build on mounted target $root, where the installation stopped (work: $work)"
    # Refresh the signed databases (-Syy): the system's own pacman may have replaced them.
elif [ -n "$target" ]; then
    echo "== $level: build mounted target $root (work: $work)"
else
    echo "== $level: start over in $work"
    ! findmnt -rn -R "$work" >/dev/null 2>&1 || die "work directory still contains mounts"
    ! findmnt -rn -R "$out" >/dev/null 2>&1 || die "output directory still contains mounts"
    rm -rf "$work" "$out"
fi
mkdir -p "$root" "$cache" "$out/esp" "$work/mirrors"

# This build's mirror lists: this machine's (the installer ranks the live
# system's first), else locachy-repos discovery (with locachy_install_keys.py's
# single last-resort fallback for CachyOS), its levels' lists made from it as
# cachyos-rate-mirrors makes them. Only CachyOS's pacman knows $arch_v3 and $arch_v4.
cp /etc/pacman.d/mirrorlist "$work/mirrors/mirrorlist"
if grep -qs '^Server' /etc/pacman.d/cachyos-mirrorlist; then
    cp /etc/pacman.d/cachyos-mirrorlist "$work/mirrors/"
else
    python3 -IB - "$here" >"$work/mirrors/cachyos-mirrorlist" <<'PY' || die "CachyOS mirror discovery failed"
import sys
sys.path.append(sys.argv[1] + "/link")
import locachy_install_keys as keys
for url in keys.cachyos_mirror_bases(keys.load(sys.argv[1], "locachy-repos")):
    print(f"Server = {url}$arch/$repo")
PY
fi
for lv in $cachy; do
    m=/etc/pacman.d/cachyos-$lv-mirrorlist
    if grep -qs '^Server' "$m"; then
        grep '^Server' "$m" | sed "s/\\\$arch_$lv/x86_64_$lv/"
    else
        sed -n 's|/\$arch/|/x86_64_'"$lv"'/|p' "$work/mirrors/cachyos-mirrorlist"
    fi >"$work/mirrors/cachyos-$lv-mirrorlist"
done
if grep -qs '^Server' /etc/pacman.d/alhp-mirrorlist; then
    grep '^Server' /etc/pacman.d/alhp-mirrorlist >"$work/mirrors/alhp-mirrorlist"
else
    python3 -I "$repos" alhp-mirrors >"$work/mirrors/alhp-mirrorlist"
fi
repo_choice >"$work/repos.rc"
python3 -I "$repos" config --level "$level" --cpu "$cpu" --mirrors "$work/mirrors" --rc "$work/repos.rc" \
    >"$work/pacman.conf" || die "locachy-repos failed"

echo "== keys: archlinux (this machine's keyring), CachyOS${alhp:+, ALHP}"
# One implementation, shared with the installer's preflight, pins them all:
# CachyOS's key (this machine's CachyOS keyring, else keyservers by its full
# fingerprint, signed locally) and, above x86-64, ALHP's keyring tarball by
# its checksum. It prints the gnupg home it made.
rm -rf -- "$repo_keys" || die "could not clear the previous keys: $repo_keys"
mkdir -m 700 -- "$repo_keys" || die "could not make $repo_keys"
gnupg=$(python3 -I "$here/link/locachy_install_keys.py" bootstrap-keyring "$repo_keys" "$level") ||
    die "the repositories' keys were not set up; the reason is above"
[ -n "$gnupg" ] && [ -d "$gnupg" ] || die "locachy_install_keys.py named no keyring directory: $gnupg"

# The API file systems for the packages' scripts, which run chrooted in the
# root, as pacstrap -N makes them: a mount namespace of our own, so nothing
# here reaches this machine; device nodes bound from this machine's /dev (a
# user namespace cannot make them).
owned_mounts=()
teardown() {
    chroot "$root" gpgconf --homedir /etc/pacman.d/gnupg --kill all 2>/dev/null || true
    chroot "$root" setpriv --reuid=locachy-builder --regid=locachy-builder --init-groups \
        gpgconf --homedir /var/lib/locachy/builder/home/.gnupg --kill all 2>/dev/null || true
    gpgconf --homedir "$gnupg" --kill all 2>/dev/null || true
    local failed=0 path i
    # Only detach mounts created by this invocation. In target mode the
    # caller owns the root/ESP mounts, which must stay intact on return.
    for ((i=${#owned_mounts[@]} - 1; i >= 0; i--)); do
        path=${owned_mounts[i]}
        if [ "$path" = "$root/sys" ]; then
            umount --lazy "$path" 2>/dev/null || failed=1
        else
            umount "$path" 2>/dev/null || failed=1
        fi
    done
    owned_mounts=()
    [ "$failed" = 0 ] || die "a build mount could not be detached; target contents left intact"
    if [ -z "$target" ]; then
        ! findmnt -rn -R "$root" >/dev/null || die "still mounted under $root"
        rm -rf "$root"/dev/* "$root"/run/* "$root"/tmp/*
    fi
    rm -f "$root/etc/resolv.conf" # Do not retain the build environment resolver.
    : >"$root/etc/resolv.conf"
    # Build child namespaces have ended; sockets are not portable inputs,
    # even if an agent left one behind. Never follow directory symlinks.
    for path in "$root/etc/pacman.d/gnupg" "$root/var/lib/locachy/builder/home"; do
        [ ! -d "$path" ] || find "$path" -type s -delete
    done
}
trap teardown EXIT
mount --bind "$root" "$root"
owned_mounts+=("$root")
mkdir -p "$root"/{dev,proc,sys,run,tmp,etc/pacman.d/hooks,var/lib/pacman,var/log,var/cache/pacman/pkg}
if [ -n "$target" ]; then
    mkdir -p "$root/efi"
    mount -t tmpfs -o mode=0755,nosuid,nodev,noexec installer-esp "$root/efi"
    owned_mounts+=("$root/efi")
fi
mount --bind "$cache" "$root/var/cache/pacman/pkg"
owned_mounts+=("$root/var/cache/pacman/pkg")
mount -t proc proc "$root/proc" -o nosuid,noexec,nodev
owned_mounts+=("$root/proc")
mount -o rbind,ro=recursive /sys "$root/sys"
owned_mounts+=("$root/sys")
for d in full null random tty urandom zero; do
    touch "$root/dev/$d"
    mount --bind "/dev/$d" "$root/dev/$d"
    owned_mounts+=("$root/dev/$d")
done
ln -sfn /proc/self/fd "$root/dev/fd"
mkdir -p "$root/dev/shm"
mount -t tmpfs shm "$root/dev/shm" -o mode=1777,nosuid,nodev
owned_mounts+=("$root/dev/shm")
mount -t tmpfs run "$root/run" -o nosuid,nodev,mode=0755
owned_mounts+=("$root/run")
mount -t tmpfs tmp "$root/tmp" -o mode=1777,strictatime,nodev,nosuid
owned_mounts+=("$root/tmp")

echo "== repositories: the stack's databases (log: $work/stack.log)"
# pacman alone takes each package from the first repository that has it. The
# stack means the newest version, the optimised layer only on an exact tie
# (link/locachy_stack.py). So the databases are fetched aside as they are,
# with their signatures, and the root gets them as the stack resolves them,
# recorded as published (its locachy-pacman-guard compares them).
stack=$here/link/locachy_stack.py
mkdir -p "$work/raw-db"
pacman --root "$root" --dbpath "$work/raw-db" --gpgdir "$gnupg" --config "$work/pacman.conf" \
    "-Sy${resume:+y}" >"$work/stack.log" 2>&1 ||
    { tail -20 "$work/stack.log"; die "the repositories' databases were not fetched; the log is $work/stack.log"; }
python3 -I "$stack" merge --config "$work/pacman.conf" --from "$work/raw-db/sync" \
    --to "$root/var/lib/pacman/sync" >>"$work/stack.log" 2>&1 ||
    { tail -5 "$work/stack.log"; die "the repositories' databases were not resolved; the log is $work/stack.log"; }
python3 -I "$stack" record --sync "$root/var/lib/pacman/sync" --file "$root/var/lib/locachy/sync-published.json" ||
    die "the root's repository databases were not recorded"

echo "== install: ${packages[*]}"
# The kernel package wants an initramfs generator; we make our own. Its
# whole output goes to pacman.log; the console gets one line per package
# fetched or installed, counted against the transaction's "Packages (N)".
# -S, not -Sy: the databases are the stack's, above.
pacman --root "$root" --dbpath "$root/var/lib/pacman" \
    --cachedir "$cache" --cachedir /var/cache/pacman/pkg \
    --gpgdir "$gnupg" --hookdir "$root/etc/pacman.d/hooks" --config "$work/pacman.conf" \
    --noconfirm --needed --assume-installed initramfs -S "${packages[@]}" 2>&1 | tee "$work/pacman.log" |
    awk '/^Packages \([0-9]+\)/ { total = substr($2, 2, length($2) - 2) }
         total && $2 == "downloading..." { printf "(%d/%s) downloading %s\n", ++fetched, total, $1; fflush() }
         $1 == "installing" { sub(/\.\.\.$/, "", $2); printf "(%d/%s) installing %s\n", ++installed, total, $2; fflush() }' ||
    { tail -20 "$work/pacman.log"; die "pacman failed; the log is $work/pacman.log"; }
grep -iE '^(error|warning)' "$work/pacman.log" | sort | uniq -c | head -20 || true

# The builds' tests run what is built for CPU here: everything that code
# uses (gcc's feature macros for it) must be this machine's too.
echo "== CPU for the system's own builds: $cpu"
cpu_macros() {
    chroot "$root" gcc "-march=$1" -dM -E -x c /dev/null | sed -n 's/^#define \(__[A-Z0-9_]*__\) 1$/\1/p' | sort -u
}
need=$(cpu_macros "$cpu") || die "gcc has no CPU $cpu"
lacking=$(comm -23 <(printf '%s\n' "$need") <(cpu_macros native | sort -u) | tr '\n' ' ')
[ -z "${lacking// }" ] || die "this machine's CPU has not what code for $cpu uses: $lacking"

echo "== the system's repositories and keyring"
python3 -I "$repos" config --level "$level" --cpu "$cpu" --mirrors /etc/pacman.d --rc "$work/repos.rc" \
    >"$root/etc/pacman.conf" || die "locachy-repos failed"
cp /etc/pacman.d/mirrorlist "$root/etc/pacman.d/mirrorlist"
[ -z "$alhp" ] || cp "$work/mirrors/alhp-mirrorlist" "$root/etc/pacman.d/alhp-mirrorlist"
# CachyOS's lists as this machine ranked them, over its packages' own (with
# $arch_vN: the system's pacman is CachyOS's).
for f in cachyos-mirrorlist $(for lv in $cachy; do echo "cachyos-$lv-mirrorlist"; done) .locachy-ranked; do
    if [ "$f" = .locachy-ranked ] || grep -qs '^Server' "/etc/pacman.d/$f"; then
        [ ! -f "/etc/pacman.d/$f" ] || cp "/etc/pacman.d/$f" "$root/etc/pacman.d/$f"
    fi
done
# ALHP's keyring is not a package: its two files go where the keyring
# packages put theirs.
[ -z "$alhp" ] || cp "$repo_keys"/keyrings/alhp* "$root/usr/share/pacman/keyrings/"
chroot "$root" pacman-key --init >/dev/null 2>&1
chroot "$root" pacman-key --populate archlinux cachyos ${alhp:+alhp} 2>&1 | tail -1
# This machine's pacman wrote the database entries of the packages named
# above, and CachyOS's adds a field (%INSTALLED_DB%) that other pacmans warn
# about at every command. The system's own pacman writes them again, in its
# own format (it rewrites an entry when the install reason changes).
chroot "$root" pacman -D --asdeps "${packages[@]}" >/dev/null 2>&1
chroot "$root" pacman -D --asexplicit "${packages[@]}" >/dev/null 2>&1
w=$(chroot "$root" pacman -Q 2>&1 >/dev/null | wc -l)
[ "$w" -eq 0 ] || die "the system's pacman warns about its own database ($w lines)"
chroot "$root" pacman -Sl | cut -d' ' -f1 | uniq -c | tr -s ' ' | tr '\n' ';'
echo

# Successful software stages are reusable only for their exact inputs. The
# disk identity checks above always run; no stage ever partitions or formats.
state=$here/link/locachy_install_state.py
stage_dir=$root/.locachy-installer
stage_fingerprint() {
    python3 -I "$state" fingerprint "$here" "$1" "$root" "$level" "$cpu"
}
stage_needed() {
    local status=0
    python3 -I "$state" needed "$stage_dir" "$1" "$2" || status=$?
    [ "$status" = 0 ] || [ "$status" = 10 ] || die "cannot read installer stage $1"
    return $((status == 10 ? 1 : 0))
}
source_input=$(stage_fingerprint sources) || die "cannot fingerprint installation sources"
s=$root/usr/local/src/locachy
if [ ! -d "$s" ] || stage_needed sources "$source_input"; then
python3 -I "$state" begin "$stage_dir" sources
 echo "== sources and package helpers in /usr/local/src/locachy"
rm -rf "$s" # this run's source, all of it (a run continued may have newer)
mkdir -p "$s"
cp -r "$here/base" "$here/init" "$here/progs" "$here/edit" "$here/link" "$here/tools" "$here/containers" \
    "$here/pkgbuilds" "$here/aur-patches" "$here/make.sh" "$here/make-root.sh" "$here/rc.conf" "$here/packages" "$s/"
[ ! -d "$here/po" ] || cp -r "$here/po" "$s/"
[ ! -d "$here/machines" ] || cp -r "$here/machines" "$s/"
if [ "${WITH_IME:-1}" = 0 ]; then
    sed '/^librime$/d; /^words$/d; /^rime-/d' "$s/packages" >"$s/packages.no-ime"
    mv "$s/packages.no-ime" "$s/packages"
fi
# The input method (WITH_IME: en, zh) is a module of its own choice (modules.json's
# "choice": "ime"); the Python below adds it, and what each chosen module requires.
python3 -I - "$s" "${LOCACHY_INSTALLER:-0}" "${WITH_FEATURES-__DEFAULT__}" "${WITH_EXTRA_PACKAGES:-}" \
    "${WITH_IME:-0}" "${WITH_REPOS:-core,extra,multilib}" "$cachy" <<'PY'
import importlib.util, json, os, stat, sys, tempfile
from pathlib import Path

src = Path(sys.argv[1])
from_installer = sys.argv[2] == "1"
raw_features = sys.argv[3]
raw_extra = sys.argv[4]
raw_ime = sys.argv[5]
raw_repos = sys.argv[6] if len(sys.argv) > 6 else "core,extra,multilib"
cachy_levels = sys.argv[7].split() if len(sys.argv) > 7 else []

mods = json.loads((src / "link/modules.json").read_text(encoding="utf-8"))
listed = {k: v for k, v in mods.items() if not v.get("choice")}
if raw_features == "__DEFAULT__":
    chosen = [] if from_installer else [k for k, v in listed.items() if v.get("default_standalone")]
else:
    chosen = [x.strip() for x in raw_features.replace(" ", ",").split(",") if x.strip()]

for m in chosen:
    if m not in listed:
        raise SystemExit(f"make-root: unknown module in WITH_FEATURES: {m}")
ime = {"en": "ime", "zh": "ime-zh", "1": "ime-zh"}.get(raw_ime)
if ime and ime not in chosen:
    chosen.append(ime)
# What they require (Chinese Pinyin: Rime and the CJK fonts), as declare-packages
# and settings take it.
for m in chosen:
    chosen += [r for r in mods[m].get("requires", []) if r not in chosen]

pkg_file = src / "packages"
pkg_text = pkg_file.read_text(encoding="utf-8")
existing = {
    line.split("#", 1)[0].strip()
    for line in pkg_text.splitlines()
    if line.split("#", 1)[0].strip()
}
added = []
for m in chosen:
    for p in mods[m].get("packages", []):
        if p not in existing:
            added.append(p)
            existing.add(p)

extras = [x.strip() for x in raw_extra.replace(",", " ").split() if x.strip()]
if not from_installer and raw_features == "__DEFAULT__" and "desktop" in chosen and "foot" not in existing:
    extras.append("foot")
for p in extras:
    if p not in existing:
        added.append(p)
        existing.add(p)

pkg_extra = ""
if added:
    pkg_extra += "\n# Selected optional modules\n" + "".join(p + "\n" for p in added)
if cachy_levels:
    pkg_extra += "\n# Mirror lists of the CachyOS levels used\n" + "".join(
        f"cachyos-{lv}-mirrorlist\n" for lv in cachy_levels
    )
if pkg_extra:
    mode = stat.S_IMODE(pkg_file.stat().st_mode)
    fd, tmp_name = tempfile.mkstemp(prefix=".packages.tmp.", dir=pkg_file.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(pkg_text + pkg_extra)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_name, mode)
        os.replace(tmp_name, pkg_file)
        dirfd = os.open(pkg_file.parent, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(dirfd)
        finally:
            os.close(dirfd)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except FileNotFoundError:
            pass
        raise

rc_updates = {}
for m in chosen:
    for k, v in (mods[m].get("rc") or {}).items():
        rc_updates[k] = v
# The repositories' sections chosen, as rc.conf says them to settings.
enabled_repos = {x.strip() for x in raw_repos.split(",") if x.strip()}
for section in ("core", "extra", "multilib"):
    if section not in enabled_repos:
        rc_updates[f"repo_{section}"] = "0"
if rc_updates:
    spec = importlib.util.spec_from_file_location("locachy_config", src / "link/locachy_config.py")
    locachy_config = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(locachy_config)
    locachy_config.update(src / "rc.conf", rc_updates)
PY
python3 -I "$state" complete "$stage_dir" sources "$source_input"
else
    echo "Installer stage sources: unchanged successful inputs, reused"
fi
# makepkg reads these drop-ins after the packaged flags. Replace only the
# architecture choice (CPU: a CPU model, or the level, then tuned generic),
# retaining security, ABI, optimization and linker flags; Rust's the same,
# Go's (levels only) the level.
tune=
[ "$cpu" != "$level" ] || tune=" -mtune=generic"
mkdir -p "$root/etc/makepkg.conf.d"
makepkg_conf=$root/etc/makepkg.conf.d/99-locachy-cpu.conf
(
    tmp=$(mktemp -- "$root/etc/makepkg.conf.d/.99-locachy-cpu.conf.XXXXXX") || exit 1
    trap 'rm -f -- "$tmp"' EXIT
    cat >"$tmp" <<EOF
# LOCachy local builds target $cpu (CPU level $level).
_locachy_cpu_flags() {
    local flag
    for flag in \$1; do
        case \$flag in -march=*|-mtune=*) ;; *) printf '%s ' "\$flag" ;; esac
    done
    printf '%s' '-march=$cpu$tune'
}
CFLAGS=\$(_locachy_cpu_flags "\${CFLAGS:-}")
CXXFLAGS=\$(_locachy_cpu_flags "\${CXXFLAGS:-}")
unset -f _locachy_cpu_flags
RUSTFLAGS="\${RUSTFLAGS:+\$RUSTFLAGS }-C target-cpu=$cpu"
EOF
    [ "$level" = x86-64 ] || echo "export GOAMD64=v${level#x86-64-v}" >>"$tmp"
    chmod 0644 "$tmp" && sync -- "$tmp" && mv -f -- "$tmp" "$makepkg_conf" && sync -- "$root/etc/makepkg.conf.d"
) || die "could not write $makepkg_conf"
cp -L /etc/resolv.conf "$root/etc/resolv.conf"
chroot "$root" sh /usr/local/src/locachy/link/install-pkg-tools /usr/local/src/locachy
if [ "${LOCACHY_INSTALLER:-0}" = 1 ]; then
    # Bootstrap has established the target's build UID. Carry only keys the
    # person approved in this live session, before the first source build.
    python3 -I "$here/link/locachy_install_keys.py" preserve "$root"
fi
# Existing targets have a manifest already: install-pkg-tools deliberately
# preserves it. Declare newly added base/module definitions before syncing.
chroot "$root" python3 -I /usr/local/src/locachy/link/declare-packages /usr/local/src/locachy
# AUR builds need an unprivileged identity. The first run can bootstrap
# pikaur without either helper already installed; its dependencies stay in
# the disposable build root. No LOCachy package hooks are installed yet.
chroot "$root" pacman -Q pikaur-static >/dev/null 2>&1 || chroot "$root" /usr/local/bin/locachy-build -i pikaur-static
package_input=$(stage_fingerprint packages) || die "cannot fingerprint installation packages"
if stage_needed packages "$package_input"; then
    python3 -I "$state" begin "$stage_dir" packages
    # A changed patch must rebuild an already installed AUR package, even
    # when the package version itself is unchanged. Mark only after success.
    python3 -I "$state" rebuild-patches "$here" packages "$root"
    chroot "$root" /usr/local/bin/locachy-pkg sync --first-install
    package_input=$(stage_fingerprint packages) || die "cannot fingerprint installed package inputs"
    python3 -I "$state" complete "$stage_dir" packages "$package_input"
else
    echo "Installer stage packages: unchanged successful inputs, reused"
fi
chroot "$root" /usr/local/bin/locachy-pkg status

system_input=$(stage_fingerprint system) || die "cannot fingerprint system build"
if [ ! -f "$root/usr/local/lib/locachy/boot/locachy.efi" ] || stage_needed system "$system_input"; then
    python3 -I "$state" begin "$stage_dir" system
    echo "== our part: built against the complete package set"
    chroot "$root" /usr/local/src/locachy/make.sh --boot "$level" "$cpu"
    python3 -I "$state" complete "$stage_dir" system "$system_input"
else
    echo "Installer stage system: unchanged successful inputs, reused"
fi
# The builder only stages boot files; it never writes the caller's ESP.
if [ -z "$target" ]; then
    cp "$root"/usr/local/lib/locachy/boot/locachy.efi "$out/esp/"
fi

echo "== result"
cp -f "$root/etc/locachy/packages" "$out/packages" 2>/dev/null || true
chroot "$root" pacman -Qi | awk -F' *: ' '/^Name/ {n = $2} /^Version/ {v = $2}
    /^Packager/ {print n, v, $2}' >"$out/packages.txt"
echo "packages: $(wc -l <"$out/packages.txt");" \
    "by packager: $(awk '{$1 = $2 = ""; print}' "$out/packages.txt" | sed 's/<.*//; s/^ *//' |
        sort | uniq -c | sort -rn | head -5 | tr -s ' ' | tr '\n' ';')"
v=$(ls "$root/usr/lib/modules")
echo "kernel $v: $(find "$root/usr/lib/modules/$v" -name '*.ko*' | wc -l) modules," \
    "modules.dep $(wc -l <"$root/usr/lib/modules/$v/modules.dep") lines"
if [ -n "$target" ]; then
    python3 -I - "$level" "$cpu" "$root/usr/local/lib/locachy/build.json" <<'PY'
import json, sys, time
level, cpu, path = sys.argv[1:]
with open(path, 'w') as f:
    json.dump({'level': level, 'cpu': cpu, 'mode': 'target-root', 'packages_verified': True,
               'boot_staged': True, 'built_at': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())}, f, sort_keys=True)
    f.write('\n')
PY
fi
teardown
trap - EXIT
if [ -n "$target" ]; then
    echo "make-root: target built and verified: $root (boot files staged, ESP unchanged)"
    exit 0
fi
du -sh -x "$root" | cut -f1
bsdtar --numeric-owner --acls --xattrs -cf - -C "$root" . | zstd -q -T0 -10 -o "$out/root.tar.zst"
ls -l "$out/root.tar.zst" "$out/esp" | awk 'NF > 5 {print $5, $NF}'
