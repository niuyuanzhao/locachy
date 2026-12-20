#!/bin/sh
# A service of the update acceptance (tools/test-update-vm.sh), started by
# process 1 from rc.conf. It stays a shell running this script, as script
# services do, and loads lib.sh from its own folder. The probe replaces this
# file (script_version), then lib.sh (library_version), as an update replaces
# files (a new file renamed over the old one); each start says which versions
# run, so the kernel log shows that the restarted service runs the new files.
. "${0%/*}/lib.sh"
script_version=1
printf '<6>update-vm-dummy: running script %s, library %s (pid %s)\n' \
    "$script_version" "$library_version" "$$" >/dev/kmsg
while :; do
    sleep 100000
done
