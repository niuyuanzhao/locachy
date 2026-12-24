# Processor architectures

[中文](ARCHITECTURES.zh.md)

LOCachy runs on x86-64 and on 64-bit ARM (`aarch64`, called ARM64 here). Both
are built from the same source, with the same process 1, programs, settings and
updates. What an architecture decides for the package, boot and build tools is
in one table, `ARCH_TABLE` in `link/locachy_sys.py`.

## Status

This is what has been checked on ARM64 (24 December 2026). On real hardware, only
the installation medium has started so far, from a Ventoy stick on a Lenovo IdeaPad
Duet Chromebook: it took the board's own kernel, and the full-screen installer came
up on the screen. With `linux-aarch64` that screen stayed dark. Nothing has been
installed on real hardware. Everything else was checked in an emulated ARM64
virtual machine: QEMU's machine type `virt` with UEFI, a Cortex-A53 CPU and a
1200x1920 screen.

- The installation medium starts as a USB stick, and as an image file on a Ventoy
  stick, with U-Boot's UEFI and with EDK2's. It takes the right kernel for each of
  ten boards' names. Of its six board kernels five reach the live system; the
  PinePhone Pro's has no driver for the emulator's disks.
- An installation from a medium with `linux-aarch64` alone onto a whole encrypted
  disk, with the profile `lenovo-duet-krane` and 4 GB of memory, runs to its end.
  Rescue mode, opened from the installer's menu, unlocks that disk and mounts it
  read-only.
- An installation with that board's own kernel, `linux-board`, runs to its end,
  and the system starts with it. An update replaces it with a newer version and
  keeps the boot image that worked. The emulator's screen has no driver in this
  kernel, so nothing was seen on it.
- The installed system starts from the disk through UEFI and asks for the disk's
  passphrase. Home, the terminal, the network, Settings, the graphical desktop
  and the lock work, and so do rebooting and powering off from Home.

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
| A board's own kernel | no | `linux-board`, for boards that have one |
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
  exclude each other, so there the list has only the present one, and the
  board's own ([below](#a-boards-own-kernel)). The package must have one kernel
  image that is an EFI program: `vmlinuz` beside its modules, or `Image`,
  `vmlinuz` or a compressed `Image.gz` in `/boot`.
- A description of its hardware for that kernel: from the firmware (ACPI or a
  DeviceTree), or a DeviceTree in the boot image.

## A board's own kernel

Not every board starts with the kernel of the repositories, or all of its
devices work with it. Another distribution may make a kernel for exactly that
board. LOCachy can use it as the package `linux-board`, on boards that a
DeviceTree describes. It comes from postmarketOS (now Nura), whose repository
says itself which kernel is for which board; LOCachy has no list of its own.
The address is `board_kernel_repo` in `rc.conf`, or Settings → Software &
Updates → Software Sources → Board kernel from.

### How it gets here

`link/locachy_board.py` fetches the repository's signed index, finds this board
in it by the DeviceTree's `compatible` strings, downloads the kernel, and makes
a pacman package of it: image, modules and DeviceTrees, no script. The package
is in a repository of its own on this machine, `[board]` in `pacman.conf`
(`/var/cache/locachy-pkgs/board`), which no other package can come from, and
`linux-board` comes from nowhere else.

### Whose key is trusted

The index is signed with that distribution's key. LOCachy brings the key along
but does not trust it: the first time, the installer, Settings or
`locachy-pkg kernel select linux-board` stops, shows the owner, the fingerprint
and what trusting it allows, and changes nothing. **Whoever holds that key can
replace this machine's kernel, and so controls the machine.** After

```sh
sudo locachy-build --trust-key FINGERPRINT
```

the same choice goes on. The accepted key is in `/etc/locachy/board-keys/`;
without it no new kernel is taken.

The signature on the index is RSA with SHA-1, as the format has it, which is
weaker than what Arch uses; the package itself is checked with SHA-256. An
index older than the last one seen is refused, so a mirror cannot bring back an
old kernel.

### Choosing it

The installer takes the kernel its own session runs on, because that one has
been seen to start this board. The row Kernel changes it. The kernel is
fetched, checked and complete before anything is written to the disk: it must
have every module the boot image needs. On an installed system it is Settings →
System → Boot → Boot kernel, or `locachy-pkg kernel select linux-board`.

