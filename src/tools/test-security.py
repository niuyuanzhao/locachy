#!/usr/bin/env python3
"""locachy-security: queued policy transitions, checked again when they run.

The TPM, the boot image builder, locachy-duress and the job service are
doubles; rc.conf and sudo's PAM file go through the real shared
configuration helper in a private directory.
"""
import contextlib
import importlib.machinery
import importlib.util
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
LINK = Path(__file__).resolve().parent.parent / "link"


def load(name, filename):
    loader = importlib.machinery.SourceFileLoader(name, str(LINK / filename))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


security = load("locachy_security", "locachy-security")

PAM = "#%PAM-1.0\nauth\t\tinclude\t\tsystem-auth\naccount\t\tinclude\t\tsystem-auth\n"


def pam_with(line):
    return PAM.replace("auth", line + "\nauth", 1)


class FakeTpm:
    def __init__(self):
        self.tokens = {"/dev/root": [], "/dev/swap": []}
        self.pending = None
        self.stuck = False
        self.cleared = []

    def find_luks_targets(self):
        return list(self.tokens)

    def device_tpm_tokens(self, dev):
        return list(enumerate(self.tokens[dev]))

    def pending_request(self):
        return self.pending

    def clear_device_tpm(self, dev):
        self.cleared.append(dev)
        if not self.stuck:
            self.tokens[dev] = []

    def drop_pending(self):
        if not self.stuck:
            self.pending = None


class SecurityTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        root = Path(self.tmp.name)
        self.calls = root / "calls"
        self.calls.write_text("")
        self.tpm = FakeTpm()
        mode = mock.patch.object(security.locachy_jobs, "execution_mode", return_value="offline")
        self.mode = mode.start()
        self.addCleanup(mode.stop)
        names = ("RC_CONF", "SUDO_PAM", "LOCK", "MARKER", "BOOT", "DURESS", "helper")
        saved = {name: getattr(security, name) for name in names}
        self.addCleanup(lambda: [setattr(security, n, v) for n, v in saved.items()])
        env = mock.patch.dict(os.environ, {"DURESS_STATUS": "set luks"})
        env.start()
        self.addCleanup(env.stop)
        security.RC_CONF = root / "rc.conf"
        security.SUDO_PAM = root / "sudo"
        security.LOCK = root / "security.lock"
        security.MARKER = root / "state" / "security-policy.json"
        security.BOOT = self.script(root / "locachy-boot", "boot")
        security.DURESS = self.script(root / "locachy-duress", "duress",
                                      'if [ "$1" = status ]; then echo "$DURESS_STATUS"; fi')
        security.RC_CONF.write_text('keymap="us"\n')
        security.SUDO_PAM.write_text(PAM)
        security.helper = {"locachy-tpm": self.tpm}.__getitem__

    def script(self, path, name, body=""):
        path.write_text(f'#!/bin/sh\necho "{name} $*" >>"{self.calls}"\n{body}\n')
        path.chmod(0o755)
        return path

    def apply(self, kind, value="off"):
        with contextlib.redirect_stdout(io.StringIO()):
            security.apply_policy(kind, value)

    def rc(self):
        return security.read_values()

    def ran(self):
        return [line.strip() for line in self.calls.read_text().splitlines()]

    def test_policy_refuses_aliased_lock_before_changing_state(self):
        security.LOCK.write_text("keep\n")
        security.LOCK.with_suffix(".alias").hardlink_to(security.LOCK)
        with self.assertRaisesRegex(OSError, "unsafe lock file"):
            self.apply("login-skip", "on")
        self.assertNotIn("login_skip", self.rc())
        self.assertFalse(security.MARKER.exists())
        self.assertEqual(self.ran(), [])

    def test_boot_lock_skip_refused_while_tpm_unlock_or_high(self):
        self.tpm.tokens["/dev/root"] = [{"type": "systemd-tpm2"}]
        with self.assertRaisesRegex(RuntimeError, "cannot be skipped"):
            self.apply("login-skip", "on")
        self.tpm.tokens["/dev/root"] = []
        self.tpm.pending = {"devices": {}}
        with self.assertRaisesRegex(RuntimeError, "cannot be skipped"):
            self.apply("login-skip", "on")
        self.tpm.pending = None
        security.RC_CONF.write_text('lock_mode="high"\n')
        with self.assertRaisesRegex(RuntimeError, "cannot be skipped"):
            self.apply("login-skip", "on")
        self.assertNotIn("login_skip", self.rc())
        self.assertFalse(security.MARKER.exists())

    def test_boot_lock_skip_needs_no_boot_image(self):
        self.apply("login-skip", "on")
        self.assertEqual(self.rc()["login_skip"], "1")
        self.apply("login-skip", "off")
        self.assertNotIn("login_skip", self.rc())
        self.assertEqual(self.ran(), [])
        self.assertFalse(security.MARKER.exists())

    def test_auto_lock_policy_and_high_threat_level(self):
        self.tpm.tokens["/dev/root"] = [{"type": "systemd-tpm2"}]
        self.apply("auto-lock", "off")
        self.assertEqual(self.rc()["auto_lock"], "0")
        self.assertEqual(self.ran(), [])
        with self.assertRaisesRegex(RuntimeError, "turn auto-lock on first"):
            self.apply("lock-mode", "high")
        self.apply("auto-lock", "on")
        self.assertEqual(self.rc()["auto_lock"], "1")
        self.assertEqual(self.ran(), [])
        security.RC_CONF.write_text('lock_mode="high"\n')
        with self.assertRaisesRegex(RuntimeError, "requires automatic locking"):
            self.apply("auto-lock", "off")
        self.assertNotIn("auto_lock", self.rc())
        self.assertFalse(security.MARKER.exists())

    def test_high_clears_tpm_first_then_writes_policy_and_boot_image(self):
        self.tpm.tokens["/dev/root"] = [{"type": "systemd-tpm2"}]
        self.tpm.pending = {"devices": {}}
        security.RC_CONF.write_text('unlock_fingerprint="1"\n')
        security.SUDO_PAM.write_text(pam_with("auth\t\tsufficient\tpam_locachy_any.so locachy-lock-fingerprint"))
        self.apply("lock-mode", "high")
        self.assertEqual(self.tpm.cleared, ["/dev/root", "/dev/swap"])
        self.assertIsNone(self.tpm.pending)
        self.assertEqual(self.rc(), {"unlock_fingerprint": "1", "lock_mode": "high"})
        self.assertNotIn("pam_locachy_any", security.SUDO_PAM.read_text())
        self.assertEqual(self.ran(), ["boot --no-prev"])
        self.assertFalse(security.MARKER.exists())

    def test_high_is_not_written_while_a_tpm_slot_remains(self):
        self.tpm.tokens["/dev/root"] = [{"type": "systemd-tpm2"}]
        self.tpm.stuck = True
        with self.assertRaisesRegex(RuntimeError, "keys remain"):
            self.apply("lock-mode", "high")
        self.assertNotIn("lock_mode", self.rc())
        self.assertEqual(self.ran(), [])
        # Unfinished: other policy changes and TPM enrollment wait for it.
        with self.assertRaisesRegex(RuntimeError, "incomplete"):
            self.apply("duress", "off")
        with self.assertRaisesRegex(RuntimeError, "incomplete"):
            security.ensure_tpm_allowed()
        self.tpm.stuck = False
        self.apply("lock-mode", "high")
        self.assertEqual(self.rc()["lock_mode"], "high")
        self.assertFalse(security.MARKER.exists())

    def test_high_refused_while_the_boot_lock_is_skipped(self):
        security.RC_CONF.write_text('login_skip="1"\n')
        with self.assertRaisesRegex(RuntimeError, "turn the boot lock on first"):
            self.apply("lock-mode", "high")
        self.assertEqual(self.rc(), {"login_skip": "1"})
        self.assertEqual(self.ran(), [])
        self.assertFalse(security.MARKER.exists())

    def test_low_keeps_the_boot_lock_choice(self):
        security.RC_CONF.write_text('lock_mode="high"\n')
        self.apply("lock-mode", "low")
        self.assertEqual(self.rc(), {"lock_mode": "low"})
        self.assertEqual(self.ran(), ["boot --no-prev"])

    def test_tpm_enrollment_checks_the_policy_when_it_runs(self):
        security.ensure_tpm_allowed()
        security.RC_CONF.write_text('login_skip="1"\n')
        with self.assertRaisesRegex(RuntimeError, "boot lock on"):
            security.ensure_tpm_allowed()
        security.RC_CONF.write_text('lock_mode="high"\n')
        with self.assertRaisesRegex(RuntimeError, "high threat level"):
            security.ensure_tpm_allowed()

    def test_biometrics_and_duress_lines_in_sudo_pam(self):
        self.apply("fingerprint", "on")
        self.apply("duress", "on")
        lines = security.SUDO_PAM.read_text().splitlines()
        self.assertEqual(lines[1], "auth\t\tsufficient\tpam_locachy_any.so locachy-lock-fingerprint")
        self.assertEqual(lines[2], "auth\t\toptional\tpam_locachy_duress.so")
        self.assertEqual(lines[3], "auth\t\tinclude\t\tsystem-auth")
        self.assertEqual(self.ran(), ["duress status", "boot --no-prev"])
        security.RC_CONF.write_text(security.RC_CONF.read_text() + 'lock_mode="high"\n')
        with self.assertRaisesRegex(RuntimeError, "password authentication only"):
            self.apply("face", "on")

    def test_duress_needs_its_password_and_an_encrypted_disk(self):
        os.environ["DURESS_STATUS"] = "not-set luks"
        with self.assertRaisesRegex(RuntimeError, "duress needs"):
            self.apply("duress", "on")
        self.assertNotIn("duress_enabled", self.rc())
        self.assertFalse(security.MARKER.exists())

    def test_remove_duress_turns_it_off_before_the_password_goes(self):
        security.RC_CONF.write_text('duress_enabled="1"\n')
        security.SUDO_PAM.write_text(pam_with("auth\t\toptional\tpam_locachy_duress.so"))
        self.apply("remove-duress")
        self.assertNotIn("duress_enabled", self.rc())
        self.assertNotIn("pam_locachy_duress", security.SUDO_PAM.read_text())
        self.assertEqual(self.ran(), ["duress clear", "boot --no-prev"])

    def test_refresh_never_keeps_an_old_verifier_and_a_failed_boot_is_not_applied(self):
        self.script(security.BOOT, "boot", "exit 1")
        with mock.patch.object(security.os, "kill") as signal_init, \
                self.assertRaises(subprocess.CalledProcessError):
            self.mode.return_value = "job"
            self.apply("refresh")
        signal_init.assert_not_called()
        self.mode.return_value = "offline"
        self.assertEqual(self.ran(), ["boot --no-prev"])
        self.assertTrue(security.MARKER.is_file())
        self.script(security.BOOT, "boot")
        self.apply("refresh")
        self.assertEqual(self.ran(), ["boot --no-prev"] * 2)
        self.assertFalse(security.MARKER.exists())

    def test_invalid_assignment_is_never_guessed(self):
        for assignment in ('lock_mode=high extra', 'lock_mode ="high"', 'auto_lock=0\v', 'login_skip=1"'):
            with self.subTest(assignment=assignment):
                security.RC_CONF.write_text(assignment + "\n")
                with self.assertRaisesRegex(RuntimeError, "invalid security policy assignment"):
                    self.apply("login-skip", "off")

    def test_queue_mode_submits_the_fixed_job_only(self):
        submitted = []
        self.mode.return_value = "queue"
        with mock.patch.object(security.os, "geteuid", lambda: 0), \
             mock.patch.object(security.locachy_jobs, "submit", lambda kind, args, **_: submitted.append((kind, args)) or 0):
            self.assertEqual(security.main(["set", "lock-mode", "high"]), 0)
            self.assertEqual(security.main(["remove-duress"]), 0)
            self.assertEqual(security.main(["refresh"]), 0)
        self.assertEqual(submitted, [("security-policy", ["set", "lock-mode", "high"]),
                                     ("security-policy", ["remove-duress"]),
                                     ("security-policy", ["refresh"])])
        self.assertNotIn("lock_mode", self.rc())
        self.assertEqual(self.ran(), [])


