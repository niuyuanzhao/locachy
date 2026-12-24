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
# LEVEL, the CPU level the system's packages are for: x86-64, x86-64-v2, -v3,
# -v4 or aarch64 (locachy_sys.py, with what else its architecture decides;
# this machine's baseline by default). link/locachy-repos stacks the repositories
# for it, the most optimised first, each falling back to the next: CachyOS's
# optimised builds (v3 and up; znver4 for a Zen 4/5 CPU), ALHP's (v2 and up),
# [cachyos] (the kernel), Arch's; on aarch64, Arch Linux ARM's alone.
# WITH_REPOS (all of the architecture's by default: core,extra,multilib or
# core,extra,alarm,aur) chooses the sections.
# WITH_KERNEL names the kernel package (the architecture's default without it).
# CPU, what the system's own builds are for (gcc's -march: the CPU model, as
# the installer finds it on the machine itself; LEVEL by default): makepkg's
# local and AUR packages, and LOCachy's programs.
# The packages' install scripts and the builds' tests run here, chrooted:
# this machine's CPU must run LEVEL's and CPU's code.
#
# Output, in out/LEVEL/:
#   root.tar.zst  the root (numeric owners, ACLs and file capabilities kept)
#   esp/          the ESP's EFI/locachy/: the unified kernel image locachy.efi,
#                 which the firmware starts as EFI/BOOT/BOOTX64.EFI (BOOTAA64.EFI
#                 on aarch64; locachy-boot)
#   packages.txt  name, version and packager of every package
set -euo pipefail
export LC_ALL=C.UTF-8

here=$(cd "$(dirname "$0")" && pwd)
. "$here/link/locachy_rc.sh"
die() { locachy_die make-root "$*"; }
arch_fact() { python3 -I "$here/link/locachy_sys.py" arch "$@"; } # [--level LEVEL] FACT: locachy_sys.py's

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
level=${level:-$(arch_fact default_level)}
target_arch=$(arch_fact --level "$level" arch) || die "LEVEL is, on this machine: $(arch_fact levels)"
cpu=${cpu:-$level}
[[ $cpu =~ ^[a-z0-9][a-z0-9._+-]*$ ]] || die "--cpu: not a CPU name: $cpu"
[ -z "$install_id" ] || [[ $install_id =~ ^[0-9a-f]{32}$ ]] || die "--install-id: not an installation ID"
[ -z "$resume" ] || { [ -n "$target" ] && [ -n "$install_id" ]; } || die "--resume needs --target-root and --install-id"
[ -z "$install_id" ] || [ -n "$target" ] || die "--install-id needs --target-root"
# Package scripts execute target code too. Refuse unsupported hardware before
# creating namespaces, touching output directories or downloading packages.
[ "$target_arch" = "$(uname -m)" ] || die "LEVEL $level is for $target_arch; this machine is $(uname -m)"
if [ "$target_arch" = x86_64 ] && [ "$level" != x86-64 ] &&
    ! /usr/lib/ld-linux-x86-64.so.2 --help | grep -q "$level (supported"; then
    die "this machine's CPU cannot run $level code, which the packages' scripts need"
fi

