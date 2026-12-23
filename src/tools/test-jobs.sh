#!/bin/bash
# test-jobs.sh NEW_OUTPUT: locachy-jobs, the system jobs' queue
# (tools/JOBS.md), without a device: as root of a user namespace with a
# private /run, its cgroups and the peers' /proc/PID/{cgroup,comm} as fixture files,
# and test-jobs-tool.sh in place of the programs the jobs run. The client is
# test-jobs.c through base/jobs.c, the programs' helper. Checked: the kinds
# and their arguments, the steps' umask, the queue (one at a time, in
# order), the peers, a job
# outliving the program that asked, cancelling (queued; running only when
# confirmed, SIGINT then kill), the log and state files, the service ended or
# killed and started again, a drain (acknowledged only when every accepted job
# has ended, a queued one runs first; it outlives a killed service). Once with
# the service as built, once with
# AddressSanitizer and UndefinedBehaviorSanitizer.
set -u
[ "$#" = 1 ] || { echo "usage: test-jobs.sh NEW_OUTPUT" >&2; exit 2; }
out=$(realpath -m "$1")
[ ! -e "$out" ] || { echo "$out exists" >&2; exit 2; }
mkdir -p "$out"
src=$(cd "$(dirname "$0")/.." && pwd)
run=/run/test-jobs
t=$run/t
defs=(-DJOBS_DIR="\"$t/jobs\"" -DJOBS_CGROUP="\"$t/cgroup\"" -DJOBS_PROC="\"$t/proc\"" -DJOBS_BIN="\"$t/bin\""
      -DJOBS_LIB="\"$t/lib\"" -DBATTERY_MODEL_CMD="\"$t/bin/locachy-battery-model\""
      -DJOBS_UNTRUSTED_KEYS="\"$t/untrusted-keys\"" -DJOBS_STOP_GRACE=2
      -DJOBS_PKG_LOCK="\"$t/pkg.lock\"" -DJOBS_CONTAINERS="\"$t/containers\"" -DJOBS_TEST_DRAIN_ANY)
# Both link the base library (tools/base-library.sh). The client's base/jobs.c
# is the library's, with the system's paths: in the namespace below they lead
# to the fixtures the service uses.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" || exit 1
read -r -a base_link <<<"$BASE_TEST_LINK"
read -r -a crypto_cflags <<<"$(pkg-config --cflags libcrypto)"
read -r -a crypto_libs <<<"$(pkg-config --libs libcrypto)"
cc=(gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -flto=auto -I"$src/base/include" -I"$src/base" -I"$src/tools"
    "${defs[@]}")
"${cc[@]}" "${crypto_cflags[@]}" "$src/progs/locachy-jobs.c" \
    "${base_link[@]}" "${crypto_libs[@]}" -o "$out/locachy-jobs" || exit 1
"${cc[@]}" "${crypto_cflags[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$src/progs/locachy-jobs.c" "${base_link[@]}" "${crypto_libs[@]}" -o "$out/locachy-jobs-san" || exit 1
"${cc[@]}" "$src/tools/test-jobs.c" "${base_link[@]}" -o "$out/test-jobs" || exit 1

inner='
set -u
src=$1 run=$2 t=$3 server=$4 client=$5
mount -t tmpfs -o mode=0755 tmpfs /run || exit 9
# The client (base/jobs.c, the system paths JOBS_DIR and JOBS_CGROUP of
# base/include/jobs.h) reaches the service of the fixtures.
mount -t tmpfs -o mode=0755 tmpfs /sys/fs/cgroup || exit 9
[ ! -e /dev/kmsg ] || mount --bind /dev/full /dev/kmsg 2>/dev/null || true
mkdir -p /run/locachy
ln -s "$t/jobs" /run/locachy/jobs
ln -s "$t/cgroup" /sys/fs/cgroup/locachy-jobs
mkdir -p "$t/cgroup/service" "$t/proc" "$t/bin" "$t/lib" "$t/files" "$t/containers"
echo "package=\"x\"" >"$t/containers/alpha.conf"
echo "host=\"1\"" >>"$t/containers/alpha.conf"
echo "package=\"x\"" >"$t/containers/beta.conf"
printf "host=1 # valid without quotes\n" >"$t/containers/unquoted.conf"
printf "host=\"1\" junk\n" >"$t/containers/junk.conf"
printf "host=1\0\n" >"$t/containers/invalid.conf"
printf "host=0\n#\377\n" >"$t/containers/invalid-utf8.conf"
echo "package=\"x\"" >"$t/containers/keys3.conf"
echo "package=\"x\"" >"$t/containers/choices4.conf"
touch "$t/cgroup/service/cgroup.procs"
for i in $(seq 1 150); do
    mkdir "$t/cgroup/job-$i"
    touch "$t/cgroup/job-$i/cgroup.procs" "$t/cgroup/job-$i/cgroup.kill"
    echo "populated 0" >"$t/cgroup/job-$i/cgroup.events"
done
install -m 755 "$src/tools/test-jobs-tool.sh" "$run/tool"
for p in locachy-pkg locachy-repos locachy-boot locachy-tpm locachy-app locachy-firmware locachy-security locachy-winmaint locachy-winiso locachy-nvidia locachy-gpu-unlock locachy-gpu-power locachy-storage locachy-battery-model; do ln -s "$run/tool" "$t/bin/$p"; done
ln -s "$run/tool" "$t/lib/network-client"
install -m 755 "$server" "$run/locachy-jobs"
install -m 755 "$client" "$run/test-jobs"
export TEST_JOBS=$t
export TEST_SRC=$src # the steps call locachy_transaction as locachy-pkg does
pass=0 fail=0
check() { local name=$1; shift; if "$@"; then echo "PASS $name"; pass=$((pass + 1)); else echo "FAIL $name"; fail=$((fail + 1)); fi; }
J() { "$run/test-jobs" "$@"; }
svc=
start_service() {
    "$run/locachy-jobs" 2>>"$t/service.log" &
    svc=$!
    for _ in $(seq 100); do [ -S "$t/jobs/control" ] && return 0; sleep 0.05; done
    return 1
}
field() { J status "$1" | cut -f"$2"; }
wait_state() { # ID STATE...: up to 15 s
    local id=$1; shift
    for _ in $(seq 300); do
        local s; s=$(field "$id" 3)
        for want in "$@"; do [ "$s" = "$want" ] && return 0; done
        sleep 0.05
    done
    echo "job $id: $(J status "$id")" >&2
    return 1
}
idle() { for _ in $(seq 300); do [ "$(J pending)" = "0 0" ] && return 0; sleep 0.05; done; return 1; }
id_of() { set -- $1; [ "$1" = ok ] && echo "$2"; }
lines() { grep -c "$1" "$t/calls" || true; }
started() { for _ in $(seq 100); do grep -q "^start $1 " "$t/calls" && return 0; sleep 0.05; done; return 1; }

check "the service starts and listens" start_service
check "the control socket is 0600, its folder 0700" \
    test "$(stat -c %a "$t/jobs/control") $(stat -c %a "$t/jobs")" = "600 700"

