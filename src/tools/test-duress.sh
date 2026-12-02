#!/bin/sh
# base/duress.c against a scratch directory only: every path it touches
# (verifier, keys, block devices, TPM) points there. test-duress.sh SCRATCH
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
scratch=${1:?usage: test-duress.sh SCRATCH}
mkdir -p "$scratch/sys"
dir=$(CDPATH= cd -- "$scratch" && pwd)
for d in sda2 sda3 sdb1 sdc1 sdd; do mkdir -p "$dir/sys/$d"; done
# The base library (tools/base-library.sh), as every program links it;
# test-duress.c includes duress.c itself, with the scratch paths below.
. "$src/tools/base-library.sh"
base_for_tests "$dir/base-lib"
# shellcheck disable=SC2086
gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -DDURESS_TEST_NO_POWEROFF \
    -DDURESS_FILE="\"$dir/duress\"" -DDURESS_SYS_BLOCK="\"$dir/sys\"" -DDURESS_DEV_DIR="\"$dir\"" \
    -DDURESS_KEY_PCR="\"$dir/pcr.pem\"" \
    -DDURESS_KEY_PK="\"$dir/PK.key\"" -DDURESS_KEY_KEK="\"$dir/KEK.key\"" -DDURESS_KEY_DB="\"$dir/db.key\"" \
    $BASE_CFLAGS -I"$src/base/include" -I"$src/base" "$src/tools/test-duress.c" $BASE_TEST_LINK -o "$dir/test-duress"
"$dir/test-duress" "$dir"
# The musl build of the base library, duress.c with it, as process 1 links it
# (static, the kernel's headers; make.sh's base_build_musl).
if command -v musl-gcc >/dev/null 2>&1; then
    base_musl_for_tests "$dir/base-musl"
    if gcc-ar t "$BASE_TEST_MUSL" | grep -qx duress.o; then
        echo "PASS duress.c builds for process 1 (the musl base library, static)"
    else
        echo "FAIL duress.c is not in the musl base library ($BASE_TEST_MUSL)"
        exit 1
    fi
fi
