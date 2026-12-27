#!/bin/bash
# test-tailnet-ssh-vm.sh: the runner of tools/test-tailnet-ssh.py, which runs
# only as process 1 of a disposable Linux guest (its docstring lists what the
# guest needs). No arguments.
#
# The guest's root is made here as pacstrap makes one: this machine's pacman,
# its configuration and keyring, the repositories' current packages (its own
# package cache read only) and only the guest's own packaged hooks.
# make-root.sh always builds the whole system, so it is not used. LOCachy's
# part comes from this tree, installed as make-root.sh and make.sh install it:
# link/install-pkg-tools (the link/locachy_*.py helpers), tailnet-ssh-client
# with its PAM service (pam.d/locachy-tailnet-ssh) and locachy-compute. The
# guest boots its own kernel with a busybox initramfs that mounts what
# LOCachy's process 1 mounts (init/init.c), then
# switch_root starts the init= program, the test, as process 1.
#
# Needs Linux, uid 0 (root of a user namespace is enough, as in a compute
# environment's shell), /dev/kvm, qemu-system-x86_64, pacman, mkfs.ext4 and
# bsdtar; without one it prints one SKIP line and exits 77. Status 0 only
# with the guest's PASS summary and no FAIL line. Everything is made in one
# new directory under ${TMPDIR:-/var/tmp}, deleted on exit.
set -euo pipefail
export LC_ALL=C.UTF-8
me=${0##*/}
skip() { printf 'SKIP: %s: %s\n' "$me" "$*"; exit 77; }
fail() { printf 'FAIL: %s: %s\n' "$me" "$*"; exit 1; }
say() { printf '%s: %s\n' "$me" "$*"; }
[ "$#" = 0 ] || { printf 'Usage: %s\n' "$0" >&2; exit 2; }
[ "$(uname -s)" = Linux ] || skip "needs Linux"
[ "$(id -u)" = 0 ] || skip "needs uid 0 (root of a user namespace is enough) for pacman and the guest's file owners"
[ -r /dev/kvm ] && [ -w /dev/kvm ] || skip "/dev/kvm is not readable and writable"
for tool in qemu-system-x86_64 pacman mkfs.ext4 bsdtar unshare chroot timeout tail; do
    command -v "$tool" >/dev/null || skip "$tool is not installed"
done
src=$(cd "$(dirname "$0")/.." && pwd)
# What the test's docstring asks of the guest: the kernel (cgroup v2, veth,
# nftables, OverlayFS), base (LOCachy's first package: shadow, util-linux,
# iproute2, systemd's sysusers for the users packages need), Python, OpenSSH,
# sudo, nftables, static busybox, and the compute module's container runtime.
packages=(base linux python openssh sudo nftables busybox podman crun)
seconds=600
summary="PASS: tailnet SSH guest test complete"

work=$(mktemp -d "${TMPDIR:-/var/tmp}/locachy-tailnet-ssh-vm.XXXXXX")
qemu=
cleanup() {
    if [ -n "$qemu" ]; then
        kill "$qemu" 2>/dev/null || true
        wait "$qemu" 2>/dev/null || true
    fi
    rm -rf --one-file-system -- "$work"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
case $work in *,*) fail "QEMU paths cannot contain commas: $work" ;; esac
# pacman's download user (pacman.conf DownloadUser) writes below it.
chmod 0755 "$work"
root=$work/root

say "installing the guest's packages: ${packages[*]}"
# The packages' scripts and hooks run chrooted in the root, with the API file
# systems make-root.sh gives them, in a mount and PID namespace of their own:
# nothing is mounted here, and agents they leave end with the namespace.
export src work root
unshare --mount --propagation private --pid --fork --kill-child bash -euo pipefail -s -- "${packages[@]}" <<'BUILD' ||
mkdir -m 0755 "$root"
mkdir -p "$root"/{dev,proc,run,tmp,var/lib/pacman} "$work/pkg"
mount -t proc proc "$root/proc" -o nosuid,noexec,nodev
for d in full null random tty urandom zero; do
    touch "$root/dev/$d"
    mount --bind "/dev/$d" "$root/dev/$d"
done
ln -s /proc/self/fd "$root/dev/fd"
mkdir "$root/dev/shm"
mount -t tmpfs shm "$root/dev/shm" -o mode=1777,nosuid,nodev
mount -t tmpfs run "$root/run" -o mode=0755,nosuid,nodev
mount -t tmpfs tmp "$root/tmp" -o mode=1777,strictatime,nodev,nosuid
# --hookdir: this machine's own hooks never run on the guest's root. The
# kernel's initramfs generator is not wanted (the guest's is made below).
# pacman refuses a --hookdir that does not exist, so the guest's is made first.
mkdir -p "$root/etc/pacman.d/hooks"
if ! pacman --root "$root" --dbpath "$root/var/lib/pacman" --cachedir "$work/pkg" --cachedir /var/cache/pacman/pkg \
        --hookdir "$root/etc/pacman.d/hooks" --noconfirm --noprogressbar --assume-installed initramfs \
        -Sy "$@" >"$work/pacman.log" 2>&1; then
    tail -n 20 "$work/pacman.log" >&2
    echo "pacman could not install the guest's packages" >&2
    exit 1
fi
# The sources at the installed system's place (make-root.sh's sources stage),
# and the helpers installed from them as make-root.sh installs them.
s=$root/usr/local/src/locachy
mkdir -p "$s/tools"
cp -r "$src/link" "$src/packages" "$s/"
install -m 755 "$src/tools/test-tailnet-ssh.py" "$s/tools/test-tailnet-ssh.py"
# install-pkg-tools installs through the base library's install_file.
install -m 644 "$src/tools/base-library.sh" "$s/tools/base-library.sh"
if ! chroot "$root" sh /usr/local/src/locachy/link/install-pkg-tools /usr/local/src/locachy \
        >"$work/install.log" 2>&1 </dev/null; then
    tail -n 20 "$work/install.log" >&2
    echo "link/install-pkg-tools failed in the guest's root" >&2
    exit 1
fi
BUILD
    fail "the guest's root was not made (the reason is above)"
# As make.sh installs them.
install -m 755 "$src/link/tailnet-ssh-client" "$root/usr/local/lib/locachy/tailnet-ssh-client"
install -D -m 644 "$src/link/pam.d/locachy-tailnet-ssh" "$root/etc/pam.d/locachy-tailnet-ssh"
install -m 755 "$src/link/locachy-compute" "$root/usr/local/bin/locachy-compute"
# As make-root.sh leaves them: the API mount points empty, a resolver file of
# the root's own (the test writes it; a symlink to systemd-resolved's would not do).
rm -rf -- "$root"/dev/* "$root"/run/* "$root"/tmp/*
rm -f -- "$root/etc/resolv.conf"
: >"$root/etc/resolv.conf"

# The guest's kernel, and the modules its initramfs loads to mount the root
# (virtio-blk, ext4), in load order, as modprobe resolves them; "builtin"
# lines are in the kernel already.
set -- "$root"/usr/lib/modules/*/vmlinuz
[ "$#" = 1 ] && [ -f "$1" ] || fail "the guest's root has not exactly one kernel: $*"
kernel=$1
kver=${kernel%/vmlinuz}
kver=${kver##*/}
cp "$kernel" "$work/vmlinuz"
chroot "$root" depmod "$kver"
ir=$work/initramfs
mkdir -p "$ir/bin" "$ir/modules"
for name in virtio_pci virtio_blk virtio_net ext4; do
    chroot "$root" modprobe --show-depends --set-version "$kver" "$name" </dev/null
done >"$work/modules.txt"
: >"$ir/modules/order"
while read -r kind path _; do
    [ "$kind" = insmod ] || continue
    file=${path##*/}
    file=${file%.ko*}.ko
    [ ! -e "$ir/modules/$file" ] || continue
    case $path in
    *.ko.zst) chroot "$root" zstd -dcq "$path" ;;
    *.ko.xz) chroot "$root" xz -dc "$path" ;;
    *.ko.gz) chroot "$root" gzip -dc "$path" ;;
    *.ko) cat "$root$path" ;;
    *) fail "unexpected module file: $path" ;;
    esac </dev/null >"$ir/modules/$file"
    printf '%s\n' "$file" >>"$ir/modules/order"