# The kinds and their arguments.
touch "$t/files/fw.cab" "$t/files/my fw.cab"
head -c 4096 /dev/zero >"$t/files/rom.bin"
rom=$t/files/rom.bin
refuse() { local r; r=$(J submit "$@"); case $r in error*) return 0;; esac; echo "accepted: $* -> $r" >&2; return 1; }
accept() { local r; r=$(J submit "$@"); case $r in ok*) return 0;; esac; echo "refused: $* -> $r" >&2; return 1; }
check "an unknown kind is refused" refuse nope
check "a package name that is an option is refused" refuse pkg-install -rf
check "a package name with ; is refused" refuse pkg-install "a;b"
check "a package name with a space is refused" refuse pkg-install "a b"
check "no package is refused" refuse pkg-install
check "33 packages are refused" refuse pkg-install $(seq -f p%g 33)
check "a swap needs two packages" refuse pkg-swap only
check "a kernel that is not linux* is refused" refuse kernel-select bash
check "headers take on or off only" refuse kernel-headers maybe
check "a repository section that is not settings'"'"' is refused" refuse repos-set core=maybe
check "the periodic ranking takes no arguments of its own" refuse repos-rank-due --all
check "the package keyring rebuild takes no arguments" refuse repos-keyring --force
check "a kind without arguments takes none" refuse pkg-sync extra
check "the boot image takes no arguments" refuse boot --now
check "a container name with a slash is refused" refuse app-build ../x
check "a container removal takes --data only" refuse app-remove alpha --force
check "a firmware archive that is not there is refused" refuse fw-local-install /nonexistent.cab
check "a relative firmware archive is refused" refuse fw-local-install files/fw.cab
check "a release from ftp is refused" refuse fw-install-release dev ftp://example.org/x.cab
check "a firmware release from a plain http URL is refused" refuse fw-install-release dev http://example.org/x.cab
check "a release with a space is refused" refuse fw-install-release dev "https://example.org/x y.cab"
check "an SPI region list with an empty region is refused" refuse spi-write internal "$rom" --regions "fd,,bios"
check "an SPI probe takes no regions" refuse spi-probe internal --regions fd
check "an SPI backup goes into a folder" refuse spi-backup internal "$rom"
check "an SPI option given twice is refused" refuse spi-verify internal "$rom" --chip A --chip B
check "an SPI option without its value is refused" refuse spi-verify internal "$rom" --chip
ln -sf "$rom" "$t/files/rom-link.bin"
check "fw-device-import refuses path traversal package" refuse fw-device-import ../x "$rom"
check "fw-device-import refuses uppercase package" refuse fw-device-import Upper "$rom"
check "fw-device-import refuses package with double dot" refuse fw-device-import a..b "$rom"
check "fw-device-import refuses missing image" refuse fw-device-import sample-pkg "$t/files/missing.bin"
check "fw-device-import refuses symlink image" refuse fw-device-import sample-pkg "$t/files/rom-link.bin"
check "fw-device-import refuses extra argument" refuse fw-device-import sample-pkg "$rom" extra
check "fw-device-check refuses bad package" refuse fw-device-check ../bad
check "fw-device-check refuses uppercase package" refuse fw-device-check BadPkg
check "fw-device-check refuses extra argument" refuse fw-device-check sample-pkg extra
check "fw-device-flash refuses missing variant" refuse fw-device-flash sample-pkg
check "fw-device-flash refuses option-like variant" refuse fw-device-flash sample-pkg --flag
check "fw-device-flash refuses slash in variant" refuse fw-device-flash sample-pkg a/b
check "fw-device-flash refuses uppercase variant" refuse fw-device-flash sample-pkg Stock
check "fw-device-flash refuses dot in variant" refuse fw-device-flash sample-pkg v1.0
check "fw-device-flash refuses bad package" refuse fw-device-flash -pkg stock
check "65 arguments are refused" refuse pkg-apply $(seq -f c%g 65)
check "a BIOS attribute that starts with - is refused" refuse bios-set -Boot 1
check "a BIOS attribute with a space is refused" refuse bios-set "Boot Order" 1
check "a BIOS value with a newline is refused" refuse bios-set Boot.Order "$(printf "a\nb")"
check "graphics MUX rejects unknown modes" refuse gpu-graphics-mux auto
check "graphics MUX rejects extra arguments" refuse gpu-graphics-mux hybrid --force
check "discrete GPU rejects a PCI path" refuse gpu-graphics-dgpu /sys/bus/pci/devices
check "NVIDIA driver rejects malformed branch" refuse gpu-driver-set 470xx-extra
check "NVIDIA driver rejects missing branch" refuse gpu-driver-set
check "NVIDIA driver rejects extra argument" refuse gpu-driver-set open --force
check "NVIDIA GSP rejects unknown mode" refuse gpu-driver-gsp maybe
check "NVIDIA GSP rejects extra argument" refuse gpu-driver-gsp off extra
check "a security switch takes on or off" refuse security-policy set login-skip maybe
check "a security lock mode takes low or high" refuse security-policy set lock-mode on
check "an unknown security key is refused" refuse security-policy set root on
check "a security request takes no extra word" refuse security-policy refresh now
check "a package install is taken" accept pkg-install foo lib32-mesa python-dlib noto-fonts-cjk
check "a swap is taken" accept pkg-swap python-dlib python-dlib-cuda
check "a kernel is taken" accept kernel-select linux-cachyos-bore
check "headers are taken" accept kernel-headers on
check "a repository section is taken" accept repos-set extra=off
check "the Arch Linux ARM sections too (locachy-repos refuses what this machine has not)" accept repos-set alarm=off
check "the periodic ranking is taken" accept repos-rank-due
check "the package keyring rebuild is taken" accept repos-keyring
check "a container removal with its data is taken" accept app-remove alpha.1 --data
check "a firmware archive with a space in its path is taken" accept fw-local-install "$t/files/my fw.cab"
check "a release by its address is taken" accept fw-install-release a45df35ac0e9 https://example.org/x.cab
check "an SPI write with every option is taken" accept spi-write ch341a_spi "$rom" --chip W25Q64.V \
    --regions fd,bios --expected-size 4096
check "an SPI backup into a folder is taken" accept spi-backup "linux_spi:dev=/dev/spidev0.0" "$t/files"
check "fw-device-import is taken" accept fw-device-import sample-pkg.1 "$rom"
check "fw-device-check is taken" accept fw-device-check sample-pkg.1
check "fw-device-flash is taken" accept fw-device-flash sample-pkg.1 variant_2-a
check "the boot image is taken" accept boot
check "a BIOS setting is taken, its value may start with -" accept bios-set Boot.Order -1
check "direct NVIDIA MUX is taken" accept gpu-graphics-mux discrete
check "discrete GPU disable is taken" accept gpu-graphics-dgpu off
check "NVIDIA open DKMS branch is taken" accept gpu-driver-set open
check "NVIDIA 580xx DKMS branch is taken" accept gpu-driver-set 580xx
check "NVIDIA numbered open DKMS branch is taken" accept gpu-driver-set 580xx-open
check "NVIDIA older numbered DKMS branch is taken" accept gpu-driver-set 470xx
check "NVIDIA unnumbered proprietary DKMS branch is taken" accept gpu-driver-set proprietary
check "NVIDIA off branch is taken" accept gpu-driver-set off
check "NVIDIA GSP auto is taken" accept gpu-driver-gsp auto
check "NVIDIA GSP off is taken" accept gpu-driver-gsp off
check "NVIDIA GSP on is taken" accept gpu-driver-gsp on
check "a security switch is taken" accept security-policy set login-skip off
check "the auto-lock security switch is taken" accept security-policy set auto-lock off
check "a security lock mode is taken" accept security-policy set lock-mode high
check "a duress removal is taken" accept security-policy remove-duress
check "a security refresh is taken" accept security-policy refresh
check "the jobs above ran" idle
check "the programs ran as their kinds say, an argument each, no shell" grep -q \
    "locachy-pkg install foo lib32-mesa python-dlib noto-fonts-cjk \[5\]" "$t/calls"
