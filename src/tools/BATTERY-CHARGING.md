# Adaptive Battery Charging

[中文](BATTERY-CHARGING.zh.md)

Adaptive Charging under **Settings → Power & Battery** is off by default. The
manual start and stop thresholds remain available. On supported hardware,
adaptive mode follows ChromiumOS `powerd`'s Adaptive Charging framework: the
`ADAPTIVE_CHARGING_20230314` model and its `ExamplePreprocessor` configuration.
`battery-history` runs that model locally in pure C; no Python or TensorFlow
runtime is involved. It uses local charging history to recognize prolonged use
on AC, holds the battery near 80% rather than keeping it full, and resumes
charging to 100% before the predicted unplug time. It does not deliberately
drain a battery that is already above the target. Without enough history or
verified model files, normal and configured manual charging stay in effect.

**Charge to Full Now** temporarily requests 100% while connected to AC on
supported hardware, in both manual and adaptive modes. It changes neither the
manual settings nor the learned history. The request ends when unplugged or at
its displayed deadline (at most 24 hours). The driver may still delay charging
because of its firmware policy or temperature limits.

## Model Files

The ChromiumOS model files are never shipped in the LOCachy source tree or in
the ISO. They are downloaded only after the user explicitly opts in
(`battery_charge_adaptive="1"`).

- **Pins.** `src/link/battery-adaptive-manifest.json` (installed as
  `/usr/local/share/locachy/battery/manifest.json`) is the only place the pins
  are written. `src/progs/battery-model-pins.h`, which `battery-history` and
  Settings compile in, is generated from it by
  `locachy-battery-model emit-header` and is never edited by hand;
  `test-battery-model.py` fails when the header differs from the generated
  output. The manifest pins two files:
  - `mlservice-model-adaptive_charging-20230314.tflite`: 124,324 bytes
  - `mlservice-model-adaptive_charging-20230314-preprocessor.pb`: 31,082 bytes

  Each file is also pinned to an exact SHA-512 digest. The download source is
  ChromiumOS's distfiles mirror (`storage.googleapis.com/chromeos-localmirror/distfiles/`).
- **Fetch.** The only download path is the system job `battery-model-fetch`
  (no arguments; see [JOBS.md](JOBS.md)), which runs
  `locachy-battery-model fetch` as root. The helper downloads each file over
  HTTPS with `curl` inside the `locachy-net` network namespace, as the
  unprivileged user `nobody` (uid and gid 65534, no supplementary groups,
  `no_new_privs`). Downloads are limited to HTTPS (TLS 1.2 or later, with
  redirects only to HTTPS) and to the pinned size. Both files are downloaded to
  staging, and each must match its pinned size and SHA-512 before either is
  installed. `manifest.installed.json` is written beside them afterwards.
- **Location.** Verified files live in `/var/lib/locachy/battery/model/`.
- **Remove.** The system job `battery-model-remove` runs
  `locachy-battery-model remove` as root, with no network access. It deletes the
  two model files, the install record and any leftover staging files. Turning
  adaptive charging off does not delete the files; the removal job does.
- **Reload.** After a fetch or remove changes the files, the helper sends
  `SIGHUP` to `battery-history` itself (found through
  `/var/lib/locachy/battery/service.pid`), so the new state applies at once.
  Saved settings need no signal: the service watches `rc.conf` and reloads
  when it is replaced.
- **Offline checks.** `locachy-battery-model status [--json]` and
  `locachy-battery-model verify` check the installed files locally and make no
  network connection.

`battery-history` never downloads anything. It verifies the files itself on
startup, on reload, and at each adaptive evaluation.

## Fail-Closed Verification

Adaptive control runs only when both files pass every check. Each must be a
regular file (not a symbolic link, FIFO or directory) of exactly its pinned size,
its SHA-512 must match the value compiled into `battery-history`, and both the
TFLite FlatBuffer and the preprocessor protobuf must parse within the supported
subset (FLOAT32 tensors, FULLY_CONNECTED and SOFTMAX operators).

If any requirement is not met, adaptive control applies no hold level and never
lowers the charge limit. It restores the manual limits, or the thresholds saved
before adaptive control took over. Those saved values sit in a hidden
`.charge-*` file under `/var/lib/locachy/battery/` until they are restored. The
states are:

- `model-missing`: adaptive is on, but one or both model files are absent.
- `model-invalid`: a model file or the model directory is a symbolic link, is not
  a regular file, has the wrong size, fails SHA-512, or does not parse. When one
  file is missing and the other is invalid, the state is `model-invalid`.
- `unsupported`: no usable control, the current limit did not stop charging,
  or adaptive charging needs exactly one inserted system pack with a usable
  serial number (not empty, `0`, or `unknown`). Manual controls do not require
  a serial number and apply to each pack that has its own control.
- `error`: the saved settings, pack identity or hardware write/readback could
  not be checked. A present but unreadable or malformed threshold file blocks
  fallback to another interface. A reported stop threshold of zero is not used
  as a charge target.

## How the Service Controls Charging

Settings and the service select the same Linux interfaces, in this order:

1. **Kernel charge thresholds:** `charge_control_end_threshold`, with the
   start threshold where available. Hardware enforces them without the daemon.
2. **Embedded controller sustainer:** charge-control command version 3 or 2
   through `/dev/cros_ec`. The service reads back the percentage pair; full
   charge disables the sustainer. It does not bypass kernel threshold controls
   or use the raw controller when a conflicting charge-limit command is present.
3. **Kernel charging switch:** `charge_behaviour` with `auto` and
   `inhibit-charge` and exactly one bracketed active mode.
4. **Write-only embedded controller:** version 1 requests normal or idle mode.
   A successful command is not a readback. The service reports an observed
   hold only when battery status and current indicate charging has stopped.
5. **Charge current limit:** the service saves the configured current, writes
   zero, and checks both readback and the battery. If zero is rejected or fails
   to stop charging, it restores the previous current and reports unsupported.
6. **Charging profile:** `charge_types` with `Standard` and `Long_Life`. A
   manual cap below 100% or an adaptive hold selects the longevity profile;
   100% or the top-up phase requests Standard. The device sets the profile's
   charge rate and any ceiling; Settings does not report a numeric cap.

The character-device and shared-charger controls are used only with one system
pack. Their release records belong to the controller, not to a battery; the
service retries release on topology changes and after a restart. Pack-local
settings are restored only for the matching battery; when a different pack is
inserted the service releases the hold without applying another pack's settings.
A start-only threshold is available manually, but cannot implement adaptive
charging or a full-charge override. Drivers may round thresholds; the Settings
page shows the effective stop threshold alongside the request when they differ.

Software limits pause charging at the stop threshold and release it at the start
threshold (five points lower by default). The service restores the saved current
on release, capped at a new maximum when the maximum dropped; it does not alter
an unowned zero. Restoring current allows charging but does not establish a 100%
limit or that the battery has begun charging. Software holds are released on AC
loss, before sleep, and on exit; `--once` does not engage them. Polling is faster
only near a software cap or while checking a newly applied hold.

## Pre-Sleep Acknowledgement

The sleep hook `/usr/local/lib/locachy/system-sleep/battery-history`
(`src/link/battery-sleep-hook`) runs before and after each sleep, as process 1
runs every hook in that directory (`pre` or `post`, then the sleep asked for,
with `SYSTEMD_SLEEP_ACTION` set). On `pre` it reads the service's pid from
`/var/lib/locachy/battery/service.pid` (written when the service starts,
removed when it stops), removes `suspend-ack`, sends `SIGUSR1`, and waits up
to 8 seconds (process 1 allows 10) for the answer. It exits 0 on `ok` or when
the service is not running, and 1 on `error`, when the service cannot be
signalled, or when no answer comes in time; process 1 logs a failed hook.
`post` sends `SIGUSR2` to end the pause, even if entering sleep failed. The
service does not engage a new hold between the two hooks. It can also detect a
resume using the boot clock if the post signal is lost. A release failure is
reported but does not prevent sleep; an unconfirmed release on service exit
produces a nonzero exit status.

On `SIGUSR1` the service releases software charging controls, runs the
suspend step of the adaptive controller, flushes buffered samples and
history, and then replaces `/var/lib/locachy/battery/suspend-ack` atomically
with one line:

```
<pid> <seq> ok
<pid> <seq> error
```

`pid` is the service's process id and `seq` counts the `SIGUSR1` requests it
has completed. `ok` means releases were accepted, with readback where the
interface provides it. `error` means a release could not be completed: the
reason and slot are logged and that slot's state becomes `error`.

## Controller Criteria

The controller is a port of ChromiumOS `powerd`'s `ChargeHistory` and
`AdaptiveChargingController`. LOCachy does not request force-discharge or
independently select a slow-charge rate.

- **Hold level:** `max(80%, current percent)`. When a start threshold exists, it
  is the end threshold minus 5. A battery that is full, or at 96% or above, does
  not begin a hold.
- **Eligibility:** at least **14 days** of retained history, and a combined
  full-plus-hold share of AC time of at least **50%** (`>= 0.5`). Until both are
  met, the state is `learning` and ordinary charging applies.
- **Prediction:** 201 features built from local history (durations floored to
  15-minute intervals) feed the
  9-bucket unplug-time model on AC plug-in and about every 30 minutes after. The
  bucket probabilities are summed from bucket 0 until the total reaches
  **>= 0.35**.
- **Delay cap:** measured from the start of holding, the predicted time until
  unplug is capped at the **30th percentile** of completed AC session durations.
- **Finish:** **2 hours** before the predicted (or capped) unplug time, charging
  resumes toward full. The state is `top-up`.
- **Retention:** up to **30 days** of daily summaries and **50** completed AC
  sessions per pack, saved to `/var/lib/locachy/battery/charge-history-<pack_id>.bin`
  only while adaptive charging is enabled.

For top-up and Charge to Full Now, kernel threshold controls receive 99% start
and 100% stop where available; other interfaces remove the hold or request the
standard profile.

## Charge States

`battery-history` writes each battery's state to `/var/lib/locachy/battery/charge-status`:

| State | Meaning |
|---|---|
| `manual` | Adaptive charging is off. Manual limits, if any, apply. |
| `full` | Charge to Full Now is active on AC. |
| `model-missing`, `model-invalid`, `unsupported`, `error` | See Fail-Closed Verification. |
| `on-battery` | AC is offline. |
| `learning` | The eligibility criteria are not yet met. |
| `hold` | Holding near the hold level. |
| `top-up` | Charging was held during this AC session and has resumed toward 100%. |
| `inactive` | Adaptive charging is on and AC is online, but no hold is active: for example, the battery was at 96% or above before a hold began, the predicted unplug is too soon for a hold, the prediction failed, or the AC state is unknown. |

## History and Clock Changes

Sleep, shutdown, and missing AC samples are not evidence that the machine stayed
plugged in. Wall-clock steps are checked against monotonic boot time. The service
does not wake a sleeping machine just to change the charge target. Older history
without verified AC data is shown, but it does not train the policy.

AC comes from the shared power-supply reader (`src/base/power-supply.c`):
`Mains`, `USB*` and `Wireless` supplies count unless their `scope` is `Device`,
and any positive `online` value (USB PD reports 2) is online. An unreadable
`online` on such a supply makes the AC state unknown, never offline.

The curves show the last 7 days. The history files of a pack that has been
removed (`<pack>.tsv`, `<pack>.meta`, `charge-history-<pack>.bin` and its
`.charge-*` baseline) are kept until they are deleted by hand; the service
never deletes them on its own.

## Configuration

- `battery_charge_adaptive="0"`: set to `"1"` to opt in on supported hardware.
- `battery_charge_start` and `battery_charge_end`: saved manual limits, in percent.
- `battery_charge_full_until`: temporary deadline written by **Charge to Full Now**,
  not a setting to keep as a permanent charge limit.

Turning adaptive mode off restores manual limits or the thresholds that were in
force before adaptive charging took control. Battery readings, history curves and
existing manual controls remain available where supported.

Software tests cover the pure-C inference engine (`test-battery-tflite.c`), the
controller state machine (`test-battery-controller.c`), the manifest and
downloader checks (`test-battery-model.py`), and charging control through
simulated power-supply files and an in-process ioctl fixture
(`test-battery-adaptive.c`). These tests do not establish how any particular
machine responds to a charging command.
