#!/usr/bin/env python3
"""Static contract checks for the gamescope gaming session module and wrapper."""
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]

FORBIDDEN_NAMES = (
    "nvidia",
    "intel",
    "amd",
    "radeon",
    "steam deck",
    "jupiter",
    "galileo",
    "lenovo",
    "thinkpad",
    "x230",
    "gpd",
    "omen",
    "pocket",
)


class GamingSessionStatic(unittest.TestCase):
    def test_modules_json_gaming_entry(self):
        modules = json.loads((SOURCE / "link/modules.json").read_text(encoding="utf-8"))
        self.assertIn("gaming", modules)
        entry = modules["gaming"]
        self.assertEqual(entry["packages"][0], "gamescope-session-locachy")
        self.assertEqual(entry["gpu"], ["vulkan", "vulkan32"])
        cmd = entry["rc"]["program_gaming"]
        self.assertTrue(cmd.startswith("/usr/local/bin/locachy-seat "), cmd)
        self.assertTrue(cmd.endswith("/usr/local/lib/locachy/gaming-session"), cmd)

    def test_gpu_drivers_vulkan32_mapping(self):
        table = json.loads((SOURCE / "link/gpu-drivers.json").read_text(encoding="utf-8"))
        self.assertIn("vulkan32", table)
        vulkan32 = table["vulkan32"]
        self.assertIsInstance(vulkan32, dict)
        self.assertTrue(vulkan32)
        for driver, pkgs in vulkan32.items():
            with self.subTest(driver=driver):
                self.assertIsInstance(pkgs, list)
                self.assertTrue(pkgs)
                for pkg in pkgs:
                    self.assertIsInstance(pkg, str)
                    self.assertTrue(pkg.startswith("lib32-"), f"{driver}: {pkg}")

    def test_gaming_session_has_no_vendor_or_machine_names(self):
        for rel in ("link/gaming-session", "progs/gaming-dbus.c"):
            lower = (SOURCE / rel).read_text(encoding="utf-8").lower()
            for word in FORBIDDEN_NAMES:
                with self.subTest(file=rel, word=word):
                    self.assertNotIn(word, lower)

    def test_gaming_session_netns_seat_and_no_systemd_or_kde(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        self.assertIn("/usr/local/bin/locachy-net", text)
        self.assertIn('"$locachy_net" --keep-sys true', text)
        self.assertIn('exec unshare --mount --propagation slave', text)
        self.assertIn('exec "$locachy_net" --keep-sys setpriv', text)
        self.assertNotIn("ip netns exec", text)
        self.assertIn("SEATD_SOCK", text)
        self.assertIn("--ambient-caps=+sys_nice", text)
        self.assertIn("--ambient-caps=-sys_nice", text)
        self.assertIn("/run/locachy/gaming.log", text)
        self.assertIn("/dev/kmsg", text)
        self.assertIn("LANG=", text)
        for required in (
            "STEAMOS_STEAM_SHUTDOWN_SENTINEL",
            "STEAMOS_STEAM_REBOOT_SENTINEL",
            "gaming-session.pid",
            "USR1",
            "gaming-dbus",
            "Switch to Desktop D-Bus interface unavailable",
            "/run/pipewire/host",
            "/run/pulse/host",
            "pipewire",
            "/sys/class/backlight/*/brightness",
        ):
            with self.subTest(required=required):
                self.assertIn(required, text)
        # Early root-stage log redirect happens before the passwd/SEATD_SOCK checks,
        # and run_in_ns does not truncate an existing gaming.log.
        root_start = text.index("case \"${1:-}\" in")
        early_redirect = text.index("exec >>/run/locachy/gaming.log 2>&1", root_start)
        passwd_check = text.index("getent passwd 1000", root_start)
        self.assertLess(early_redirect, passwd_check)
        run_in_ns_body = text[text.index("run_in_ns()"):root_start]
        self.assertIn('chown "$uid:$gid" /run/locachy/gaming.log', run_in_ns_body)
        # gamescope-session starts in host netns before exec into locachy-net for Steam.
        gs_launch = run_in_ns_body.index("/usr/lib/steamos/gamescope-session")
        netns_exec = run_in_ns_body.index('exec "$locachy_net" --keep-sys setpriv')
        self.assertLess(gs_launch, netns_exec)
        lower = text.lower()
        for forbidden in ("systemd", "kwriteconfig", "pkexec"):
            with self.subTest(forbidden=forbidden):
                self.assertNotIn(forbidden, lower)

    def test_power_sentinels_forward_after_session_cleanup(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        cleanup = text[text.index("    cleanup() {"):text.index("    trap cleanup EXIT")]
        dispatch = text[text.index('    if [ -z "$steam_pid" ]; then'):text.index("\nrun_in_ns()")]
        probe = r'''
            pid_file=$1/session.pid
            shutdown_sentinel=$1/shutdown
            reboot_sentinel=$1/reboot
            steam_pid= mango_pid=mango gs_pid=gamescope gs_watch=gswatch gdbus_pid=gaming-dbus dbus_pid=private-bus
            steam_status=42 power_action= expected=$3
            touch "$pid_file" "$1/$2"
            exec 3>&1
            stop_pid() { [ -z "$1" ] || printf 'stop %s %s\n' "$1" "${3:-0}"; }
            dbus-send() {
                if [ -e "$pid_file" ] || [ -e "$shutdown_sentinel" ] || [ -e "$reboot_sentinel" ]; then
                    printf '%s\n' 'session was not cleaned up' >&2
                    return 2
                fi
                printf 'call %s %s\n' "$DBUS_SYSTEM_BUS_ADDRESS" "$*" >&3
                if [ "$expected" = refuse ]; then
                    printf '%s\n' 'Error org.freedesktop.DBus.Error.Failed: system job running' >&2
                    return 1
                fi
            }
            report() { printf 'report %s %s\n' "$1" "$2" >&2; }
        '''
        probe += 'run_as_user() {\n' + cleanup + dispatch + '\nrun_as_user\n'
        for sentinel, action in (("shutdown", "PowerOff"), ("reboot", "Reboot")):
            for result in ("ok", "refuse"):
                with self.subTest(sentinel=sentinel, result=result), tempfile.TemporaryDirectory() as tmp:
                    out = subprocess.run(["bash", "-eu", "-c", probe, "probe", tmp, sentinel, result],
                                         capture_output=True, text=True, timeout=5)
                    self.assertEqual(out.returncode, 0, out.stderr)
                    self.assertEqual(out.stdout.splitlines(), [
                        "stop mango 0", "stop gamescope 1", "stop gswatch 0", "stop gaming-dbus 0", "stop private-bus 0",
                        "call unix:path=/run/dbus/system_bus_socket --system --print-reply --reply-timeout=5000 "
                        "--dest=org.freedesktop.login1 /org/freedesktop/login1 "
                        f"org.freedesktop.login1.Manager.{action} boolean:true",
                    ])
                    if result == "refuse":
                        self.assertEqual(out.stderr, f"report 0 power action {action} refused: "
                                         "Error org.freedesktop.DBus.Error.Failed: system job running\n")
                    else:
                        self.assertEqual(out.stderr, "")

    def test_locachy_net_keep_sys_contract_and_syntax(self):
        script = SOURCE / "link/locachy-net"
        res = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        text = script.read_text(encoding="utf-8")
        self.assertIn("--keep-sys", text)
        self.assertIn('nsenter --net="/run/netns/$NS"', text)
        self.assertIn("unshare --mount --propagation slave", text)
        self.assertIn("/etc/netns/$1/resolv.conf", text)
        self.assertIn("mount --bind -o ro", text)
        self.assertIn('exec ip netns exec "$NS" "$@"', text)

    def test_gaming_dbus_contract(self):
        text = (SOURCE / "progs/gaming-dbus.c").read_text(encoding="utf-8")
        for required in (
            "com.steampowered.SteamOSManager1",
            "/com/steampowered/SteamOSManager1",
            "SessionManagement1",
            "SwitchToDesktopMode",
            "SwitchToGameMode",
            "DefaultLoginMode",
            "SIGUSR1",
        ):
            with self.subTest(required=required):
                self.assertIn(required, text)

    def test_gamepad_udev_rules_have_no_vendor_ids(self):
        text = (SOURCE / "link/93-locachy-gamepads.rules").read_text(encoding="utf-8")
        for line in text.splitlines():
            for forbidden in ("idVendor", "idProduct", "ATTRS{"):
                self.assertNotIn(forbidden, line)

    def test_make_sh_installs_gaming_session_and_gamepad_rules(self):
        make = (SOURCE / "make.sh").read_text(encoding="utf-8")
        self.assertRegex(make, r"\bgaming-session\b")
        self.assertRegex(make, r"\bgaming-dbus\b")
        self.assertIn("progs/gaming-dbus.c", make)
        self.assertIn("93-locachy-gamepads.rules", make)
        self.assertIn("/usr/local/lib/udev/rules.d/93-locachy-gamepads.rules", make)
        self.assertIn("94-locachy-backlight.rules", make)
        self.assertIn("/usr/local/lib/udev/rules.d/94-locachy-backlight.rules", make)
        bl_rules = (SOURCE / "link/94-locachy-backlight.rules").read_text(encoding="utf-8")
        self.assertIn('SUBSYSTEM=="backlight"', bl_rules)
        self.assertIn("chgrp video", bl_rules)
        pw_conf = (SOURCE / "link/50-locachy-sockets.conf").read_text(encoding="utf-8")
        self.assertIn('host/pipewire-0', pw_conf)
        pulse_conf = (SOURCE / "link/50-locachy-pulse.conf").read_text(encoding="utf-8")
        self.assertIn('unix:host/native', pulse_conf)

    def test_bilingual_docs_exist(self):
        for name in ("GAMING.md", "GAMING.zh.md"):
            doc = SOURCE / "tools" / name
            with self.subTest(doc=name):
                self.assertTrue(doc.is_file())
                self.assertTrue(doc.read_text(encoding="utf-8").strip())

    def test_gaming_session_bash_syntax_and_safe_env_loader(self):
        script = SOURCE / "link/gaming-session"
        res = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        with tempfile.TemporaryDirectory(prefix="locachy-gaming-env-") as tmp:
            pwn = Path(tmp) / "pwned"
            env_file = Path(tmp) / "gamescope-environment"
            env_file.write_text(
                f"DISPLAY=:1\n"
                f"GAMESCOPE_WAYLAND_DISPLAY=gamescope-0\n"
                f"STEAM_NOTE=hello world $(touch {pwn})\n"
                f"UID=0\n"
                f"123BAD=nope\n"
                f"NOT_AN_ASSIGNMENT\n",
                encoding="utf-8",
            )
            # Extract and test load_gamescope_env without executing the wrapper's main body.
            body = script.read_text(encoding="utf-8")
            start = body.index("load_gamescope_env()")
            end = body.index("\nrun_as_user()", start)
            probe = body[start:end] + (
                f'\nload_gamescope_env "{env_file}"\n'
                'printf "%s\\n%s\\n%s\\n" "$DISPLAY" "$GAMESCOPE_WAYLAND_DISPLAY" "$STEAM_NOTE"\n'
            )
            out = subprocess.run(["bash", "-eu", "-c", probe], capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertFalse(pwn.exists(), "load_gamescope_env executed command substitution")
            self.assertEqual(
                out.stdout.splitlines(),
                [":1", "gamescope-0", f"hello world $(touch {pwn})"],
            )

    def test_gamescope_exit_pipe_wakes_wait_n_with_status(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        self.assertIn("gs_watch=$!", text)
        self.assertIn('wait -n "$steam_pid" "$gs_watch"', text)
        # Exercise the exact unlinked FIFO + fd 3 watcher + double-fork pattern without root.
        probe = r'''
            set -eu
            tmp=$1
            fifo="$tmp/.gamescope.exit"
            mkfifo -m 0600 "$fifo"
            exec 3<>"$fifo"
            exec 4>"$fifo"
            exec 3<"$fifo"
            rm -f "$fifo"
            (
                setsid bash -c '
                    printf "%s\n" "$$" >&4
                    sleep 0.15
                    printf "9\n" >&4
                    exit 9
                ' _ 3<&- 4>&4 &
            )
            exec 4>&-
            IFS= read -r -t 5 gs_pid <&3
            (
                gs_rc=1
                IFS= read -r gs_rc <&3 || gs_rc=1
                [[ "$gs_rc" =~ ^[0-9]+$ ]] || gs_rc=1
                exit "$gs_rc"
            ) &
            gs_watch=$!
            exec 3<&-
            sleep 10 &
            steam_pid=$!
            status=0
            wait -n "$steam_pid" "$gs_watch" || status=$?
            kill "$steam_pid" 2>/dev/null || true
            wait "$steam_pid" 2>/dev/null || true
            printf 'gs_pid=%s status=%s\n' "$gs_pid" "$status"
        '''
        with tempfile.TemporaryDirectory(prefix="locachy-gs-pipe-") as tmp:
            out = subprocess.run(["bash", "-eu", "-c", probe, "probe", tmp],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertRegex(out.stdout.strip(), r"^gs_pid=[1-9][0-9]* status=9$")


if __name__ == "__main__":
    unittest.main()
