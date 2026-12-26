# LOCachy idle screen power and display ownership

[中文](DISPLAY-POWER.zh.md)

## Independent controls

- **Security & Privacy → Screen Locking → Auto-lock** controls idle locking and the lock before lid sleep or critical-battery hibernation. Its saved idle delay is `lock_after`, ten minutes by default; `0` disables only idle-triggered locking. After an idle lock, **Unlock without password within** (`lock_grace`, 5 seconds by default; `0` asks immediately) lets input unlock without authentication. It does not apply to the lock key, lid, sleep, critical-battery or high-threat lock. The delays remain configured when Auto-lock is off. High threat refuses the off setting and disables the grace.
- **Power & Battery → Display → Automatic display-off** controls only blanking the displays. `auto_blank="1"` enables it; missing or `0` means off. `blank_after` is the independently stored delay in minutes, from 1 to 60 (default 5). Invalid/missing values use the default, not zero. Changing or disabling the timer does not discard the stored delay.
- The two idle deadlines are independent. Input wakes the display but does not authenticate or unlock a locked session. Display-off does not suspend the machine or alter brightness, lid behaviour, or a manual lock request. Existing Wayland idle inhibitors keep both shared-desktop timers off while their work continues.
- **Brightness** never goes below 1 % (or one step, on a panel with fewer than 100), whichever way it is set: keys, the Control Center, Settings, or the level restored at boot. A PWM backlight at its lowest step can be as good as dark. As in gnome-settings-daemon, 0 is allowed only on a `raw` backlight with fewer than 99 steps; the backlight a machine profile names (`backlight_hidraw`) also goes down to 0. The level is kept as a percentage in `/var/lib/locachy/brightness`; a 0 kept by an older version comes back as 1 %.

## Keep awake

**Keep awake** in the Control Center keeps the screen on, as `caffeinate` does on macOS. While it is on, the screen does not turn off by itself and does not lock by itself. This applies at Home, on the shared desktop and in direct framebuffer programs. The Control Center's button in the top bar (**Ctrl**) is then lit and reads **Awake** while the Control Center is closed.