check "a swap removes, then installs" sh -c "grep -A2 \"locachy-pkg remove python-dlib \[2\]\" \"$t/calls\" | grep -q \"locachy-pkg install python-dlib-cuda \[2\]\""
check "a kernel: locachy-pkg kernel select" grep -q "locachy-pkg kernel select linux-cachyos-bore \[3\]" "$t/calls"
check "a section: locachy-repos apply --set" grep -q "locachy-repos apply --set extra=off \[3\]" "$t/calls"
check "the periodic ranking runs locachy-repos rank --due" grep -q "locachy-repos rank --due \[2\]" "$t/calls"
check "the package keyring rebuild runs locachy-repos keyring" grep -q "locachy-repos keyring \[1\]" "$t/calls"
check "a BIOS setting: locachy-firmware bios-set, two words" grep -q "locachy-firmware bios-set Boot.Order -1 \[3\]" "$t/calls"
check "NVIDIA driver set invokes locachy-nvidia set open" grep -q "locachy-nvidia set open \[2\]" "$t/calls"
check "NVIDIA driver set invokes locachy-nvidia set 580xx" grep -q "locachy-nvidia set 580xx \[2\]" "$t/calls"
check "NVIDIA driver set forwards the numbered open branch" grep -q "locachy-nvidia set 580xx-open \[2\]" "$t/calls"
check "NVIDIA driver set forwards the older numbered branch" grep -q "locachy-nvidia set 470xx \[2\]" "$t/calls"
check "NVIDIA driver set forwards the unnumbered branch" grep -q "locachy-nvidia set proprietary \[2\]" "$t/calls"
check "NVIDIA GSP invokes locachy-nvidia gsp off" grep -q "locachy-nvidia gsp off \[2\]" "$t/calls"
check "a security switch: locachy-security, its words" grep -q "locachy-security set login-skip off \[3\]" "$t/calls"
check "a named path with a space is taken whole, as one copy" grep -q "fwupd-action local-install $t/jobs/[0-9]*.input \[3\]" "$t/calls"
check "an SPI write: its options as given, its image as its copy" grep -q \
    "spi-write ch341a_spi $t/jobs/[0-9]*.input --chip W25Q64.V --regions fd,bios --expected-size 4096 \[9\]" "$t/calls"
check "fw-device-import ran locachy-firmware device-import with spooled copy" grep -q \
    "locachy-firmware device-import sample-pkg.1 $t/jobs/[0-9]*.input \[3\]" "$t/calls"
check "fw-device-check ran locachy-firmware device-check" grep -q \
    "locachy-firmware device-check sample-pkg.1 \[2\]" "$t/calls"
check "fw-device-flash ran locachy-firmware device-flash" grep -q \
    "locachy-firmware device-flash sample-pkg.1 variant_2-a \[3\]" "$t/calls"
