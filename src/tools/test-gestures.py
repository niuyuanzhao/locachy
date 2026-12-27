#!/usr/bin/env python3
"""Gesture hotplug glue with udev/process fixtures, and the touchpad's
bindings as libinput-gestures reads them; no input or display access.
  python3 -B tools/test-gestures.py SCRATCH_PARENT
"""
import importlib.machinery
import importlib.util
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
# The shared locachy_*.py modules, imported normally, from the source tree.
sys.path.insert(0, str(SOURCE / "link"))
loader = importlib.machinery.SourceFileLoader("gesture_glue", str(SOURCE / "link/gestures"))
spec = importlib.util.spec_from_loader(loader.name, loader)
glue = importlib.util.module_from_spec(spec)
loader.exec_module(glue)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class Device:
    def __init__(self, path, node=None, touch=True, action="add", initialized="100", touchpad=False):
        self.sys_path = path
        self.device_node = node
        self.action = action
        self.touch = touch
        self.initialized = initialized
        self.touchpad = touchpad

    def get(self, key):
        if key == "ID_INPUT_TOUCHPAD":
            return "1" if self.touchpad else None
        if key == "USEC_INITIALIZED":
            return self.initialized
        return "1" if key == "ID_INPUT_TOUCHSCREEN" and self.touch else None


class Context:
    def __init__(self):
        self.devices = []
        self.monitor = None

    def list_devices(self, *, subsystem):
        if self.monitor is not None:
            assert self.monitor.started, "snapshot taken before subscribing"
        assert subsystem == "input"
        return list(self.devices)


class Child:
    def __init__(self, args, **kwargs):
        self.args = args
        self.kwargs = kwargs
        self.status = None
        self.terminated = self.waited = self.killed = 0
        self.stubborn = False

    def poll(self):
        return self.status

    def terminate(self):
        self.terminated += 1
        if not self.stubborn:
            self.status = -signal.SIGTERM

    def wait(self, timeout=None):
        self.waited += 1
        if self.status is None:
            raise subprocess.TimeoutExpired(self.args, timeout)
        return self.status

    def kill(self):
        self.killed += 1
        self.status = -signal.SIGKILL


