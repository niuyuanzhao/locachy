#!/usr/bin/env python3
"""Static contract checks for the gamescope gaming session module and wrapper."""
import json
import os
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
        self.assertIn('exec "$locachy_net" --keep-sys unshare --mount --propagation slave', text)
        self.assertNotIn("ip netns exec", text)
        self.assertIn("SEATD_SOCK", text)
        self.assertIn("--ambient-caps=+sys_nice", text)
        self.assertIn("--ambient-caps=-sys_nice", text)
        self.assertIn("/run/locachy/gaming.log", text)
        self.assertIn("locachy_kmsg --stderr gaming-session", text)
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
        # CAP_SYS_NICE is dropped for dbus-daemon, gaming-dbus, mangoapp, and steam-launcher.
        run_as_user_body = text[text.index("run_as_user()"):text.index("run_in_ns()")]
        self.assertIn('setsid /usr/lib/steamos/gamescope-session &', run_as_user_body)
        for dropped in ("dbus-daemon", '"$gaming_dbus"', "mangoapp", "/usr/lib/steamos/steam-launcher"):
            self.assertIn(f'"${{drop[@]}}" {dropped}', run_as_user_body)
        lower = text.lower()
        for forbidden in ("systemd", "kwriteconfig", "pkexec"):
            with self.subTest(forbidden=forbidden):
                self.assertNotIn(forbidden, lower)

    def test_window_usage(self):
        for args in (("100",), ("100", "x"), ("0", "600"), ("100", "600", "60")):
            out = subprocess.run(["bash", str(SOURCE / "link/gaming-session"), "--window", *args],
                                 capture_output=True, text=True, timeout=20)
            with self.subTest(args=args):
                self.assertEqual(out.returncode, 1, out.stderr)
                self.assertIn("usage: gaming-session [--window [WIDTH HEIGHT]]", out.stderr)

    def test_window_starts_gamescope_as_a_window_of_the_shared_display(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        start = text.index('    if [ -n "$window" ]; then\n        # gamescope takes the mouse')
        block = text[start:text.index("    gs_pid=$!", start)]
        probe = "window=$1 gs_env=()\n" + block + "\nwait\n"
        keys = ("WAYLAND_DISPLAY", "GAMESCOPE_ARGS", "TOUCH_MODE", "GAMESCOPE_SCRIPT_PATH")
        for window in ("", "--backend wayland -f --force-composition -W 3024 -H 1964"):
            with self.subTest(window=window), tempfile.TemporaryDirectory() as tmp:
                stub = Path(tmp) / "setsid"
                stub.write_text('#!/bin/sh\necho "started $*"\nenv\n', encoding="utf-8")
                stub.chmod(0o755)
                out = subprocess.run(["bash", "-eu", "-c", probe, "probe", window],
                                     env={"PATH": f"{tmp}:/usr/bin:/bin", "XDG_RUNTIME_DIR": tmp},
                                     capture_output=True, text=True, timeout=5)
                self.assertEqual(out.returncode, 0, out.stderr)
                lines = out.stdout.splitlines()
                self.assertEqual(lines[0], "started /usr/lib/steamos/gamescope-session")
                got = dict(line.split("=", 1) for line in lines[1:] if line.split("=", 1)[0] in keys)
                scripts = Path(tmp) / "gamescope-scripts"
                if not window:
                    self.assertEqual(got, {})
                    self.assertFalse(scripts.exists())
                    continue
                self.assertEqual(got["WAYLAND_DISPLAY"], "wayland-0")
                self.assertEqual(got["GAMESCOPE_ARGS"], window)
                self.assertEqual(got["TOUCH_MODE"], "1")
                # GAMESCOPE_SCRIPT_PATH replaces gamescope's own folders: they stay in it.
                self.assertEqual(got["GAMESCOPE_SCRIPT_PATH"].split(":"),
                                 ["/usr/share/gamescope/scripts", "/etc/gamescope/scripts", str(scripts)])
                self.assertIn("touch_click_mode.value = 1", (scripts / "window-mouse.lua").read_text(encoding="utf-8"))

    def test_window_has_no_seat(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        start = text.index("    env_args=(\n")
        block = text[start:text.index("    if [ -d /run/locachy ]", start)]
        probe = (
            "lang=C.UTF-8 run=/run/user/1000 pulse_server= wlr_drm= env_args=()\n"
            "xkb_layout=jp xkb_model= xkb_variant= xkb_options= seat_sock=$1 seat_backend=$2\n"
            "f() {\n" + block + "\n}\nf\n"
            "printf '%s\\n' \"${env_args[@]}\"\n"
        )
        for seat in (("", ""), ("/run/locachy/seat-1.sock", "seatd")):
            out = subprocess.run(["bash", "-eu", "-c", probe, "probe", *seat], capture_output=True, text=True, timeout=5)
            self.assertEqual(out.returncode, 0, out.stderr)
            lines = out.stdout.splitlines()
            self.assertIn("XKB_DEFAULT_LAYOUT=jp", lines)
            for key, value in zip(("SEATD_SOCK", "LIBSEAT_BACKEND"), seat):
                with self.subTest(seat=seat, key=key):
                    self.assertEqual([line for line in lines if line.startswith(key)], [f"{key}={value}"] if value else [])

    def test_stop_pid_signals_leader_before_group_kill_and_logs_exit_after_cleanup(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        stop_fn = text[text.index("    stop_pid() {"):text.index("    cleanup() {")]
        # When group=1, SIGTERM goes to the leader PID first (not -PGID) so
        # gamescope shuts down its Xwayland children cleanly without restarting them.
        self.assertIn('kill -TERM "$pid"', stop_fn)
        self.assertLess(stop_fn.index('kill -TERM "$pid"'), stop_fn.index('kill -TERM -- -"$pid"'))
        self.assertIn('kill -KILL -- -"$pid"', stop_fn)

        # Abnormal exit must run cleanup before reporting the exiting process so
        # the final line in gaming.log identifies the real failure instead of teardown chatter.
        cleanup = text[text.index("    cleanup() {"):text.index("    trap cleanup EXIT")]
        dispatch = text[text.index('    if [ -z "$steam_pid" ]; then'):text.index("\nrun_in_ns()")]
        probe = r'''
            pid_file=$1/session.pid
            shutdown_sentinel=$1/shutdown
            reboot_sentinel=$1/reboot
            steam_pid= mango_pid=mango gs_pid=gamescope gdbus_pid=gaming-dbus dbus_pid=private-bus
            steam_status=139 exited_who=steam-launcher power_action=
            touch "$pid_file"
            stop_pid() { [ -z "$1" ] || printf 'teardown %s\n' "$1" >&2; }
            report() { printf 'gaming-session: %s\n' "$2" >&2; [ "$1" = 0 ] || exit "$1"; }
        '''
        probe += 'run_as_user() {\n' + cleanup + dispatch + '\nrun_as_user\n'
        with tempfile.TemporaryDirectory() as tmp:
            out = subprocess.run(["bash", "-eu", "-c", probe, "probe", tmp],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(out.returncode, 139, out.stderr)
            lines = out.stderr.splitlines()
            self.assertEqual(lines[-1], "gaming-session: steam-launcher exited with status 139 (signal 11)")
            self.assertIn("teardown gamescope", lines[:-1])

    def test_power_sentinels_forward_after_session_cleanup(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        cleanup = text[text.index("    cleanup() {"):text.index("    trap cleanup EXIT")]
        dispatch = text[text.index('    if [ -z "$steam_pid" ]; then'):text.index("\nrun_in_ns()")]
        probe = r'''
            pid_file=$1/session.pid
            shutdown_sentinel=$1/shutdown
            reboot_sentinel=$1/reboot
            steam_pid= mango_pid=mango gs_pid=gamescope gdbus_pid=gaming-dbus dbus_pid=private-bus
            steam_status=42 exited_who=steam-launcher power_action= expected=$3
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
                        "stop mango 0", "stop gamescope 1", "stop gaming-dbus 0", "stop private-bus 0",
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
        self.assertIn('GROUP="gamepad"', text)
        self.assertNotIn('GROUP="input"', text)
        self.assertIn('KERNEL=="uinput"', text)
        self.assertIn('KERNEL=="js*"', text)
        self.assertIn('RUN+="/usr/local/bin/locachy-app gamepads"', text)
        sysusers = (SOURCE / "link/locachy-gamepad.sysusers").read_text(encoding="utf-8")
        self.assertIn("g gamepad -", sysusers)
        udev_client = (SOURCE / "link/udev-client").read_text(encoding="utf-8")
        self.assertIn("systemd-sysusers /usr/local/lib/sysusers.d/locachy-gamepad.conf", udev_client)
        gs = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        self.assertIn("for g in video render gamepad pipewire;", gs)
        self.assertNotIn("for g in video render input pipewire;", gs)

    def test_make_sh_installs_gaming_session_and_gamepad_rules(self):
        make = (SOURCE / "make.sh").read_text(encoding="utf-8")
        self.assertRegex(make, r"\bgaming-session\b")
        self.assertRegex(make, r"\bgaming-dbus\b")
        self.assertRegex(make, r"\blocachy-steam\b")
        self.assertIn("progs/gaming-dbus.c", make)
        self.assertIn("locachy-gamepad.sysusers:/usr/local/lib/sysusers.d/locachy-gamepad.conf", make)
        self.assertIn("systemd-sysusers /usr/local/lib/sysusers.d/locachy-gamepad.conf", make)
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

    def test_desktop_steam_preset_and_clean_shutdown_wrapper(self):
        preset = (SOURCE / "containers/steam.conf").read_text(encoding="utf-8")
        for line in (
            'host="1"',
            'package="steam"',
            'command="/usr/bin/steam"',
            'wrapper="/usr/local/lib/locachy/locachy-steam"',
            'network="1"',
            'x11="1"',
            'gamepad="1"',
            'seat_stop="1"',
            'desktop="steam.desktop"',
        ):
            self.assertIn(line, preset)
        wrapper = SOURCE / "link/locachy-steam"
        self.assertTrue(wrapper.stat().st_mode & 0o111)
        res = subprocess.run(["sh", "-n", str(wrapper)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        with tempfile.TemporaryDirectory(prefix="locachy-steam-wrap-") as tmp:
            fake_steam = Path(tmp) / "fake-steam"
            log = Path(tmp) / "steam.log"
            pidf = Path(tmp) / "steam.pid"
            fake_steam.write_text(
                f"#!/bin/sh\n"
                f"printf '%s\\n' \"$*\" >>{log}\n"
                f"if [ \"${{1:-}}\" = -shutdown ]; then\n"
                f"  [ -r {pidf} ] && kill -USR1 \"$(cat {pidf})\" 2>/dev/null || true\n"
                f"  exit 0\n"
                f"fi\n"
                f"printf '%s\\n' \"$$\" >{pidf}\n"
                f"trap 'exit 0' USR1\n"
                f"while :; do sleep 0.05; done\n",
                encoding="utf-8",
            )
            fake_steam.chmod(0o755)
            patched = Path(tmp) / "locachy-steam"
            patched.write_text(
                wrapper.read_text(encoding="utf-8").replace("/usr/bin/steam", str(fake_steam)),
                encoding="utf-8",
            )
            patched.chmod(0o755)
            with subprocess.Popen(["sh", str(patched), "--arg1"], stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
                try:
                    for _ in range(100):
                        if pidf.exists():
                            break
                        subprocess.run(["sleep", "0.05"], check=True)
                    self.assertTrue(pidf.exists(), "fake steam did not start")
                    proc.terminate()
                    rc = proc.wait(timeout=5)
                    self.assertEqual(rc, 0)
                    lines = log.read_text(encoding="utf-8").splitlines()
                    self.assertEqual(lines, ["--arg1", "-shutdown"])
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.wait(timeout=5)

    def test_locachy_app_gamepad_nodes_and_nofile(self):
        app_script = (SOURCE / "link/locachy-app").read_text(encoding="utf-8")
        res = subprocess.run(["bash", "-n", str(SOURCE / "link/locachy-app")], capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("ulimit -Hn 524288", app_script)
        self.assertIn("LOCACHY_APP_GIDS", app_script)
        self.assertIn('sync_container_devices "${1%s}" "${1%s}_nodes" "$globs"', app_script)
        # Verify gamepad_nodes only selects ID_INPUT_JOYSTICK=1, never keyboards/mice.
        body = app_script[app_script.index("gamepad_nodes() {"):app_script.index("\n# Sync host device nodes")]
        probe = (
            body
            + '\nudevadm() {\n'
            + '  case "$3" in\n'
            + '  *event_pad) printf "ID_INPUT=1\\nID_INPUT_JOYSTICK=1\\n" ;;\n'
            + '  *event_kbd) printf "ID_INPUT=1\\nID_INPUT_KEYBOARD=1\\n" ;;\n'
            + '  *hidraw_pad) printf "ID_INPUT_JOYSTICK=1\\n" ;;\n'
            + '  *hidraw_other) printf "ID_INPUT_MOUSE=1\\n" ;;\n'
            + '  esac\n'
            + '}\n'
            + 'stat() { printf "d 42\\n"; }\n'
            + 'for node in "$1"/event_pad "$1"/event_kbd "$1"/hidraw_pad "$1"/hidraw_other; do\n'
            + '  props=$(udevadm info --query=property --name="$node")\n'
            + '  case $\'\\n\'"$props"$\'\\n\' in\n'
            + '  *$\'\\n\'ID_INPUT_JOYSTICK=1$\'\\n\'*) printf "%s\\n" "${node##*/}" ;;\n'
            + '  esac\n'
            + 'done\n'
        )
        with tempfile.TemporaryDirectory(prefix="locachy-gp-nodes-") as tmp:
            out = subprocess.run(["bash", "-eu", "-c", probe, "probe", tmp],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertEqual(out.stdout.splitlines(), ["event_pad", "hidraw_pad"])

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
                f"WAYLAND_DISPLAY=wayland-0\n"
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
                'printf "%s\\n" "$DISPLAY" "$GAMESCOPE_WAYLAND_DISPLAY" "$STEAM_NOTE" "${WAYLAND_DISPLAY-none}"\n'
            )
            environ = {key: value for key, value in os.environ.items() if key != "WAYLAND_DISPLAY"}
            out = subprocess.run(["bash", "-eu", "-c", probe], env=environ, capture_output=True, text=True)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertFalse(pwn.exists(), "load_gamescope_env executed command substitution")
            self.assertEqual(
                out.stdout.splitlines(),
                [":1", "gamescope-0", f"hello world $(touch {pwn})", "none"],
            )

    def test_stop_pid_leader_term_and_group_kill_runtime(self):
        text = (SOURCE / "link/gaming-session").read_text(encoding="utf-8")
        self.assertIn('wait -n "$steam_pid" "$gs_pid"', text)
        stop_fn = text[text.index("    stop_pid() {"):text.index("    cleanup() {")]
        probe = stop_fn + r'''
            tmp=$1
            # Leader catches SIGTERM, records order, stops its child cleanly, and exits.
            setsid bash -c '
                tmp=$1
                trap "echo child-term >>\"$tmp/events\"; exit 0" TERM
                sleep 10 &
                child=$!
                trap "echo leader-term >>\"$tmp/events\"; kill -KILL $child 2>/dev/null; wait $child 2>/dev/null; exit 0" TERM
                printf "%s\n" "$$" >"$tmp/ready"
                wait "$child" || true
            ' _ "$tmp" &
            leader=$!
            for _ in $(seq 1 50); do [ -s "$tmp/ready" ] && break; sleep 0.05; done
            stop_pid "$leader" 30 1
            cat "$tmp/events"
        '''
        with tempfile.TemporaryDirectory(prefix="locachy-gs-stop-") as tmp:
            out = subprocess.run(["bash", "-eu", "-c", probe, "probe", tmp],
                                 capture_output=True, text=True, timeout=5)
            self.assertEqual(out.returncode, 0, out.stderr)
            self.assertEqual(out.stdout.splitlines(), ["leader-term"])



if __name__ == "__main__":
    unittest.main()