check "the boot image: locachy-boot alone" grep -q "locachy-boot  \[0\]" "$t/calls"
input_reply=$(printf queue-input-probe | J submit-input tpm-enroll)
printf "TPM input submission: %s\n" "$input_reply"
input_id=$(id_of "$input_reply")
check "a TPM input pipe is accepted and the job completes" wait_state "$input_id" done
check "TPM input never appears in state or log" sh -c "! grep -R -q queue-input-probe \"$t/jobs\""
check "TPM mutation requires its input pipe" refuse tpm-enroll
check "TPM input does not serialize into arguments" test "$(field "$input_id" 7)" = ""
want_input=$(printf queue-input-probe | sha256sum)
check "the queued TPM worker receives the exact pipe bytes" test "$(cat "$t/input-$input_id.sha256")" = "$want_input"
check "fixed boot --luks is accepted" accept boot --luks
check "fixed boot registration is accepted" accept boot --register-only
check "fixed boot --winmaint-shrink is accepted" accept boot --winmaint-shrink
check "tb-sync takes no arguments" refuse tb-sync --extra
check "tb-sync is accepted" accept tb-sync
check "winmaint-create rejects out-of-range size" refuse winmaint-create --size-gib 20
check "winmaint-create rejects size over ceiling" refuse winmaint-create --size-gib 5000
check "winmaint-create rejects leading zero" refuse winmaint-create --size-gib 048
check "winmaint-create rejects bare --disk without size" refuse winmaint-create --disk /dev/sda
check "winmaint-create rejects --disk with path traversal" refuse winmaint-create --size-gib 64 --disk /dev/../sda
check "winmaint-create rejects --disk outside /dev" refuse winmaint-create --size-gib 64 --disk /etc/passwd
check "winmaint-create rejects --disk with option-like name" refuse winmaint-create --size-gib 64 --disk /dev/-sda
check "winmaint-create accepts valid size" accept winmaint-create --size-gib 64
check "winmaint-create accepts valid size and --disk" accept winmaint-create --size-gib 64 --disk /dev/nvme1n1
check "winmaint-reclaim rejects extra arg" refuse winmaint-reclaim --now
check "winmaint-reclaim is accepted" accept winmaint-reclaim
check "winmaint-boot-once is accepted" accept winmaint-boot-once
check "winmaint-heal-boot is accepted" accept winmaint-heal-boot
check "winmaint-boot-default refuses no mode" refuse winmaint-boot-default
check "winmaint-boot-default refuses an unknown mode" refuse winmaint-boot-default linux
check "winmaint-boot-default refuses locachy --reboot" refuse winmaint-boot-default locachy --reboot
check "winmaint-boot-default refuses other flags" refuse winmaint-boot-default windows --force
check "winmaint-boot-default accepts windows" accept winmaint-boot-default windows
check "winmaint-boot-default accepts windows --reboot" accept winmaint-boot-default windows --reboot
check "winmaint-boot-default accepts locachy" accept winmaint-boot-default locachy
check "winiso-fetch refuses another positional" refuse winiso-fetch windows
check "winiso-fetch refuses an uppercase language" refuse winiso-fetch --lang EN-us
check "winiso-fetch refuses a language without region" refuse winiso-fetch --lang en
check "winiso-fetch refuses a four-letter language" refuse winiso-fetch --lang engl-US
check "winiso-fetch refuses a long region" refuse winiso-fetch --lang en-USA
check "winiso-fetch refuses a two-digit region" refuse winiso-fetch --lang es-41
check "winiso-fetch refuses a shell-like language" refuse winiso-fetch --lang "en-US;id"
check "winiso-fetch refuses an empty language" refuse winiso-fetch --lang ""
check "winiso-fetch refuses --version" refuse winiso-fetch --version 11
check "winiso-fetch refuses a repeated language" refuse winiso-fetch --lang en-US --lang zh-CN
check "winiso-fetch refuses a trailing option" refuse winiso-fetch --lang en-US --force
check "winiso-fetch accepts no options" accept winiso-fetch
check "winiso-fetch accepts --lang en-US" accept winiso-fetch --lang en-US
check "winiso-fetch accepts --lang es-419" accept winiso-fetch --lang es-419
check "gpu-unlock-install refuses off" refuse gpu-unlock-install off
check "gpu-unlock-install refuses shell injection" refuse gpu-unlock-install "all;id"
check "gpu-unlock-install accepts all" accept gpu-unlock-install all
check "gpu-unlock-set accepts BDF and off" accept gpu-unlock-set 0000:01:00.0
check "gpu-unlock-set accepts off" accept gpu-unlock-set off
check "gpu-unlock-remove refuses extra arg" refuse gpu-unlock-remove now
check "gpu-unlock-remove is accepted" accept gpu-unlock-remove
check "gpu-power-apply refuses a mode name with a shell character" refuse gpu-power-apply "full;id"
check "gpu-power-apply refuses an uppercase mode name" refuse gpu-power-apply Full
check "gpu-power-apply refuses a mode name not starting with a letter" refuse gpu-power-apply _full
check "gpu-power-apply refuses a mode name of 33 characters" refuse gpu-power-apply abcdefghijklmnopqrstuvwxyz0123456
check "gpu-power-apply refuses two modes" refuse gpu-power-apply full eco
check "gpu-power-apply accepts no arg and valid modes" accept gpu-power-apply
check "gpu-power-apply accepts full" accept gpu-power-apply full
check "gpu-power-apply accepts any profile mode name" accept gpu-power-apply quiet_2
check "gpu-powerd refuses invalid value" refuse gpu-powerd auto
check "gpu-powerd accepts on" accept gpu-powerd on
check "the rebuild is a fixed queued kind" accept locachy-rebuild
check "the rebuild permits only its fixed flag" refuse locachy-rebuild --anything
check "the LOCachy source update is a fixed queued kind" accept locachy-source
check "the LOCachy source update takes no argument" refuse locachy-source --anything
check "TPM pending is accepted without input" accept tpm-pending
check "TPM clear is accepted without input" accept tpm-clear
check "new fixed kinds finish" idle
check "tb-sync ran network-client --sync-tb-filter" grep -q "network-client --sync-tb-filter \[1\]" "$t/calls"
check "boot --winmaint-shrink ran locachy-boot --winmaint-shrink" grep -q "locachy-boot --winmaint-shrink \[1\]" "$t/calls"
check "winmaint-create ran locachy-winmaint create --size-gib 64" grep -q "locachy-winmaint create --size-gib 64 \[3\]" "$t/calls"
check "winmaint-create --disk ran locachy-winmaint create --size-gib 64 --disk /dev/nvme1n1" grep -q "locachy-winmaint create --size-gib 64 --disk /dev/nvme1n1 \[5\]" "$t/calls"
check "winmaint-reclaim ran locachy-winmaint reclaim" grep -q "locachy-winmaint reclaim \[1\]" "$t/calls"
check "winmaint-boot-once ran locachy-winmaint boot-once" grep -q "locachy-winmaint boot-once \[1\]" "$t/calls"
check "winmaint-heal-boot ran locachy-winmaint heal-boot" grep -q "locachy-winmaint heal-boot \[1\]" "$t/calls"
check "winmaint-boot-default ran locachy-winmaint boot-default windows" grep -q "locachy-winmaint boot-default windows \[2\]" "$t/calls"
check "winmaint-boot-default ran locachy-winmaint boot-default windows --reboot" grep -q "locachy-winmaint boot-default windows --reboot \[3\]" "$t/calls"
check "winmaint-boot-default ran locachy-winmaint boot-default locachy" grep -q "locachy-winmaint boot-default locachy \[2\]" "$t/calls"
check "winiso-fetch ran locachy-winiso fetch windows" grep -q "locachy-winiso fetch windows \[2\]" "$t/calls"
check "winiso-fetch ran locachy-winiso fetch windows --lang es-419" grep -q "locachy-winiso fetch windows --lang es-419 \[4\]" "$t/calls"
check "gpu-unlock-install ran locachy-gpu-unlock install --target all" grep -q "locachy-gpu-unlock install --target all \[3\]" "$t/calls"
check "gpu-unlock-set ran locachy-gpu-unlock set 0000:01:00.0" grep -q "locachy-gpu-unlock set 0000:01:00.0 \[2\]" "$t/calls"
check "gpu-unlock-remove ran locachy-gpu-unlock remove" grep -q "locachy-gpu-unlock remove \[1\]" "$t/calls"
check "gpu-power-apply ran locachy-gpu-power apply full" grep -q "locachy-gpu-power apply full \[2\]" "$t/calls"
check "gpu-power-apply ran locachy-gpu-power apply quiet_2" grep -q "locachy-gpu-power apply quiet_2 \[2\]" "$t/calls"
check "gpu-powerd ran locachy-gpu-power nvidia-powerd on" grep -q "locachy-gpu-power nvidia-powerd on \[2\]" "$t/calls"
# Storage volume kinds: strict argument validation and exact argv dispatch.
check "storage-mount refuses uppercase name" refuse storage-mount Data
check "storage-mount refuses path traversal" refuse storage-mount ../data
check "storage-mount refuses option-like name" refuse storage-mount -data
check "storage-mount refuses shell metacharacters" refuse storage-mount "data;id"
check "storage-mount refuses overlong name" refuse storage-mount a23456789012345678901234567890123
check "storage-mount refuses extra argument" refuse storage-mount data extra
check "storage-umount refuses missing name" refuse storage-umount
check "storage-set-role refuses unknown role" refuse storage-set-role data root
check "storage-set-auto refuses invalid toggle" refuse storage-set-auto data yes
check "storage-set-compute refuses invalid name" refuse storage-set-compute /dev/sda
check "storage-set-compute refuses --force" refuse storage-set-compute none --force
check "storage-set-compute refuses --stop-envs" refuse storage-set-compute data --stop-envs
check "storage-set-compute refuses extra arguments" refuse storage-set-compute data extra
check "storage-remove refuses invalid name" refuse storage-remove .hidden
check "storage-attach refuses device outside /dev" refuse storage-attach --name data --dev /etc/passwd --role shared
check "storage-attach refuses device subdirectory" refuse storage-attach --name data --dev /dev/disk/by-id/x --role shared
check "storage-attach refuses device traversal" refuse storage-attach --name data --dev /dev/../sda --role shared
check "storage-attach refuses wrong flag order" refuse storage-attach --dev /dev/nvme1n1p1 --name data --role shared
check "storage-format refuses unknown fs" refuse storage-format --name data --dev /dev/nvme1n1 --fs xfs --role data --encrypt none
check "storage-format refuses unknown encrypt" refuse storage-format --name data --dev /dev/nvme1n1 --fs ext4 --role data --encrypt aes
check "storage-array refuses single device" refuse storage-array --name pool --devs /dev/nvme1n1 --raid raid1 --role shared --encrypt none
check "storage-array refuses trailing comma" refuse storage-array --name pool --devs /dev/nvme1n1,/dev/nvme2n1, --raid raid1 --role shared --encrypt none
check "storage-array refuses unknown raid" refuse storage-array --name pool --devs /dev/nvme1n1,/dev/nvme2n1 --raid raid5 --role shared --encrypt none
check "storage-array refuses bad device in list" refuse storage-array --name pool --devs /dev/nvme1n1,/tmp/x --raid raid1 --role shared --encrypt none
check "storage-mount accepts valid name" accept storage-mount data_1.0-a
check "storage-umount accepts valid name" accept storage-umount data_1.0-a
check "storage-set-role accepts valid args" accept storage-set-role data compute
check "storage-set-auto accepts valid args" accept storage-set-auto data off
check "storage-set-compute accepts volume name" accept storage-set-compute data
check "storage-set-compute accepts none" accept storage-set-compute none
check "storage-remove accepts valid name" accept storage-remove data
check "storage-attach accepts valid args" accept storage-attach --name bulk --dev /dev/nvme1n1p1 --role shared
check "storage-format accepts valid args" accept storage-format --name scratch --dev /dev/nvme2n1 --fs btrfs --role compute --encrypt luks
check "storage-array accepts valid args" accept storage-array --name pool0 --devs /dev/nvme1n1,/dev/nvme2n1 --raid raid1 --role shared --encrypt none
check "storage kinds finish" idle
check "storage-mount ran locachy-storage mount" grep -q "locachy-storage mount data_1.0-a \[2\]" "$t/calls"
check "storage-umount ran locachy-storage umount" grep -q "locachy-storage umount data_1.0-a \[2\]" "$t/calls"
check "storage-set-role ran locachy-storage set-role" grep -q "locachy-storage set-role data compute \[3\]" "$t/calls"
check "storage-set-auto ran locachy-storage set-auto" grep -q "locachy-storage set-auto data off \[3\]" "$t/calls"
check "storage-set-compute ran locachy-storage set-compute-storage data" grep -q "locachy-storage set-compute-storage data \[2\]" "$t/calls"
check "storage-set-compute ran locachy-storage set-compute-storage none" grep -q "locachy-storage set-compute-storage none \[2\]" "$t/calls"
check "storage-remove ran locachy-storage remove" grep -q "locachy-storage remove data \[2\]" "$t/calls"
check "storage-attach ran locachy-storage create --mode attach" grep -q "locachy-storage create --mode attach --name bulk --dev /dev/nvme1n1p1 --role shared \[9\]" "$t/calls"
check "storage-format ran locachy-storage create --mode format" grep -q "locachy-storage create --mode format --name scratch --dev /dev/nvme2n1 --fs btrfs --role compute --encrypt luks \[13\]" "$t/calls"
check "storage-array ran locachy-storage create --mode array" grep -q "locachy-storage create --mode array --name pool0 --devs /dev/nvme1n1,/dev/nvme2n1 --raid raid1 --role shared --encrypt none \[13\]" "$t/calls"
# Adaptive charging model kinds: no arguments, outside pkg.lock.
check "battery-model-fetch refuses unexpected arguments" refuse battery-model-fetch extra
check "battery-model-fetch refuses options" refuse battery-model-fetch --force
check "battery-model-remove refuses unexpected arguments" refuse battery-model-remove extra
bmf=$(id_of "$(J submit battery-model-fetch)")
check "battery-model-fetch is accepted" test -n "$bmf"
check "battery-model-fetch finishes" wait_state "$bmf" done
bmr=$(id_of "$(J submit battery-model-remove)")
check "battery-model-remove is accepted" test -n "$bmr"
check "battery-model-remove finishes" wait_state "$bmr" done
check "battery-model-fetch ran locachy-battery-model fetch" grep -q "locachy-battery-model fetch \[1\]" "$t/calls"
check "battery-model-remove ran locachy-battery-model remove" grep -q "locachy-battery-model remove \[1\]" "$t/calls"
check "battery-model jobs do not hold the package domain" sh -c "[ -f \"$t/domains\" ] && ! grep -qx \"$bmf\" \"$t/domains\" && ! grep -qx \"$bmr\" \"$t/domains\""
# The service keeps its own files to root (umask 077); the files a step
# writes (mirror lists, pacman.conf, rc.conf) are read by others too.
check "every step runs with umask 022, not the umask of the service" \
    sh -c "[ -s \"$t/umasks\" ] && ! grep -qv \" 0022\$\" \"$t/umasks\""
