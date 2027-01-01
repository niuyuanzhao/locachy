#!/usr/bin/env python3
"""locachy-tpm's TPM 2.0 and Secure Boot rules, with the firmware's
variables, the LUKS tools and the TPM played by doubles; nothing reaches a
disk, the firmware or a TPM.
  python3 -B tools/test-tpm.py
"""
import base64
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("tpm_tool", str(SOURCE / "link/locachy-tpm"))
spec = importlib.util.spec_from_loader(loader.name, loader)
tpm = importlib.util.module_from_spec(spec)
loader.exec_module(tpm)

OURS = b"\x30\x82our-certificate-der"
THEIRS = b"\x30\x82microsoft-certificate-der"
DISKS = {"/dev/root": "11111111-root", "/dev/swap": "22222222-swap"}


def signature_list(certs):
    """EFI_SIGNATURE_LIST of X.509 certificates, one owner GUID each."""
    out = b""
    for cert in certs:
        entry = b"\x11" * 16 + cert
        out += tpm.EFI_CERT_X509 + struct.pack("<III", 28 + len(entry), 0, len(entry)) + entry
    return out


class Tpm(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="tpm-test-")
        self.addCleanup(self.tmp.cleanup)
        root = Path(self.tmp.name)
        target = mock.patch.object(tpm.lsys, "BOOT_TARGET", root / "boot-target")
        target.start()
        self.addCleanup(target.stop)
        self.vars = {"SetupMode": b"\x00", "SecureBoot": b"\x01", "db": signature_list([THEIRS, OURS])}
        cert = root / "db.pem"
        cert.write_text("-----BEGIN CERTIFICATE-----\n" + base64.b64encode(OURS).decode() +
                        "\n-----END CERTIFICATE-----\n")
        public = root / "tpm2-pcr-public-key.pem"
        public.write_text("public\n")
        self.calls = []
        self.passwords = []
        self.security = tpm.security_helper()
        self.security.RC_CONF = root / "rc.conf"
        self.security.RC_CONF.write_text('login_skip="0"\nlock_mode="low"\n')
        self.security.LOCK = root / "security.lock"
        self.security.MARKER = root / "security-policy.json"
        self.patch("security_helper", lambda: self.security)
        mode = mock.patch.object(tpm.locachy_jobs, "execution_mode", return_value="offline")
        mode.start()
        self.addCleanup(mode.stop)
        self.failing = set()      # commands (their first two words) that fail
        self.tokens = {}       # dev -> [token]
        self.token_unlocks = set()  # devices whose external TPM token opens now
        self.pending_slots = set()  # (dev, key text), the extra password slots
        self.absent = set()         # disks blkid cannot find
        self.pcrs = root / "class/tpm0/pcr-sha256"  # measured by the firmware, 11 by the stub, 8 by nobody
        self.pcrs.mkdir(parents=True)
        (self.pcrs.parent / "tpm_version_major").write_text("2\n")
        for pcr, value in ((0, "3D45"), (2, "9A00"), (7, "65CA"), (8, "0000"), (11, "00B7"), (17, "FFFF")):
            (self.pcrs / str(pcr)).write_text(value * 16 + "\n")
        for name, value in (("TPM_CLASS", root / "class"), ("SB_DB_CERT", cert), ("PCR_PUBLIC", public), ("PENDING", root / "pending"),
                            ("LOCACHY_BOOT", root / "no-locachy-boot"), ("SECURITYFS", root / "no-securityfs")):
            self.patch(name, value)
        self.patch("efi_variable", lambda name, guid: self.vars.get(name))
        self.patch("find_luks_targets", lambda: list(DISKS))
        self.patch("device_tpm_tokens", lambda dev: list(enumerate(self.tokens.get(dev, []))))
        p = mock.patch.object(tpm.subprocess, "run", self.run_command)
        p.start()
        self.addCleanup(p.stop)

    def patch(self, name, value):
        p = mock.patch.object(tpm, name, value)
        p.start()
        self.addCleanup(p.stop)

    def run_command(self, command, **kwargs):
        env = kwargs.get("env") or {}
        pass_fds = kwargs.get("pass_fds", ())
        ram = []
        for fd in pass_fds:
            try:
                ram.append(os.read(fd, 4096))
            except OSError:
                ram.append(b"")
        if ram:
            self.assertNotIn("PASSWORD", env)
            self.assertTrue(any(a.startswith("--unlock-key-file=/proc/self/fd/") for a in command) or
                            command[:2] == ["cryptsetup", "luksAddKey"])
            self.passwords.extend(ram)
        self.calls.append((command, {k: env[k] for k in ("PASSWORD", "NEWPASSWORD", "NEWPIN", "PIN") if k in env}))
        out = ""
        failed = tuple(command[:2]) in self.failing or any(c in self.failing for c in command)
        rc = 1 if failed else 0
        if command[:2] == ["cryptsetup", "luksUUID"]:
            out = DISKS[command[2]] + "\n"
        elif command[:2] == ["blkid", "-U"]:
            dev = {u: d for d, u in DISKS.items()}[command[2]]
            out = "" if dev in self.absent else dev + "\n"
        elif command == [tpm.lsys.TPM_TOOL, "status", "--json"]:
            out = json.dumps({"enrolled": {"/dev/root": [{"pcrs": [7], "signed_pcrs": [11]}]}})
        elif command[:2] == ["cryptsetup", "luksDump"]:
            out = json.dumps({"keyslots": {"0": {}}, "tokens": {}})
        elif command[:2] == ["cryptsetup", "luksAddKey"] and not failed:
            dev = command[-2]
            uuid = DISKS[dev]
            request = tpm.pending_request()
            if request and uuid in request["devices"]:
                key = tpm.PENDING / request["devices"][uuid]
                self.assertEqual(ram[-1].decode("utf-8"), key.read_text())
                self.pending_slots.add((dev, key.read_text()))
        elif command[0] == "systemd-cryptenroll" and "--password" in command and not failed:
            # The key and its association must already be durable when a
            # command can change the header (or die after doing so).
            uuid = DISKS[command[-1]]
            request = tpm.pending_request()
            key = tpm.PENDING / request["devices"][uuid]
            self.assertEqual(key.read_text(), env["NEWPASSWORD"])
            self.pending_slots.add((command[-1], env["NEWPASSWORD"]))
        elif command[:2] == ["cryptsetup", "open"] and "--test-passphrase" in command and not failed:
            key = Path(command[command.index("--key-file") + 1]).read_text()
            token_opens = command[-1] in self.token_unlocks and "--disable-external-tokens" not in command
            rc = 0 if token_opens or (command[-1], key) in self.pending_slots else 2
        elif command[:2] == ["cryptsetup", "luksRemoveKey"] and not failed:
            self.pending_slots.discard((command[-1], Path(command[-2]).read_text()))
        return types.SimpleNamespace(returncode=rc, stdout=out, stderr="")

    def commands(self, first):
        return [c for c in self.calls if isinstance(c[0], list) and c[0][0] == first]

    def enrolled(self):
        """The TPM enrollments: (device, command, environment)."""
        return [(c[-1], c, env) for c, env in self.commands("systemd-cryptenroll") if "--tpm2-device=auto" in c]

    def quiet(self):
        stack = contextlib.ExitStack()
        stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
        stack.enter_context(contextlib.redirect_stderr(io.StringIO()))
        return stack

    def test_own_keys_are_this_machines_db_certificate_with_secure_boot_on(self):
        self.assertTrue(tpm.secure_boot_own())
        self.assertEqual(tpm.db_certificates(), [THEIRS, OURS])
        self.vars["db"] = signature_list([THEIRS])
        self.assertFalse(tpm.secure_boot_own())
        self.vars["db"] = signature_list([OURS])
        self.vars["SetupMode"] = b"\x01"
        self.assertFalse(tpm.secure_boot_own())
        self.vars["SetupMode"], self.vars["SecureBoot"] = b"\x00", b"\x00"
        self.assertFalse(tpm.secure_boot_own())
        self.vars["db"] = b"\x00" * 10  # cut short: nothing read past it
        self.assertEqual(tpm.db_certificates(), [])

    def test_with_own_keys_pcr_7_and_the_signed_pcr_11_policy_no_pin(self):
        tpm.enroll_tpm2("/dev/root", ("passphrase", "pass phrase"))
        [(dev, cmd, env)] = self.enrolled()
        self.assertEqual(dev, "/dev/root")
        for option in ("--tpm2-pcrs=7", f"--tpm2-public-key={tpm.PCR_PUBLIC}", "--tpm2-public-key-pcrs=11",
                       "--wipe-slot=tpm2"):
            self.assertIn(option, cmd)
        self.assertFalse(any("pin" in option for option in cmd))
        self.assertEqual(env, {})
        self.assertIn(b"pass phrase", self.passwords)

    def test_without_own_keys_heads_binding_pcrs_0_7_without_the_pcr_key(self):
        """As HEAD binds, also when a PCR key is on the disk (systemd-cryptenroll
        would take it by itself): nothing refused, no PIN."""
        self.vars["db"] = signature_list([THEIRS])
        with mock.patch.object(sys, "argv", ["locachy-tpm", "enroll", "--passphrase-stdin"]), \
                mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), self.quiet():
            self.assertEqual(tpm.main(), 0)
        enrolled = self.enrolled()
        self.assertEqual([d for d, _, _ in enrolled], ["/dev/root", "/dev/swap"])
        for _, cmd, env in enrolled:
            self.assertIn("--tpm2-pcrs=0+7", cmd)
            self.assertIn("--tpm2-public-key=", cmd)
            self.assertNotIn("--tpm2-public-key-pcrs=11", cmd)
            self.assertFalse(any("pin" in option for option in cmd))
            self.assertEqual(env, {})
            self.assertIn(b"pw", self.passwords)
        # --pcrs is HEAD's literal binding even with own keys on.
        self.calls.clear()
        self.vars["db"] = signature_list([OURS])
        with mock.patch.object(sys, "argv", ["locachy-tpm", "enroll", "--pcrs", "0+2+7", "--passphrase-stdin",
                                             "/dev/root"]), \
                mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), self.quiet():
            self.assertEqual(tpm.main(), 0)
        [(_, cmd, _)] = self.enrolled()
        self.assertIn("--tpm2-pcrs=0+2+7", cmd)

    def test_mutating_cli_registers_fixed_jobs_before_touching_disks(self):
        accepted = []
        def submit(kind, args=(), secret=None, wait=True, startup_wait=0):
            accepted.append((kind, list(args), secret, wait, startup_wait))
            return 0
        mode = mock.patch.object(tpm.locachy_jobs, "execution_mode", return_value="queue")
        queue = mock.patch.object(tpm.locachy_jobs, "submit", side_effect=submit)
        for seam in (mode, queue):
            seam.start()
            self.addCleanup(seam.stop)
        cases = [
            (["enroll", "--passphrase-stdin", "/dev/root"], "tpm-enroll", ["/dev/root"], "pw"),
            (["clear", "/dev/root"], "tpm-clear", ["/dev/root"], None),
            (["prepare", "--passphrase-stdin"], "tpm-prepare", [], "pw"),
            (["secure-boot", "--enroll", "--microsoft", "--passphrase-stdin"], "secure-boot",
             ["--enroll", "--microsoft", "--passphrase-stdin"], "pw"),
            (["enroll", "--pending", "--submit-only"], "tpm-pending", [], None),
        ]
        for command, kind, args, secret in cases:
            with self.subTest(command=command), \
                 mock.patch.object(sys, "argv", ["locachy-tpm", *command]), \
                 mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                 mock.patch.object(tpm.os, "geteuid", return_value=0), self.quiet():
                self.assertEqual(tpm.main(), 0)
                self.assertEqual(accepted[-1][:3], (kind, args, secret))
        self.assertEqual(self.calls, [])
        self.assertFalse(accepted[-1][3])

    def test_rebuild_failure_is_reported_by_enroll_clear_and_pending(self):
        boot = Path(self.tmp.name) / "locachy-boot"
        boot.write_text("fixture")
        self.patch("LOCACHY_BOOT", boot)
        self.failing.add(str(boot))
        for command in (["enroll", "--passphrase-stdin", "/dev/root"], ["clear", "/dev/root"]):
            with self.subTest(command=command), \
                    mock.patch.object(sys, "argv", ["locachy-tpm"] + command), \
                    mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                    mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                    mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), self.quiet():
                self.assertEqual(tpm.main(), 1)
        with self.quiet():
            tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
            self.assertEqual(tpm.cmd_pending(), 1)
        self.assertIn(([str(boot), "--luks"], {}), self.calls)

    def test_enroll_clear_and_pending_rewrite_the_boot_target_even_when_the_rebuild_fails(self):
        # The boot target's kexec lines follow the bindings (PCR 11 rules kexec
        # out) through the shared writer, before the image is made again.
        boot = Path(self.tmp.name) / "locachy-boot"
        boot.write_text("fixture")
        self.patch("LOCACHY_BOOT", boot)
        self.failing.add(str(boot))
        tpm.lsys.BOOT_TARGET.write_text("release=fixture\nuki=/efi/test.efi\nkexec=1\n")
        writer = [tpm.lsys.TPM_TOOL, "status", "--json"]
        for command in (["enroll", "--passphrase-stdin", "/dev/root"], ["clear", "/dev/root"]):
            self.calls.clear()
            with self.subTest(command=command), \
                    mock.patch.object(sys, "argv", ["locachy-tpm"] + command), \
                    mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                    mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                    mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), self.quiet():
                self.assertEqual(tpm.main(), 1)
                commands = [c for c, _ in self.calls]
                self.assertIn(writer, commands)
                self.assertLess(commands.index(writer), commands.index([str(boot), "--luks"]))
        self.calls.clear()
        with self.quiet():
            tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
            self.assertEqual(tpm.cmd_pending(), 1)
        self.assertIn(writer, [c for c, _ in self.calls])
        # A failing writer fails the command too, with the image made.
        self.failing.discard(str(boot))
        self.addCleanup(setattr, tpm.lsys, "BOOT_TARGET", tpm.lsys.BOOT_TARGET)
        tpm.lsys.BOOT_TARGET = Path(self.tmp.name) / "target-directory"
        tpm.lsys.BOOT_TARGET.mkdir()
        self.assertIn("kexec=0", (Path(self.tmp.name) / "boot-target").read_text())
        self.calls.clear()
        with mock.patch.object(sys, "argv", ["locachy-tpm", "clear", "/dev/root"]), \
                mock.patch.object(tpm.os, "geteuid", lambda: 0), self.quiet():
            self.assertEqual(tpm.main(), 1)
        self.assertIn(([str(boot), "--luks"], {}), self.calls)

    def test_no_pcr_key_no_enrollment(self):
        tpm.PCR_PUBLIC.unlink()
        with self.assertRaisesRegex(RuntimeError, "no PCR key"):
            tpm.enroll_tpm2("/dev/root", ("passphrase", "pw"))
        self.assertEqual(self.calls, [])

    def test_pending_key_check_rejects_bogus_key_even_when_tpm_unlocks(self):
        self.token_unlocks.update(DISKS)
        key = Path(self.tmp.name) / "bogus.key"
        key.write_text("not enrolled in any key slot")
        for dev in DISKS:
            # cryptsetup can try external tokens before the given key file.
            # A zero status without disabling them is not proof of this key.
            result = tpm.subprocess.run(["cryptsetup", "open", "--test-passphrase", "--key-file", str(key), dev])
            self.assertEqual(result.returncode, 0)
            self.assertFalse(tpm.pending_key_present(dev, key))
            self.pending_slots.add((dev, key.read_text()))
            self.assertTrue(tpm.pending_key_present(dev, key))
            self.pending_slots.remove((dev, key.read_text()))
            self.assertFalse(tpm.pending_key_present(dev, key))

    def test_prepare_adds_both_pending_slots_while_tpm_opens_and_retry_reuses_them(self):
        self.token_unlocks.update(DISKS)
        unlocks = {dev: ("tpm2",) for dev in DISKS}
        tpm.prepare_pending(list(DISKS), unlocks)
        request = tpm.pending_request()
        keys = {dev: (tpm.PENDING / request["devices"][uuid]).read_text() for dev, uuid in DISKS.items()}
        self.assertEqual(self.pending_slots, set(keys.items()))
        added = [cmd for cmd, _ in self.commands("systemd-cryptenroll") if "--password" in cmd]
        self.assertEqual([cmd[-1] for cmd in added], list(DISKS))
        self.assertTrue(all("--unlock-tpm2-device=auto" in cmd for cmd in added))
        self.calls.clear()
        tpm.prepare_pending(list(DISKS), unlocks)
        self.assertEqual(self.pending_slots, set(keys.items()))
        self.assertFalse(any("--password" in cmd for cmd, _ in self.commands("systemd-cryptenroll")))
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        self.assertFalse(tpm.PENDING.exists())
        self.assertEqual(self.pending_slots, set())

    def test_installer_leaves_key_slots_then_the_first_start_with_own_keys_binds_and_removes_them(self):
        with self.quiet():
            tpm.prepare_pending(list(DISKS), {d: ("passphrase", "pass phrase") for d in DISKS})
        pending = tpm.PENDING
        self.assertEqual(pending.stat().st_mode & 0o777, 0o700)
        request = json.loads((pending / "request.json").read_text())
        self.assertEqual(sorted(request["devices"]), sorted(DISKS.values()))
        added = [(c, env) for c, env in self.commands("cryptsetup") if c[1] == "luksAddKey"]
        self.assertEqual([c[-2] for c, _ in added], ["/dev/root", "/dev/swap"])
        for c, env in added:
            key = pending / request["devices"][DISKS[c[-2]]]
            self.assertEqual(key.stat().st_mode & 0o777, 0o600)
            self.assertEqual(env, {})
            self.assertIn(b"pass phrase", self.passwords)
            self.assertIn(key.read_bytes(), self.passwords)
            self.assertEqual(len(key.read_text()), 64)
        self.calls.clear()

        # A start without Secure Boot on: it waits.
        self.vars["SecureBoot"] = b"\x00"
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        self.assertTrue(pending.is_dir())
        self.assertEqual(self.enrolled(), [])

        self.vars["SecureBoot"] = b"\x01"
        keys = {d: pending / request["devices"][u] for d, u in DISKS.items()}
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        enrolled = self.enrolled()
        self.assertEqual(sorted(d for d, _, _ in enrolled), sorted(DISKS))
        for dev, cmd, env in enrolled:
            self.assertIn(f"--unlock-key-file={keys[dev]}", cmd)
            self.assertIn("--tpm2-pcrs=7", cmd)
            self.assertIn("--tpm2-public-key-pcrs=11", cmd)
            self.assertEqual(env, {})
        removed = [c for c, _ in self.commands("cryptsetup") if c[1] == "luksRemoveKey"]
        self.assertEqual(sorted((c[-1], c[-2]) for c in removed), sorted((d, str(keys[d])) for d in DISKS))
        self.assertFalse(pending.exists())

    def test_secure_boot_enroll_signs_first_and_rebinds_what_the_tpm_opened(self):
        made = []
        self.patch("SB_DB_KEY", Path(self.tmp.name) / "db.key")
        self.patch("PCR_PRIVATE", Path(self.tmp.name) / "pcr.key")
        self.patch("rebuild_boot", lambda *a: made.append("boot") or 0)
        image = Path(self.tmp.name) / "locachy.efi"
        image.write_bytes(b"EFI")
        self.patch("BOOT_IMAGE", image)
        self.patch("ESP_IMAGES", (image,))
        args = types.SimpleNamespace(enroll=True, microsoft=False, passphrase_stdin=False)
        with self.quiet() as out:
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        commands = [c[0][:2] for c in self.calls]
        self.assertIn(["sbctl", "create-keys"], commands)
        self.assertIn(["ukify", "genkey"], commands)
        self.assertNotIn(["sbctl", "enroll-keys"], commands)

        # Setup mode, the root bound as HEAD binds: its TPM token adds the
        # key slot of the binding to come (no passphrase), then the keys.
        self.vars["SetupMode"] = b"\x01"
        self.tokens["/dev/root"] = [{"type": "systemd-tpm2", "tpm2-pcrs": [0, 7]}]
        self.calls.clear()
        args.microsoft = True
        with self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 0)
        self.assertEqual(made, ["boot"])
        sequence = [c for c, _ in self.calls if c[0] == "systemd-cryptenroll" or c[:2] == ["sbctl", "enroll-keys"]]
        self.assertEqual(sequence[0][:2], ["systemd-cryptenroll", "--password"])
        self.assertIn("--unlock-tpm2-device=auto", sequence[0])
        self.assertEqual(sequence[0][-1], "/dev/root")
        self.assertEqual(sequence[-1], ["sbctl", "enroll-keys", "--microsoft"])
        self.assertTrue((tpm.PENDING / "request.json").is_file())
        tpm.drop_pending()

        # The TPM does not open it here (bound with the signed policy): the
        # passphrase; sbctl refusing leaves no binding waiting.
        self.calls.clear()
        self.failing = {"--unlock-tpm2-device=auto", "enroll-keys"}
        with self.quiet(), mock.patch.object(tpm.getpass, "getpass", lambda prompt: "typed"):
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        added = [env for c, env in self.commands("cryptsetup") if c[1] == "luksAddKey"]
        self.assertTrue(added and all("PASSWORD" not in env and "NEWPASSWORD" not in env for env in added))
        self.assertIn(b"typed", self.passwords)
        self.assertFalse(tpm.PENDING.exists())

    def test_keys_are_not_enrolled_when_the_signed_image_is_not_on_the_esp(self):
        self.patch("SB_DB_KEY", Path(self.tmp.name) / "db.key")
        self.patch("PCR_PRIVATE", Path(self.tmp.name) / "pcr.key")
        self.patch("rebuild_boot", lambda *a: 0)
        self.patch("BOOT_IMAGE", Path(self.tmp.name) / "missing.efi")
        self.vars["SetupMode"] = b"\x01"
        args = types.SimpleNamespace(enroll=True, microsoft=False, passphrase_stdin=False)
        with self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        self.assertNotIn(["sbctl", "enroll-keys"], [c[0][:2] for c in self.calls])

    def test_keys_are_not_enrolled_unless_the_esp_image_verifies(self):
        self.patch("SB_DB_KEY", Path(self.tmp.name) / "db.key")
        self.patch("PCR_PRIVATE", Path(self.tmp.name) / "pcr.key")
        self.patch("rebuild_boot", lambda *a: 0)
        image = Path(self.tmp.name) / "locachy.efi"
        image.write_bytes(b"EFI")
        esp = [Path(self.tmp.name) / f"esp-{n}.efi" for n in (1, 2)]
        for p in esp:
            p.write_bytes(b"EFI")
        self.patch("BOOT_IMAGE", image)
        self.patch("ESP_IMAGES", tuple(esp))
        self.vars["SetupMode"] = b"\x01"
        args = types.SimpleNamespace(enroll=True, microsoft=False, passphrase_stdin=False)

        # The signature check of the image on the ESP is the one this machine's db certificate makes:
        # verified with sbverify, once per image, and the keys follow only when every image verifies.
        with self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 0)
        verified = [c for c, _ in self.calls if c[0] == "sbverify"]
        self.assertEqual([c[-1] for c in verified], [str(p) for p in tpm.ESP_IMAGES])
        self.assertTrue(all(c[1:3] == ["--cert", str(tpm.SB_DB_CERT)] for c in verified))
        self.assertIn(["sbctl", "enroll-keys"], [c[0][:2] for c in self.calls])

        # sbverify rejects an image: no key is enrolled.
        self.calls.clear()
        self.vars["SetupMode"] = b"\x01"
        self.failing = {"sbverify"}
        with self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        self.assertNotIn(["sbctl", "enroll-keys"], [c[0][:2] for c in self.calls])

        # No db certificate to check against: refused before any verifier runs.
        self.calls.clear()
        self.failing = set()
        self.patch("SB_DB_CERT", Path(self.tmp.name) / "no-such-cert.pem")
        with self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        self.assertFalse([c for c, _ in self.calls if c[0] == "sbverify"])
        self.assertNotIn(["sbctl", "enroll-keys"], [c[0][:2] for c in self.calls])

        # No sbverify on the system: sbctl verify decides, and its refusal keeps the keys out.
        self.calls.clear()
        real_run = self.run_command

        def without_sbverify(command, **kwargs):
            if command[0] == "sbverify":
                raise FileNotFoundError(2, "sbverify: not found")
            return real_run(command, **kwargs)

        self.patch("SB_DB_CERT", Path(self.tmp.name) / "db.pem")
        self.failing = {"verify"}
        with mock.patch.object(tpm.subprocess, "run", without_sbverify), self.quiet():
            self.assertEqual(tpm.cmd_secure_boot(args), 1)
        self.assertIn(["sbctl", "verify", str(tpm.ESP_IMAGES[0])], [c for c, _ in self.calls])
        self.assertNotIn(["sbctl", "enroll-keys"], [c[0][:2] for c in self.calls])

    def test_a_new_binding_or_clear_gives_up_the_waiting_one(self):
        with self.quiet():
            tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        self.vars["db"] = signature_list([THEIRS])
        with mock.patch.object(sys, "argv", ["locachy-tpm", "enroll", "--passphrase-stdin", "/dev/root"]), \
                mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), self.quiet():
            self.assertEqual(tpm.main(), 0)
        self.assertFalse(tpm.PENDING.exists())
        self.assertIn("luksRemoveKey", [c[1] for c, _ in self.commands("cryptsetup")])

    def test_missing_disk_keeps_its_pending_binding_while_other_disk_finishes(self):
        tpm.prepare_pending(list(DISKS), {d: ("passphrase", "pw") for d in DISKS})
        self.calls.clear()
        self.absent.add("/dev/swap")
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 1)
        request = tpm.pending_request()
        self.assertEqual(list(request["devices"]), [DISKS["/dev/swap"]])
        self.assertTrue((tpm.PENDING / request["devices"][DISKS["/dev/swap"]]).is_file())
        self.assertEqual([d for d, _, _ in self.enrolled()], ["/dev/root"])
        self.absent.clear()
        self.calls.clear()
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        self.assertEqual([d for d, _, _ in self.enrolled()], ["/dev/swap"])
        self.assertFalse(tpm.PENDING.exists())
        self.assertEqual(self.pending_slots, set())

    def test_failed_pending_slot_removal_keeps_the_key_and_retries_cleanup_only(self):
        tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        request = tpm.pending_request()
        key = tpm.PENDING / request["devices"][DISKS["/dev/root"]]
        text = key.read_text()
        self.failing.add("luksRemoveKey")
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 1)
        self.assertEqual(key.read_text(), text)
        self.assertIn(("/dev/root", text), self.pending_slots)
        self.assertEqual(tpm.pending_request()["enrolled"], [DISKS["/dev/root"]])
        self.calls.clear()
        self.failing.clear()
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        self.assertEqual(self.enrolled(), [])
        self.assertFalse(tpm.PENDING.exists())

    def test_drop_pending_retains_missing_or_unremovable_slots_and_returns_failure(self):
        tpm.prepare_pending(list(DISKS), {d: ("passphrase", "pw") for d in DISKS})
        self.absent.add("/dev/swap")
        self.failing.add("luksRemoveKey")
        before = {u: (tpm.PENDING / n).read_text() for u, n in tpm.pending_request()["devices"].items()}
        with self.quiet(), self.assertRaisesRegex(RuntimeError, "cleanup incomplete"):
            tpm.drop_pending()
        self.assertEqual(before, {u: (tpm.PENDING / n).read_text()
                                  for u, n in tpm.pending_request()["devices"].items()})
        self.failing.clear()
        self.absent.clear()
        tpm.drop_pending()
        self.assertFalse(tpm.PENDING.exists())
        self.assertEqual(self.pending_slots, set())

    def test_interrupted_prepare_reuses_the_key_and_does_not_add_a_second_slot(self):
        # Stop after the header changed, before cryptsetup luksAddKey returned.
        real_run = self.run_command
        def interrupted(command, **kwargs):
            result = real_run(command, **kwargs)
            if command[:2] == ["cryptsetup", "luksAddKey"]:
                raise OSError("interrupted after adding the key")
            return result
        with mock.patch.object(tpm.subprocess, "run", interrupted), \
                self.assertRaisesRegex(OSError, "interrupted"):
            tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        request = tpm.pending_request()
        key = tpm.PENDING / request["devices"][DISKS["/dev/root"]]
        text = key.read_text()
        self.calls.clear()
        tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        self.assertEqual(key.read_text(), text)
        self.assertFalse(any(c[:2] == ["cryptsetup", "luksAddKey"] for c, _ in self.commands("cryptsetup")))
        self.assertEqual(self.pending_slots, {("/dev/root", text)})

    def test_failed_atomic_request_save_preserves_the_old_request_and_no_header_changes(self):
        tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        before = (tpm.PENDING / "request.json").read_text()
        real_replace = tpm.os.replace
        # os.replace's own shape: locachy_config renames by name in the open
        # directory (src_dir_fd, dst_dir_fd).
        def fail_request(src, dst, *, src_dir_fd=None, dst_dir_fd=None):
            if Path(dst).name == "request.json":
                raise OSError("cannot replace request")
            real_replace(src, dst, src_dir_fd=src_dir_fd, dst_dir_fd=dst_dir_fd)
        self.calls.clear()
        with mock.patch.object(tpm.os, "replace", fail_request), self.assertRaisesRegex(OSError, "cannot replace"):
            tpm.prepare_pending(["/dev/swap"], {"/dev/swap": ("passphrase", "pw")})
        self.assertEqual((tpm.PENDING / "request.json").read_text(), before)
        self.assertFalse(any(c[:2] == ["cryptsetup", "luksAddKey"] for c, _ in self.commands("cryptsetup")))
        # The unassociated key was never used; reuse it after the retry.
        key = tpm.PENDING / (DISKS["/dev/swap"] + ".key")
        text = key.read_text()
        tpm.prepare_pending(["/dev/swap"], {"/dev/swap": ("passphrase", "pw")})
        self.assertEqual(key.read_text(), text)
        self.assertIn(("/dev/swap", text), self.pending_slots)

    def test_interrupted_retirement_retries_without_the_already_removed_slot(self):
        tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        request = tpm.pending_request()
        key = tpm.PENDING / request["devices"][DISKS["/dev/root"]]
        real_write = tpm.locachy_config.write_json_record
        def fail_empty(path, request, *args, **kwargs):
            if path == tpm.PENDING / "request.json" and not request["devices"]:
                raise OSError("stopped after removing the slot")
            return real_write(path, request, *args, **kwargs)
        with mock.patch.object(tpm.locachy_config, "write_json_record", fail_empty), self.quiet():
            self.assertEqual(tpm.cmd_pending(), 1)
        self.assertTrue(key.is_file())
        self.assertEqual(self.pending_slots, set())
        self.calls.clear()
        with self.quiet():
            self.assertEqual(tpm.cmd_pending(), 0)
        self.assertEqual(self.enrolled(), [])
        self.assertFalse(any(c[1] == "luksRemoveKey" for c, _ in self.commands("cryptsetup")))
        self.assertFalse(tpm.PENDING.exists())

    def test_unreadable_key_check_or_corrupt_request_never_discards_recovery_material(self):
        tpm.prepare_pending(["/dev/root"], {"/dev/root": ("passphrase", "pw")})
        request = tpm.pending_request()
        key = tpm.PENDING / request["devices"][DISKS["/dev/root"]]
        self.failing.add("--test-passphrase")
        with self.quiet(), self.assertRaisesRegex(RuntimeError, "cleanup incomplete"):
            tpm.drop_pending()
        self.assertTrue(key.is_file())
        self.assertEqual(tpm.pending_request(), request)
        (tpm.PENDING / "request.json").write_text('{"devices":')
        with self.assertRaisesRegex(RuntimeError, "left untouched"):
            tpm.drop_pending()
        self.assertTrue(key.is_file())

    def test_pcrs_the_firmware_never_extends_are_refused_with_the_reason(self):
        """All zeros (or ones) in every bank: any system started here has the
        same. Nothing is changed on the disk, and an old binding stays."""
        self.tokens["/dev/root"] = [{"type": "systemd-tpm2", "tpm2-pcrs": [0, 7]}]
        own, theirs = signature_list([OURS]), signature_list([THEIRS])
        zero, passphrase = "0" * 64 + "\n", ["--passphrase-stdin", "/dev/root"]
        for db, pcr7, options, said in ((theirs, zero, [], "PCR 7 of"), (own, zero, [], "PCR 7 of"),
                                        (own, None, ["--pcrs", "0+2+8+17"], "PCR 8+17 of")):
            with self.subTest(said=said, own=db == own), \
                    mock.patch.object(sys, "argv", ["locachy-tpm", "enroll", *options, *passphrase]), \
                    mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                    mock.patch.object(tpm.os, "geteuid", lambda: 0), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                self.vars["db"] = db
                (self.pcrs / "7").write_text(pcr7 or "65CA" * 16)
                self.calls.clear()
                self.assertEqual(tpm.main(), 1)
                self.assertIn(said, err.getvalue())
                self.assertIn("does not record in the TPM what it starts", err.getvalue())
                self.assertEqual(self.commands("systemd-cryptenroll") + self.commands("cryptsetup"), [])
        # The installer's waiting binding is refused before it makes a key slot; status says why.
        (self.pcrs / "7").write_text(zero)
        with mock.patch.object(sys, "argv", ["locachy-tpm", "prepare", "--passphrase-stdin"]), \
                mock.patch.object(sys, "stdin", io.StringIO("pw\n")), \
                mock.patch.object(tpm.os, "geteuid", lambda: 0), self.quiet():
            self.assertEqual(tpm.main(), 1)
        self.assertFalse(tpm.PENDING.exists())
        with contextlib.redirect_stdout(io.StringIO()) as out:
            tpm.cmd_status(types.SimpleNamespace(json=True))
        st = json.loads(out.getvalue())
        self.assertIn("PCR 7 of", st["refused"])
        self.assertEqual(st["enrolled"]["/dev/root"][0]["pcrs"], [0, 7])
        # Another bank that is extended is enough: systemd binds that one.
        sha1 = self.pcrs.parent / "pcr-sha1"
        sha1.mkdir()
        (sha1 / "7").write_text("65CA" * 10 + "\n")
        self.assertEqual(tpm.not_measured([7]), "")

    def test_tpm12_refuses_an_unextended_pcr_before_it_clears_the_old_binding(self):
        def command(fd, tag, ordinal, body=b"", *, auth=None):
            return {0x65: (0, struct.pack(">II", 4, 24)), 0x15: (0, bytes(20))}.get(ordinal, (0, b""))
        self.patch("_tpm12_cmd", command)
        self.patch("tpm12_sysfs_flags", lambda dev: (True, True, True))
        self.patch("clear_device_tpm", lambda dev: self.fail("the old binding was cleared"))
        with self.assertRaisesRegex(RuntimeError, "PCR 0 of the TPM shows no measurement"):
            tpm.enroll_tpm12("/dev/root", os.devnull, "pw", [0])

    def test_status_says_which_binding(self):
        self.tokens["/dev/root"] = [{"type": "systemd-tpm2", "tpm2-pcrs": [7], "tpm2_pubkey": "x",
                                     "tpm2_pubkey_pcrs": [11]}]
        self.tokens["/dev/swap"] = [{"type": "systemd-tpm2", "tpm2-pcrs": [0, 7]}]
        with mock.patch.object(tpm, "tpm_info", lambda: (2, "/dev/tpm0")), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            tpm.cmd_status(types.SimpleNamespace(json=True))
        st = json.loads(out.getvalue())
        self.assertEqual(st["enrolled"]["/dev/root"], [{"type": "systemd-tpm2", "pcrs": [7], "signed_pcrs": [11]}])
        self.assertEqual(st["enrolled"]["/dev/swap"], [{"type": "systemd-tpm2", "pcrs": [0, 7], "signed_pcrs": []}])
        self.assertTrue(st["bound_own_keys"] and st["secure_boot_own"])
        self.assertFalse(st["pending"] or st["refused"])
        self.assertNotIn("pin", out.getvalue())

    def test_tpm12_rolls_back_only_one_unambiguous_new_slot(self):
        dev = "/dev/root"
        old_slots = {"0", "4"}
        real_run = self.run_command
        self.patch("clear_device_tpm", lambda dev: None)
        self.patch("tpm12_seal_secret", lambda dev, key, pcrs: b"sealed")
        for added, remove_fails, message in (
            ({"3"}, False, "cryptsetup token import failed"),
            ({"3"}, True, "cryptsetup token import failed.*could not remove new LUKS2 keyslot 3.*exit status 1"),
            ({"3", "7"}, False, r"before: \['0', '4'\], after: \['0', '3', '4', '7'\]"),
            (set(), False, r"before: \['0', '4'\], after: \['0', '4'\]"),
        ):
            slots = old_slots.copy()
            removed, imported = [], []

            def run(command, **kwargs):
                action = command[1]
                if action == "luksDump":
                    return types.SimpleNamespace(returncode=0, stdout=json.dumps({"keyslots": dict.fromkeys(slots),
                                                                                  "tokens": {}}))
                if action == "luksAddKey":
                    self.assertIn("--disable-external-tokens", command)
                    slots.update(added)
                    return real_run(command, **kwargs)
                if action == "token":
                    imported.append(json.loads(kwargs["input"])["keyslots"])
                    return types.SimpleNamespace(returncode=1)
                if action == "luksKillSlot":
                    [fd] = kwargs["pass_fds"]
                    self.assertEqual(command[command.index("--key-file") + 1], f"/proc/self/fd/{fd}")
                    self.assertEqual(os.read(fd, 4096), b"pw")  # fresh pipe, not the pipe consumed by luksAddKey
                    self.assertTrue(kwargs["check"])
                    self.assertEqual(command[-2:], [dev, "3"])
                    removed.append(command[-1])
                    if remove_fails:
                        raise tpm.subprocess.CalledProcessError(1, command)
                    slots.remove(command[-1])
                    return types.SimpleNamespace(returncode=0)
                self.fail(f"unexpected command: {command}")

            with self.subTest(added=added, remove_fails=remove_fails), \
                    mock.patch.object(tpm.subprocess, "run", run), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                with self.assertRaisesRegex(RuntimeError, message):
                    tpm.enroll_tpm12(dev, "/dev/tpm1", "pw", [0])
                self.assertIn(f"TPM unlocking is now off for {dev}; the recovery passphrase still works",
                              err.getvalue())
                self.assertEqual(imported, [["3"]] if len(added) == 1 else [])
                self.assertEqual(removed, ["3"] if len(added) == 1 else [])
                self.assertEqual(slots, old_slots | (set() if removed and not remove_fails else added))

    def test_tpm12_token_records_the_tpm_that_sealed_and_no_env_picks_it(self):
        """The unseal plugin must open the TPM enrollment sealed with: the
        token says which (tpm_device, the sysfs name); nothing in the
        environment chooses the device of this root tool."""
        self.assertNotIn("LOCACHY_TPM", (SOURCE / "link/locachy-tpm").read_text())
        with mock.patch.dict(os.environ, {"LOCACHY_TPM_DEV": "/dev/fake", "LOCACHY_TPM_VER": "1"}):
            self.assertNotEqual(tpm.tpm_info(), (1, "/dev/fake"))
        imported = []
        real_run = self.run_command

        def run(command, **kwargs):
            if command[:3] == ["cryptsetup", "token", "import"]:
                imported.append(json.loads(kwargs["input"]))
            return real_run(command, **kwargs)
        slots = iter([{"keyslots": {"0": {}}, "tokens": {}}, {"keyslots": {"0": {}, "1": {}}, "tokens": {}}])
        with mock.patch.object(tpm.subprocess, "run", run), \
                mock.patch.object(tpm, "clear_device_tpm", lambda dev: None), \
                mock.patch.object(tpm, "tpm12_seal_secret", lambda dev, key, pcrs: b"\x01" * 64), \
                mock.patch.object(tpm, "luks_meta", lambda dev: next(slots)):
            tpm.enroll_tpm12("/dev/root", "/dev/tpm1", "pw", [0])
        [token] = imported
        self.assertEqual((token["type"], token["keyslots"], token["pcrs"], token["tpm_device"]),
                         ("locachy-tpm12", ["1"], [0], "tpm1"))
        print("PASS tpm: the TPM 1.2 token records the TPM that sealed (tpm_device); no environment override",
              flush=True)


if __name__ == "__main__":
    unittest.main()
