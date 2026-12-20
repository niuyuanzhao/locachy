#!/bin/bash
# Updates take effect by themselves, on the real system: the image make-root.sh
# built, booted by test-root-boot.sh through OVMF with LOCachy's own process 1
# and the real PAM unlock, with
#   ROOT_BOOT_FILES   tools/update-vm, copied into the user's Documents: the
#                     probe (update-probe/probe.py) and the dummy service
#                     (update-dummy/dummy.sh, which loads lib.sh)
#   ROOT_BOOT_RC      the two services that run them (written below)
#   ROOT_BOOT_DRIVER  test-update-vm.py: unlocks, opens term, keeps it open
#                     until the probe asks, types into it, closes it, powers off
# The probe replaces process 1 in place (a byte-different copy installed as
# make.sh installs it), installs a binary that fails --check-reexec, replaces
# the dummy's script and then a file it loads, and names another kernel in the
# boot target (no restart happens: term holds it, then update_apply=services).
# Every image file is a private copy (snapshot); nothing of the host changes.
#   test-update-vm.sh LEVEL BUILT_OUTPUT_DIRECTORY NEW_TEST_DIRECTORY
# Status 0 only with every probe check PASS (test-update-vm.py judges the
# serial log); ROOT_BOOT_TIMEOUT (default 900 s) bounds the whole run.
set -euo pipefail
if [ "$#" != 3 ]; then
    printf 'Usage: %s LEVEL BUILT_OUTPUT_DIRECTORY NEW_TEST_DIRECTORY\n' "$0" >&2
    exit 2
fi
tools=$(cd "$(dirname "$0")" && pwd)
rc=$(mktemp "${TMPDIR:-/tmp}/update-vm-rc.XXXXXX")
trap 'rm -f "$rc"' EXIT
# Process 1 runs each through sh -c, as root; the glob is the test user's home
# (test-root-boot.sh: uid 1000's), the image's only one.
cat >"$rc" <<'EOF'
service_updateprobe="/usr/bin/python3 -I /home/*/Documents/update-probe/probe.py"
service_updatedummy="/bin/sh /home/*/Documents/update-dummy/dummy.sh"
EOF
status=0
ROOT_BOOT_DRIVER=test-update-vm.py ROOT_BOOT_RC="$rc" ROOT_BOOT_FILES="$tools/update-vm" \
    ROOT_BOOT_TIMEOUT="${ROOT_BOOT_TIMEOUT:-900}" bash "$tools/test-root-boot.sh" "$@" || status=$?
exit "$status"