check "a malformed request (a trailing NUL) is refused" sh -c "\"$run/test-jobs\" raw submit pkg-sync \"\" | grep -q \"malformed\""
check "an unknown request is refused" sh -c "\"$run/test-jobs\" raw frobnicate | grep -q \"unknown request\""
check "an unknown job is refused" sh -c "\"$run/test-jobs\" cancel 99999 | grep -q \"no such job\""

# The package domain: a package job waits while another holder has
# JOBS_PKG_LOCK, starts nothing, and its step then inherits the domain.
exec 9>"$t/pkg.lock"
flock -x 9
d=$(id_of "$(J submit pkg-sync)")
sleep 0.5
check "a package job waits for the package domain, starting nothing" test "$(grep -c "^start $d " "$t/calls")" = 0
exec 9>&-
check "then it runs" wait_state "$d" done
check "its step inherited the domain lock" grep -qx "$d" "$t/domains"
fwid=$(grep -m1 " locachy-firmware bios-set " "$t/calls" | cut -d" " -f2)
check "a firmware step does not hold the package domain" sh -c "[ -n \"$fwid\" ] && ! grep -qx \"$fwid\" \"$t/domains\""
check "the step gets no lock path from the environment" grep -qx "$d " "$t/lockenv"
# The boot image kinds hold the domain too: a security job, whoever asked,
# waits for it, and settings follows that job by its kind.
exec 9>"$t/pkg.lock"
flock -x 9
sp=$(id_of "$(J --comm locachy-securi submit security-policy refresh)")
tp=$(id_of "$(J submit tpm-pending)")
sleep 0.5
check "a security-policy job waits for the package domain" test "$(grep -c "^start $sp " "$t/calls")" = 0
check "settings follows a security job by its kind, whoever asked" \
    sh -c "\"$run/test-jobs\" --comm settings mine | grep -q \"^$sp:security-policy:running:locachy-securi\$\""
check "firmware does not follow it" sh -c "! \"$run/test-jobs\" --comm firmware mine | grep -q \"^$sp:\""
exec 9>&-
check "then the security job runs" wait_state "$sp" done
check "then the TPM job runs" wait_state "$tp" done
sb=$(id_of "$(J submit secure-boot)")
check "a Secure Boot job runs" wait_state "$sb" done
check "security, TPM and Secure Boot steps inherited the domain" \
    sh -c "grep -qx $sp \"$t/domains\" && grep -qx $tp \"$t/domains\" && grep -qx $sb \"$t/domains\""

# One at a time, in order.
a_reply=$(J submit pkg-install slow)
a=$(id_of "$a_reply")
b_reply=$(J submit pkg-remove fail)
b=$(id_of "$b_reply")
c_reply=$(J submit repos-rank)
c=$(id_of "$c_reply")
check "submit replies report immediate dispatch and queue position" \
    test "$a_reply / $b_reply / $c_reply" = "ok $a 0 / ok $b 1 / ok $c 2"
check "the first runs at once, the others wait in order" \
    test "$(field "$a" 3) $(field "$a" 5) $(field "$b" 3) $(field "$b" 5) $(field "$c" 5)" = "running 0 queued 1 2"
