# NVIDIA GPU Unlock and Machine GPU Power Profiles

LOCachy integrates discrete NVIDIA GPU configuration through the same native layers used for the rest of the system: machine profiles in `/usr/local/share/locachy/machines/`, `rc.conf` layering, `/etc/modules-load.d/` and `/etc/modprobe.d/` (loaded by `src/base/modload.c`), `locachy-boot` unified kernel images, and `locachy-jobs` system jobs driven from Settings.

## Graphics routing and GPU enablement

Under **Settings → Input & Output → NVIDIA GPU**, three controls do different jobs:

- **Hybrid graphics policy** follows `gpu_graphics_policy="auto"` (the default) or `"off"`. When the installed system can positively identify a built-in NVIDIA hybrid with the internal panel on the integrated GPU, it prefers that panel for the native display and puts the integrated DRM card first for labwc while retaining both cards' outputs. Unclear topology, an explicit Display GPU, or opting out preserves the existing selection. This does not install drivers, force an application onto NVIDIA, change firmware, or affect CUDA. It applies the next time graphics starts.
- **Firmware display routing** changes the physical MUX between hybrid and direct NVIDIA display on machines exposing the supported Linux `asus-armoury` firmware control. It shows the configured mode, not the active mode when a restart is pending. The system does not restart automatically.
- **NVIDIA discrete GPU** enables or disables the hardware via a separate `asus-armoury` control. Disabling it removes its outputs and CUDA until it is enabled again. It is refused unless hybrid routing is confirmed, no restart is pending and an integrated GPU has a connected internal panel; the driver may refuse a GPU that is in use. Ordinary driver-managed idle power and `gpu-unlock`'s RTD3 policy are unchanged.

Confirm firmware changes with a second Enter. `locachy-gpu-graphics status --json` reads back the configured values. `set-mux hybrid|discrete` and `set-dgpu on|off` are privileged system jobs. Unsupported, unreadable or conflicting firmware controls are not guessed. If the machine exposes a different switch only in BIOS Setup, use BIOS Setup; an older UKI does not undo an already written firmware setting.

## 0. NVIDIA DKMS Driver Management (`locachy-nvidia`)

LOCachy manages NVIDIA drivers strictly through **DKMS** (never prebuilt kernel-flavor module packages), in coordination with its multi-kernel selector (`locachy-pkg kernel select`):

- **Repository candidates**: reads the enabled package repositories and discovers every complete NVIDIA DKMS + user-space `utils` package pair. The candidate set is dynamic and is not limited to `open`, `580xx`, or any other named branch. A pair is not a candidate until both packages for the same branch and driver version are available.
- **`auto`**: tries open modules before proprietary ones, newest first within each group. A branch must support every detected NVIDIA GPU. An unavailable compatibility list stops selection rather than silently skipping to a lower-priority branch. On success it records `nvidia_driver="auto"` in `rc.conf`.
- **Selected branch**: installs that branch's complete DKMS + `utils` pair, `dkms`, and active kernel headers.
- **`off`**: removes installed NVIDIA driver packages, clears manifest leaves, removes `/etc/modprobe.d/40-locachy-nvidia.conf`, and rebuilds the UKI. Removal does not require compatibility data.

### Compatibility checks for exact driver versions

`locachy-nvidia` reads PCI IDs from sysfs. For releases that ship both module types, it verifies the SHA-256 of the exact NVIDIA release archive and reads its support JSON without running the installer. It also reads the release's module documentation when an older JSON format does not record proprietary GSP support. For releases that ship only proprietary modules, it uses the current-device table in the same release's `supportedchips.html`. A full subsystem match takes precedence over the old subsystem-device-only format and the generic device entry. Product names and chip codenames are display information, not compatibility evidence.

`status` can report the installed driver offline without fetching support data. When the exact-version data is unavailable locally, compatibility that cannot be checked remains unverified. Applying a driver choice can retrieve official NVIDIA support data for that same version. If the required data is unavailable, or no branch can be confirmed for every GPU in `auto`, the tool gives the reason and stops before changing packages. It does not guess a branch for an unrecognized PCI ID or substitute a list from a different driver version.

Settings exposes two rows at the top of **Input & Output → NVIDIA GPU**:

- **NVIDIA driver (DKMS)** (`nvidia_driver="auto"|BRANCH|"off"`): press `Enter`, use `Left`/`Right` to change the selection, and press `Enter` again to apply via `gpu-driver-set`. `BRANCH` is one of the complete candidates discovered from enabled repositories.
- **NVIDIA GSP firmware** (`nvidia_gsp="auto"|"off"|"on"`): applies through `gpu-driver-gsp`. `auto` leaves the driver's default; where adjustable, `off` writes `options nvidia NVreg_EnableGpuFirmware=0` and `on` forces GSP on. Open kernel modules require GSP-RM, so GSP remains enabled with them.

CLI interface:

```sh
locachy-nvidia status [--json | --tsv]
locachy-nvidia set auto|BRANCH|off [--force]
locachy-nvidia gsp auto|off|on
```

An explicit `set BRANCH` requires confirmed compatibility unless `--force` is given to bypass that check. `--force` does not make an unverified driver compatible or make `auto` guess a branch. Switching candidates resolves dependencies and replaces conflicting packages in a single pacman transaction without importing signing keys. After checking the installed versions, it updates `/etc/locachy/packages`, writes `/etc/modprobe.d/40-locachy-nvidia.conf` (`blacklist nouveau`, `options nouveau modeset=0`, `options nvidia-drm modeset=1`, `softdep nvidia post: nvidia-uvm`, and any feature data required by the selected candidate), refreshes `nvidia-powerd` when enabled, and rebuilds the UKI. It uses the selected candidate's package metadata and exact-version feature data; it does not assume a fixed branch or package name.

## 1. Pre-driver NVIDIA GPU Unlock (`locachy-gpu-unlock`)