# Canonical absolute paths reject symlinks in parents as well as the final
# component. realpath -m validates a not-yet-created work/cache directory.
canonical_directory() {
    [[ "$1" = /* && "$1" != / && "$1" != *$'\n'* ]] || die "directory must be absolute and not /: $1"
    if ! locachy_canonical_dir --new "$1"; then
        [ -L "$1" ] || [ ! -e "$1" ] || [ -d "$1" ] || die "not a directory: $1"
        die "directory must be canonical without symlinks: $1"
    fi
}
for path in "$target" "$work_arg" "$cache_arg"; do
    [ -z "$path" ] || canonical_directory "$path"
done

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
locachy_reject_inside "$work" "$cache" make-root "work directory must be outside cache"
locachy_reject_inside "$cache" "$work" make-root "cache directory must be outside work"
locachy_reject_inside "$here" "$work" make-root "work directory must not contain the source tree"
if [ -n "$target" ]; then
    locachy_reject_inside "$root" "$work" make-root "target root must be outside work and cache"
    locachy_reject_inside "$root" "$cache" make-root "target root must be outside work and cache"
    [ "$work" = "$root/.locachy-installer" ] || locachy_reject_inside "$work" "$root" make-root "target work must use the reserved .locachy-installer directory"
    [ "$cache" = "$root/var/cache/pacman/pkg" ] || locachy_reject_inside "$cache" "$root" make-root "target cache must use the reserved var/cache/pacman/pkg directory"
    # Never reset an existing work directory. The empty-root check happens
    # before either reserved directory is created, including namespace reexec.
    [ -n "$resume" ] || [ ! -e "$work" ] || [ -z "$(find "$work" -mindepth 1 -maxdepth 1 -print -quit)" ] ||
        die "target work directory must be empty"
else
    locachy_reject_inside "$cache" "$root" make-root "cache directory must be outside target root"
    canonical_directory "$out"
    locachy_reject_inside "$cache" "$out" make-root "cache directory must be outside output"
    locachy_reject_inside "$out" "$cache" make-root "output directory must be outside cache and work"
    locachy_reject_inside "$out" "$work" make-root "output directory must be outside cache and work"
    locachy_reject_inside "$work" "$out" make-root "work directory must be outside output"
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
grep -q '^Server' /etc/pacman.d/mirrorlist || die "/etc/pacman.d/mirrorlist has no Arch mirror"

if [ -n "$resume" ]; then
    echo "== $level: build on mounted target $root, where the installation stopped (work: $work)"
elif [ -n "$target" ]; then
    echo "== $level: build mounted target $root (work: $work)"
else
    echo "== $level: start over in $work"
    ! findmnt -rn -R "$work" >/dev/null 2>&1 || die "work directory still contains mounts"
    ! findmnt -rn -R "$out" >/dev/null 2>&1 || die "output directory still contains mounts"
    rm -rf "$work" "$out"
fi
mkdir -p "$root" "$cache" "$out/esp" "$work/mirrors"

# This build's mirror lists, keys and first packages are its architecture's.
for fact in default_level baseline_march rust_baseline_cpu repo_sections keyrings bootstrap_packages \
    assume_installed has_cachyos has_alhp; do
    value=$(arch_fact --level "$level" "$fact") || die "no $fact for $level"
    printf -v "$fact" '%s' "$value"
done
# CPU as gcc (march) and rustc (rust_cpu) name it: a baseline level is only the
# packages' name for it, and rustc knows CPUs, not gcc's Arm architectures.
[ "$cpu" != "$baseline_march" ] || cpu=$default_level
march=$cpu rust_cpu=$cpu
[ "$cpu" != "$default_level" ] || march=$baseline_march
case $cpu in "$default_level"|armv[0-9]*) rust_cpu=$rust_baseline_cpu ;; esac
cachy= alhp=
[ "$has_cachyos" = 0 ] || cachy=$(python3 -I "$repos" cachyos-levels --level "$level" --cpu "$cpu") || die "locachy-repos failed"
[ "$has_alhp" = 0 ] || [ "$level" = "$default_level" ] || alhp=1
# Only enough to run the normal package tools. The complete leaf manifest
# is reconciled by locachy-pkg inside the new root, never classified here.
packages=(base base-devel git python curl pacman-contrib $bootstrap_packages)
for lv in $cachy; do packages+=("cachyos-$lv-mirrorlist"); done
# What LOCachy makes itself (its own initramfs), so the kernel's package need not bring.
assume=()
for name in $assume_installed; do assume+=(--assume-installed "$name"); done

cp /etc/pacman.d/mirrorlist "$work/mirrors/mirrorlist"
if [ "$has_cachyos" = 0 ]; then :
elif grep -qs '^Server' /etc/pacman.d/cachyos-mirrorlist; then
    cp /etc/pacman.d/cachyos-mirrorlist "$work/mirrors/"
else
    python3 -IB - "$here" >"$work/mirrors/cachyos-mirrorlist" <<'PY' || die "CachyOS mirror discovery failed"
import sys
sys.path.insert(0, sys.argv[1] + "/link")
import locachy_install_keys as keys, locachy_sys as lsys
for url in keys.cachyos_mirror_bases(lsys.load_helper("locachy-repos", extra_dirs=(sys.argv[1] + "/link",))):
    print(f"Server = {url}$arch/$repo")
PY
fi
for lv in $cachy; do
    m=/etc/pacman.d/cachyos-$lv-mirrorlist
    if grep -qs '^Server' "$m"; then grep '^Server' "$m" | sed "s/\\\$arch_$lv/x86_64_$lv/"
    else sed -n 's|/\$arch/|/x86_64_'"$lv"'/|p' "$work/mirrors/cachyos-mirrorlist"; fi >"$work/mirrors/cachyos-$lv-mirrorlist"
done
if [ "$has_alhp" = 0 ]; then :
elif grep -qs '^Server' /etc/pacman.d/alhp-mirrorlist; then grep '^Server' /etc/pacman.d/alhp-mirrorlist >"$work/mirrors/alhp-mirrorlist"
else python3 -I "$repos" alhp-mirrors >"$work/mirrors/alhp-mirrorlist"; fi
for s in $repo_sections; do
    case ",${WITH_REPOS:-${repo_sections// /,}}," in *",$s,"*) ;; *) printf 'repo_%s="0"\n' "$s" ;; esac
done >"$work/repos.rc"
# This board's own kernel, if chosen, as the installer's preflight made it
# ready here: its repository layer, which the configurations below then name.
python3 -I "$here/link/locachy_install_keys.py" board-layer "$root" "${WITH_KERNEL:-}" || die "the board's kernel was not copied"
python3 -I "$repos" config --level "$level" --cpu "$cpu" --mirrors "$work/mirrors" --rc "$work/repos.rc" --root "$root" \
    >"$work/pacman.conf" || die "locachy-repos failed"

echo "== keys: ${keyrings// /, }${alhp:+, alhp}"
# One implementation, shared with the installer's preflight, pins them all:
# CachyOS's key (this machine's CachyOS keyring, else keyservers by its full
# fingerprint, signed locally) and, above x86-64, ALHP's keyring tarball by
# its checksum; on aarch64, this machine's Arch Linux ARM keyring. It prints
# the gnupg home it made.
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
track_mount() { # DEST MOUNT_ARGS...
    local dest=$1; shift
    mount "$@" "$dest"
    owned_mounts+=("$dest")
}
track_mount "$root" --bind "$root"
mkdir -p "$root"/{dev,dev/shm,proc,sys,run,tmp,etc/pacman.d/hooks,var/lib/pacman,var/log,var/cache/pacman/pkg}
if [ -n "$target" ]; then
    mkdir -p "$root/efi"
    track_mount "$root/efi" -t tmpfs -o mode=0755,nosuid,nodev,noexec installer-esp
fi
track_mount "$root/var/cache/pacman/pkg" --bind "$cache"
track_mount "$root/proc" -t proc proc -o nosuid,noexec,nodev
track_mount "$root/sys" -o rbind,ro=recursive /sys
for d in full null random tty urandom zero; do
    touch "$root/dev/$d"
    track_mount "$root/dev/$d" --bind "/dev/$d"
done
ln -sfn /proc/self/fd "$root/dev/fd"
track_mount "$root/dev/shm" -t tmpfs shm -o mode=1777,nosuid,nodev
track_mount "$root/run" -t tmpfs run -o nosuid,nodev,mode=0755
track_mount "$root/tmp" -t tmpfs tmp -o mode=1777,strictatime,nodev,nosuid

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
# The kernel package wants an initramfs generator (assume, above). Its
# whole output goes to pacman.log; the console gets one line per package
# fetched or installed, counted against the transaction's "Packages (N)".
# -S, not -Sy: the databases are the stack's, above.
pacman --root "$root" --dbpath "$root/var/lib/pacman" \
    --cachedir "$cache" --cachedir /var/cache/pacman/pkg \
    --gpgdir "$gnupg" --hookdir "$root/etc/pacman.d/hooks" --config "$work/pacman.conf" \
    --noconfirm --needed "${assume[@]}" -S "${packages[@]}" 2>&1 | tee "$work/pacman.log" |
    awk '/^Packages \([0-9]+\)/ { total = substr($2, 2, length($2) - 2) }
         total && $2 == "downloading..." { printf "(%d/%s) downloading %s\n", ++fetched, total, $1; fflush() }
         $1 == "installing" { sub(/\.\.\.$/, "", $2); printf "(%d/%s) installing %s\n", ++installed, total, $2; fflush() }' ||
    { tail -20 "$work/pacman.log"; die "pacman failed; the log is $work/pacman.log"; }
grep -iE '^(error|warning)' "$work/pacman.log" | sort | uniq -c | head -20 || true

# The builds' tests run what is built for CPU here: everything that code
# uses (gcc's feature macros for it) must be this machine's too. The baseline
# is every machine's of its architecture.
echo "== CPU for the system's own builds: $cpu"
cpu_macros() {
    chroot "$root" gcc "-march=$1" -dM -E -x c /dev/null | sed -n 's/^#define \(__[A-Z0-9_]*__\) 1$/\1/p' | sort -u
}
need=$(cpu_macros "$march") || die "gcc has no CPU $cpu"
if [ "$march" != "$baseline_march" ]; then
    native=$(cpu_macros native) || die "gcc cannot identify the native CPU"
    lacking=$(comm -23 <(printf '%s\n' "$need") <(printf '%s\n' "$native") | tr '\n' ' ')
    [ -z "${lacking// }" ] || die "this machine's CPU has not what code for $cpu uses: $lacking"
fi

echo "== the system's repositories and keyring"
python3 -I "$repos" config --level "$level" --cpu "$cpu" --mirrors /etc/pacman.d --rc "$work/repos.rc" --root "$root" \
    >"$root/etc/pacman.conf" || die "locachy-repos failed"
cp /etc/pacman.d/mirrorlist "$root/etc/pacman.d/mirrorlist"
[ -z "$alhp" ] || cp "$work/mirrors/alhp-mirrorlist" "$root/etc/pacman.d/alhp-mirrorlist"
# CachyOS's lists as this machine ranked them, over its packages' own (with
# $arch_vN: the system's pacman is CachyOS's).
for f in $([ "$has_cachyos" = 0 ] || echo cachyos-mirrorlist) \
    $(for lv in $cachy; do echo "cachyos-$lv-mirrorlist"; done) .locachy-ranked; do
    if [ "$f" = .locachy-ranked ] || grep -qs '^Server' "/etc/pacman.d/$f"; then
        [ ! -f "/etc/pacman.d/$f" ] || cp "/etc/pacman.d/$f" "$root/etc/pacman.d/$f"
    fi
done
# ALHP's keyring is not a package: its two files go where the keyring
# packages put theirs.
[ -z "$alhp" ] || cp "$repo_keys"/keyrings/alhp* "$root/usr/share/pacman/keyrings/"
chroot "$root" pacman-key --init >/dev/null 2>&1
chroot "$root" pacman-key --populate $keyrings ${alhp:+alhp} 2>&1 | tail -1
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
# Select the input method and any required modules from the same metadata as preflight.
python3 -I -B - "$s" "${LOCACHY_INSTALLER:-0}" "${WITH_FEATURES-__DEFAULT__}" "${WITH_EXTRA_PACKAGES:-}" \
    "${WITH_IME-}" "$cachy" "${target_arch:-}" "${WITH_KERNEL:-}" <<'PY'
import sys
from pathlib import Path

src = Path(sys.argv[1])
from_installer = sys.argv[2] == "1"
raw_features, raw_extra, raw_ime = sys.argv[3], sys.argv[4], sys.argv[5]
cachy_levels, target_arch, kernel = (sys.argv[6:] + [""] * 3)[:3]

sys.path.insert(0, str(src / "link"))
import locachy_config as cfg
import locachy_sys as lsys
import locachy_upstream as upstream

arch = lsys.arch_info(target_arch)
mods = upstream.module_definitions(src, arch["arch"])
listed = {k: v for k, v in mods.items() if not v.get("choice")}
if raw_features == "__DEFAULT__":
    roots = [] if from_installer else [k for k, v in listed.items() if v.get("default_standalone")]
else:
    roots = [x.strip() for x in raw_features.replace(" ", ",").split(",") if x.strip()]

for m in roots:
    if m not in listed:
        raise SystemExit(f"make-root: unknown module in WITH_FEATURES, or not for {arch['arch']}: {m}")
packages, rc_updates = upstream.module_selection(mods, roots, raw_ime)
packages.extend(raw_extra.replace(",", " ").split())
if not from_installer and raw_features == "__DEFAULT__" and "desktop" in roots:
    packages.append("foot")

pkg_file = src / "packages"
# The base list as this architecture has it (no change where the list is written for it).
names = cfg.manifest_names(pkg_file.read_text(encoding="utf-8"))
own = lsys.filter_base_packages(names, arch["arch"], kernel)
cfg.update_package_manifest(pkg_file, remove=set(names) - set(own), add=own,
                            header=f"This architecture's ({arch['arch']})")
if raw_ime == "0":
    cfg.update_package_manifest(pkg_file, remove=upstream.ime_packages(mods))
cfg.update_package_manifest(pkg_file, add=packages, header="Selected optional modules")
cfg.update_package_manifest(pkg_file, add=[f"cachyos-{lv}-mirrorlist" for lv in cachy_levels.split()],
                            header="Mirror lists of the CachyOS levels used")

if rc_updates:
    cfg.update(src / "rc.conf", rc_updates)
PY
if [ "${LOCACHY_INSTALLER:-0}" = 1 ]; then
    # Sources regenerated the base manifest for an unfinished installation:
    # replace any stale /etc/locachy/packages from an earlier failed attempt.
    rm -f "$root/etc/locachy/packages"
fi
python3 -I "$state" complete "$stage_dir" sources "$source_input"
else
    echo "Installer stage sources: unchanged successful inputs, reused"
fi
# The kernel chosen and the repositories left out, for the package tools and the
# first boot image: in the target's own rc.conf, which make.sh makes only later.
# Not in the source's: make.sh would take them for defaults of that source, and
# take them out again with the next source, which has none.
target_rc=$root/etc/locachy/rc.conf
changes="boot_kernel${WITH_KERNEL:+=$WITH_KERNEL}"
for section in $repo_sections; do
    changes+=" repo_$section"
    ! grep -q "^repo_$section=" "$work/repos.rc" || changes+="=0"
done
if [[ $changes == *=* ]] || [ -e "$target_rc" ]; then
    [ -e "$target_rc" ] || install -D -m 644 "$s/rc.conf" "$target_rc"
    python3 -I "$here/link/locachy_config.py" change "$target_rc" $changes
fi
# makepkg reads these drop-ins after the packaged flags. Replace only the
# architecture choice (CPU: a CPU model, or the level, then tuned generic),
# retaining security, ABI, optimization and linker flags; Rust's the same,
# Go's (x86-64's levels only) the level. The package tools read .pkg.tar.zst,
# which Arch Linux ARM's makepkg.conf does not make.
tune=
[ "$cpu" != "$level" ] || tune=" -mtune=generic"
mkdir -p "$root/etc/makepkg.conf.d"
makepkg_conf=$root/etc/makepkg.conf.d/99-locachy-cpu.conf
(
    tmp=$(mktemp -- "$root/etc/makepkg.conf.d/.99-locachy-cpu.conf.XXXXXX") || exit 1
    trap 'rm -f -- "$tmp"' EXIT
    cpu=${march:-$cpu} # as gcc names it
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
RUSTFLAGS="\${RUSTFLAGS:+\$RUSTFLAGS }-C target-cpu=${rust_cpu:-$cpu}"
EOF
    case $level in
    x86-64) ;;
    x86-64-v*) echo "export GOAMD64=v${level#x86-64-v}" ;;
    *) echo "PKGEXT='.pkg.tar.zst'" ;;
    esac >>"$tmp"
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
chroot "$root" pacman -Q pikaur >/dev/null 2>&1 || chroot "$root" /usr/local/bin/locachy-build -i pikaur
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
    chroot "$root" /usr/local/src/locachy/make.sh --boot --reuse /.locachy-installer/programs "$level" "$cpu"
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
    python3 -I -c 'import json,sys,time; open(sys.argv[3],"w").write(json.dumps({"level":sys.argv[1],"cpu":sys.argv[2],"mode":"target-root","packages_verified":True,"boot_staged":True,"built_at":time.strftime("%Y-%m-%dT%H:%M:%SZ",time.gmtime())},sort_keys=True)+"\n")' \
        "$level" "$cpu" "$root/usr/local/lib/locachy/build.json"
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
