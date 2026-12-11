# Machine Device Firmware (`locachy-firmware`)

[中文](MACHINE-FIRMWARE.zh.md)

LOCachy supports declarative, per-machine device firmware packages alongside
machine profiles in `/usr/local/share/locachy/machines/`. A machine profile
names its firmware packages; each package declares its stock checksum, patch
variants, configuration conditions, and flasher metadata. Neither `locachy/`
nor the installed system ships proprietary `.bin` firmware blobs — the user
imports a verified local stock image before any variant can be built or
flashed.

## Design rules

- **No proprietary `.bin` blobs in `locachy/`.** Firmware packages contain
  metadata and patch declarations (`firmware.conf`), never redistributed vendor
  binaries.
- **Generic framework.** Production code names no machine, controller, or
  firmware package. Everything comes from `machines/<profile>.conf` and
  `machines/<pkg>/firmware.conf`.
- **Never auto-flashed.** Neither boot, `settings --apply`, nor changing a
  setting in `/etc/locachy/rc.conf` ever flashes a device. Flashing happens
  only when the user explicitly confirms the package, variant, and full
  SHA-256, and executes through `locachy-jobs` under `/run/locachy/firmware.lock`.

## Machine profile and package layout

A machine profile (`src/machines/<profile>.conf`, installed to
`/usr/local/share/locachy/machines/`) declares one or more space-separated
firmware package directories:

```sh
device_firmware="<pkg> ..."
```

Each package lives in `src/machines/<pkg>/` and carries a `firmware.conf` file
read with a strict `KEY="value"` parser (never sourced as shell):

| Key | Meaning |
|---|---|
| `description` | Short English description of the device firmware package. |
| `flasher` | Flasher command or backend used to probe, dry-run, and write the device. |
| `ac_required` | Whether AC power must be connected before flashing (`1` / `0`). |
| `stocks` | Optional space-separated list of supported stock firmware revision IDs (for devices shipped with multiple vendor firmware versions). When set, use the per-revision `_<rev>` keys below instead of bare `stock_sha256` / `sha256_<v>`. |
| `stock_sha256` / `stock_sha256_<rev>` | Required lowercase 64-character SHA-256 digest of the unmodified vendor stock image (must be unique across all declared revisions). |
| `stock_size` / `stock_size_<rev>` | Exact size in bytes of the unmodified stock image (`stock_size` acts as the default when `stock_size_<rev>` is omitted). |
| `stock_label` / `stock_label_<rev>` | Optional short human-readable label for the stock revision (defaults to `<rev>` when `stocks` is set). |
| `source_note` | Short note explaining where the user obtains the stock image (for example, the vendor update package or an existing backup). |
| `variants` | Space-separated list of variant names offered by the package (must include `stock`). |
| `label_<v>` | Short English label shown next to variant `<v>` in the UI and CLI. |
| `patch_<v>` / `patch_<v>_<rev>` | Byte-patch specification applied to the stock image to produce variant `<v>`, using `0xOFFSET:OLD->NEW` entries (forbidden for `stock`). Every `OLD` byte is checked against the stock image before patching. |
| `sha256_<v>` / `sha256_<v>_<rev>` | Required lowercase 64-character SHA-256 digest of the resulting image for variant `<v>` (one explicit digest per supported stock revision when `stocks` is set). |
| `hw_id_<v>` / `hw_id_<v>_<rev>` | Optional expected live hardware version ID reported by `flasher --check` (`HW_ID\t<id>`) when variant `<v>` is running on the device (must be unique per variant within a stock revision). When declared, `device-flash` verifies the live ID both before flashing (refusing unknown hardware batches) and after flashing (confirming the target variant booted). |
| `hw_id_recovery` | Optional space-separated live hardware IDs representing a blank/interrupted recovery bootloader state; allowed before flashing only when restoring the `stock` variant. |
| `when_<v>` | Optional condition (`KEY=val1|val2`, comma-separated for multiple keys; an empty option matches an unset or empty key) evaluated against the active layered `rc.conf` to show which variant matches the current system configuration. |

### Installation by `make.sh`

`make.sh` installs every `src/machines/*.conf` file and every `src/machines/*/`
package directory that contains either `dkms.conf` or `firmware.conf` into
`/usr/local/share/locachy/machines/`:

- Directories are installed with mode `0755`.
- Regular files are installed with mode `0644`.
- Symlinks and any other non-regular entries are skipped.
- Subdirectories containing neither `dkms.conf` nor `firmware.conf` are
  reported and skipped.

## Local stock import and verification

Before a package can be checked or flashed, the user supplies a local copy of
the vendor stock image:

- The import job (`fw-device-import`) receives a spooled copy of the file
  accepted by `locachy-jobs` (regular file, `O_NOFOLLOW`, verified by size and
  SHA-256 before execution; see [JOBS.md](JOBS.md)).
- `locachy-firmware device-import` hashes the image and matches it uniquely
  against the declared `stock_sha256` / `stock_sha256_<rev>` entries, checks
  its exact byte size against `stock_size` / `stock_size_<rev>`, and validates
  the image with the package's flasher in `--dry-run` mode. Unknown stock
  revisions are always rejected rather than heuristically patched.
