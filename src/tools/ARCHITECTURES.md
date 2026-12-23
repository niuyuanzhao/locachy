# Processor architectures

[中文](ARCHITECTURES.zh.md)

LOCachy runs on x86-64 and on 64-bit ARM (`aarch64`, called ARM64 here). Both
are built from the same source, with the same process 1, programs, settings and
updates. What an architecture decides for the package, boot and build tools is
in one table, `ARCH_TABLE` in `link/locachy_sys.py`.

## Status

This is what has been checked on ARM64 (23 December 2026), all of it in an
emulated ARM64 virtual machine: QEMU's machine type `virt` with UEFI, a
Cortex-A53 CPU and a 1200x1920 screen. Nothing has run on real ARM64 hardware
yet.

- The installation medium starts as a USB stick and shows the full-screen
  installer. An installation from it onto a whole encrypted disk, with the
  profile `lenovo-duet-krane` and 4 GB of memory, runs to its end. Rescue mode,
  opened from the installer's menu, unlocks that disk and mounts it read-only.
- The installed system starts from the disk through UEFI and asks for the disk's
  passphrase. Home, the terminal, the network, Settings, the graphical desktop
  and the lock work, and so do rebooting and powering off from Home.
- The two kernel drivers for the MT8183 tablet
  ([GPU-HARDWARE.md](GPU-HARDWARE.md), `lenovo-duet-krane.conf`) build and
  install with DKMS. What they do on the tablet has not been checked.

The virtual machine has no 3D graphics. Mesa then draws the desktop on the CPU,
in several threads, and parts of the top bar can be missing there; with
`LP_NUM_THREADS=0` in `/etc/locachy/labwc/environment` they are not.

Not checked: graphics with the tablet's own GPU, sleep, sound, touch, Bluetooth,
the camera, charging, and the TPM on the tablet.

## What differs

| | x86-64 | ARM64 |
|---|---|---|
| CPU levels of the packages | `x86-64`, `x86-64-v2`, `x86-64-v3`, `x86-64-v4` | `aarch64` |
| CPU needed at least | any x86-64 | ARMv8-A |
| Packages from | CachyOS, ALHP, Arch Linux | Arch Linux ARM |
| Repository sections | `core`, `extra`, `multilib` | `core`, `extra`, `alarm`, `aur` |
| Keyrings that sign them | `archlinux`, `cachyos`, `alhp` | `archlinuxarm` |
| Mirrors that ranking keeps | HTTPS only | HTTPS and plain HTTP |
| Kernel package unless `boot_kernel` names another | `linux-cachyos-bore` | `linux-aarch64` |
| Fallback boot file on the ESP | `EFI/BOOT/BOOTX64.EFI` | `EFI/BOOT/BOOTAA64.EFI` |
| CPU microcode in the boot image | Intel's and AMD's | none |
| DeviceTree in the boot image | no | for boards that need one |
| Installation medium | UEFI (with Secure Boot too) and BIOS | UEFI with Secure Boot off |
| Virtual machines run with | `qemu-system-x86_64`, machine `q35` | `qemu-system-aarch64`, machine `virt` |

### CPU levels and repositories

A CPU level says how new the instructions are that the packages may use. The
installer takes the highest level this machine's C library reports as
supported, unless another is chosen. Each level uses these repositories, in
this order:

| Level | Repositories |
|---|---|
| `x86-64` | `[cachyos]`, Arch |
| `x86-64-v2` | ALHP v2, `[cachyos]`, Arch |
| `x86-64-v3` | CachyOS v3, ALHP v3 and v2, `[cachyos]`, Arch |
| `x86-64-v4` | CachyOS v4 and v3 (on Zen 4 and Zen 5 its `znver4` builds first), ALHP v4, v3 and v2, `[cachyos]`, Arch |
| `aarch64` | Arch Linux ARM |

The newest version of a package wins, whichever repository has it
([UPDATES.md](UPDATES.md), Repository stack). ARM64 has a single level: no
repository here rebuilds its packages for newer ARM CPUs.