class LuksPolicyTest(unittest.TestCase):
    ROOT_UUID = "8129ca5c-784a-47e7-921a-d7a952726599"
    SWAP_UUID = "a1b2c3d4-e5f6-4708-9a0b-c1d2e3f45678"

    def policy(self, root, tree, *, labels="", swaps="", forced=False):
        # Run the same probe locachy-boot embeds, against the actual shared
        # mount/device interfaces and fixture kernel- and tool-output data.
        boot = (LINK / "locachy-boot").read_text()
        code = boot.split('>"$work/luks-policy" <<\'PY\'\n', 1)[1].split('\nPY\n', 1)[0]
        sys_helper = security.lsys.__file__
        argv = ["-", sys_helper, str(int(forced)), str(int(bool(swaps)))]
        lookup = subprocess.CompletedProcess(["blkid"], 0 if labels else 2, labels, "")
        with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "path", sys.path[:]), \
                mock.patch.object(security.lsys, "mountinfo_for", return_value=root), \
                mock.patch.object(security.lsys.os.path, "exists", side_effect=tree.__contains__), \
                mock.patch.object(security.lsys, "lsblk_devices", side_effect=lambda _cols, dev, **_: tree[dev]) as lsblk, \
                mock.patch.object(security.lsys, "capture_tool", return_value=lookup) as blkid, \
                mock.patch.object(Path, "read_text", return_value=swaps), contextlib.redirect_stdout(io.StringIO()) as out:
            exec(compile(code, str(LINK / "locachy-boot"), "exec"), {})
        return out.getvalue(), lsblk, blkid

    def test_live_root_through_lvm_and_active_swap_win_over_duplicate_labels(self):
        root = {"source": "/dev/mapper/root-lv", "majmin": "253:1"}
        tree = {"/dev/block/253:1": [{"path": "/dev/mapper/root-lv", "type": "lvm", "children": [
            {"path": "/dev/dm-0", "type": "crypt", "children": [
                {"path": "/dev/sda2", "fstype": "crypto_LUKS", "uuid": self.ROOT_UUID}]}]}],
            "/dev/dm-2": [{"path": "/dev/dm-2", "type": "crypt", "label": "locachy-swap", "children": [
                {"path": "/dev/sda3", "fstype": "crypto_LUKS", "uuid": self.SWAP_UUID}]}],
            "/dev/dm-4": [{"path": "/dev/dm-4", "type": "crypt", "label": "extra-swap", "children": [
                {"path": "/dev/sdc4", "fstype": "crypto_LUKS", "uuid": "deadbeef-dead-4eef-bead-deadbeef0001"}]}]}
        policy, lsblk, blkid = self.policy(root, tree, labels="/dev/sdb2\n/dev/sda2\n",
                                          swaps="Filename Type Size Used Priority\n/dev/dm-2 partition 1 0 -2\n"
                                                "/dev/dm-4 partition 1 0 -3\n")
        self.assertEqual(policy, f"require_luks=1\nroot_luks_uuid={self.ROOT_UUID}\nswap_luks_uuid={self.SWAP_UUID}\n")
        self.assertEqual({call.args[1] for call in lsblk.call_args_list}, set(tree))
        self.assertTrue(all("--inverse" in call.kwargs["options"] for call in lsblk.call_args_list))
        blkid.assert_not_called()

    def test_known_plain_root_is_not_redirected_to_another_disks_label(self):
        policy, _, blkid = self.policy({"source": "/dev/sda2", "majmin": "8:2"},
                                       {"/dev/sda2": [{"path": "/dev/sda2", "fstype": "ext4"}]})
        self.assertEqual(policy, "")
        blkid.assert_called() # for a swap that is not in use, never for the root
        self.assertTrue(all("LABEL=locachy-swap-crypt" in call.args[0] for call in blkid.call_args_list))

    def test_encrypted_swap_alone_does_not_require_encrypted_root(self):
        root = {"source": "/dev/sda2", "majmin": "8:2"}
        tree = {"/dev/sda2": [{"path": "/dev/sda2", "fstype": "ext4"}],
                "/dev/dm-2": [{"path": "/dev/dm-2", "type": "crypt", "label": "locachy-swap", "children": [
                    {"path": "/dev/sda3", "fstype": "crypto_LUKS", "uuid": self.SWAP_UUID}]}]}
        for forced in (False, True):
            policy, _, blkid = self.policy(root, tree, forced=forced,
                                           swaps="Filename Type Size Used Priority\n/dev/dm-2 partition 1 0 -2\n")
            self.assertEqual(policy, f"swap_luks_uuid={self.SWAP_UUID}\n")
            blkid.assert_not_called()

    def test_forced_image_without_a_target_does_not_pin_a_host_disk(self):
        policy, _, blkid = self.policy({"source": "overlay", "majmin": "0:1"}, {}, labels="/dev/sdb2\n", forced=True)
        self.assertEqual(policy, "")
        blkid.assert_not_called()

    def test_forced_mounted_target_without_a_uuid_does_not_publish(self):
        with self.assertRaisesRegex(SystemExit, r"mounted root /dev/mapper/target has no identifiable LUKS UUID"):
            self.policy({"source": "/dev/mapper/target", "majmin": "253:1"}, {}, forced=True)

    def test_ambiguous_fallback_names_every_matching_device_and_refuses_to_pin(self):
        root = {"source": "/dev/mapper/target", "majmin": "253:1"}
        with self.assertRaisesRegex(SystemExit, r"LABEL=locachy-crypt: /dev/sda2, /dev/sdb2"):
            self.policy(root, {}, labels="/dev/sdb2\n/dev/sda2\n", forced=True)


if __name__ == "__main__":
    unittest.main()