Some NVIDIA GPUs carry firmware speed selectors that are applied before the driver initializes. `locachy-gpu-unlock` integrates upstream [Zagitta/gpu-unlock](https://github.com/Zagitta/gpu-unlock) directly into LOCachy. Upstream's kernel module lifts that limit for the PCI IDs in its recipe table; its README states the exact effect and scope. LOCachy adds one action in Settings (`Input & Output -> NVIDIA GPU -> NVIDIA GPU unlock (gpu-unlock)` -> `Enter`) or the CLI:

```sh
locachy-gpu-unlock status [--json]
locachy-gpu-unlock install [--target all|0000:01:00.0] [--repo URL] [--branch NAME]
locachy-gpu-unlock set off|all|0000:01:00.0
locachy-gpu-unlock remove
```

How it works:

1. **A recipe, built like every local package**: `pkgbuilds/gpu-unlock` (`upstream.json`, provider `git`: the upstream repository, its branch, its packages) is the recipe. On `install`, `locachy-gpu-unlock` has `locachy_upstream` fetch the upstream recipe files at one commit through `locachy-net` (nothing is checked out or run on the host), makes that candidate the effective recipe, and runs `locachy-build -i --local gpu-unlock`: the disposable build root, the build user and the build record of every local package. The recipe's `adapter.sh` sources upstream's `PKGBUILD` with its first source pinned to that commit, and its `prepare()` inserts the PCI IDs of the patch input `extra-pci-ids.tsv` (such as `GA103(0x2460)` for RTX 3080 Ti Laptop) that upstream's `kernel/gpu_unlock/recipes.c` does not list yet, once. Upstream's own `PKGBUILD` downloads the pinned NVIDIA firmware inputs and verifies their SHA-256 checksums.
2. **Package manifest and DKMS**: `locachy-gpu-unlock` has the selected kernel's headers declared and installed via `locachy-pkg` (the build dependencies are the recipe's, installed in the disposable build root only), and records the recipe's packages `gpu-unlock-dkms` and `gpu-unlock-firmware` in `/etc/locachy/packages` with the shared locked manifest editor.
3. **Native boot ordering without modifying initramfs**: LOCachy does not bundle `nvidia` into the initramfs. After `switch_root`, process 1 calls `modules_start()` (`src/base/modload.c`), which loads `/etc/modules-load.d/*.conf` strictly before PCI `coldplug()` loads `nvidia`, and also honors `softdep` rules in `/etc/modprobe.d/`. `locachy-gpu-unlock` writes:
   - `/etc/modules-load.d/50-locachy-gpu-unlock.conf` (`gpu_unlock`)
   - `/etc/modprobe.d/50-locachy-gpu-unlock.conf` (`softdep nvidia pre: gpu_unlock` and `options nvidia NVreg_DynamicPowerManagement=0x00`, keeping the dGPU powered so RTD3 power-off does not reset unlocked speed selectors; modload merges these options with `locachy-nvidia`'s drop-in, so neither tool names the other)
   - `gpu_unlock_targets="..."` in `/etc/locachy/rc.conf`
4. **UKI kernel command line**: `locachy-boot` reads layered `gpu_unlock_targets` (`all` or comma-separated `DDDD:BB:DD.F` PCI BDFs) and appends `gpu_unlock.targets=...` to the unified kernel image command line, then rebuilds the boot image.
5. **Removal**: Pressing `Delete` twice on the Settings row (or running `locachy-gpu-unlock remove`) removes the drop-in files, clears `gpu_unlock_targets`, removes the packages and manifest entries, and rebuilds the UKI.

Power-state note: upstream `gpu-unlock` hooks S3 suspend/resume to re-apply speed selectors after sleep; it does not currently re-apply across S4 hibernation.

Driver compatibility note: upstream reports (`Zagitta/gpu-unlock` #135) show that GSP-RM itself does not prevent the unlock. The breakage on branch 595 came from NVIDIA's `NVreg_GpuInitOnProbe` default of `0` (lazy init re-latched the speed selector); branch 615+ returns the default to probe-time `AUTO`. The HP RTX 3080 Ti Laptop (`GA103`, `0x2460`) is reported working (`Zagitta/gpu-unlock` #88). One reported case (#206) had selectors reverted under the 580-series open module while the proprietary 580xx with GSP off kept them latched, which is why `580xx` stays available as a manual fallback.

## 2. Machine GPU Power Profiles (`locachy-gpu-power`)

Machine-specific discrete GPU power control is data in the machine profile, alongside display card defaults and `boot_cmdline`: `src/machines/PROFILE.conf`, installed to `/usr/local/share/locachy/machines/` and layered under `/etc/locachy/rc.conf` (a non-empty `rc.conf` value overrides the profile's). `locachy-gpu-power` names no machine, driver or module; everything comes from the profile and from the driver package's own `dkms.conf`.

### Profile Keys

| Key | Meaning |
|---|---|
| `gpu_power_method="module"` | The only method: an out-of-tree kernel module whose parameters select the power mode. Unset: the machine has no GPU power control. Any other value is an error. |
| `gpu_power_driver="PKG"` | The module's driver package, the directory `machines/PKG/` (below). |
| `driver_packages="PKG ..."` | Not a GPU key: the other driver packages this machine needs, directories `machines/PKG/` separated by spaces (below). |
| `arch="ARCH"` | Not a GPU key: the architecture the machine has, `x86_64` or `aarch64` (as `uname -m` prints it). The installer and Settings offer the profile only there; a profile without the key is offered everywhere. |
| `gpu_power_modes="A B ..."` | The modes the machine offers, in order. Names: `a-z`, `0-9` and `_`, starting with a letter, at most 32 characters, never `auto`. `auto` is always offered in addition. |
| `gpu_power_params_MODE="k=v ..."` | The module parameters of each mode (required). Each token is `name=value`: the name a C identifier, the value only letters, digits and `_ . , : + -`; a name given twice is refused. |
| `gpu_power_label_MODE="..."` | Optional English description of a mode: printable ASCII, at most 80 characters. Settings shows it next to the mode name as it is (machine data like `description=`, not translated). |
| `gpu_power_auto="performance=A balanced=B power=C ac=B battery=C"` | What `auto` resolves to: the mode mapped to the current `power_profile` (`performance`, `balanced`, `power`), otherwise the one for AC or battery. `ac=` and `battery=` are required; every target must be one of `gpu_power_modes`. |
| `module_packages_MODULE="PKG ..."` | Optional hardware driver packages tied to an optional module from `link/modules.json` (for example `module_packages_fprintd`). `locachy-pkg` installs and keeps them (and active-kernel headers whenever a `*-dkms` package is installed) only while `MODULE` is declared, and prunes them when `MODULE` is removed. |
| `boot_devicetree="FILE.dtb ..."` | Not a GPU key: the kernel package's DeviceTree files for this machine, for a board that needs one. File names without directories, separated by spaces; `*` stands for any characters. `locachy-boot` puts the matching files into the boot image and the right one is chosen at boot ([ARCHITECTURES.md](ARCHITECTURES.md)). |

`gpu_power_mode` (the default mode) and `nvidia_powerd` are ordinary layered keys a profile may set too. A profile that breaks any of these rules is refused with a clear error: `status` reports it in `error`, and `apply` fails before changing anything.

### Driver Packages

Every subdirectory `src/machines/PKG/` with a `dkms.conf` is an out-of-tree kernel module in standard DKMS form: a `dkms.conf` with `PACKAGE_NAME`, `PACKAGE_VERSION` and `BUILT_MODULE_NAME[0]`, plus its sources, and patches in `patches/` where it has any. `make.sh` installs every `machines/*.conf` and every such directory (folders 755, regular files 644; symlinks and other kinds are left out); a subdirectory that is neither a driver package nor a device-firmware package is reported and skipped.

A profile names the ones its machine needs in `driver_packages`, and the one with GPU power modes in `gpu_power_driver`. Both go through the same code (`locachy_drivers.py`), which reads only the three keys above, with a strict reader: one `KEY="value"` or `KEY=value` line each with a plain value; `dkms.conf` is never sourced as shell. It:

1. copies each named package (regular files only) to `/usr/src/PACKAGE_NAME-PACKAGE_VERSION`. A copy whose sources differ is replaced and its module built again; one that was deleted is written back;
2. puts the package's `modules-load.conf`, if it has one, in place as `/etc/modules-load.d/50-locachy-PACKAGE_NAME.conf`. A package needs one only when its module must be loaded early or no device alias loads it; all others are loaded for their device at start;
3. builds and installs the module with DKMS for every installed kernel that has its headers and does not have the module yet. The module installed before stays until the new one is built. A kernel without headers is named, and nothing is built for it. A kernel that the package's `BUILD_EXCLUSIVE_*` lines rule out is reported as not needing it. After a kernel update, the running kernel's old module tree, which LOCachy keeps until the restart, is left as it is;
4. removes the packages it registered before that the profile no longer names, and the older version of a package once every kernel with headers has the new one and no kernel without headers still uses the older: the DKMS registration with the modules built from it, the `/usr/src` copy and the load list.

A failed build is reported with DKMS's reason and the path of its log. The module that worked before stays, the other packages, the boot image and the update go on, and the build is tried again the next time. `locachy-pkg sync` repeats the reason as its last line and then exits with status 1; an installation, `locachy-pkg install` and a change of kernel do not fail because of it.

What is registered is recorded in `/var/lib/locachy/driver-packages`, one package version and its `machines/` directory per line. A newly built module is used from the next start; only `locachy-gpu-power apply` loads its module at once.

This runs at installation and after every LOCachy update or rebuild (`make.sh`, before the boot image is made), whenever `locachy-pkg` syncs, installs or removes host packages or changes the kernel (Settings runs `locachy-pkg sync` when a changed machine profile names other driver packages), and in `locachy-gpu-power`. The GPU power driver is only taken once `locachy-gpu-power apply` has run or DKMS has any version of it; from then on it is kept current with the others until `remove`. A kernel installed later gets the registered packages from DKMS's own pacman hook. A profile that names a driver package also declares `dkms`: `locachy-pkg` installs it with the boot kernel's headers, brings the headers of another kernel chosen in Settings, and keeps the headers of every declared kernel as long as DKMS is needed.

### Applying GPU Power

When `apply` succeeds it records the applied module and package in `/var/lib/locachy/gpu-power.json` through the shared locked writer (`locachy_config.py`). An unreadable or malformed record is reported as an error, never guessed. `apply`:

1. if a previously applied module is recorded and differs from the new profile's module, unloads it with `rmmod` when it is still loaded (`/sys/module/MODULE` exists, with `-` as `_`, as the kernel names it), logging the unload and recording it for `status`. If `rmmod` fails (for instance because the module is in use), `apply` reports why, leaves the record intact (with `unload_error`) so the next `apply` or `remove` retries, and stops before touching any driver package;
2. brings the driver packages up to date as above, the GPU power driver included (through `locachy-pkg sync` first when DKMS is not installed). If there is no module to load for the running kernel, `apply` stops with the reason and leaves the loaded one as it is;
3. writes `/etc/modprobe.d/50-locachy-PACKAGE_NAME.conf` (`options MODULE PARAMS` of the effective mode), starting with the line `# Managed by locachy-gpu-power`, and removes any other `modprobe.d` file carrying that line;
4. changes the running module: `modprobe -r MODULE` when `/sys/module/MODULE` exists (loading a loaded module keeps its old parameters), then `modprobe MODULE PARAMS`, and records the applied module and package in `/var/lib/locachy/gpu-power.json`;
5. syncs `service_nvidia_powerd` with `nvidia_powerd`.

On a machine without `gpu_power_method`, `apply` unloads any previously applied module that is still loaded (leaving the record to retry if `rmmod` fails), removes its driver package and the managed `modprobe.d` file, and syncs `nvidia-powerd`; `apply MODE` is refused there.

`remove` deletes the managed `modprobe.d` file and disables `service_nvidia_powerd` (`nvidia_powerd="0"`), unloads the applied module recorded in `/var/lib/locachy/gpu-power.json` with `rmmod` (keeping the record on failure so a later call retries), and removes the GPU power driver's package, whatever the profile names now. The packages in `driver_packages` stay.

### Adding a Machine

Write `machines/PROFILE.conf` with the keys above (besides `description=`, `brand=` and its other hardware defaults). If it needs a kernel module that its kernel package does not have, or has in a broken form, add `machines/PKG/` in DKMS form and name it in `driver_packages`, or in `gpu_power_driver` when the module sets GPU power modes. State in its `dkms.conf` where the source comes from and when the package can be dropped, give a changed package a new `PACKAGE_VERSION`, and limit it to the kernels it is for with DKMS's `BUILD_EXCLUSIVE_*` keys. Data udev looks up by hardware, such as an accelerometer's mount matrix that systemd does not have or has wrong, goes in `machines/PROFILE.hwdb` (hwdb(7)); `make.sh` installs the entries of all profiles, and each applies to the hardware it names, whatever profile is selected. No code changes: Settings, `locachy-gpu-power`, `locachy_drivers.py` and `make.sh` take all of it from there.

### Example: HP OMEN 17-ck1xxx (`hp-omen-17-ck1.conf`)

Board `8A1A` (Intel i9-12900HX + NVIDIA RTX 3080 Ti Laptop):

- `display_card="xe"`, `extdisplay_card="xe"` — keeps the direct framebuffer and extended display on the Intel iGPU without waking the dGPU.
- `boot_cmdline="i915.force_probe=!4688 xe.force_probe=4688"` — hands PCI ID `0x4688` to the `xe` driver (`i915` is excluded for it). (`locachy-boot` layers `boot_cmdline` from the active machine profile unless overridden in `/etc/locachy/rc.conf`, and permits `!` for `force_probe` exclusions. `nouveau` and `nvidia-drm` options stay in `locachy-nvidia`'s `/etc/modprobe.d/40-locachy-nvidia.conf`, so switching NVIDIA to `off` leaves the dGPU unblocked.)
- `gpu_power_method="module"`, `gpu_power_driver="hp-omen-gpu"`, `gpu_power_mode="full"`, `nvidia_powerd="1"` — sets the BIOS WMI GPU power modes through the in-tree driver package `src/machines/hp-omen-gpu/` (module `hp_omen_gpu`, parameters `ctgp`, `ppab`, `dstate`; drop-ins `50-locachy-hp-omen-gpu.conf`), raising the RTX 3080 Ti Laptop from the 115 W factory cap to 150 W cTGP and up to 175 W with Dynamic Boost (`nvidia-powerd`).

`hp_omen_gpu` calls the same HP BIOS WMI query as upstream `hp-wmi` (`GUID 5FB7F034-2C63-45E9-BE91-3D44E2C707E4`, `HPWMI_GM 0x20008`, query `0x21` read / `0x22` write), always reads back and preserves `gpu_slowdown_temp` verbatim, exports no `MODULE_ALIAS`, and leaves no polling daemon or background timer running.

The modes this profile declares (`gpu_power_modes="full ctgp stock eco"`):

| Mode | `gpu_power_params_MODE` | Meaning |
|---|---|---|
| `full` | `ctgp=1 ppab=1 dstate=1` | 150 W cTGP + PPAB Dynamic Boost (+25 W, to 175 W), D1 100% |
| `ctgp` | `ctgp=1 ppab=0 dstate=1` | 150 W cTGP fixed, D1 100% |
| `stock` | `ctgp=0 ppab=0 dstate=1` | factory 115 W TGP, D1 100% |
| `eco` | `ctgp=0 ppab=0 dstate=2` | factory TGP, D2 50% |

With `gpu_power_auto="performance=full balanced=ctgp power=eco ac=ctgp battery=stock"`, `auto` is `full` under `power_profile="performance"`, `ctgp` under `balanced`, `eco` under `power`, and otherwise `ctgp` on AC and `stock` on battery.

### Example: Lenovo IdeaPad Duet Chromebook (`lenovo-duet-krane.conf`)

`driver_packages="mt8183-uart mtk-auxadc-thermal"`, both for this board's MediaTek MT8183 on `aarch64` only. Both build and install with DKMS; what they do on the tablet itself has not been checked yet.

- `mt8183-uart` is for Bluetooth. The kernel's own UART driver (`8250_mtk`) has the flow control registers at addresses this chip does not use, so the flow control Bluetooth needs does not work. The package is that driver with the right addresses, without DMA, and takes over only the UART that has a device on it. It can go once the kernel's driver has the MT8183's addresses.
- `mtk-auxadc-thermal` is for the CPU temperature, which the kernel needs to slow a hot CPU down. It is the kernel's own driver, which the `linux-aarch64` package leaves out. DKMS skips it for a kernel that has the driver (`CONFIG_MTK_SOC_THERMAL`).

Starting the tablet needs neither: when a build fails, only Bluetooth or the CPU temperature is affected. `dkms status` lists what is built for which kernel.

### Settings and CLI

Settings exposes two rows under `Power & Battery -> NVIDIA GPU power`:

- **GPU power mode** (`gpu_power_mode`): cycles through `auto` and the profile's modes, read from `locachy-gpu-power status --json`, each shown as its name with its label, e.g. `full (cTGP 150 W + Dynamic Boost to 175 W)`; `auto` shows `Auto (follow power profile)`. Without a method the row shows `not on this machine`; with a refused profile, `profile error`, and adjusting the row shows the error; when the status gives no modes at all (the tool missing), `unavailable`. A configured mode the profile does not offer also shows `profile error`; the next step from it is `auto`. While the mode is `auto`, changing `power_profile` applies it again (`gpu-power-apply`).
- **NVIDIA Dynamic Boost (nvidia-powerd)** (`nvidia_powerd`): toggles `service_nvidia_powerd="/usr/bin/nvidia-powerd"` under process 1 when `/usr/bin/nvidia-powerd` is installed.

Choosing a machine profile in Settings (`System -> About This System -> Machine profile`) applies GPU power (`gpu-power-apply`) when the new or the previous profile has a `gpu_power_method`, so a previous driver goes, syncs the host's packages (`pkg-sync`) when `driver_packages` changes, which builds the new machine's drivers and removes the old one's, and fails with the reason when a driver could not be built, and rebuilds the boot image when `boot_cmdline` or `boot_devicetree` changes.

CLI interface:

```sh
locachy-gpu-power status [--json]
locachy-gpu-power apply [auto|MODE]     # MODE: one the machine profile offers
locachy-gpu-power nvidia-powerd on|off
locachy-gpu-power remove
```

`status --json` reports `method` (`none` when unset), `driver`, `module`, `modes` (a list of `{name, label, params}`), `mode`, `effective_mode`, `params` (the effective mode's parameters), `module_loaded`, `modprobe_configured`, `applied_module`, `applied_package`, `applied_module_loaded`, `unloaded_module` (the previously applied module unloaded by the last switch or removal), `stale_module` (a previously applied module that still differs from the active profile and is loaded or failed to unload), `unload_error`, `error` (empty when the profile and applied-state record are valid; the exit status is 1 otherwise), `nvidia_powerd`, `nvidia_powerd_service` and `nvidia_powerd_available`.
