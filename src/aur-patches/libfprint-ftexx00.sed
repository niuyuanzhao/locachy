# Adapt the AUR libfprint-ftexx00 recipe without pinning pkgver or checksums
# (tools/check-upstream-patches.py audits drift against live AUR daily):
# - Add patchelf to makedepends and strip any legacy LIBGUSB_0.1.0 symbol
#   version tags from libfprint-2.so.2.0.0 so it links cleanly against current
#   Arch libgusb (which exports those symbols under LIBGUSB_0.2.8).
# - Drop the systemd fprintd.service.d drop-in (LOCachy does not use systemd).
s/^makedepends=(\(.*\))$/makedepends=(\1 'patchelf')/
/^[[:space:]]*tar -xf data\.tar\.\*$/a\
  for _sym in $(nm -Du --with-symbol-versions usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0 | awk '/@LIBGUSB_0\\.1\\.0$/ { sub(/@.*/, "", $2); print $2 }'); do patchelf --clear-symbol-version "$_sym" usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0; done
/^[[:space:]]*# Create systemd override file$/,/^[[:space:]]*EOF$/d
/^[[:space:]]*# Install systemd override file$/,+2d
