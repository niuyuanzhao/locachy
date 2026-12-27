# UEFI boot entries

[中文](EFI.zh.md)

The installed system has two formal UEFI entries: `LOCachy` for
`\EFI\locachy\locachy.efi` and `LOCachy (Previous)` for
`\EFI\locachy\locachy-prev.efi` (so firmware without a "boot from file" menu
still offers the previous UKI in its boot menu). `EFI/BOOT/BOOTX64.EFI`, on
ARM64 `EFI/BOOT/BOOTAA64.EFI` ([ARCHITECTURES.md](ARCHITECTURES.md)), remains
the removable-media fallback, not the only normal boot route.

The previous image is the last one that started. An update copies the image it
replaces there only if the running system was started from that image (each
image has its own name, `locachy.image=`, on its command line), so several
updates without a restart, or an update after a start from Previous, leave the
previous image as it is. A system started from Previous stays on it
([UPDATES.md](UPDATES.md), When an update takes effect). An image of a release that gave no names counts as the
running one if it is older than this start and the firmware says that it started
it. It is copied unchanged, not
rebuilt or re-signed with newly created keys. In particular, after first enabling
own-key Secure Boot, an older unsigned previous image cannot boot with Secure
Boot enabled.

A start that stops before the root is mounted (no root found, the encrypted root
not opened, no screen or no keyboard for the passphrase) leaves the kernel's log
in `EFI/locachy/boot-failed.txt` on LOCachy's own EFI partition, and the screen
says so; the last lines of the file say why. That partition is not encrypted,
and the log holds hardware names, addresses and serial numbers, but no passphrase
or key. The next good start removes the file. At the high threat level
([DURESS.md](DURESS.md)) it is not written.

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
other operating systems and Secure Boot keys are left alone during a normal update.
For security-policy changes, the builder writes and syncs both new ESP copies before
replacing either one. If staging runs out of space, all old images stay in place.
The previous image is removed only after both replacements are synced. On a verified
FAT partition without a usable GPT identity (for example an MBR ESP), the previous
file is removed but firmware entries are left alone with a warning.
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

RUNTIME_ROOT is a root that `make.sh --boot` has installed LOCachy in, with its
`boot_kernel`; PACKAGE_CACHE has the packages `systemd-ukify` and `python-pefile`.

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

## Live / Rescue ISO Secure Boot (a distribution-signed chain)

This chain is for x86-64 only. An installation medium for ARM64 starts only with
Secure Boot off ([ARCHITECTURES.md](ARCHITECTURES.md)).

The installation medium starts with Secure Boot on, without a prompt and
without any key of LOCachy's own, on every machine whose firmware trusts
Microsoft's UEFI CA: factory-default machines and LOCachy installations with
their own keys plus Microsoft's (`sbctl enroll-keys --microsoft`, which carries
both the 2011 and the 2023 CAs). It uses a chain its distribution signs, as
shipped:

1. Firmware loads `\EFI\BOOT\BOOTx64.EFI`: Fedora's Microsoft-signed
   `shimx64.efi`.
2. shim checks and starts `grubx64.efi` in the same directory: Fedora's GRUB,
   signed with Fedora's key, which shim carries.
3. GRUB reads `\EFI\BOOT\grub.cfg`, made from the medium's own boot entries
   (Installer and LOCachy Rescue), and starts Fedora's signed kernel through
   shim's verification, with LOCachy's initramfs.

The medium holds no secret, so its own initramfs and root are not signed: the
disk still needs its passphrase, and the TPM opens it only for this machine's
own signed images and Secure Boot state (PCR 7 records which authority started
what; this chain does not reproduce it). With Secure Boot on, the kernel locks
down (`integrity`): only the kernel's own signed modules load, which Rescue's
work needs no more than (dm-crypt, file systems, the network).

`installer/sb-chain.py` takes the newest released Fedora's `shim-x64`,
`grub2-efi-x64` and `kernel-core`/`kernel-modules-core`/`kernel-modules` from
Fedora's repository metadata at build time, over HTTPS from Fedora's server,
and checks every file against the metadata's SHA-256; at boot, shim, GRUB, the
kernel and lockdown check every signature again. `make-installer.sh` puts the
kernel and its modules into the live root (a `pkgbase` file names the kernel to
mkinitcpio, which makes its initramfs with archiso's configuration), and
`installer/iso-secureboot.sh`, run by mkarchiso before the EFI image is sized,
installs shim, GRUB, MokManager and the menu. `build.json` records the release
and package versions under `secure_boot`. When Fedora's repository cannot be
reached, the medium is built without the chain and says so: it then starts only
with Secure Boot off. `LOCACHY_ISO_SB=0` leaves the chain out. BIOS start keeps
the medium's own kernel.

Reference: [efibootmgr(8)](https://man.archlinux.org/man/efibootmgr.8.en).