class Gestures(unittest.TestCase):
    def setUp(self):
        self.context = Context()
        self.children = []
        self.transform = 0
        self.pad = Device("/sys/pad", "/dev/input/event2", touch=False, touchpad=True)
        self.glue = glue.Gestures(self.popen, lambda name: "/usr/bin/" + name, lambda: (self.transform, 0, 0))
        self.addCleanup(self.glue.close)

    def popen(self, args, **kwargs):
        child = Child(args, **kwargs)
        self.children.append(child)
        return child

    def sync(self, *devices):
        self.context.devices = [self.pad, *devices]
        self.glue.sync(self.context)

    def screens(self):
        return [c for c in self.children if c.args[0].endswith("/lisgd")]

    def test_initial_devices_and_duplicate_change(self):
        one = Device("/sys/devices/one/event5", "/dev/input/event5")
        two = Device("/sys/devices/two/event6", "/dev/input/event6")
        self.sync(one, two, Device("/sys/mouse", "/dev/input/event7", touch=False),
                  Device("/sys/input", "/dev/input/mouse0"), Device("/sys/input2", None))
        self.assertEqual(len(self.children), 3)
        self.sync(one, two)
        self.assertEqual(len(self.children), 3)
        touchpad = self.children[0]
        self.assertEqual(touchpad.args, ["/usr/bin/libinput-gestures", "--device", "all", "-c", glue.CONFIG])
        for child in self.screens():
            self.assertNotIn("start_new_session", child.kwargs)
            self.assertNotIn("preexec_fn", child.kwargs)
            self.assertEqual(child.kwargs["stdin"], subprocess.DEVNULL)
            self.assertEqual(child.args[3:5], ["-o", "0"])
            self.assertEqual(child.args[5], "-g")
            self.assertIn(" --show &", child.args[6])
            self.assertIn(" --hide &", child.args[8])
            self.assertEqual(child.args[9], "-g")
            self.assertIn("4,DU,*,*,R,", child.args[10])
            self.assertIn("--action home &", child.args[10])

    def test_tag_delayed_until_change(self):
        one = Device("/sys/one", "/dev/input/event5", touch=False)
        self.sync(one)
        self.assertEqual(self.screens(), [])
        one.touch = True
        self.sync(one)
        self.assertEqual(len(self.screens()), 1)
        one.touch = False
        self.sync(one)
        self.assertEqual(self.screens()[0].terminated, 1)
        self.assertFalse(self.glue.screens)

    def test_remove_without_properties_only_stops_matching_lisgd(self):
        one = Device("/sys/one", "/dev/input/event5")
        two = Device("/sys/two", "/dev/input/event6")
        self.sync(one, two)
        first, second = self.screens()
        self.glue.remove(one.sys_path)
        self.assertEqual((first.terminated, first.waited), (1, 1))
        self.assertEqual(second.terminated, 0)
        self.assertEqual(self.children[0].terminated, 0)
        self.glue.remove(one.sys_path)  # Duplicate remove is harmless.
        self.assertEqual(first.terminated, 1)

    def test_event_node_and_sys_path_reuse(self):
        old = Device("/sys/old", "/dev/input/event5")
        self.sync(old)
        first = self.screens()[0]
        new = Device("/sys/new", "/dev/input/event5")
        self.sync(new)
        self.assertEqual(first.terminated, 1)
        self.assertEqual(len(self.glue.screens), 1)
        second = self.screens()[-1]
        new.initialized = "200"  # Same path/node, new udev incarnation.
        self.sync(new)
        self.assertEqual(second.terminated, 1)
        self.assertEqual(len(self.glue.screens), 1)
        new.device_node = "/dev/input/event8"
        self.sync(new)
        self.assertEqual(self.screens()[-1].args[2], "/dev/input/event8")
        self.assertEqual(len(self.glue.screens), 1)

    def test_touchpad_replug_restarts_standard_tool_with_current_devices(self):
        self.sync()
        first = self.children[0]
        self.pad.initialized = "200"
        self.sync()
        self.assertEqual((first.terminated, first.waited), (1, 1))
        second = self.children[-1]
        self.pad.device_node = "/dev/input/event9"
        self.sync()
        self.assertEqual((second.terminated, second.waited), (1, 1))
        self.context.devices = []
        self.glue.sync(self.context)
        self.assertIsNone(self.glue.touchpad)
        before = len(self.children)
        self.glue.sync(self.context)
        self.assertEqual(len(self.children), before)
        self.sync()
        self.assertEqual(len(self.children), before + 1)

    def test_dead_children_are_reaped_and_restarted(self):
        one = Device("/sys/one", "/dev/input/event5")
        self.sync(one)
        pad, screen = self.children
        pad.status = screen.status = 3
        self.sync(one)
        self.assertEqual((pad.waited, screen.waited), (1, 1))
        self.assertEqual(len(self.children), 4)
        self.sync()
        self.assertFalse(self.glue.screens)

    def test_cleanup_reaps_even_stubborn_child_without_group_kill(self):
        self.sync(Device("/sys/one", "/dev/input/event5"))
        screen = self.screens()[0]
        screen.stubborn = True
        self.glue.close()
        self.assertEqual((screen.terminated, screen.killed, screen.waited), (1, 1, 2))
        self.assertTrue(all(c.waited for c in self.children))
        self.assertFalse(self.glue.screens)
        self.assertIsNone(self.glue.touchpad)

    def test_absent_tools_do_not_start_other_programs(self):
        self.glue.close()
        self.glue = glue.Gestures(self.popen, lambda name: None)
        self.sync(Device("/sys/one", "/dev/input/event5"))
        self.assertEqual(self.children, [])

    def test_subscribe_before_snapshot_and_ignore_old_queued_removal(self):
        one = Device("/sys/one", "/dev/input/event5")
        self.context.devices = [one]
        context = self.context
        steps = []

        class Monitor:
            started = False
            done = False

            def filter_by(self, **kwargs):
                steps.append(("filter", kwargs))

            def start(self):
                self.started = True
                steps.append("start")

            def poll(self, timeout):
                if len(steps) == 2:
                    steps.append("remove")
                    return Device(one.sys_path, action="remove")
                self.done = True
                return None

        monitor = Monitor()
        context.monitor = monitor
        glue.run(context, monitor, lambda: monitor.done, self.popen, lambda name: "/usr/bin/" + name,
                 read_panel=lambda: (self.transform, 0, 0))
        self.assertEqual(steps, [("filter", {"subsystem": "input"}), "start", "remove"])
        self.assertEqual(len(self.screens()), 1)
        self.assertTrue(all(c.terminated == 1 and c.waited == 1 for c in self.children))

    def test_exception_and_stop_both_reap_children(self):
        context = self.context
        context.devices = [Device("/sys/one", "/dev/input/event5")]

        class Monitor:
            started = False

            def filter_by(self, **kwargs):
                pass

            def start(self):
                self.started = True

            def poll(self, timeout):
                raise RuntimeError("monitor failed")

        monitor = Monitor()
        context.monitor = monitor
        with self.assertRaisesRegex(RuntimeError, "monitor failed"):
            glue.run(context, monitor, lambda: False, self.popen, lambda name: "/usr/bin/" + name,
                     read_panel=lambda: (self.transform, 0, 0))
        self.assertTrue(all(c.waited for c in self.children))

    def test_lisgd_orientation_matches_each_transform(self):
        one = Device("/sys/one", "/dev/input/event5")
        expected = {0: "0", 1: "3", 2: "2", 3: "1"}
        for transform, orientation in expected.items():
            with self.subTest(transform=transform):
                self.assertEqual(glue.lisgd_orientation(transform), int(orientation))
                children = []
                g = glue.Gestures(lambda args, **kw: children.append(Child(args, **kw)) or children[-1],
                                  lambda name: "/usr/bin/" + name, lambda: (transform, 0, 0))
                try:
                    self.context.devices = [one]
                    g.sync(self.context)
                    self.assertEqual(len(children), 1)
                    self.assertEqual(children[0].args[1:5], ["-d", "/dev/input/event5", "-o", orientation])
                finally:
                    g.close()

    def test_sighup_reloads_transform_and_restarts_only_lisgd(self):
        one = Device("/sys/one", "/dev/input/event5")
        self.context.devices = [self.pad, one]
        self.transform = 3
        reloading = False
        turns = 0

        class Monitor:
            started = False
            done = False

            def filter_by(self, **kwargs):
                pass

            def start(self):
                self.started = True

            def poll(self, timeout):
                nonlocal reloading, turns
                turns += 1
                if turns == 1:
                    self.transform_trigger()
                else:
                    self.done = True
                return None

        monitor = Monitor()

        def trigger():
            nonlocal reloading
            self.transform = 1
            reloading = True

        monitor.transform_trigger = trigger

        def consume():
            nonlocal reloading
            if not reloading:
                return False
            reloading = False
            return True

        self.context.monitor = monitor
        glue.run(self.context, monitor, lambda: monitor.done, self.popen,
                 lambda name: "/usr/bin/" + name, reload_pending=consume,
                 read_panel=lambda: (self.transform, 1200, 1920))
        pads = [c for c in self.children if c.args[0].endswith("/libinput-gestures")]
        screens = self.screens()
        self.assertEqual(len(pads), 1)
        self.assertEqual(len(screens), 2)
        # The panel's size goes with -w/-h, so lisgd never asks a wl_output
        # (whose turn would override -o).
        self.assertEqual(screens[0].args[3:9], ["-o", "1", "-w", "1200", "-h", "1920"])
        self.assertEqual(screens[1].args[3:9], ["-o", "3", "-w", "1200", "-h", "1920"])
        self.assertEqual((screens[0].terminated, screens[0].waited), (1, 1))
        self.assertEqual((screens[1].terminated, screens[1].waited), (1, 1))
        self.assertEqual((pads[0].terminated, pads[0].waited), (1, 1))

    def test_read_panel_parses_and_falls_back_to_zero(self):
        with mock.patch.object(glue.subprocess, "run",
                               return_value=subprocess.CompletedProcess([], 0, stdout="3 1200 1920\n", stderr="")) as run:
            self.assertEqual(glue.read_panel("/fake/locachy-config"), (3, 1200, 1920))
        self.assertEqual(run.call_args.args[0], ["/fake/locachy-config", "monitor", "panel"])
        for result in (
            subprocess.CompletedProcess([], 1, stdout="", stderr=""),
            subprocess.CompletedProcess([], 1, stdout="3 1200 1920\n", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="7 0 0\n", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="3\n", stderr=""),
            subprocess.CompletedProcess([], 0, stdout="bad\n", stderr=""),
        ):
            with mock.patch.object(glue.subprocess, "run", return_value=result):
                self.assertEqual(glue.read_panel("/fake/locachy-config"), (0, 0, 0))
        with mock.patch.object(glue.subprocess, "run", side_effect=OSError("missing")):
            self.assertEqual(glue.read_panel("/fake/locachy-config"), (0, 0, 0))

    def test_main_uses_udev_channel_and_sigterm_and_sighup_work(self):
        context = object()
        monitor = object()
        handlers = {}
        calls = []
        module = mock.Mock()
        module.Context.return_value = context
        module.Monitor.from_netlink.return_value = monitor

        def run(actual_context, actual_monitor, stopped, *, reload_pending, wakeup_fd=None):
            calls.append((actual_context, actual_monitor))
            self.assertFalse(stopped())
            self.assertFalse(reload_pending())
            handlers[signal.SIGHUP](signal.SIGHUP, None)
            self.assertTrue(reload_pending())
            self.assertFalse(reload_pending())
            handlers[signal.SIGTERM](signal.SIGTERM, None)
            self.assertTrue(stopped())

        with mock.patch.dict(sys.modules, {"pyudev": module}), \
                mock.patch.object(glue.signal, "signal", side_effect=lambda sig, fn: handlers.setdefault(sig, fn)), \
                mock.patch.object(glue, "run", side_effect=run):
            glue.main()
        module.Monitor.from_netlink.assert_called_once_with(context, source="udev")
        self.assertEqual(calls, [(context, monitor)])
        self.assertIn(signal.SIGINT, handlers)
        self.assertIn(signal.SIGHUP, handlers)