done <"$work/modules.txt"
# The test's static busybox runs the initramfs too.
install -m 755 "$root/usr/bin/busybox" "$ir/bin/busybox"
# The root as LOCachy's process 1 hands it to its services (init/init.c:
# mount_kernel_fs, then switch_root: /dev, /proc and /sys moved, the cgroup
# file system with /sys, devpts, /dev/shm, /run, /tmp, the /dev/fd links),
# then the command line's init= as process 1 (switch_root keeps the PID).
cat >"$ir/init" <<'INIT'
#!/bin/busybox sh
b=/bin/busybox
fail() { echo "FAIL: guest initramfs: $*"; $b poweroff -f; }
$b mkdir -p /dev /proc /sys /new
$b mount -t devtmpfs -o nosuid devtmpfs /dev
$b mount -t proc -o nosuid,nodev,noexec proc /proc
$b mount -t sysfs -o nosuid,nodev,noexec sysfs /sys
$b mount -t cgroup2 -o nosuid,nodev,noexec cgroup2 /sys/fs/cgroup || fail "cannot mount cgroup2"
echo +memory >/sys/fs/cgroup/cgroup.subtree_control || echo "guest initramfs: cannot enable the memory controller"
init= root=
for arg in $($b cat /proc/cmdline); do
    case $arg in
    init=*) init=${arg#init=} ;;
    root=*) root=${arg#root=} ;;
    esac
done
[ -n "$init" ] && [ -n "$root" ] || fail "no init= or root= on the command line"
for m in $($b cat /modules/order); do $b insmod "/modules/$m" || fail "insmod $m"; done
n=0
while [ ! -b "$root" ]; do
    n=$((n + 1))
    [ "$n" -le 30 ] || fail "no root device $root"
    $b sleep 1
done
$b mount -t ext4 -o rw "$root" /new || fail "cannot mount $root"
for d in dev proc sys; do $b mount -o move "/$d" "/new/$d" || fail "cannot move /$d"; done
$b mkdir -p /new/dev/pts /new/dev/shm
$b mount -t devpts -o nosuid,noexec,mode=0620,gid=5 devpts /new/dev/pts || fail "cannot mount devpts"
$b mount -t tmpfs -o nosuid,nodev,mode=1777 shm /new/dev/shm || fail "cannot mount /dev/shm"
$b mount -t tmpfs -o nosuid,nodev,mode=0755 run /new/run || fail "cannot mount /run"
$b mount -t tmpfs -o nosuid,nodev,mode=1777 tmp /new/tmp || fail "cannot mount /tmp"
$b ln -s /proc/self/fd /new/dev/fd
$b ln -s /proc/self/fd/0 /new/dev/stdin
$b ln -s /proc/self/fd/1 /new/dev/stdout
$b ln -s /proc/self/fd/2 /new/dev/stderr
export PATH=/usr/local/sbin:/usr/local/bin:/usr/bin
exec $b switch_root /new "$init"
INIT
chmod 755 "$ir/init"
# newc, as tools/test-pointer-libinput.sh makes its initramfs; the kernel's
# own built-in initramfs supplies /dev/console.
(cd "$ir" && bsdtar --format newc -cf - .) >"$work/initramfs.cpio"

# The root as an ext4 disk, made from the directory without mounting it (as
# tools/test-root-boot.sh makes its disk): owners, modes and file
# capabilities as this namespace sees them, which is as the guest sees them.
used=$(du -sm "$root" | cut -f1)
truncate -s "$((used * 5 / 4 + 1024))M" "$work/root.img"
mkfs.ext4 -q -F -d "$root" "$work/root.img"
say "guest root: ${used} MiB on a $((used * 5 / 4 + 1024)) MiB disk; kernel $kver"
rm -rf --one-file-system -- "$root"

say "booting the guest (at most ${seconds} s); its PASS and FAIL lines follow"
start=$SECONDS
timeout --signal=TERM --kill-after=10 "$seconds" qemu-system-x86_64 \
    -accel kvm -machine q35 -cpu host -smp 2 -m 2048 \
    -nodefaults -display none -monitor none -serial stdio -no-reboot \
    -netdev user,id=lan,restrict=on -device virtio-net-pci,netdev=lan \
    -kernel "$work/vmlinuz" -initrd "$work/initramfs.cpio" \
    -append "console=ttyS0 loglevel=4 panic=-1 root=/dev/vda init=/usr/local/src/locachy/tools/test-tailnet-ssh.py locachy.tailnet-ssh-test=1" \
    -drive "if=virtio,format=raw,file=$work/root.img" </dev/null >"$work/serial.log" 2>&1 &
qemu=$!
tail -n +1 -F --pid="$qemu" "$work/serial.log" 2>/dev/null | tr -d '\r' | grep --line-buffered -E '^(PASS|FAIL)[: ]' || true
status=0
wait "$qemu" || status=$?
qemu=

tr -d '\r' <"$work/serial.log" >"$work/serial.txt"
result=0
if grep -q '^FAIL' "$work/serial.txt"; then
    result=1
elif ! grep -qxF "$summary" "$work/serial.txt"; then
    printf 'FAIL: %s: the guest printed no PASS summary (QEMU status %s after %s s)\n' "$me" "$status" "$((SECONDS - start))"
    result=1
fi
if [ "$result" != 0 ]; then
    printf '%s: the guest console, last 80 lines:\n' "$me" >&2
    tail -n 80 "$work/serial.txt" >&2
elif [ "$status" != 0 ]; then
    say "QEMU status $status after the PASS summary: the guest did not power off"
fi
say "guest ran $((SECONDS - start)) s"
exit "$result"