- Only after every check passes is the image stored at:
  ```
  /var/lib/locachy/firmware/<pkg>/stock.bin
  ```
  with mode `0600` owned by `root:root`.
- Any subsequent variant build reads `stock.bin`, re-hashes it to re-verify its
  exact stock revision and `stock_size`, verifies every `OLD` byte in that
  revision's `patch_<v>` / `patch_<v>_<rev>`, applies the patch, and verifies
  the output digest against `sha256_<v>` / `sha256_<v>_<rev>` before passing
  the image to the flasher.

## TUI, CLI, and system jobs

### `firmware` TUI ("Machine Firmware" tab)

The `firmware` program exposes a **Machine Firmware** tab listing every
firmware package declared by the active machine profile's `device_firmware`
key, its import status (including the matched stock revision once verified),
the variant matching current `rc.conf` (`when_<v>`), and all available
variants.

- Importing a stock image prompts for a local path and submits
  `fw-device-import`.
- Checking a device submits `fw-device-check` (read-only device probe; never
  writes flash).
- Flashing a variant always opens an explicit confirmation dialog showing the
  package name, selected variant, verified stock base revision (when named),
  and full 64-character SHA-256 digest of the image to be written. Only after
  explicit confirmation does it submit `fw-device-flash`.

### CLI (`locachy-firmware`)

```sh
locachy-firmware device-list
locachy-firmware device-info <pkg> <variant>
locachy-firmware device-import <pkg> <file>
locachy-firmware device-check <pkg>
locachy-firmware device-flash <pkg> <variant>
```

### System jobs (`locachy-jobs`)

All mutating and hardware-accessing device-firmware actions run through
`locachy-jobs` in the **`firmware`** domain (serialized under
`/run/locachy/firmware.lock`, outside `/run/locachy/pkg.lock`):

| Job kind | Command | Notes |
|---|---|---|
| `fw-device-import` | `locachy-firmware device-import` | Spools `<file>` at acceptance into `/run/locachy/jobs/ID.input` (0600, root); verifies `stock_size`, `stock_sha256`, and `--dry-run` before installing `/var/lib/locachy/firmware/<pkg>/stock.bin`. |
| `fw-device-check` | `locachy-firmware device-check` | Runs the package's read-only device probe (`--check`) without writing flash; when the flasher prints `HW_ID\t<id>`, records the verified live ID in `/var/lib/locachy/firmware/<pkg>/last-check.json` (`0600`) and reports which variant is currently running. |
| `fw-device-flash` | `locachy-firmware device-flash` | Re-verifies stock, live pre-flash `HW_ID` (when `hw_id_*` is declared), patch, `sha256_<v>`, AC power (`ac_required`), writes to the device, and re-checks post-flash `HW_ID` to confirm the target variant booted. |

See [JOBS.md](JOBS.md) for the full job queue specification, spooling rules,
and shutdown wait behavior.

## Example: GPD Pocket 3 touchpad (`machines/gpd-pocket3-touchpad/`)

The GPD Pocket 3 built-in touchpad reports to Linux as a standard USB HID
mouse rather than a touchpad, synthesizing taps into `BTN_LEFT` inside its
controller firmware (see [TOUCHPADS.md](TOUCHPADS.md)). Because libinput
cannot intercept taps synthesized in hardware, disabling tap-to-click while
keeping the physical mouse buttons requires a controller firmware variant.

The machine profile declares `device_firmware="gpd-pocket3-touchpad"`, and
`machines/gpd-pocket3-touchpad/firmware.conf` defines two variants built from
the user-imported stock image (revision `a305a108`):

- **Pointing-only variant** (`when_<v>` matches `touchpad_clicks=pointing`):
  applies the 2-byte patch `0x14d5:d1->e0 0x0e9c:12->92` to the verified stock
  image — disabling hardware tap-to-click while keeping pointer movement and
  physical buttons working, and tagging the controller's read-only I2C version
  register (`0x1D`) as `92` (`hw_id_notap_a305a108="92"`) so live hardware
  checks distinguish it unambiguously from stock (`12`), verified against its
  `sha256_<v>_<rev>`.
- **Stock recovery variant** (`when_<v>` matches `touchpad_clicks=tap|press`,
  or when `touchpad_clicks` is unset/default): writes back the unmodified
  verified `stock.bin` (`hw_id_stock_a305a108="12"`) to restore factory tap
  behavior; `hw_id_recovery="00"` allows `stock` recovery if a previous flash
  was interrupted, while blocking patched variants on unknown factory versions.

Changing **Settings → Input & Output → Mouse & Touchpad → Touchpad Clicks**
updates `touchpad_clicks` in `/etc/locachy/rc.conf` and changes which variant
matches in **firmware → Machine Firmware**, but never flashes the controller
automatically; the user opens `firmware`, reviews the package, variant, and
full SHA-256, and confirms `fw-device-flash` explicitly.