What the system compiles itself (LOCachy's programs, local and AUR packages)
is built for the CPU model the installer finds. Where gcc can build for the CPU
but has no name for it, that is recorded as `native`.

Settings → Software & Updates → Software Sources turns the sections on and off.
In `rc.conf` they are `repo_extra` and `repo_multilib` on x86-64, and
`repo_extra`, `repo_alarm` and `repo_aur` on ARM64.

### Whose keys are trusted

On x86-64, Arch's keys come from the package `archlinux-keyring` and CachyOS's
from `cachyos-keyring`. ALHP's keyring is fetched from ALHP and checked against
a checksum in the source; it is used from `x86-64-v2` up. On ARM64 all four
sections are Arch Linux ARM's, and their packages are checked with the package
`archlinuxarm-keyring` alone.

### What ARM64 does not offer

- **The gaming session** ([GAMING.md](GAMING.md)). Steam and the 32-bit
  libraries it needs come from Arch's `multilib`, which exists only for x86-64.
- **Maintenance Windows** ([WINMAINT.md](WINMAINT.md)). It installs the x64
  edition of Windows, with x64 drivers.
- **Unlocking with your face.** The AUR recipes of howdy, of its dlib and of
  the infrared emitter tool are for x86-64 only.
- **32-bit programs.** There is no `multilib` section.
- **Secure Boot on the installation medium.** The signed boot chain of the
  x86-64 medium ([EFI.md](EFI.md)) is fetched for x86-64 only.

Settings does not list the first three on ARM64, and `make-root.sh` and
`locachy-install` refuse them. In `link/modules.json`, `"arch"` names the
architectures an optional component is for; a component without it is offered on
all. Whether each package of such a component exists for ARM64 depends on Arch
Linux ARM and on the AUR recipe.

## Unsigned package databases over HTTP

A package database is a repository's list of packages and versions. Arch Linux
ARM publishes its databases without signatures, and most of its mirrors have
plain HTTP only. LOCachy accepts both on ARM64. (Arch's own databases are
unsigned too, but on x86-64 only HTTPS mirrors are kept.) The packages are a
different matter: pacman runs with `SigLevel = Required DatabaseOptional`, so
each package must carry a valid signature from the `archlinuxarm` keyring, or it
is not installed.

Someone who controls a mirror, or the network on the way to it, therefore
cannot get a package of their own installed. They can still:

- serve an old database, so that updates, security fixes among them, do not
  appear, or a package not yet installed is offered in an older version that
  Arch Linux ARM once signed;
- see which packages this machine downloads.

## What an ARM64 machine needs

- A 64-bit ARM CPU, ARMv8-A or newer.
- UEFI firmware that starts `EFI/BOOT/BOOTAA64.EFI` or a UEFI boot entry from
  the EFI system partition. LOCachy has no boot loader and no other way to
  start.
- A kernel package that supports the machine. Settings → System → Boot → Boot
  kernel lists the kernels of the enabled repositories that have a headers
  package and can be installed beside the present one. Arch Linux ARM's kernels
  exclude each other, so there the list has only the present one. The package
  must have one kernel image: `vmlinuz` beside its modules, or `Image` or
  `vmlinuz-*` in `/boot`.
- A description of its hardware for that kernel: from the firmware (ACPI or a
  DeviceTree), or a DeviceTree in the boot image.

## DeviceTree in the boot image

A DeviceTree is a file (`.dtb`) that tells the kernel which devices a board has
and how they are connected. The first of its `compatible` strings names the
board. Firmware can hand one to the kernel, but it may not match the kernel in
use. The kernel package brings DeviceTrees of its own, and `locachy-boot` can
put them into the boot image, `locachy.efi`.

### Which ones go in

Only `.dtb` files installed by the selected kernel package are considered:

1. **The board it runs on.** `locachy-boot` reads the first `compatible` string
   of the running DeviceTree (`/sys/firmware/devicetree/base/compatible`) and
   takes every file that contains it. This needs no setting.
2. **The files named in `boot_devicetree`**, a key of the machine profile: file
   names without directories, separated by spaces, with `*` for
   any characters. This is for an image made on another machine.

`locachy-boot` prints the names of the files it put in. A name in
`boot_devicetree` that matches no file adds nothing, and `locachy-boot` says so.

### Which one is used

The image begins with systemd-stub, which the firmware starts. It compares the
first `compatible` string of the firmware's DeviceTree with the first one of
each DeviceTree in the image. The first that is equal replaces the firmware's.
If the firmware supplies no DeviceTree, systemd-stub identifies the machine by
its SMBIOS hardware IDs instead
([systemd-stub(7)](https://man.archlinux.org/man/systemd-stub.7.en)).

If none matches, the image starts all the same and the kernel gets what the
firmware supplied. Whether the machine then starts, and which of its devices
work, depends on that description. LOCachy shows no message about it.

### Updates

A package update that brings a new kernel or new DeviceTrees makes a new boot
image. When the image carries a DeviceTree, the restart for a new kernel always
goes through the firmware: kexec would hand the running DeviceTree to the new
kernel ([UPDATES.md](UPDATES.md), When an update takes effect).

## The screen before the root is mounted

The passphrase of an encrypted disk is asked before the root is mounted, on a
page that needs a DRM device (the kernel's display interface). So does the page
that says there is no root. A kernel with `CONFIG_DRM_SIMPLEDRM` or
`CONFIG_DRM_EFIDRM` built in shows both on the screen the firmware set up. Arch
Linux ARM's `linux-aarch64` (7.4) has neither.

For such a kernel, `locachy-boot` puts the display's own drivers in the
initramfs: the modules for a `compatible` string of a DeviceTree in the image,
or for a device of the machine it runs on (a virtual machine's virtio GPU, for
example), and the modules those need. For `lenovo-duet-krane` that is 8 modules,
0.6 MB unpacked. An image made elsewhere has only the DeviceTrees' drivers; made
again on the machine itself, it has both. With an encrypted root, the drivers of
touchscreens and keyboards are in the initramfs as well, on every architecture,
so the passphrase can be typed on the on-screen keyboard.

A display driver that names firmware files is left out: started in the
initramfs without them, it would stay without them until the next start. On a
board whose display has only such a driver (in that kernel Rockchip's and
Tegra's), neither page can be seen with that kernel.

## Adding a machine that needs a DeviceTree

1. Find the board's name. On the machine, under any Linux started with a
   DeviceTree, the first line of this is the name:

   ```sh
   tr '\0' '\n' </sys/firmware/devicetree/base/compatible
   ```

   systemd-stub compares the name in the firmware's own DeviceTree. If that
   Linux was started with another one, the two names can differ.

2. Find the kernel's files that contain it:

   ```sh
   pacman -Qlq linux-aarch64 | grep '\.dtb$' | xargs grep -laF -- 'NAME'
   ```

   The file to use has the name as its first `compatible` string;
   `fdtget FILE / compatible` (package `dtc`) prints them in order. If no file
   has it, this kernel package has no DeviceTree for the board.

3. Write `machines/PROFILE.conf` with the file's name. When one model has
   several variants, name them all; the right one is chosen at boot. The profile
   `lenovo-duet-krane`, for example, has:

   ```conf
   brand="Lenovo"
   description="IdeaPad Duet Chromebook (krane)"
   arch="aarch64"
   boot_devicetree="mt8183-kukui-krane-*.dtb"
   ```

   Other hardware defaults go in the same file
   ([GPU-HARDWARE.md](GPU-HARDWARE.md), Profile Keys).

4. Select the profile: `machine="PROFILE"` in `rc.conf`, or Settings → System →
   About This System → Machine profile. Then make the boot image again with
   Settings → System → Boot → Boot image, or `sudo locachy-boot`, and check the
   names it prints.

## Making an installation medium for ARM64

`make-installer.sh` makes the medium of the architecture of the machine it runs
on. On an ARM64 machine that has pacman, for example a virtual machine running
Arch Linux ARM, that is an image for ARM64 machines with UEFI. It has the same
live system, full-screen installer and rescue mode as the x86-64 medium, and
archiso makes it as well. It holds no keys, passwords or accounts of yours.

It has been started as a USB stick in QEMU, and not on a real machine yet
([Status](#status)).

It needs:

- The packages below, archiso's tools. The live programs are built in the
  medium's own system while it is made, with the medium's packages.

  ```sh
  sudo pacman -S --needed arch-install-scripts dosfstools mtools libisoburn \
      erofs-utils archlinuxarm-keyring git patch python
  ```

- archiso itself, which Arch Linux ARM does not package. Take a release from its
  repository; `installer/archiso-readonly-seed.patch` must apply to it, or the
  build stops. It applies to v92:

  ```sh
  git clone --depth 1 --branch v92 https://gitlab.archlinux.org/archlinux/archiso.git ~/archiso
  ```

- A checkout of the app presets, `locachy-apps`, here beside the source's.
- At least one `Server` line in `/etc/pacman.d/mirrorlist`.

Then, in the source, with two directories that do not exist yet:

```sh
sudo env MKARCHISO="$HOME/archiso/archiso/mkarchiso" \
    ARCHISO_BASELINE="$HOME/archiso/configs/baseline" \
    LOCACHY_APPS_SRC="$PWD/../../locachy-apps" \
    ./make-installer.sh /var/tmp/medium-work /var/tmp/medium
```

mkarchiso warns that `stubble` is not in the package list and that DeviceTrees
will not be merged. That is about archiso's own way of adding them, which is not
used here.

The image is `/var/tmp/medium/locachy-installer-DATE-aarch64.iso`. Write it to a
USB stick, which erases the stick; `lsblk` shows its name:

```sh
sudo dd if=/var/tmp/medium/locachy-installer-DATE-aarch64.iso of=/dev/sdX bs=4M conv=fsync status=progress
```

### How it starts

The firmware starts `EFI/BOOT/BOOTAA64.EFI` on the stick, which is systemd-boot.
It starts the installer after three seconds, or the rescue mode if that is
chosen. The kernel is Arch Linux ARM's `linux-aarch64`. While the medium is made,
`locachy-boot --medium` puts systemd-stub in front of it, together with the
DeviceTrees that the `boot_devicetree` of *any* machine profile names. So one
medium serves every board that has a profile, and which DeviceTree is used is
decided as described above. A board without a profile starts with what its
firmware supplies.

Packages come from this machine's mirrors while the medium is made. The live
system uses the list in Arch Linux ARM's package `pacman-mirrorlist`.

The live system runs from the stick, or from memory if there is enough: archiso
copies it when the memory available is 2 GiB more than its size. The installer
builds the new system on the machine itself, as on x86-64, which takes long on a
slow CPU.

## Building a root for ARM64

`make-root.sh` builds the root on an ARM64 machine that has pacman, for example
one running Arch Linux ARM. A virtual machine will do. The packages' install
scripts and the builds run there, so its CPU must be able to run them. It needs:

- the package `archlinuxarm-keyring`, whose keys check everything downloaded;
- at least one `Server` line in `/etc/pacman.d/mirrorlist`.

For a machine that needs a DeviceTree, first set `machine="PROFILE"` in the
source's `rc.conf`, so that its `boot_devicetree` is used. Then, in the source:

```sh
sudo ./make-root.sh
```

Without an argument it builds for the baseline of the machine it runs on, here
`aarch64`, and compiles for any ARMv8-A CPU; `--cpu` names another. `WITH_REPOS`
chooses the sections (`core,extra,alarm,aur` unless set) and `WITH_FEATURES` the
optional components. The result is in `out/aarch64/`:

| File | Contents |
|---|---|
| `root.tar.zst` | The root file system. |
| `esp/locachy.efi` | The boot image. |
| `packages.txt` | Name, version and packager of every package. |

The root goes on an ext4 file system labelled `locachy-root`. The boot image
goes on the EFI system partition twice, as `EFI/locachy/locachy.efi` and as
`EFI/BOOT/BOOTAA64.EFI`. `make-root.sh` makes no user account and no password,
and does not encrypt the disk; these are the installer's work.

Without a user nobody can pass the lock screen. Make one before the first start,
on the ARM64 machine, with the new root mounted at `/mnt`:

```sh
sudo arch-chroot /mnt /usr/local/bin/locachy-setup
```

It asks for the name and the password, and lets the user run `sudo`.

## Arch recipes on ARM64

LOCachy builds a few Arch packages itself, with its own changes (`pkgbuilds/`).
Most of them start from Arch's own recipe, and Arch's recipes name only
`x86_64`. On ARM64:

- The version is the one Arch Linux ARM has in `extra`. The recipe is Arch's for
  that version, from Arch's packaging GitLab.
- Arch Linux ARM numbers its own rebuild of `X-1` as `X-1.1`. When Arch has no
  such release, the recipe of `X-1` is used.
- makepkg runs with `--ignorearch`, so the recipe is built although it does not
  name `aarch64`. Dependencies the recipe lists for `aarch64` alone are
  installed too.

AUR recipes get no such option: whether one builds on ARM64 is up to the recipe.
Where a recipe that LOCachy needs is plain source and only leaves out `aarch64`,
a patch in `aur-patches/` adds it (`tree-sitter-cpp`).
