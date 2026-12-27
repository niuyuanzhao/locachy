#!/bin/bash
# test-builder.sh: the build root (locachy-build), as root on a built system
# with the network (a few minutes: it builds mihomo, written in Go, and
# pipes.sh). What a build sees:
#   - it runs as locachy-builder, its HOME its home
#   - nothing of the host's own state: /home, /root, /var/lib/locachy but its
#     home and the hand-over; root's cache read-only; /run, /tmp its own; of
#     /dev, no disks, no screen, no input
# What a build leaves:
#   - Go's caches in the build user's home, nothing set for them
#   - nothing new on the host's root outside /var, /home, /tmp (not in /,
#     /root, /etc, /usr, /opt); the host's packages unchanged
#   - root's cache root's, which the build user cannot write; no root of the
#     run left; no package twice in a build root's database
set -u
here=$(dirname "$(readlink -f "$0")")/..
b=/usr/local/bin/locachy-build
user=locachy-builder
home=/var/lib/locachy/builder/home
cache=/var/cache/locachy-pkgs
log=/var/tmp/test-builder
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
v() { sed -n "s/^$1=//p" $log.seen; }

$b --run sh -c 'echo user=$(id -un); echo home=$HOME; echo homes=$(ls -A /home | wc -l)
    echo root=$(ls -A /root 2>/dev/null | wc -l); echo state=$(cd /var/lib/locachy && find . -maxdepth 2 | sort | tr "\n" " ")
    touch /var/cache/locachy-pkgs/x 2>/dev/null && echo cache=written || echo cache=read-only
    echo run=$(ls -A /run | tr "\n" " "); echo tmp=$(ls -A /tmp | wc -l); echo dev=$(ls /dev | tr "\n" " ")
    echo conf=$(ls -A /etc/makepkg.conf.d 2>/dev/null | tr "\n" " "); f=/etc/makepkg.conf.d/99-locachy-cpu.conf
    [ ! -e $f ] || echo cpuconf="$(stat -c %a $f) $(sha256sum <$f | cut -d " " -f 1) $(head -n 1 $f)"' >$log.seen 2>&1
seen_status=$?
check "build root --run probe exited 0 (status $seen_status)" "[ $seen_status = 0 ]"
check "it runs as $user ($(v user)), HOME its home ($(v home))" "[ \"$(v user)\" = $user ] && [ \"$(v home)\" = $home ]"
check "/home and /root show nothing ($(v homes), $(v root))" "[ \"$(v homes)\" = 0 ] && [ \"$(v root)\" = 0 ]"
check "/var/lib/locachy: its home and the hand-over only ($(v state))" \
    "[ \"$(v state)\" = '. ./builder ./builder/home ./builder/out' ]"
