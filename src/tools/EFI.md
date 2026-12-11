# UEFI boot entries

[中文](EFI.zh.md)

The installed system has two formal UEFI entries: `LOCachy` for
`\EFI\locachy\locachy.efi` and `LOCachy (Previous)` for
`\EFI\locachy\locachy-prev.efi` (so firmware without a "boot from file" menu
still offers the previous UKI in its boot menu). `EFI/BOOT/BOOTX64.EFI`
remains the removable-media fallback, not the only normal boot route.

The previous image is copied unchanged from the old current image. It is not
rebuilt or re-signed with newly created keys. In particular, after first enabling
own-key Secure Boot, an older unsigned previous image cannot boot with Secure
Boot enabled.

After writing the images, the installer runs the installed source's
`locachy-efi --esp TARGET --first`. It registers the selected ESP and puts
`LOCachy` and `LOCachy (Previous)` first in BootOrder, keeping every other
entry and its relative order.
An unavailable or unwritable firmware-variable store gives a visible warning;
the target images stay installed and the fallback is retained.

On an existing system, the first source-first update installs package tools
before it finishes compiling LOCachy; its earlier pacman hooks may still run
the old boot helper. The new EFI helper and registration path become available
when that update completes `make.sh`.
No separate installation through the package-tools bootstrap is needed.

Every normal `locachy-boot` image update also checks the entry. It reuses an
exact matching active entry, activates an inactive one, or appends it to
BootOrder if absent. It does not keep moving LOCachy ahead of an order the user
chose. If no exact entry exists, it creates one. Old entries pointing to other
partitions, even those named LOCachy, are reported and left untouched. BootNext,
other operating systems and Secure Boot keys are never changed by this helper.
The installer's registration runs after the final ESP images and any requested
Secure Boot enrollment, before marking installation complete. Boot#### and
BootOrder may affect firmware measurements such as PCR 1; LOCachy's default
bindings do not use PCR 1 (own keys: PCR 7 plus signed PCR 11; TPM-only: 0+7;
TPM 1.2: 0). A custom PCR policy may require re-enrollment.

To repair only the entry on an installed system, as root:

```sh
locachy-boot --register-only
```

This does not rebuild or replace an image. Unlike a normal image update, an
unsuccessful explicit repair exits nonzero. `locachy-efi --esp /efi --first`
explicitly makes it first again; normal updates never request that priority.

## Identity and failure rules

The helper uses standard `findmnt`, `lsblk --properties-by blkid`, and
`efibootmgr`; it never writes raw EFI variables. The target must be an explicit
FAT mount on a GPT EFI System Partition, its mount major/minor must match the
block node, its parent must be a disk, and its non-linked loader file must
exist. Partition number and PARTUUID come from block metadata, not from
trimming names, so SATA, NVMe and MMC naming all use the same path.