repeat=$(id_of "$(J submit pkg-remove fail)")
check "the same queued request registers a separate event" test "$repeat" != "$b"
touch "$t/release-$a"
check "the queue runs out" wait_state "$c" done
check "each ended as its program did" test "$(field "$a" 3)/$(field "$a" 4) $(field "$b" 3)/$(field "$b" 4)" = "done/0 failed/5"
check "never two at a time" test "$(lines OVERLAP)" = 0
check "in the order asked" sh -c "grep -E \"^(start|end) ($a|$b|$c) \" \"$t/calls\" | cut -d\" \" -f1,2 | tr \"\n\" \" \" | grep -qx \"start $a end $a start $b end $b start $c end $c \""
check "a row says who asked" test "$(field "$a" 6)" = test-jobs
check "a row has the last line of the output" test "$(field "$a" 8)" = "locachy-pkg: last line of job $a"

# Cross-program visibility (jobs_mine): settings, settings-window, packages and firmware.
# On an empty queue: the repeat above is its last job and may still run once c is done.
wait_state "$repeat" failed
m1=$(id_of "$(J --comm settings submit pkg-install slow)")
m2=$(id_of "$(J --comm firmware submit fw-refresh)")
check "packages sees a running package job from settings, not a queued fw job" \
    sh -c "\"$run/test-jobs\" --comm packages mine | grep -q \"^$m1:pkg-install:running:settings\$\" && ! \"$run/test-jobs\" --comm packages mine | grep -q \"^$m2:\""
check "settings-window sees jobs from settings and packages" \
    sh -c "\"$run/test-jobs\" --comm settings-window mine | grep -q \"^$m1:pkg-install:running:settings\$\""
check "firmware sees both the active package job and its own queued fw job" \
    sh -c "\"$run/test-jobs\" --comm firmware mine | grep -q \"^$m1:\" && \"$run/test-jobs\" --comm firmware mine | grep -q \"^$m2:fw-refresh:queued:firmware\$\""
touch "$t/release-$m1"
check "cross-program test jobs finish" wait_state "$m2" done
check "once ended, a job from settings is not in packages mine, still in settings-window" \
    sh -c "! \"$run/test-jobs\" --comm packages mine | grep -q \"^$m1:\" && \"$run/test-jobs\" --comm settings-window mine | grep -q \"^$m1:pkg-install:done:settings\$\""

# A build stopped for source signing keys: not a failure.
k1=$(id_of "$(J submit pkg-apply host keys)")
check "an apply that stopped for keys (untrusted-keys, status 1): waiting for keys" wait_state "$k1" keys
rm -f "$t/untrusted-keys"
k2=$(id_of "$(J submit app-build keys3)")
check "a build that exits 3: waiting for keys" wait_state "$k2" keys
k3=$(id_of "$(J submit fw-verify keys3)")
check "status 3 of a program that builds nothing: failed" wait_state "$k3" failed
echo "old KEY" >"$t/untrusted-keys"; touch -d "2000-01-01" "$t/untrusted-keys"
k4=$(id_of "$(J submit pkg-install fail)")
check "keys listed before the job: failed" wait_state "$k4" failed
rm -f "$t/untrusted-keys"
c1=$(id_of "$(J submit app-build choices4)")
check "a build that exits 4: waiting for choices" wait_state "$c1" choices
c2=$(id_of "$(J submit fw-verify choices4)")
check "status 4 of a program that builds nothing: failed" wait_state "$c2" failed
check "choices state flags and label match base/jobs.c" "$run/test-jobs" state-check
check "waiting for keys or choices is an end: the queue went on" idle

# The log and the state.
check "the state file is root'"'"'s alone" test "$(stat -c %a "$t/jobs/$a.state")" = 600
check "the log is root'"'"'s alone" test "$(stat -c %a "$t/jobs/$a.log")" = 600
check "the state file says how it ended" grep -qx "state=failed" "$t/jobs/$b.state"
check "log ID: its output" sh -c "\"$run/test-jobs\" log $a | grep -q \"working on install slow\""

# A job outlives the program that asked.
"$run/test-jobs" hold pkg-install slow >"$t/hold.out" &
holder=$!
for _ in $(seq 100); do [ -s "$t/hold.out" ] && break; sleep 0.05; done
h=$(id_of "$(cat "$t/hold.out")")
kill -KILL "$holder"; wait "$holder" 2>/dev/null
check "the program that asked has gone; its job runs" test "$(field "$h" 3)" = running
touch "$t/release-$h"
check "and ends as it would have" wait_state "$h" done

# Cancelling.
x=$(id_of "$(J submit pkg-install slow)")
y=$(id_of "$(J submit pkg-sync)")
check "a queued job: removed" test "$(J cancel "$y")" = "ok removed"
check "removed, it is cancelled" test "$(field "$y" 3)" = cancelled
check "a running job: not without confirm" sh -c "\"$run/test-jobs\" cancel $x | grep -q \"^confirm .*half-changed\""
check "not confirmed, it runs on" test "$(field "$x" 3)" = running
touch "$t/release-$x"
check "it ends as it would have" wait_state "$x" done
check "the removed job never ran" test "$(grep -c "^start $y " "$t/calls")" = 0
check "an ended job: nothing to cancel" test "$(J cancel "$x")" = "ok ended"
z=$(id_of "$(J submit pkg-install child)")
for _ in $(seq 100); do grep -q "^start $z " "$t/calls" && [ "$(wc -l <"$t/cgroup/job-$z/cgroup.procs")" -ge 2 ] && break; sleep 0.05; done
check "confirmed: stopping" test "$(J cancel "$z" confirm)" = "ok stopping"
check "what the step ran stopped on SIGINT; the job is cancelled" wait_state "$z" cancelled
check "SIGINT went to what the step runs, not to the step" test "$(lines "TOOL-SIGINT $z")" = 0
check "the step saw it end" sh -c "\"$run/test-jobs\" log $z | grep -q \"child ended with 130\""
d=$(id_of "$(J submit pkg-install deaf)")
started "$d"
J cancel "$d" confirm >/dev/null
check "a job deaf to SIGINT is killed after the grace" wait_state "$d" cancelled
check "killed: status 137" test "$(field "$d" 4)" = 137
rm -f "$t/running" # it was killed before it could say it ended

# Peers.
quiet() { "$@" >/dev/null 2>&1; }
not() { ! "$@"; }
check "a container'"'"'s process is refused" not quiet J --cgroup 0::/app_firefox list
check "a container'"'"'s process cannot submit" not quiet J --cgroup 0::/app_firefox submit pkg-sync
check "a process in a container subgroup is also refused" not quiet J --cgroup 0::/app_firefox/child list
check "a native window (root, app_window-*) is a peer" quiet J --cgroup 0::/app_window-settings-1 list
check "a direct program (pN) is a peer" quiet J --cgroup 0::/p7 list
check "a peer whose cgroup cannot be told is refused" not quiet J --cgroup "" list
check "a v2 entry after a non-v2 first cgroup line is refused" \
    not quiet J --cgroup "$(printf "1:name=systemd:/\n0::/p7")" list
check "the user (uid 1000) cannot reach the socket" sh -c "\"$run/test-jobs\" --uid 1000 list | grep -q \"Permission denied\""
check "the refusals are in the service'"'"'s log" test "$(grep -c "refused" "$t/service.log")" -ge 2
check "the refusal says which container subgroup was denied" grep -q "(test-jobs) refused: 0::/app_firefox/child" "$t/service.log"

