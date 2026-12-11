#!/bin/bash
# iso-secureboot.sh ISOFS_DIR [BOOT_DIR] [INSTALL_DIR]
# Sign the live UEFI boot chain (systemd-boot + kernels) and place Microsoft-
# signed shimx64.efi + mmx64.efi + the public signing certificate (DER) onto
# the ISO/ESP layout before mkarchiso packs efiboot.img and the ISO image.
#
# Required environment:
#   LOCACHY_ISO_SB_KEY   PEM private key for sbsign
#   LOCACHY_ISO_SB_CERT  PEM X.509 certificate matching LOCACHY_ISO_SB_KEY
# Optional environment:
#   LOCACHY_ISO_SHIM_DIR Directory containing Microsoft-signed shimx64.efi and
#                        mmx64.efi (default: /usr/share/shim-signed)
set -euo pipefail
export LC_ALL=C.UTF-8

die() {
    echo "iso-secureboot: $*" >&2
    exit 1
}

[ "$#" -ge 1 ] && [ "$#" -le 3 ] || {
    echo "usage: iso-secureboot.sh ISOFS_DIR [BOOT_DIR] [INSTALL_DIR]" >&2
    exit 2
}

isofs_dir=$1
boot_dir=${2:-}
install_dir=${3:-arch}

key=${LOCACHY_ISO_SB_KEY:-}
cert=${LOCACHY_ISO_SB_CERT:-}
shim_dir=${LOCACHY_ISO_SHIM_DIR:-/usr/share/shim-signed}

[ -d "$isofs_dir" ] || die "isofs directory is missing: $isofs_dir"
[ -n "$key" ] && [ -r "$key" ] && [ -f "$key" ] || die "LOCACHY_ISO_SB_KEY is missing or unreadable: $key"
[ -n "$cert" ] && [ -r "$cert" ] && [ -f "$cert" ] || die "LOCACHY_ISO_SB_CERT is missing or unreadable: $cert"

for tool in sbsign sbverify openssl; do
    command -v "$tool" >/dev/null || die "required tool is not available: $tool"
done

# Verify key and certificate match before touching any output binary.
key_pub=$(openssl pkey -in "$key" -pubout 2>/dev/null) || die "LOCACHY_ISO_SB_KEY is not a readable PEM private key: $key"
cert_pub=$(openssl x509 -in "$cert" -pubkey -noout 2>/dev/null) || die "LOCACHY_ISO_SB_CERT is not a readable PEM certificate: $cert"
[ -n "$key_pub" ] && [ "$key_pub" = "$cert_pub" ] || die "LOCACHY_ISO_SB_KEY does not match LOCACHY_ISO_SB_CERT"

shim_efi=$shim_dir/shimx64.efi
mm_efi=$shim_dir/mmx64.efi
for bin in "$shim_efi" "$mm_efi"; do
    [ -r "$bin" ] && [ -f "$bin" ] || die "packaged shim binary is missing: $bin (install shim-signed or set LOCACHY_ISO_SHIM_DIR)"
    # Require an existing Authenticode PE signature table; refuse unsigned files.
    sbverify --list "$bin" 2>/dev/null | grep -q 'signature 1' ||
        die "shim binary has no PE signature (refusing unsigned shim): $bin"
done

efi_boot_dir=$isofs_dir/EFI/BOOT
[ -d "$efi_boot_dir" ] || die "EFI/BOOT directory is missing under $isofs_dir"

# archiso writes BOOTx64.EFI on x86_64; accept uppercase BOOTX64.EFI too.
loader_src=
for candidate in "$efi_boot_dir/BOOTx64.EFI" "$efi_boot_dir/BOOTX64.EFI"; do
    if [ -f "$candidate" ]; then
        loader_src=$candidate
        break
    fi
done
[ -n "$loader_src" ] || die "systemd-boot loader is missing under $efi_boot_dir"