def touchpad_conf():
    """libinput-gestures.conf as libinput-gestures reads it (get_conf,
    conf_gesture): whole-line comments; gesture TYPE MOTION [FINGERS]
    COMMAND, FINGERS one digit, none meaning every finger count."""
    bindings, settings = {}, {}
    for line in (SOURCE / "link/libinput-gestures.conf").read_text().splitlines():
        line = line.strip()
        if not line or line[0] == "#":
            continue
        key, rest = line.split(maxsplit=1)
        if key != "gesture":
            assert key in ("swipe_threshold", "timeout"), f"unexpected conf command: {line}"
            settings[key] = rest
            continue
        kind, motion, command = rest.split(maxsplit=2)
        fingers, *tail = command.split(maxsplit=1)
        if fingers.isdigit() and len(fingers) == 1:
            command = tail[0]
        else:
            fingers = ""
        assert (kind, motion, fingers) not in bindings, f"bound twice: {line}"
        bindings[(kind, motion, fingers)] = shlex.split(command)
    return bindings, settings


class TouchpadBindings(unittest.TestCase):
    def setUp(self):
        self.bindings, self.settings = touchpad_conf()
        control = "/usr/local/lib/locachy/labwc-control"
        self.wanted = {
            # base/pointer.c swipe(): up "home", left "switch next", right
            # "switch prev"; labwc-control carries them to process 1.
            ("swipe", "up", "3"): [control, "--action", "home"],
            ("swipe", "left", "3"): [control, "--action", "next"],
            ("swipe", "right", "3"): [control, "--action", "prev"],
            ("swipe", "up", "4"): [glue.OVERVIEW, "--show"],
            ("swipe", "down", "4"): [glue.OVERVIEW, "--hide"],
        }

    def test_three_finger_swipes_as_direct_programs_and_overview_kept(self):
        self.assertEqual(self.bindings, self.wanted)
        # Home the way the shared compositor's home key asks for it.
        rc = ET.parse(SOURCE / "link/labwc-rc.xml").getroot()
        ns = {"o": "http://openbox.org/3.4/rc"}
        key = rc.find("o:keyboard/o:keybind[@key='HOME-KEY']/o:action[@name='Execute']", ns)
        self.assertEqual(shlex.split(key.get("command")), self.bindings[("swipe", "up", "3")])

    def test_two_finger_movements_not_bound(self):
        # No binding for two fingers or for every finger count: two-finger
        # scrolling and pinching stay the application's.
        self.assertEqual([k for k in self.bindings if not (k[2].isdigit() and int(k[2]) >= 3)], [])

    def test_swipe_length_and_time_as_direct_programs(self):
        units = re.search(r"^#define SWIPE_UNITS ([0-9.]+)", (SOURCE / "base/pointer.c").read_text(), re.M)
        self.assertIsNotNone(units)
        self.assertEqual(int(self.settings["swipe_threshold"]), int(float(units.group(1))))
        self.assertEqual(float(self.settings["timeout"]), 0)