check "root's cache read-only to it" "[ \"$(v cache)\" = read-only ] && [ ! -e $cache/x ]"
check "/run and /tmp its own (run: $(v run))" "[ $seen_status = 0 ] && ! v run | grep -q -e locachy -e user -e dbus && [ \"$(v tmp)\" = 0 ]"
check "/dev: no disks, screen or input" "[ $seen_status = 0 ] && [ -n \"$(v dev)\" ] && ! v dev | grep -q -w -e sda -e dri -e input -e kmsg -e fb0"
# make-root.sh writes one makepkg drop-in of ours, 99-locachy-cpu.conf: the CPU
# choice and Go's level, nothing for Go's caches. It must be what make-root.sh's
# own lines (the level's facts, then the writer) make for the CPU and level its
# first line names, byte for byte and 0644; any other makepkg file of ours (a
# writer's leftover too) fails, and so does a level link/locachy_sys.py lacks.
cpu_conf_ok() {
    local seen mode sum head cpu level facts block want made status
    local re='^# LOCachy local builds target ([a-z0-9][a-z0-9._+-]*) \(CPU level ([a-z0-9-]+)\)\.$'
    v conf | tr ' ' '\n' | grep locachy | grep -qvxF 99-locachy-cpu.conf && return 1
    v conf | tr ' ' '\n' | grep -qxF 99-locachy-cpu.conf || return 0
    seen=$(v cpuconf)
    mode=${seen%% *} sum=${seen#* } head=${seen#* * }
    sum=${sum%% *}
    [[ $head =~ $re ]] || return 1
    cpu=${BASH_REMATCH[1]} level=${BASH_REMATCH[2]}
    facts=$(sed -n '/^arch_fact() /p; /^for fact in default_level /,/^case \$cpu in .*rust_cpu=/p' "$here/make-root.sh")
    block=$(sed -n '/^tune=$/,/^) || die "could not write \$makepkg_conf"$/p' "$here/make-root.sh")
    [ -n "$facts" ] && [ -n "$block" ] || return 1
    want=$(mktemp -d $log.cpu.XXXXXX) || return 1
    bash -c 'set -eu; die() { echo "$*" >&2; exit 1; }; root=$1 cpu=$2 level=$3 here=$4; eval "$5"; eval "$6"' \
        bash "$want" "$cpu" "$level" "$here" "$facts" "$block" >/dev/null 2>&1
    made=$want/etc/makepkg.conf.d/99-locachy-cpu.conf
    [ -f "$made" ] && [ "$mode $sum" = "$(stat -c %a "$made") $(sha256sum <"$made" | cut -d ' ' -f 1)" ]
    status=$?
    rm -rf "$want"
    return $status
}
check "makepkg settings of ours: make-root.sh's CPU drop-in only, as it writes it; none for Go's caches (there: $(v conf))" \
    "[ $seen_status = 0 ] && cpu_conf_ok"

marker=$log.marker
touch $marker
sleep 1
packages=$(pacman -Q | sha256sum)
$b -r mihomo >$log.mihomo 2>&1
status=$?
check "mihomo (Go) built" "[ $status = 0 ] && ls $cache/mihomo-[0-9]*.pkg.tar.zst >/dev/null 2>&1"
check "Go's cache in the build user's home, the build user's" \
    "[ -d $home/.cache/go-build ] && [ \"$(stat -c %U $home/.cache/go-build 2>/dev/null)\" = $user ]"
$b pipes.sh >$log.pipes 2>&1
pipes_status=$?
check "pipes.sh built after it" "[ $pipes_status = 0 ] && ls $cache/pipes.sh-[0-9]*.pkg.tar.zst >/dev/null 2>&1"
check "no package twice in a build root's database" "[ $status = 0 ] && [ $pipes_status = 0 ] && ! grep -q 'duplicated database entry' $log.mihomo $log.pipes"
new=$(find / -xdev \( -path /var -o -path /home -o -path /tmp \) -prune -o -newer $marker -print 2>/dev/null | head -5)
check "nothing new on the host's root but in /var, /home, /tmp ($new)" "[ -z \"$new\" ]"
check "the host's packages unchanged" "[ \"$(pacman -Q | sha256sum)\" = \"$packages\" ]"
check "root's cache all root's" "[ -z \"$(find $cache \( ! -user root -o ! -group root \) | head -1)\" ]"
check "the build user cannot write in it" \
    "! setpriv --reuid=$user --regid=$user --init-groups touch $cache/x 2>/dev/null && [ ! -e $cache/x ]"
check "no root of a run left; the builder has its home and its lock only ($(ls /var/lib/locachy/builder | tr '\n' ' '))" \
    "[ \"$(ls /var/lib/locachy/builder | tr '\n' ' ')\" = 'home lock ' ]"
check "shell-metacharacter package name is rejected before entering build root" \
    "! $b \"foo'\$(id)\" >/dev/null 2>&1"

rm -f $marker
[ $fail = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; tail -n 5 $log.mihomo $log.pipes; }
exit $fail