Only a matching label, GPT UUID, partition number and loader path is reused.
`efibootmgr --create-only` avoids changing BootOrder as a side effect; the
helper then writes exactly the intended order and rereads firmware state.
Partial failure is retryable: an entry created before an order-write failure
is reused by the next call. Legacy boot, absent/read-only efivarfs, unsupported
targets, command errors and firmware refusing to retain state are all explicit
failures. On a normal image update these do not discard the successfully
updated UKI or fallback. Package jobs run pacman in `locachy-net` through
`ip netns exec`, which mounts a sysfs of its own over `/sys` without
efivarfs; the rebuild hooks then run there. In such a private mount namespace
(never process 1's) the helper mounts efivarfs again, as process 1 does at
boot. A normal image update also checks that `/efi` is an
actual FAT mount before touching ESP files: a stale directory on the root
filesystem is not treated as a mounted ESP.

## Tests

`python3 -B tools/test-efi.py SCRATCH_PARENT` passes 15 tests covering target identity, SATA/NVMe/MMC,
parsing both File(PATH) and bare file device paths, idempotence, inactive/order
repair, wrong targets/labels, failures and integration order with doubles.

On the Linux development server, the isolated real test is:

```sh
bash tools/test-efi-vm.sh RUNTIME_ROOT PACKAGE_CACHE NEW_OUTPUT
```

It boots a diskless 2-vCPU/2-GiB OVMF guest with private NVRAM and a disposable
128-MiB GPT ESP. Runtime/source/cache are read-only; cached ukify/pefile packages
are extracted only in the guest overlay. No host firmware, display, input or
network is exposed. It actually writes and rereads Boot#### and BootOrder,
checks installation priority, repeat calls without duplicates, inactive/missing
order repair, deletion followed by `--register-only`, and an actual boot-image
rebuild preserving an intentionally changed order.

## Read-only installation media

The installer applies `installer/archiso-readonly-seed.patch` to a working copy
of packaged mkarchiso. It creates an empty `loader/random-seed` and sets its FAT
read-only attribute with mtools. No shared random seed is distributed. This
prevents systemd-boot from trying to update the seed on optical media, including
USB optical firmware whose FAT protocol initially appears writable. The packaged
builder is left unchanged; patch-context drift stops the build.

`python3 -B tools/test-optical-boot.py NEW_OUTPUT_DIRECTORY` uses the actual
upstream EFI construction functions and systemd-boot in sequential two-vCPU,
512-MiB OVMF usb-bot/scsi-cd guests. It checks the FAT attribute, reproduces the
unpatched write-protected failure, and boots the patched image to a tiny init.

## Live / Rescue ISO Secure Boot (Microsoft-signed shim)

When built with Secure Boot signing enabled, the installer/rescue ISO uses the
standard upstream Microsoft-signed `shim-signed` chain (`shimx64.efi` and
`mmx64.efi`, default directory `/usr/share/shim-signed`, overridable with
`LOCACHY_ISO_SHIM_DIR`):

1. Firmware loads `\EFI\BOOT\BOOTx64.EFI`, which is the Microsoft-signed
   `shimx64.efi`. Because it is signed by the Microsoft UEFI CA, it starts on
   both factory-default Secure Boot machines and LOCachy installations enrolled
   with `sbctl enroll-keys --microsoft`.
2. `shimx64.efi` verifies and chains to `\EFI\BOOT\grubx64.efi` in the same
   directory, which carries LOCachy's `sbsign`-signed `systemd-boot`.
3. `systemd-boot` verifies and boots the `sbsign`-signed live kernel
   (`vmlinuz-*`), offering both the Installer and LOCachy Rescue entries.

`make-installer.sh` selects the signing key through environment variables and
records `secure_boot` (mode, shim filename, and DER certificate SHA-256) in
`build.json`:

- `LOCACHY_ISO_SB_KEY` + `LOCACHY_ISO_SB_CERT`: sign with an explicit PEM key
  and certificate (both must be set together). If signed with a machine's own
  `sbctl` `db` key (`/var/lib/sbctl/keys/db/db.key` and `db.pem`), the ISO
  boots on that machine with zero MOK prompt.
- `LOCACHY_ISO_SB_EPHEMERAL=1`: generate a fresh RSA-4096 signing key under
  `$work/sb/` (mode `0700`, never copied into the source tree or ISO). Official
  CI releases use explicit signing secrets when configured and fall back to
  ephemeral signing otherwise, printing the certificate SHA-256 in the build
  log and `build.json`.
- Unset: preserve the unsigned local development build and warn explicitly.

Only the public DER certificate (`LOCACHY-ISO.cer`, placed at the ESP root and
under `EFI/BOOT/LOCACHY-ISO.cer`) enters the ISO. On a machine whose firmware
`db` does not already contain the signing key, `shimx64.efi` launches
MokManager (`\EFI\BOOT\mmx64.efi`) on first boot: choose *Enroll key from
disk*, select `LOCACHY-ISO.cer`, verify its SHA-256 fingerprint against the
build record (`build.json` / release notes), confirm, and reboot. Secure Boot
stays enabled throughout; trust is never enrolled automatically.

Reference: [efibootmgr(8)](https://man.archlinux.org/man/efibootmgr.8.en).