# The service ended (SIGTERM, as process 1 ends a service) and started again.
r=$(id_of "$(J submit pkg-install slow)")
q=$(id_of "$(J submit pkg-sync)")
lost_reply=$(printf queue-restart-probe | J submit-input tpm-enroll)
lost=$(id_of "$lost_reply")
check "an input job waits behind the active operation" test "$(field "$lost" 3)" = queued
started "$r"
kill -TERM "$svc"; wait "$svc"; st=$?
check "SIGTERM ends the service cleanly" test "$st" = 0
check "its running job goes on" test "$(cat "$t/running" 2>/dev/null)" = "$r"
check "the state files keep the queue" sh -c "grep -qx state=running \"$t/jobs/$r.state\" && grep -qx state=queued \"$t/jobs/$q.state\""
check "without the service a client says so" sh -c "\"$run/test-jobs\" list | grep -q \"does not run\""
echo "populated 1" >"$t/cgroup/job-$r/cgroup.events" # what the kernel says while it runs
check "without the service, the running job is still seen (its cgroup)" test "$(J pending)" = "1 $r"
echo "populated 0" >"$t/cgroup/job-$r/cgroup.events"
check "started again" start_service
check "a queued input job is failed after service restart" test "$(field "$lost" 3)" = failed
check "lost input has a visible failure status" test "$(field "$lost" 4)" = 125
check "the lost input job never executed" test "$(grep -c "^start $lost " "$t/calls")" = 0
check "it finds the running job and the queue" test "$(field "$r" 3) $(field "$q" 3) $(field "$q" 5)" = "running queued 1"
touch "$t/release-$r"
check "the job it found ends as it would have" wait_state "$r" done
check "then the queue goes on" wait_state "$q" done
check "still never two at a time" test "$(lines OVERLAP)" = 0
s=$(id_of "$(J submit pkg-install slow)")
started "$s"
kill -KILL "$svc"; wait "$svc" 2>/dev/null
check "killed, the service leaves its job running" test "$(cat "$t/running" 2>/dev/null)" = "$s"
touch "$t/release-$s"
for _ in $(seq 200); do [ -e "$t/running" ] || break; sleep 0.05; done
check "started again after its job ended" start_service
check "the job that ended meanwhile is done" wait_state "$s" done
u=$(id_of "$(J submit pkg-install fail)")
check "and the queue runs again" wait_state "$u" failed
# Deliver SIGTERM and SIGCHLD in the same signal drain: the completion is
# recorded, but the queue must not advance until the service starts again.
term_job=$(id_of "$(J submit pkg-install slow)")
term_next=$(id_of "$(J submit pkg-sync)")
started "$term_job"
runner=$(grep "^runner=" "$t/jobs/$term_job.state" | cut -d= -f2)
kill -STOP "$svc"
touch "$t/release-$term_job"
runner_stat=
for _ in $(seq 100); do
    IFS= read -r runner_stat <"/proc/$runner/stat" || break
    [[ $runner_stat == *") Z "* ]] && break
    sleep 0.05