- The machine never goes to sleep because nobody uses it, with or without Keep awake. It sleeps when you or a program ask for it (the power button, Home's sleep), and when the lid closes with no other screen connected, on mains power too. At `battery_critical` percent or less it hibernates, or powers off, only while the battery is discharging. Keep awake changes none of these.
- For one second after waking, the power button does nothing. The press that woke the machine is reported by some keyboard controllers only once it is awake, and would put it back to sleep, or do whatever else `power_button` says.
- **Lock** works as always. If you lock the screen yourself, the lock screen stays lit too.
- It stays on until you turn it off or the machine starts again. An update that replaces process 1 in place does not end it.
- Turning it off starts both idle timers again from zero. It cannot be changed while the screen is locked.
- Process 1 keeps the state. The file `/run/locachy/keep-awake` exists while it is on. A program asks for a change by sending `keep-awake` with `on`, `off` or `toggle` on its control link.
- To hide the button, turn **Keep awake** off under **Settings → Appearance & Apps → Control Center → Control center items**, or remove `awake` from `control_center_items` ([Control Center](TABLET.md#shared-control-center-control_center_items)). If you changed that list before Keep awake existed, the button is not in it; turn it on there.

## Output ownership

Process 1 uses the connectors' DRM DPMS property only while it owns DRM and only restores outputs it powered down. An active extended-display task is explicitly excluded: the user may be entering a pairing code, and a paired session holds the existing live-link lock deferral. No output lease is changed and the sender connection is not stopped, restarted, or awakened as a side effect.

While labwc owns DRM, its trusted `labwc-control` uses the compositor's output-power protocol. The helper records only outputs whose power it changed, restores those on pointer/keyboard activity or seat release, and does not change saved monitor modes or positions. A lost power controller returns control to process 1 rather than leaving a knowingly black session. The output power protocol is not exposed to sandboxed containers.

## Power profile and zram

Both are rc.conf keys, written by make.sh only in an old rc.conf that lacks them:

- `power_profile` (**Settings: Power & Battery**): `auto` (battery power saving,
  AC balanced; the default), `power`, `balanced` or `performance`. It sets the
  CPU's energy preference, or its frequency governor when the driver has none,
  and the ACPI platform profile.
- `zram`: `"1"` (the default) keeps compressed swap in RAM on `/dev/zram0`, above
  the disk swap, when the machine has at least 512 MiB of RAM; `"0"` turns it
  off. It is turned off before hibernation, so the hibernation image goes to the
  disk swap (`teardown_zram_swap` in `init/init.c`).

Status: `init/init.c` applies `power_profile` (`apply_power_profile`). It writes
the CPU `energy_performance_preference` (intel_pstate or amd_pstate), for a CPU
without one its `scaling_governor` (`performance` for that profile, else
`schedutil`, or `ondemand` where that is not offered, or `powersave` where the
driver has only its own two), and the ACPI
`platform_profile` when the setting changes and on an AC/battery change, and
re-applies it on SIGHUP. Not verified on hardware yet.

## Hooks around a sleep

Process 1 runs every executable in `/usr/local/lib/locachy/system-sleep/`
around each write to `/sys/power/state`, as systemd-sleep runs the hooks in
`/usr/lib/systemd/system-sleep/` (systemd-suspend.service(8)), with the same
arguments:

- first: `pre` just before the sleep, `post` just after it, also when the
  kernel refused to sleep;
- second: the sleep asked for: `suspend`, `hibernate`, or
  `suspend-then-hibernate` (a lid-closed sleep that hibernates after
  `hibernate_after`);
- `SYSTEMD_SLEEP_ACTION`: what this write is, `suspend` or `hibernate`.

The hooks run at the same time, each in a session of its own, their output in
the kernel log. Process 1 goes on once all have exited, at most 10 s later
(systemd-sleep waits 90 s; process 1 also keeps the lock and the screens
meanwhile). A hook's exit is its acknowledgement: a service that must release
or save something before the machine sleeps is asked inside its hook, which
waits for the service's answer and exits non-zero when the answer is an error
or does not come in time. A non-zero exit, and a hook still running after
10 s (it is ended with its session), are logged; the sleep goes on. Hidden
files and files without the execute bit are not run.

Hooks that packages install in `/usr/lib/systemd/system-sleep/` are not run:
they pair with systemd units that never run here (the NVIDIA one's `post`
resumes what `nvidia-suspend.service` suspended).

Status: `tools/test-init-services.c` runs real hooks (arguments, environment,
skipped files, a failing hook, a hook that hangs). Not verified on hardware.

## Kernel and driver defaults

make.sh installs these LOCachy defaults. Each is replaced by a file of the same
name in the directory that takes precedence over it.

- **Audio:** `/usr/local/lib/modprobe.d/50-locachy-pm.conf` (from
  `link/50-locachy-pm.conf`): `options snd_hda_intel power_save=1
  power_save_controller=Y`. An HDA codec powers down after 1 s of silence. If a
  codec pops when it wakes, put `power_save=0` in
  `/etc/modprobe.d/50-locachy-pm.conf`, which masks this file. Wi-Fi power saving
  is NetworkManager's, not a module option.
- **PCI and USB runtime PM, SATA link power:**
  `/usr/local/lib/udev/rules.d/85-locachy-pm.rules` (from
  `link/85-locachy-pm.rules`):
  - PCI devices get `power/control=auto`, except display controllers (class
    `0x03`) and communication controllers (`0x07`, such as Intel MEI and serial
    ports), which keep their driver's policy.
  - USB devices get `auto`, except HID (`03`) and wireless (`e0`) devices. A
    device with an interface of class HID (`03`), audio (`01`), video (`0e`),
    wireless (`e0`), CDC (`02`, `0a`) or printer (`07`) keeps its parent on
    (`power/control=on`). The interface rules also run on `bind`, because udev
    does not order the events of different devices.
  - SATA hosts that report `link_power_management_supported=1` get
    `link_power_management_policy=medium_power`; the DIPM variant is left out,
    as it causes I/O stalls on some SSDs.
  - I2C devices are left alone: touch controllers and pens sit there.
  - To change one rule, put a file of the same name in `/etc/udev/rules.d`; to
    disable the whole file, link it to `/dev/null` there.
  - Check on the machine after install: `grep -r . /sys/bus/usb/devices/*/power/control`.
- **Wi-Fi:** `/etc/NetworkManager/conf.d/30-locachy-network.conf` (from
  `link/NetworkManager.conf`) sets `wifi.powersave=3`, which enables Wi-Fi power
  saving.
- **Writeback and swap read-ahead:** `/usr/local/lib/sysctl.d/50-locachy.conf`
  (from `link/50-locachy-sysctl.conf`): `vm.dirty_writeback_centisecs = 1500`
  (write back every 15 s instead of 5 s, for fewer disk wake-ups) and
  `vm.page-cluster = 0` (no swap read-ahead, which only costs time on zram). The
  NMI watchdog stays on: it is what reports hard lockups.

## Check

`tools/test-init-screen.c` covers independent deadlines, failure without a timer spin, waking the direct path, preserving an active extdisplay session, compositor-owned output, a late auto-lock request when Auto-lock is off, and Keep awake against both idle timers. `tools/test-init-lock.c`, `tools/test-init-power.c` and `tools/test-init-reexec.c` cover Keep awake with a requested lock, a requested sleep and the replacement of process 1. `tools/test-screen-power.sh` covers restoring only the lessor's display-power changes without changing leases or waking an output that was already off. The labwc test path covers private seat messages and supported output-power protocol behavior. None of these tests uses a real screen, so they do not show how an actual panel behaves.