Its distribution publishes no headers package, and LOCachy does not make one
yet, so drivers built on this machine (`driver_packages`, DKMS packages) are not
available with it for now. What a device needs has to be in that kernel.

### Updates

It is updated with the system ([UPDATES.md](UPDATES.md), Repository stack).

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
   has it, this kernel package has no DeviceTree for the board; it may have a
   kernel of its own ([above](#a-boards-own-kernel)):
   `python3 -I /usr/local/lib/locachy/locachy_board.py find NAME`.

3. Write `machines/PROFILE.conf` with the file's name. When one model has
   several variants, name them all; the right one is chosen at boot. The profile
   `lenovo-duet-krane`, for example, has:

   ```conf
   brand="Lenovo"
   description="IdeaPad Duet Chromebook (krane)"
   arch="aarch64"
   board="of:google,krane"
   boot_devicetree="mt8183-kukui-krane-*.dtb"
   ```

   `board` is the board's name, or a pattern for several, by which the installer
   recognises the machine.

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

[Status](#status) says where it has been started.

It needs:

- The packages below, archiso's tools. The live programs are built in the
  medium's own system while it is made, with the medium's packages.

  ```sh
  sudo pacman -S --needed arch-install-scripts dosfstools mtools libisoburn \
      erofs-utils grub dtc apk-tools archlinuxarm-keyring git patch python
  ```

- archiso itself, which Arch Linux ARM does not package. Take a release from its
  repository; `installer/archiso-readonly-seed.patch` must apply to it, or the
  build stops. It applies to v92:

  ```sh
  git clone --depth 1 --branch v92 https://gitlab.archlinux.org/archlinux/archiso.git ~/archiso
  ```

- A checkout of the app presets, `locachy-apps`, here beside the source's.
- At least one `Server` line in `/etc/pacman.d/mirrorlist`.
- The key of the repository that has the boards' own kernels
  ([Whose key is trusted](#whose-key-is-trusted)), accepted on this machine:
  `sudo locachy-build --trust-key FINGERPRINT`, or, without LOCachy,
  `sudo python3 -I link/locachy_board.py trust-key FINGERPRINT` in the source. The
  build stops and shows the fingerprint when it is missing. It also stops when the
  repository cannot be reached or one of the kernels cannot be used. With
  `LOCACHY_BOARD_KERNELS=0` it makes a medium with the generic kernel alone. The
  medium does not carry the accepted key: whoever installs from it decides anew.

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

The firmware starts `EFI/BOOT/BOOTAA64.EFI` on the stick, which is the medium's
own GRUB. GRUB reads the board's name, the first `compatible` string of the
DeviceTree that the firmware supplies, and picks the kernel by it:

| The board | Kernel | Description of the hardware |
|---|---|---|
| has a kernel of its own on the medium | that kernel | that kernel's DeviceTree for the board |
| is known to the generic kernel | `linux-aarch64` | that kernel's DeviceTree for the board |
| is in neither, or its name fits several different boards | `linux-aarch64` | the firmware's |
| has no DeviceTree (ACPI) | `linux-aarch64` | the firmware's |

The menu shows the board's name and the kernel, and starts the installer after
five seconds; the second line is the rescue mode. A board with a kernel of its own
has two more lines, which start the generic kernel instead.

Which boards have a kernel of their own is not written down in LOCachy: each build
reads it from the repository's signed data. A kernel goes on the medium when a
board's device package asks for that one alone, is not installed by flashing from a
computer, and starts through systemd-boot or a Chromebook's firmware. In December
2026 these are 6 kernels for 116 boards. `build.json` beside the image lists them.
The installation then takes the kernel that the live system runs on
([Choosing it](#choosing-it)).

The image can be written to a stick, or its file can lie on a Ventoy stick beside
others. It finds itself by an ID that no other image has, so the file may have any
name. It may be up to two folders deep, on an exFAT, NTFS, FAT or UDF partition; a
copy that was not finished is not taken. File systems of other kinds, such as an
installed system's, are never mounted by this search. The x86-64 medium searches in
the same way.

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