sign_and_verify() {
    local target=$1 tmp
    tmp=$(mktemp "${target}.sb.XXXXXX")
    if ! sbsign --key "$key" --cert "$cert" --output "$tmp" "$target"; then
        rm -f -- "$tmp"
        die "sbsign failed for $target"
    fi
    if ! sbverify --cert "$cert" "$tmp" >/dev/null; then
        rm -f -- "$tmp"
        die "sbverify failed for $target"
    fi
    chmod 0644 -- "$tmp"
    mv -f -- "$tmp" "$target"
}

# Microsoft-signed shimx64.efi chains to grubx64.efi in the same \EFI\BOOT\ dir.
# Move systemd-boot there, sign it, and install shimx64.efi + mmx64.efi.
mv -f -- "$loader_src" "$efi_boot_dir/grubx64.efi"
sign_and_verify "$efi_boot_dir/grubx64.efi"

install -m 0644 -- "$shim_efi" "$efi_boot_dir/BOOTx64.EFI"
install -m 0644 -- "$mm_efi" "$efi_boot_dir/mmx64.efi"

# Sign live kernels in boot_dir (which mkarchiso copies into efiboot.img via
# _make_boot_on_fat) and in isofs_dir (ISO9660 copy for manual-copy media).
# Also sign any EFI kernel copy if present.
shopt -s nullglob
signed_kernels=0
if [ -n "$boot_dir" ] && [ -d "$boot_dir" ]; then
    for kernel in "$boot_dir"/vmlinuz-*; do
        [ -f "$kernel" ] || continue
        sign_and_verify "$kernel"
        signed_kernels=$((signed_kernels + 1))
        iso_copy=$isofs_dir/$install_dir/boot/x86_64/${kernel##*/}
        if [ -f "$iso_copy" ]; then
            install -m 0644 -- "$kernel" "$iso_copy"
            sbverify --cert "$cert" "$iso_copy" >/dev/null ||
                die "sbverify failed for ISO9660 kernel copy: $iso_copy"
        fi
    done
fi

if [ "$signed_kernels" = 0 ]; then
    for kernel in "$isofs_dir/$install_dir/boot/x86_64"/vmlinuz-*; do
        [ -f "$kernel" ] || continue
        sign_and_verify "$kernel"
        signed_kernels=$((signed_kernels + 1))
    done
fi

for efi_kernel in "$isofs_dir"/EFI/vmlinuz-* "$isofs_dir"/EFI/*/vmlinuz-*; do
    [ -f "$efi_kernel" ] || continue
    sign_and_verify "$efi_kernel"
    signed_kernels=$((signed_kernels + 1))
done
shopt -u nullglob

[ "$signed_kernels" -gt 0 ] || die "no live kernel found to sign under ${boot_dir:-$isofs_dir/$install_dir/boot/x86_64}"

# Export ONLY the public DER certificate into the ISO/ESP so MokManager
# (mmx64.efi) can let the user inspect and enroll it on first boot.
cer_tmp=$(mktemp "$isofs_dir/.LOCACHY-ISO.cer.XXXXXX")
if ! openssl x509 -in "$cert" -outform DER -out "$cer_tmp"; then
    rm -f -- "$cer_tmp"
    die "failed to export DER certificate from $cert"
fi
install -m 0644 -- "$cer_tmp" "$isofs_dir/LOCACHY-ISO.cer"
install -m 0644 -- "$cer_tmp" "$efi_boot_dir/LOCACHY-ISO.cer"
rm -f -- "$cer_tmp"

fpr=$(openssl x509 -in "$cert" -noout -fingerprint -sha256 | sed 's/^[^=]*=//')
printf 'iso-secureboot: signed systemd-boot (EFI/BOOT/grubx64.efi) and %d kernel(s); installed shimx64.efi + mmx64.efi; MOK cert SHA-256: %s\n' \
    "$signed_kernels" "$fpr"