class WakeupDrain(unittest.TestCase):
    def test_shared_drain_empties_and_raises_unexpected_errors(self):
        import errno
        import os
        self.assertEqual(glue.drain_fd.__module__, "locachy_network")
        r, w = os.pipe()
        os.set_blocking(r, False)
        try:
            os.write(w, b"\0" * 100)
            glue.drain_fd(r)
            with self.assertRaises(BlockingIOError):
                os.read(r, 1)
        finally:
            os.close(r)
            os.close(w)
        with self.assertRaises(OSError) as bad:
            glue.drain_fd(r)
        self.assertEqual(bad.exception.errno, errno.EBADF)


class OverviewLifetime(unittest.TestCase):
    def test_background_command_does_not_block_lisgd_or_kill_overview(self):
        # Real harmless subprocesses, no Wayland or input devices. A stand-in
        # shell models lisgd's system(command); the overview remains in the
        # inherited group and is cleaned up explicitly by this test.
        with tempfile.TemporaryDirectory(prefix="gesture-command-", dir=SCRATCH) as directory:
            path = Path(directory)
            pidfile = path / "overview.pid"
            command = f"{sys.executable} -c 'import os,time; print(os.getpid(),flush=True); time.sleep(30)' >{pidfile} &"
            child = subprocess.Popen(["sh", "-c", command])
            self.assertEqual(child.wait(timeout=3), 0)
            pid = int(pidfile.read_text()) if pidfile.exists() and pidfile.read_text() else None
            # The shell can finish before the background process has printed.
            if pid is None:
                import time
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    text = pidfile.read_text() if pidfile.exists() else ""
                    if text:
                        pid = int(text)
                        break
                    time.sleep(0.01)
            self.assertIsNotNone(pid)
            import os
            try:
                os.kill(pid, 0)
                self.assertEqual(os.getpgid(pid), os.getpgrp())
            finally:
                if pid is not None:
                    os.kill(pid, signal.SIGTERM)


if __name__ == "__main__":
    unittest.main()