done
runner_status=${runner_stat#*) }
check "SIGCHLD is pending before SIGTERM" test "${runner_status%% *}" = Z
kill -TERM "$svc"; kill -CONT "$svc"; wait "$svc"; st=$?
check "the service ends cleanly with SIGTERM and SIGCHLD pending" test "$st" = 0
check "the exiting service saved the completion without dispatching" \
    sh -c "grep -qx state=done \"$t/jobs/$term_job.state\" && grep -qx state=queued \"$t/jobs/$term_next.state\""
check "the next job did not start before restart" test "$(lines "^start $term_next ")" = 0
check "the service restarts and dispatches the pending job" start_service
check "the pending job runs only after restart" wait_state "$term_next" done

# Images: copied at acceptance. The tool runs on the copy and the digest is the
# one accepted; a copy changed afterwards does not run; a cancelled copy leaves
# nothing; a link, or a file over 64 MiB, is refused.
img=$t/files/fw.cab
printf "firmware image A" >"$img"
sum_a=$(sha256sum "$img" | cut -d" " -f1) # not "want": wait_state uses that name
ia=$(id_of "$(J submit fw-local-install "$img")")
check "an image job is taken" test -n "$ia"
check "it runs, and the tool runs its copy, not the named file" wait_state "$ia" done
check "the tool got the copy with the digest accepted" grep -q "^$ia $sum_a $t/jobs/$ia.input\$" "$t/images"
check "the job keeps the digest of its copy" grep -qx "image_sha256=$sum_a" "$t/jobs/$ia.state"
check "the copy goes when the job ends" test ! -e "$t/jobs/$ia.input"
s3=$(id_of "$(J submit pkg-install slow)")
started "$s3"
img2=$t/files/fw2.cab
printf "firmware image B" >"$img2"
want2=$(sha256sum "$img2" | cut -d" " -f1)
q3=$(id_of "$(J submit fw-local-install "$img2")")
printf "replaced after acceptance" >"$img2"
touch "$t/release-$s3"
check "a named file changed after acceptance: the accepted copy runs" wait_state "$q3" done
check "the digest that ran is the accepted one" grep -q "^$q3 $want2 " "$t/images"
big=$t/files/big.cab
truncate -s 67108865 "$big"
check "an image over 64 MiB is refused" refuse fw-local-install "$big"
ln -sf "$img" "$t/files/link.cab"
check "an image given as a link is refused" refuse fw-local-install "$t/files/link.cab"
s4=$(id_of "$(J submit pkg-install slow)")
started "$s4"
img4=$t/files/fw4.cab
printf "firmware image C" >"$img4"
q4=$(id_of "$(J submit fw-local-install "$img4")")
printf "x" >>"$t/jobs/$q4.input"
touch "$t/release-$s4"
check "a copy changed after acceptance does not run" wait_state "$q4" failed
check "its tool never started" test "$(grep -c "^start $q4 " "$t/calls")" = 0
s5=$(id_of "$(J submit pkg-install slow)")
started "$s5"
img5=$t/files/fw5.cab
printf "firmware image D" >"$img5"
q5=$(id_of "$(J submit fw-local-install "$img5")")
check "a queued image job holds its copy" test -e "$t/jobs/$q5.input"
check "cancelling it removes the copy" sh -c "\"$run/test-jobs\" cancel $q5 | grep -q \"^ok removed\" && test ! -e \"$t/jobs/$q5.input\""
touch "$t/release-$s5"
check "the queue goes on after the cancelled image job" wait_state "$s5" done
dfw_img=$t/files/dev-fw.bin
printf "device firmware stock image" >"$dfw_img"
dfw_sum=$(sha256sum "$dfw_img" | cut -d" " -f1)
dfw_id=$(id_of "$(J submit fw-device-import sample-pkg "$dfw_img")")
check "fw-device-import spools its image copy" test -n "$dfw_id"
check "fw-device-import runs to completion" wait_state "$dfw_id" done
check "fw-device-import passes the spooled copy with matching digest" grep -q "^$dfw_id $dfw_sum $t/jobs/$dfw_id.input\$" "$t/images"
check "fw-device-import records image_sha256 in job state" grep -qx "image_sha256=$dfw_sum" "$t/jobs/$dfw_id.state"
check "fw-device-import cleans up its spooled copy on completion" test ! -e "$t/jobs/$dfw_id.input"
check "fw-device-import does not hold the package domain" sh -c "! grep -qx \"$dfw_id\" \"$t/domains\""

# App builds: the kind is the app own host setting, checked at acceptance.
check "a host app build is refused as an ordinary one" refuse app-build alpha
check "an ordinary app build is refused as a host one" refuse app-host-build beta
check "a build of an app that is not there is refused" refuse app-host-build nosuch
check "unquoted host value also selects the host kind" refuse app-build unquoted
check "trailing junk does not declare a host app" refuse app-host-build junk
check "a binary configuration is not accepted as an ordinary app" refuse app-build invalid
check "an invalid UTF-8 snapshot is not accepted as an ordinary app" refuse app-build invalid-utf8
hb=$(id_of "$(J submit app-host-build alpha)")
check "a host app build is taken as the host kind" test -n "$hb"
check "it runs" wait_state "$hb" done
check "its step got the package domain descriptor" grep -qx "$hb" "$t/domains"
check "the one it holds: inherited, not reopened" grep -qx "$hb held refused" "$t/lockuse"
check "locachy-pkg holds the inherited domain in a host build" grep -qx "$hb held" "$t/pkguse"
ob=$(id_of "$(J submit app-build beta)")
check "an ordinary app build is taken" test -n "$ob"
check "it runs without the package domain" wait_state "$ob" done
check "its step has no package domain descriptor" sh -c "! grep -qx \"$ob\" \"$t/domains\""
check "locachy-pkg is refused the domain in an ordinary build" grep -qx "$ob refused" "$t/pkguse"
s6=$(id_of "$(J submit pkg-install slow)")
started "$s6"
hb2=$(id_of "$(J submit app-host-build alpha)")
sleep 0.5
check "a host build waits while a package job holds the domain" test "$(grep -c "^start $hb2 " "$t/calls")" = 0
touch "$t/release-$s6"
check "then the host build runs" wait_state "$hb2" done
exec 9>"$t/pkg.lock"
flock -x 9
ob2=$(id_of "$(J submit app-build beta)")
check "an ordinary build runs while the domain is held outside the queue" wait_state "$ob2" done
hb3=$(id_of "$(J submit app-host-build alpha)")
sleep 0.5
check "a host build waits for the domain held outside the queue" test "$(grep -c "^start $hb3 " "$t/calls")" = 0
exec 9>&-
check "then the host build runs once the domain is free" wait_state "$hb3" done

# A drain (process 1 shutdown): acknowledged once nothing is accepted or
# running, and no new job is taken while it waits.
s2=$(id_of "$(J submit pkg-install slow)")
started "$s2"
q2=$(id_of "$(J submit repos-rank)")
"$run/test-jobs" raw drain 10 >"$t/drain.out" 2>&1 &
dp=$!
sleep 0.5
check "a drain is not acknowledged while a job runs" test ! -s "$t/drain.out"
check "a drain takes no new job" refuse pkg-sync
check "a queued job can still be cancelled while it drains" \
    sh -c "\"$run/test-jobs\" cancel $q2 | grep -q \"^ok removed\""
touch "$t/release-$s2"
wait "$dp"
check "the drain is acknowledged with its epoch" sh -c "grep -qx drained \"$t/drain.out\" && grep -qx 10 \"$t/drain.out\""
check "the cancelled queued job never started" test "$(grep -c "^start $q2 " "$t/calls")" = 0
# The drain holds while the service ends and starts again. A service started again
# has no drain (its drain file removed); a drain it takes is acknowledged only
# when every job it accepted has ended, a queued one included: it runs first.
kill -TERM "$svc"; wait "$svc"; rm -f "$t/jobs/drain"
check "the service starts again with no drain held" start_service
r1=$(id_of "$(J submit pkg-install slow)")
started "$r1"
r2=$(id_of "$(J submit pkg-install slow)")
check "a job submitted behind the running one is queued" test "$(field "$r2" 3)" = queued
"$run/test-jobs" raw drain 20 >"$t/drain2.out" 2>&1 &
dp2=$!
sleep 0.3
check "a drain takes no new job while accepted ones run" refuse pkg-sync
touch "$t/release-$r1"
check "the queued job runs before the drain is acknowledged" started "$r2"
sleep 0.3
check "the drain is not acknowledged while that queued job runs" test ! -s "$t/drain2.out"
touch "$t/release-$r2"
wait "$dp2"
check "the drain is acknowledged once it ended, with its epoch" \
    sh -c "grep -qx drained \"$t/drain2.out\" && grep -qx 20 \"$t/drain2.out\""
check "the job it waited for is done" wait_state "$r2" done
n0=$(grep -c "^start" "$t/calls")
check "after the acknowledgement a new job is refused" refuse pkg-sync
sleep 0.3
check "after the acknowledgement no job starts" test "$(grep -c "^start" "$t/calls")" = "$n0"
# A drain outlives its service: the service is killed midway and started again.
# The job it had goes on, the queued one runs once that has ended, the drain is
# not acknowledged before then, an older epoch is refused and new jobs too.
kill -TERM "$svc"; wait "$svc"; rm -f "$t/jobs/drain"
check "the service starts again for a drain that outlives it" start_service
d1=$(id_of "$(J submit pkg-install slow)")
started "$d1"
d2=$(id_of "$(J submit pkg-install slow)")
"$run/test-jobs" raw drain 30 >"$t/drain3.out" 2>&1 &
dp3=$!
sleep 0.3
kill -KILL "$svc"; wait "$svc" 2>/dev/null
wait "$dp3" 2>/dev/null
rm -f "$t/jobs/control" # a killed service leaves its socket: the next one binds it again
check "a service killed mid-drain never acknowledged it" sh -c "! grep -qx drained \"$t/drain3.out\""
check "the service starts again" start_service
check "a drain with an older epoch is refused" sh -c "\"$run/test-jobs\" raw drain 5 | grep -q \"drain refused\""
check "a new job is refused while the drain holds" refuse pkg-sync
check "the job it had goes on, found by its lock" test "$(field "$d1" 3)" = running
"$run/test-jobs" raw drain 30 >"$t/drain4.out" 2>&1 &
dp4=$!
touch "$t/release-$d1"
check "the queued job it had runs next" started "$d2"
sleep 0.3
check "the drain is not acknowledged while that job runs" test ! -s "$t/drain4.out"
touch "$t/release-$d2"
wait "$dp4"
check "the drain is acknowledged once every accepted job ended" grep -qx drained "$t/drain4.out"
kill -TERM "$svc"; wait "$svc"
sed "s/^/service: /" "$t/service.log"
sed "s/^/calls: /" "$t/calls"
echo "$pass passed, $fail failed"
[ "$fail" = 0 ] && echo "ALL PASSED"
'

status=0
for server in locachy-jobs locachy-jobs-san; do
    job_rc=0
    timeout 300 unshare --map-auto --map-root-user --mount bash -c "$inner" sh "$src" "$run" "$t" \
        "$out/$server" "$out/test-jobs" >"$out/$server.log" 2>&1 || job_rc=$?
    if [ "$job_rc" -eq 0 ] && grep -qx 'ALL PASSED' "$out/$server.log" && ! grep -qE 'Sanitizer|runtime error' "$out/$server.log"; then
        grep '^PASS' "$out/$server.log" | sed "s/^PASS/PASS ($server)/"
    else
        grep '^FAIL' "$out/$server.log" | sed "s/^FAIL/FAIL ($server)/" || true
        echo "FAIL locachy-jobs ($server, status $job_rc): $out/$server.log"
        status=1
    fi
done
exit "$status"
