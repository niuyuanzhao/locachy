#!/usr/bin/env python3
"""Device-free unit tests for managed OpenSSH server support in tailnet-ssh-client."""
import importlib.machinery
import importlib.util
import io
import ipaddress
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest.mock import Mock, patch
from urllib.parse import urlparse

SOURCE = Path(__file__).resolve().parents[1] / "link/tailnet-ssh-client"
# The shared locachy_*.py modules, imported normally, from the source tree.
sys.path.insert(0, str(SOURCE.parent))
sys.dont_write_bytecode = True
import locachy_network as network

SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
if SCRATCH:
    Path(SCRATCH).mkdir(parents=True, exist_ok=True)

loader = importlib.machinery.SourceFileLoader("tailnet_ssh_client", str(SOURCE))
spec = importlib.util.spec_from_loader(loader.name, loader)
mod = importlib.util.module_from_spec(spec)
loader.exec_module(mod)


def check_fixture_path(path, **kwargs):
    return mod.lsys.check_trusted_path(path, owners=(os.geteuid(),), err_cls=RuntimeError, **kwargs)


class SshdConfigTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="sshd-config-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.root.chmod(0o755)

    def _gen_keypair(self, name, comment=""):
        path = self.root / name
        cmd = ["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(path)]
        if comment:
            cmd.extend(["-C", comment])
        subprocess.run(cmd, check=True, stdin=subprocess.DEVNULL)
        return path, Path(str(path) + ".pub").read_text(encoding="utf-8").strip()

    def test_trusted_path_requires_root_group_and_mode_mask(self):
        good = types.SimpleNamespace(st_mode=stat.S_IFREG | 0o600, st_uid=0, st_gid=0)
        bad_uid = types.SimpleNamespace(st_mode=stat.S_IFREG | 0o600, st_uid=1000, st_gid=0)
        bad_gid = types.SimpleNamespace(st_mode=stat.S_IFREG | 0o600, st_uid=0, st_gid=1000)
        bad_mode = types.SimpleNamespace(st_mode=stat.S_IFREG | 0o644, st_uid=0, st_gid=0)
        bad_kind = types.SimpleNamespace(st_mode=stat.S_IFLNK | 0o600, st_uid=0, st_gid=0)
        with patch.object(mod.os, "lstat", return_value=good):
            self.assertIs(mod.check_ssh_path("key", forbid_mode=0o177), good)
        for info in (bad_uid, bad_gid, bad_mode, bad_kind):
            with self.subTest(info=info), patch.object(mod.os, "fstat", return_value=info):
                with self.assertRaises(RuntimeError):
                    mod.check_ssh_path(10, forbid_mode=0o177)

    def test_rc_conf_parsing(self):
        missing = self.root / "missing.conf"
        self.assertEqual(mod.read_rc(missing), ("tailscale", 22, False))

        rc = self.root / "rc.conf"
        rc.write_text(
            "# comment\n"
            "\n"
            'ssh_listen="lan"\n'
            'ssh_port="2222" # custom port\n'
            'ssh_password="1"\n',
            encoding="utf-8",
        )
        self.assertEqual(mod.read_rc(rc), ("lan", 2222, True))

        # Last occurrence wins.
        rc.write_text(
            'ssh_listen="lan"\n'
            'ssh_listen="tailscale"\n'
            'ssh_port="2222"\n'
            'ssh_port="2200"\n'
            'ssh_password="1"\n'
            'ssh_password="0"\n',
            encoding="utf-8",
        )
        self.assertEqual(mod.read_rc(rc), ("tailscale", 2200, False))

        # Unquoted values, as base/rc.c and locachy_config read them.
        rc.write_text("  ssh_listen=lan\nssh_port=2222 # hand-edited\nssh_password=1\n", encoding="utf-8")
        self.assertEqual(mod.read_rc(rc), ("lan", 2222, True))

        # Invalid values fall back safely.
        for bad_port in ("0", "65536", "-1", "ssh", "22.5", "٢٢"):
            rc.write_text(
                f'ssh_listen="everywhere"\nssh_port="{bad_port}"\nssh_password="yes"\n',
                encoding="utf-8",
            )
            self.assertEqual(mod.read_rc(rc), ("tailscale", 22, False))

    def test_ssh_config_modes_and_validation(self):
        with self.assertRaises(ValueError):
            mod.ssh_config(())

        bound = (
            ("tailscale0", ipaddress.ip_address("100.64.17.1")),
            ("tailscale0", ipaddress.ip_address("fd7a:115c:a1e0::17")),
            ("eth0", ipaddress.ip_address("192.168.10.2")),
            # Duplicate address on another entry should not emit duplicate ListenAddress.
            ("eth1", ipaddress.ip_address("192.168.10.2")),
        )
        host_key, _ = self._gen_keypair("host_ed25519")
        host_key.chmod(0o600)

        with patch.object(mod, "HOST_KEY", host_key):
            default_cfg = mod.ssh_config(bound, port=22, password_auth=False)
            pwd_cfg = mod.ssh_config(bound, port=2222, password_auth=True)

        self.assertIn("ListenAddress 100.64.17.1:22\n", default_cfg)
        self.assertIn("ListenAddress [fd7a:115c:a1e0::17]:22\n", default_cfg)
        self.assertEqual(default_cfg.count("ListenAddress 192.168.10.2:22\n"), 1)
        for expected in (
            "Port 22",
            "UsePAM yes",
            "PAMServiceName locachy-tailnet-ssh",
            "PasswordAuthentication no",
            "AuthenticationMethods publickey",
            "PermitRootLogin no",
            "KbdInteractiveAuthentication no",
            "PermitEmptyPasswords no",
            "PubkeyAuthentication yes",
            "HostbasedAuthentication no",
            "GSSAPIAuthentication no",
            "AuthorizedKeysFile none",
            f"AuthorizedKeysCommand {mod.CLIENT} --authorized-keys %u %U",
            "AuthorizedKeysCommandUser nobody",
            "StrictModes yes",
            "AllowTcpForwarding local",
            "AllowStreamLocalForwarding no",
            "AllowAgentForwarding no",
            "GatewayPorts no",
            "X11Forwarding no",
            "PermitTunnel no",
            "PermitUserRC no",
            "PermitUserEnvironment no",
            "UseDNS no",
            "LogLevel VERBOSE",
            "Subsystem sftp internal-sftp",
        ):
            self.assertIn(expected + "\n", default_cfg)
        self.assertNotIn("DisableForwarding", default_cfg)

        self.assertIn("ListenAddress 100.64.17.1:2222\n", pwd_cfg)
        self.assertIn("ListenAddress [fd7a:115c:a1e0::17]:2222\n", pwd_cfg)
        self.assertIn("Port 2222\n", pwd_cfg)
        self.assertIn("UsePAM yes\n", pwd_cfg)
        self.assertIn(f"PAMServiceName {mod.PAM_SERVICE}\n", pwd_cfg)
        self.assertIn("PasswordAuthentication yes\n", pwd_cfg)
        self.assertIn("PermitRootLogin no\n", pwd_cfg)
        self.assertIn("PermitEmptyPasswords no\n", pwd_cfg)
        self.assertIn("KbdInteractiveAuthentication no\n", pwd_cfg)
        self.assertNotIn("AuthenticationMethods publickey", pwd_cfg)

        if os.access(mod.SSHD, os.X_OK):
            for name, text in (("default.conf", default_cfg), ("password.conf", pwd_cfg)):
                cfg_path = self.root / name
                cfg_path.write_text(text, encoding="utf-8")
                res = subprocess.run([mod.SSHD, "-t", "-f", str(cfg_path)],
                                     capture_output=True, text=True, timeout=10)
                self.assertEqual(res.returncode, 0, f"sshd -t failed for {name}: {res.stderr}")
                mod.write_ssh_config(text, target=cfg_path)
                self.assertEqual(cfg_path.read_text(), text)

    def test_pam_service_moves_each_opened_session(self):
        # The service file make.sh installs is the one sshd_config names: OpenSSH's own
        # sshd stack, then the client's session move, run as root by pam_exec at
        # session open only, its failure reason shown to the person logging in.
        pam = SOURCE.parent / "pam.d" / mod.PAM_SERVICE
        self.assertEqual(mod.PAM_FILE, Path("/etc/pam.d") / pam.name)
        rules = [line.split() for line in pam.read_text(encoding="utf-8").splitlines()
                 if line.strip() and not line.startswith("#")]
        self.assertEqual(rules, [
            ["auth", "include", "sshd"],
            ["account", "include", "sshd"],
            ["password", "include", "sshd"],
            ["session", "include", "sshd"],
            ["session", "required", "pam_exec.so", "type=open_session", "stdout", mod.CLIENT, "--session-open"],
        ])
        self.assertEqual(mod.WRITE_ARITY["--session-open"], (0,))

    def _fake_cgroups(self):
        """The service's cgroup, daemon/ and sessions/ as plain directories with the
        files drain and session_open use, each empty (populated 0)."""
        group = self.root / "locachy-tailnet-ssh"
        for path in (group, group / "daemon", group / "sessions"):
            path.mkdir()
            for name in ("cgroup.kill", "cgroup.procs"):
                (path / name).write_text("")
            (path / "cgroup.events").write_text("populated 0\nfrozen 0\n")
        return group, group / "daemon", group / "sessions"

    def test_session_open_moves_only_a_listener_connection(self):
        group, daemon, sessions = self._fake_cgroups()
        (daemon / "cgroup.procs").write_text("4100\n4242\n")
        with patch.object(mod, "GROUP", group), patch.object(mod, "DAEMON", daemon), \
                patch.object(mod, "SESSIONS", sessions):
            # pam_exec's child: its parent is the connection's privileged sshd.
            with patch.object(mod.os, "getppid", return_value=4242):
                mod.session_open()
            self.assertEqual((sessions / "cgroup.procs").read_text(), "4242\n")
            (sessions / "cgroup.procs").write_text("")
            # A caller whose parent is not in daemon/ (a root shell, a process in a
            # session, a pid that is a prefix of a listed one) moves nothing.
            for parent in (4243, 424, 1):
                with self.subTest(parent=parent), patch.object(mod.os, "getppid", return_value=parent):
                    with self.assertRaisesRegex(RuntimeError, "not a connection of the SSH listener"):
                        mod.session_open()
            self.assertEqual((sessions / "cgroup.procs").read_text(), "")
            # As pam_exec runs it: root, the command word alone.
            with patch.object(mod.os, "getppid", return_value=4100), \
                    patch.object(mod.os, "geteuid", return_value=0), patch.object(mod.os, "umask"):
                self.assertEqual(mod.main(["--session-open"]), 0)
                with self.assertRaisesRegex(RuntimeError, "run as root"):
                    mod.main(["--session-open", "extra"])
            self.assertEqual((sessions / "cgroup.procs").read_text(), "4100\n")
            self.assertEqual((group / "cgroup.procs").read_text(), "")

    def test_listener_stop_keeps_sessions_unless_ssh_is_turned_off(self):
        group, daemon, sessions = self._fake_cgroups()
        cases = (
            # rc.conf still starts the service: process 1 restarting it (an update), a failed listener.
            (f'service_tailnet_ssh="{mod.CLIENT}"\nssh_listen="lan"\n', False),
            # The person turned SSH off: settings removed the key, or wrote it empty over a machine profile's.
            ('ssh_listen="lan"\n', True),
            ('service_tailnet_ssh=""\n', True),
            (None, True),   # no rc.conf
            ("dir", True),  # rc.conf unreadable: said so, then as when turned off
        )
        for index, (text, ended) in enumerate(cases):
            rc = self.root / f"rc-{index}.conf"
            if text == "dir":
                rc.mkdir()
            elif text is not None:
                rc.write_text(text, encoding="utf-8")
            for path in (group, daemon, sessions):
                (path / "cgroup.kill").write_text("")
            server = Mock()
            server.poll.return_value = None
            err = io.StringIO()
            with self.subTest(rc=text), patch.object(mod, "GROUP", group), patch.object(mod, "DAEMON", daemon), \
                    patch.object(mod, "SESSIONS", sessions), patch.object(mod, "RC", rc), \
                    patch.object(mod.sys, "stderr", err):
                self.assertEqual(mod.stop_listener(server), ended)
                server.terminate.assert_called_once_with()
                server.wait.assert_called_once_with(timeout=5)
                # cgroup.kill on the parent ends sessions/ with daemon/; on daemon/ alone, it leaves them.
                killed = [path.name for path in (group, daemon, sessions) if (path / "cgroup.kill").read_text() == "1\n"]
                self.assertEqual(killed, [group.name] if ended else ["daemon"])
                self.assertEqual("ending the open SSH sessions" in err.getvalue(), text == "dir")

    def test_addresses_filtering(self):
        links = [
            {
                "ifname": "lo",
                "link_type": "loopback",
                "flags": ["LOOPBACK", "UP", "LOWER_UP"],
                "addr_info": [
                    {"local": "127.0.0.1", "scope": "host"},
                    {"local": "127.0.0.2", "scope": "global"},
                ],
            },
            {
                "ifname": "tailscale0",
                "link_type": "none",
                "flags": ["POINTOPOINT", "UP", "LOWER_UP"],
                "addr_info": [
                    {"local": "100.64.17.1", "scope": "global"},
                    {"local": "fd7a:115c:a1e0::17", "scope": "global"},
                    {"local": "fd7a:115c:a1e0::99", "scope": "global", "tentative": True},
                    {"local": "203.0.113.1", "scope": "global"},
                    {"local": "fe80::1", "scope": "link"},
                ],
            },
            {
                "ifname": "eth0",
                "link_type": "ether",
                "flags": ["BROADCAST", "UP", "LOWER_UP", "MULTICAST"],
                "addr_info": [
                    {"local": "192.168.1.20", "scope": "global"},
                    {"local": "2001:db8::20", "scope": "global"},
                    {"local": "2001:db8::21", "scope": "global", "flags": ["dadfailed"]},
                    {"local": "fe80::20", "scope": "link"},
                    {"local": "fe80::21", "scope": "global"},
                    {"local": "224.0.0.1", "scope": "global"},
                    {"local": "0.0.0.0", "scope": "global"},
                ],
            },
            {
                "ifname": "wlan0",
                "link_type": "ether",
                "flags": ["BROADCAST", "UP", "LOWER_UP", "MULTICAST"],
                "addr_info": [
                    {"local": "10.0.0.5", "scope": "global"},
                ],
            },
            {
                "ifname": "eth1",
                "link_type": "ether",
                "flags": ["BROADCAST", "MULTICAST"],  # DOWN
                "addr_info": [
                    {"local": "192.168.2.20", "scope": "global"},
                ],
            },
            {
                "ifname": "mihomo",
                "link_type": "none",
                "flags": ["POINTOPOINT", "UP", "LOWER_UP"],
                "addr_info": [
                    {"local": "198.18.0.1", "scope": "global"},
                ],
            },
            {
                "ifname": "tb0",
                "link_type": "ether",
                "flags": ["BROADCAST", "UP", "LOWER_UP", "MULTICAST"],
                "addr_info": [
                    {"local": "192.168.99.1", "scope": "global"},
                    {"local": "fe80::99", "scope": "link"},
                ],
            },
            {"ifname": "enslaved0", "link_type": "ether", "master": "br0",
             "flags": ["UP", "LOWER_UP", "MULTICAST"],
             "addr_info": [{"local": "192.168.3.1", "scope": "global"}]},
            {"ifname": "veth0", "link_type": "ether", "flags": ["UP", "LOWER_UP", "MULTICAST"],
             "addr_info": [{"local": "192.168.4.1", "scope": "global"}]},
            {"ifname": "reused0", "link_type": "ether", "flags": ["UP", "LOWER_UP", "MULTICAST"],
             "addr_info": [{"local": "192.168.6.1", "scope": "global"}]},
            {"ifname": "noarp0", "link_type": "ether", "flags": ["UP", "LOWER_UP", "MULTICAST", "NOARP"],
             "addr_info": [{"local": "192.168.5.1", "scope": "global"}]},
        ]
        drivers = {"tb0": "thunderbolt-net", "eth0": "e1000e", "wlan0": "iwlwifi", "eth1": "e1000e",
                   "enslaved0": "e1000e", "noarp0": "e1000e", "reused0": "e1000e"}
        for index, link in enumerate(links, 1):
            link["ifindex"] = index
        # Put rejected interfaces first so a consumer that selects just one
        # address cannot accidentally hide a classification failure.
        invalid = {"enslaved0", "veth0", "noarp0", "tb0", "mihomo", "reused0"}
        links.sort(key=lambda link: link["ifname"] not in invalid)
        fake_ip = types.SimpleNamespace(stdout=json.dumps(links).encode())
        sys_net = self.root / "net"
        for link in links:
            name = link["ifname"]
            device = sys_net / name / "device"
            device.mkdir(parents=True)
            (device.parent / "ifindex").write_text(str(99 if name == "reused0" else link["ifindex"]))
            if name in drivers:
                (device / "driver").symlink_to(f"../../../drivers/{drivers[name]}")
        discover = network.interface_addresses
        backend = SOURCE.with_name("locachy-compute")
        loader = importlib.machinery.SourceFileLoader("compute_lan_fixture", str(backend))
        compute = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
        loader.exec_module(compute)
        with patch.object(network.locachy_sys, "capture_command", return_value=fake_ip) as ip, \
                patch.object(network, "interface_addresses", side_effect=lambda sys_net=None, **kw:
                             discover(sys_net=sys_net or self.root / "net", **kw)):
            ts_only = mod.addresses("tailscale", sys_net=sys_net)
            lan_and_ts = mod.addresses("lan", sys_net=sys_net)
            self.assertEqual(compute._ssh_host_addresses(), ("100.64.17.1", "192.168.1.20"))
            ipv6 = discover(prefix=("eth0",), family=socket.AF_INET6, sys_net=sys_net)
        self.assertEqual(ip.call_count, 4)
        self.assertTrue(all(entry.ifname == "eth0" and entry.driver == "e1000e"
                            and entry.family == socket.AF_INET6 for entry in ipv6))
        self.assertEqual(len(ipv6), 4)

        # Simulate a network-namespace link absent from the inherited host sysfs.
        with patch.object(network.locachy_sys, "capture_command", return_value=fake_ip):
            host_view = mod.addresses("lan", sys_net=self.root / "host-net")
        self.assertEqual(host_view, ts_only)

        failed = subprocess.CalledProcessError(1, "ip")
        with patch.object(network.locachy_sys, "capture_command", side_effect=failed), \
                self.assertRaises(subprocess.CalledProcessError):
            mod.addresses("lan")

        self.assertEqual(ts_only, (
            ("tailscale0", ipaddress.ip_address("100.64.17.1")),
            ("tailscale0", ipaddress.ip_address("fd7a:115c:a1e0::17")),
        ))
        self.assertEqual(lan_and_ts, (
            ("eth0", ipaddress.ip_address("192.168.1.20")),
            ("eth0", ipaddress.ip_address("2001:db8::20")),
            ("tailscale0", ipaddress.ip_address("100.64.17.1")),
            ("tailscale0", ipaddress.ip_address("fd7a:115c:a1e0::17")),
            ("wlan0", ipaddress.ip_address("10.0.0.5")),
        ))

    def test_firewall_rules_and_filter_sync(self):
        ts_bound = (
            ("tailscale0", ipaddress.ip_address("100.64.17.1")),
            ("tailscale0", ipaddress.ip_address("fd7a:115c:a1e0::17")),
        )
        lan_bound = (
            ("eth0", ipaddress.ip_address("192.168.1.20")),
            ("eth0", ipaddress.ip_address("2001:db8::20")),
            ("tailscale0", ipaddress.ip_address("100.64.17.1")),
        )

        def lan_sync(bound, port):
            return mod.filter_set_rules("ssh_lan", tuple((i, a, port) for i, a in bound), (mod.DEVICE,))

        self.assertEqual(mod.firewall_rules((), 22), "destroy table inet locachy-tailnet-ssh\n")
        self.assertEqual(
            lan_sync((), 22),
            "flush set inet locachy-filter ssh_lan_v4\nflush set inet locachy-filter ssh_lan_v6\n",
        )

        ts_fw = mod.firewall_rules(ts_bound, 22)
        self.assertIn('iifname != "tailscale0" ip daddr 100.64.17.1 tcp dport 22 drop\n', ts_fw)
        self.assertIn('iifname != "tailscale0" ip6 daddr fd7a:115c:a1e0::17 tcp dport 22 drop\n', ts_fw)
        ts_sync = lan_sync(ts_bound, 22)
        self.assertNotIn("add element", ts_sync)

        lan_fw = mod.firewall_rules(lan_bound, 2222)
        self.assertIn('iifname != "eth0" ip daddr 192.168.1.20 tcp dport 2222 drop\n', lan_fw)
        self.assertIn('iifname != "eth0" ip6 daddr 2001:db8::20 tcp dport 2222 drop\n', lan_fw)
        self.assertIn('iifname != "tailscale0" ip daddr 100.64.17.1 tcp dport 2222 drop\n', lan_fw)
        lan_sync_text = lan_sync(lan_bound, 2222)
        self.assertIn("flush set inet locachy-filter ssh_lan_v4\n", lan_sync_text)
        self.assertIn("flush set inet locachy-filter ssh_lan_v6\n", lan_sync_text)
        self.assertIn('add element inet locachy-filter ssh_lan_v4 { "eth0" . 192.168.1.20 . 2222 }\n', lan_sync_text)
        self.assertIn('add element inet locachy-filter ssh_lan_v6 { "eth0" . 2001:db8::20 . 2222 }\n', lan_sync_text)
        self.assertNotIn("tailscale0", lan_sync_text)
        with self.assertRaises(ValueError):
            lan_sync(lan_bound, 0)

        calls = []
        with patch.object(mod, "checked", side_effect=lambda *a, **kw: calls.append((a, kw.get("input")))), \
                patch.object(mod, "_nft_sets_exist", return_value=False):
            mod.firewall(lan_bound, 2222)
        self.assertEqual(len(calls), 1)

        calls.clear()
        with patch.object(mod, "checked", side_effect=lambda *a, **kw: calls.append((a, kw.get("input")))), \
                patch.object(mod, "_nft_sets_exist", return_value=True):
            mod.firewall(lan_bound, 2222)
        self.assertEqual(len(calls), 2)
        self.assertIn("ssh_lan_v4", calls[1][1])
        self.assertEqual(calls[1][1], lan_sync_text)

        # An nft that cannot even run means the sets are not there.
        with patch.object(mod.subprocess, "run", side_effect=OSError(2, "no nft")):
            self.assertFalse(mod._nft_sets_exist("ssh_lan"))

    def test_authorized_keys_crud_and_rejections(self):
        base = self.root / "tailnet-ssh"
        keys = base / "authorized_keys"
        _, pub1 = self._gen_keypair("k1", comment="alice@laptop")
        _, pub2 = self._gen_keypair("k2", comment="alice@workstation")

        with patch.object(mod, "BASE", base), \
                patch.object(mod, "KEYS", keys), \
                patch.object(mod, "check_ssh_path", side_effect=check_fixture_path):
            self.assertEqual(mod.keys_list("alice"), [])

            fp1 = mod.keys_add("alice", pub1 + "\n")
            self.assertTrue(fp1.startswith("SHA256:"))
            self.assertEqual((keys / "alice").stat().st_mode & 0o777, 0o644)

            # Duplicate key body (even with another comment) is a no-op.
            parts = pub1.split()
            fp1_dup = mod.keys_add("alice", f"{parts[0]} {parts[1]} renamed@host")
            self.assertEqual(fp1_dup, fp1)
            entries = mod.keys_list("alice")
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0]["fingerprint"], fp1)
            self.assertEqual(entries[0]["comment"], "alice@laptop")

            fp2 = mod.keys_add("alice", pub2 + "\r\n")
            self.assertTrue(fp2.startswith("SHA256:"))
            self.assertNotEqual(fp1, fp2)
            entries = mod.keys_list("alice")
            self.assertEqual([e["fingerprint"] for e in entries], [fp1, fp2])

            for bad_user in ("", "root", ".hidden", "../bob", "a/b", "Alice", "a" * 33):
                with self.assertRaises(ValueError):
                    mod.keys_add(bad_user, pub1)
                with self.assertRaises(ValueError):
                    mod.keys_list(bad_user)

            for bad_key in (
                "",
                "# comment only",
                pub1 + "\n" + pub2,
                pub1 + "\x00",
                "not-a-valid-key AAAAB3Nza",
                'command="/bin/sh" ' + pub1,
            ):
                with self.assertRaises((ValueError, subprocess.SubprocessError)):
                    mod.keys_add("alice", bad_key)

            with self.assertRaises(ValueError):
                mod.keys_remove("alice", 0)
            with self.assertRaises(ValueError):
                mod.keys_remove("alice", 3)

            mod.keys_remove("alice", 1)
            entries = mod.keys_list("alice")
            self.assertEqual([e["fingerprint"] for e in entries], [fp2])

            mod.keys_remove("alice", 1)
            self.assertFalse((keys / "alice").exists())
            self.assertEqual(mod.keys_list("alice"), [])

            # Lines the list cannot read (comments, option-prefixed keys) are
            # kept as they are through an add and a remove (they were dropped
            # once, locking people out).
            (keys / "alice").write_text("# hand note\n" + 'from="10.0.0.0/8" ' + pub2 + "\n" + pub1 + "\n",
                                        encoding="utf-8")
            (keys / "alice").chmod(0o644)
            self.assertEqual([e["fingerprint"] for e in mod.keys_list("alice")], [fp1])
            mod.keys_add("alice", pub2)
            mod.keys_remove("alice", 1)
            self.assertEqual((keys / "alice").read_text(encoding="utf-8"),
                             "# hand note\n" + 'from="10.0.0.0/8" ' + pub2 + "\n" + pub2 + "\n")
            # The key at the index is the one removed, found again by its body.
            mod.keys_remove("alice", 1)
            self.assertEqual((keys / "alice").read_text(encoding="utf-8"),
                             "# hand note\n" + 'from="10.0.0.0/8" ' + pub2 + "\n")
            (keys / "alice").unlink()

            # Symlinked authorized_keys target must be rejected.
            target = self.root / "elsewhere"
            target.write_text(pub1 + "\n", encoding="utf-8")
            (keys / "alice").symlink_to(target)
            with self.assertRaises(OSError):
                mod.keys_list("alice")
            with self.assertRaises(OSError):
                mod.keys_add("alice", pub1)
            with self.assertRaises(OSError):
                mod.keys_remove("alice", 1)
            self.assertEqual(target.read_text(encoding="utf-8"), pub1 + "\n")

    def test_host_key_fingerprint_and_regen(self):
        base = self.root / "ssh-host"
        keys = base / "authorized_keys"
        host_key = base / "ssh_host_ed25519_key"
        host_pub = Path(str(host_key) + ".pub")

        with patch.object(mod, "BASE", base), \
                patch.object(mod, "KEYS", keys), \
                patch.object(mod, "HOST_KEY", host_key), \
                patch.object(mod, "HOST_PUBLIC_KEY", host_pub), \
                patch.object(mod, "check_ssh_path", side_effect=check_fixture_path):
            self.assertEqual(mod.host_key_fingerprint(), "")

            mod.ensure_host_key()
            self.assertTrue(host_key.is_file())
            self.assertEqual(host_key.stat().st_mode & 0o777, 0o600)
            fp1 = mod.host_key_fingerprint()
            self.assertTrue(fp1.startswith("SHA256:"))

            host_pub.write_text("stale pub\n", encoding="utf-8")
            with patch.object(mod, "signal_reload") as reload_mock:
                fp2 = mod.ensure_host_key(replace=True)
                reload_mock.assert_called_once()
            self.assertTrue(fp2.startswith("SHA256:"))
            self.assertNotEqual(fp1, fp2)
            self.assertEqual(host_key.stat().st_mode & 0o777, 0o600)
            self.assertFalse(host_pub.exists())
            self.assertEqual(mod.host_key_fingerprint(), fp2)

    def test_signal_reload_handles_missing_and_stale_pidfile(self):
        run_dir = self.root / "run"
        run_dir.mkdir(mode=0o700)
        pidfile = run_dir / "supervisor.pid"
        with patch.object(mod, "RUN", run_dir), \
                patch.object(mod, "PIDFILE", pidfile), \
                patch.object(mod, "check_ssh_path", side_effect=check_fixture_path):
            self.assertFalse(mod.signal_reload())
            pidfile.write_text("not-a-pid\n", encoding="utf-8")
            pidfile.chmod(0o600)
            self.assertFalse(mod.signal_reload())
            pidfile.write_text(f"{os.getpid()}\n", encoding="utf-8")
            with patch.object(mod, "_pid_is_supervisor", return_value=False):
                self.assertFalse(mod.signal_reload())
            with patch.object(mod, "_pid_is_supervisor", return_value=True), \
                    patch.object(mod.os, "kill") as kill_mock:
                self.assertTrue(mod.signal_reload())
                kill_mock.assert_called_once_with(os.getpid(), mod.signal.SIGHUP)

    def test_keys_pending_staging_dedup_and_safety(self):
        base = self.root / "pending-base"
        keys = base / "authorized_keys"
        home = self.root / "home-alice"
        ssh_dir = home / ".ssh"
        ssh_dir.mkdir(parents=True, mode=0o700)
        _, pub1 = self._gen_keypair("p1", comment="alice@existing")
        _, pub2 = self._gen_keypair("p2", comment="alice@new-laptop")
        _, pub3 = self._gen_keypair("p3", comment="alice\twith\ttabs")
        fake_pw = types.SimpleNamespace(pw_dir=str(home), pw_uid=os.geteuid())

        with patch.object(mod, "BASE", base), \
                patch.object(mod, "KEYS", keys), \
                patch.object(mod, "check_ssh_path", side_effect=check_fixture_path), \
                patch.object(mod.pwd, "getpwnam", return_value=fake_pw):
            # Missing ~/.ssh/authorized_keys returns empty cleanly.
            self.assertEqual(mod.keys_pending("alice"), [])

            # Enroll pub1 as already authorized.
            fp1 = mod.keys_add("alice", pub1)
            self.assertTrue(fp1.startswith("SHA256:"))

            # Stage existing key, duplicate pending key, options-bearing line,
            # malformed line, comment, and a key with tabs in comment.
            auth_file = ssh_dir / "authorized_keys"
            auth_file.write_text(
                "# staged by ssh-copy-id\n"
                "\n"
                + pub1 + "\n"
                + 'command="/bin/sh" ' + pub2 + "\n"
                + "not-a-key garbage\n"
                + pub2 + "\n"
                + pub2 + " duplicate-comment\n"
                + pub3 + "\n",
                encoding="utf-8",
            )
            auth_file.chmod(0o600)

            pending = mod.keys_pending("alice")
            self.assertEqual(len(pending), 2)
            self.assertEqual(pending[0]["comment"], "alice@new-laptop")
            self.assertTrue(pending[0]["fingerprint"].startswith("SHA256:"))
            self.assertNotIn("\t", pending[1]["comment"])
            self.assertNotIn("\t", pending[1]["line"])
            self.assertEqual(pending[1]["comment"], "alice with tabs")
            # Authorized store must remain untouched (still only pub1).
            self.assertEqual([e["fingerprint"] for e in mod.keys_list("alice")], [fp1])

            # World-writable authorized_keys must be ignored.
            auth_file.chmod(0o666)
            self.assertEqual(mod.keys_pending("alice"), [])
            auth_file.chmod(0o600)

            # Oversized (> 64 KiB) authorized_keys must be ignored.
            auth_file.write_text((pub2 + "\n") * 2000, encoding="utf-8")
            self.assertGreater(auth_file.stat().st_size, mod.PENDING_MAX_BYTES)
            self.assertEqual(mod.keys_pending("alice"), [])

            # Symlinked authorized_keys must be rejected (O_NOFOLLOW).
            target = self.root / "real_keys"
            target.write_text(pub2 + "\n", encoding="utf-8")
            auth_file.unlink()
            auth_file.symlink_to(target)
            self.assertEqual(mod.keys_pending("alice"), [])

            # Symlinked .ssh directory must be rejected (O_DIRECTORY|O_NOFOLLOW).
            real_ssh = self.root / "real_ssh"
            real_ssh.mkdir(mode=0o700)
            (real_ssh / "authorized_keys").write_text(pub2 + "\n", encoding="utf-8")
            auth_file.unlink()
            ssh_dir.rmdir()
            ssh_dir.symlink_to(real_ssh)
            self.assertEqual(mod.keys_pending("alice"), [])

            # Unknown user returns empty; invalid user name raises ValueError.
            with patch.object(mod.pwd, "getpwnam", side_effect=KeyError("nobody")):
                self.assertEqual(mod.keys_pending("ghost"), [])
            with self.assertRaises(ValueError):
                mod.keys_pending("root")

    def test_keys_add_file_import_and_rejections(self):
        base = self.root / "file-import-base"
        keys = base / "authorized_keys"
        _, pub1 = self._gen_keypair("f1", comment="alice@usb")
        _, pub2 = self._gen_keypair("f2", comment="alice@second")
        pub_file = self.root / "operator.pub"
        pub_file.write_text(f"# header\n{pub1}\n", encoding="utf-8")

        with patch.object(mod, "BASE", base), \
                patch.object(mod, "KEYS", keys), \
                patch.object(mod, "check_ssh_path", side_effect=check_fixture_path):
            fp1 = mod.keys_add_file("alice", str(pub_file))
            self.assertTrue(fp1.startswith("SHA256:"))
            self.assertEqual(len(mod.keys_list("alice")), 1)

            # Multi-key file is refused.
            multi = self.root / "multi.pub"
            multi.write_text(f"{pub1}\n{pub2}\n", encoding="utf-8")
            with self.assertRaises(ValueError):
                mod.keys_add_file("alice", str(multi))

            # Symlinked .pub file is refused (O_NOFOLLOW).
            link = self.root / "link.pub"
            link.symlink_to(pub_file)
            with self.assertRaises(OSError):
                mod.keys_add_file("alice", str(link))

    def test_enroll_filter_rules_and_url_selection(self):
        def enroll_rules(bound):
            return mod.filter_set_rules("ssh_enroll", bound, (mod.DEVICE, "lo"))

        self.assertEqual(
            enroll_rules(()),
            "flush set inet locachy-filter ssh_enroll_v4\n"
            "flush set inet locachy-filter ssh_enroll_v6\n",
        )
        bound = (
            ("tailscale0", ipaddress.ip_address("100.64.17.1"), 41234),
            ("eth0", ipaddress.ip_address("192.168.1.20"), 41235),
            ("eth0", ipaddress.ip_address("2001:db8::20"), 41236),
            ("lo", ipaddress.ip_address("127.0.0.1"), 41237),
        )
        rules = enroll_rules(bound)
        self.assertIn('add element inet locachy-filter ssh_enroll_v4 { "eth0" . 192.168.1.20 . 41235 }\n', rules)
        self.assertIn('add element inet locachy-filter ssh_enroll_v6 { "eth0" . 2001:db8::20 . 41236 }\n', rules)
        self.assertNotIn("tailscale0", rules)
        self.assertNotIn('"lo"', rules)

        url = mod._select_receive_url([(i, a, p, None) for i, a, p in bound], "ABCDEF")
        self.assertEqual(url, "http://100.64.17.1:41234/ABCDEF")
        lan_only = [
            ("eth0", ipaddress.ip_address("2001:db8::20"), 41236, None),
            ("eth0", ipaddress.ip_address("192.168.1.20"), 41235, None),
        ]
        self.assertEqual(mod._select_receive_url(lan_only, "ABCDEF"), "http://192.168.1.20:41235/ABCDEF")
        v6_only = [("eth0", ipaddress.ip_address("2001:db8::20"), 41236, None)]
        self.assertEqual(mod._select_receive_url(v6_only, "ABCDEF"), "http://[2001:db8::20]:41236/ABCDEF")

    def test_http_rejects_ambiguous_or_oversized_requests_before_continue(self):
        for request, code in (
            (b"PUT /ABCDEF HTTP/1.1\r\nContent-Length: 1\r\ncontent-length: 1", "400"),
            (b"PUT /ABCDEF HTTP/1.1\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: identity", "411"),
            (b"PUT /ABCDEF HTTP/1.1\r\nContent-Length: " + b"9" * 5000, "413"),
            (b"PUT /ABCDEF HTTP/1.1\r\nX-Long: " + b"x" * mod.RECEIVE_MAX_HEADERS, "431"),
            (b"PUT /\xff HTTP/1.1\r\nContent-Length: 1", "403"),
            (b"GET /ABCDEF HTTP/1.1\r\nContent-Length: 1", "405"),
        ):
            with self.subTest(code=code):
                request += b"\r\nExpect: 100-continue\r\n\r\n"
                conn = Mock()
                stream = memoryview(request)

                def read(size):
                    nonlocal stream
                    data, stream = stream[:size], stream[size:]
                    return bytes(data)

                conn.recv.side_effect = read
                parsed, status, _body = mod._read_http_request(conn, "/ABCDEF", time.monotonic() + 1)
                self.assertIsNone(parsed)
                self.assertTrue(status.startswith(code + " "), status)
                conn.sendall.assert_not_called()

    def test_http_reads_share_one_absolute_deadline(self):
        conn = Mock()
        conn.recv.side_effect = [b"PUT /ABCDEF ", b"HTTP/1.1"]
        with patch.object(mod.time, "monotonic", side_effect=[10, 11, 12]), \
                self.assertRaises(socket.timeout):
            mod._read_http_request(conn, "/ABCDEF", 12)
        self.assertEqual(conn.recv.call_count, 2)
        self.assertEqual([call.args for call in conn.settimeout.call_args_list], [(2,), (1,)])
        conn.sendall.assert_not_called()

    def _raw_http(self, host, port, req_bytes, body_after_100=None):
        with socket.create_connection((host, port), timeout=5) as conn:
            conn.settimeout(5)
            conn.sendall(req_bytes)
            chunks = []
            if body_after_100 is not None:
                prelim = b""
                while b"\r\n\r\n" not in prelim:
                    data = conn.recv(4096)
                    if not data:
                        break
                    prelim += data
                self.assertTrue(prelim.startswith(b"HTTP/1.1 100 Continue\r\n\r\n"), prelim)
                rest = prelim.split(b"\r\n\r\n", 1)[1]
                if rest:
                    chunks.append(rest)
                conn.sendall(body_after_100)
            while True:
                data = conn.recv(4096)
                if not data:
                    break
                chunks.append(data)
            return b"".join(chunks).decode("utf-8", errors="replace")

    def _spawn_receive(self, base, rc_path, timeout=15):
        env = os.environ.copy()
        env["LOCACHY_SSH_BASE"] = str(base)
        env["LOCACHY_SSH_RC"] = str(rc_path)
        env["LOCACHY_SSH_NO_NETNS"] = "1"
        env["LOCACHY_SSH_BIND_ADDR"] = "127.0.0.1"
        # Not -I (its shebang's): the script's directory gives the source
        # tree's locachy_*.py, where an installed system's library path would.
        proc = subprocess.Popen(
            [sys.executable, "-E", "-s", "-B", str(SOURCE), "--receive-key", "alice", "--timeout", str(timeout)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            env=env,
        )
        ready = proc.stdout.readline().strip()
        return proc, ready

    def test_receive_key_http_flow_rejections_and_no_autowrite(self):
        base = self.root / "recv-base"
        keys = base / "authorized_keys"
        rc_path = self.root / "recv-rc.conf"
        rc_path.write_text('ssh_listen="tailscale"\n', encoding="utf-8")
        _, pub = self._gen_keypair("r1", comment="macbook@studio")

        proc, ready = self._spawn_receive(base, rc_path, timeout=15)
        try:
            parts = ready.split("\t")
            self.assertEqual(len(parts), 3, f"unexpected READY line: {ready!r}")
            self.assertEqual(parts[0], "READY")
            self.assertEqual(parts[2], "15")
            parsed_url = urlparse(parts[1])
            self.assertEqual(parsed_url.scheme, "http")
            self.assertEqual(parsed_url.hostname, "127.0.0.1")
            self.assertTrue(parsed_url.port and parsed_url.port > 0)
            token = parsed_url.path.lstrip("/")
            self.assertEqual(len(token), mod.RECEIVE_TOKEN_LEN)
            for ch in token:
                self.assertIn(ch, mod.RECEIVE_TOKEN_ALPHABET)

            host, port = parsed_url.hostname, parsed_url.port

            # 1. Wrong token rejected with 403.
            bad_tok = self._raw_http(
                host, port,
                f"PUT /WRONG1 HTTP/1.1\r\nHost: {host}:{port}\r\nContent-Length: {len(pub)}\r\n\r\n{pub}".encode("utf-8"),
            )
            self.assertTrue(bad_tok.startswith("HTTP/1.1 403 "), bad_tok)

            # 2. Oversized body (> 4096) rejected with 413.
            big_len = mod.RECEIVE_MAX_BODY + 1
            oversized = self._raw_http(
                host, port,
                f"PUT /{token} HTTP/1.1\r\nHost: {host}:{port}\r\nContent-Length: {big_len}\r\n\r\n".encode("ascii"),
            )
            self.assertTrue(oversized.startswith("HTTP/1.1 413 "), oversized)

            # 3. Chunked transfer encoding rejected with 411.
            chunked = self._raw_http(
                host, port,
                f"PUT /{token} HTTP/1.1\r\nHost: {host}:{port}\r\nTransfer-Encoding: chunked\r\n\r\n".encode("ascii"),
            )
            self.assertTrue(chunked.startswith("HTTP/1.1 411 "), chunked)

            # 4. Invalid public key rejected with 400.
            bad_body = b"not-a-valid-ssh-key\n"
            invalid = self._raw_http(
                host, port,
                f"PUT /{token} HTTP/1.1\r\nHost: {host}:{port}\r\nContent-Length: {len(bad_body)}\r\n\r\n".encode("ascii") + bad_body,
            )
            self.assertTrue(invalid.startswith("HTTP/1.1 400 "), invalid)

            # 5. Valid curl-style PUT with Expect: 100-continue succeeds with 200 OK.
            good_body = (pub + "\n").encode("utf-8")
            ok_resp = self._raw_http(
                host, port,
                (
                    f"PUT /{token} HTTP/1.1\r\n"
                    f"Host: {host}:{port}\r\n"
                    f"Expect: 100-continue\r\n"
                    f"Content-Length: {len(good_body)}\r\n\r\n"
                ).encode("ascii"),
                body_after_100=good_body,
            )
            self.assertTrue(ok_resp.startswith("HTTP/1.1 200 OK\r\n"), ok_resp)
            self.assertIn("SHA256:", ok_resp)

            key_line = proc.stdout.readline().strip()
            rc_code = proc.wait(timeout=5)
            self.assertEqual(rc_code, 0, proc.stderr.read())
            kparts = key_line.split("\t")
            self.assertEqual(len(kparts), 6, f"unexpected KEY line: {key_line!r}")
            self.assertEqual(kparts[0], "KEY")
            self.assertEqual(kparts[1], "127.0.0.1")
            self.assertEqual(kparts[2], "ssh-ed25519")
            self.assertTrue(kparts[3].startswith("SHA256:"))
            self.assertIn(kparts[3], ok_resp)
            self.assertEqual(kparts[4], "macbook@studio")
            self.assertEqual(kparts[5], pub)

            # Receiving a key must NEVER auto-write authorized_keys.
            self.assertFalse((keys / "alice").exists())
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=5)

    def test_receive_key_timeout_and_sigterm(self):
        base = self.root / "recv-timeout-base"
        rc_path = self.root / "recv-timeout-rc.conf"
        rc_path.write_text('ssh_listen="tailscale"\n', encoding="utf-8")

        proc, ready = self._spawn_receive(base, rc_path, timeout=1)
        try:
            self.assertTrue(ready.startswith("READY\thttp://127.0.0.1:"), ready)
            rc_code = proc.wait(timeout=5)
            self.assertEqual(rc_code, 124)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)

        proc2, ready2 = self._spawn_receive(base, rc_path, timeout=30)
        try:
            self.assertTrue(ready2.startswith("READY\thttp://127.0.0.1:"), ready2)
            proc2.send_signal(signal.SIGTERM)
            rc_code2 = proc2.wait(timeout=5)
            self.assertNotEqual(rc_code2, 0)
        finally:
            if proc2.poll() is None:
                proc2.kill()
                proc2.wait(timeout=5)

    def _fake_sshd(self, rejected):
        """sshd -t -f FILE stand-in: refuses the staged file when it holds the rejected text."""
        path = self.root / "fake-sshd"
        path.write_text("#!/bin/sh\n"
                        'case "$3" in /proc/[0-9]*/fd/*) ;; *) exit 2;; esac\n'
                        'grep -q "^Port " "$3" || exit 3\n'
                        f'if grep -q {rejected} "$3"; then echo "fake sshd: bad directive" >&2; exit 1; fi\n'
                        'stat -Lc %i "$3" > "${0%/*}/validated-inode"\n')
        path.chmod(0o755)
        return path

    def test_write_ssh_config_stages_checks_then_replaces_the_config(self):
        target = self.root / "sshd_config"
        target.write_text("Port 22\n")
        inode = target.stat().st_ino
        with patch.object(mod, "SSHD", str(self._fake_sshd("INVALID-DIRECTIVE"))):
            mod.write_ssh_config("Port 2222\n", target=target)
        self.assertEqual(target.read_text(), "Port 2222\n")
        self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o600)
        self.assertNotEqual(target.stat().st_ino, inode)  # replaced as a whole, not rewritten in place
        self.assertEqual(int((self.root / "validated-inode").read_text()), target.stat().st_ino)
        self.assertEqual(sorted(p.name for p in self.root.iterdir()),
                         ["fake-sshd", "sshd_config", "sshd_config.lock", "validated-inode"])

    def test_a_failed_sshd_check_keeps_the_previous_config(self):
        target = self.root / "sshd_config"
        target.write_text("Port 22\n")
        inode = target.stat().st_ino
        with patch.object(mod, "SSHD", str(self._fake_sshd("INVALID-DIRECTIVE"))):
            with self.assertRaisesRegex(RuntimeError, "sshd config validation failed: fake sshd: bad directive"):
                mod.write_ssh_config("Port 2222\nINVALID-DIRECTIVE yes\n", target=target)
        self.assertEqual(target.read_text(), "Port 22\n")
        self.assertEqual(target.stat().st_ino, inode)
        # The staged file is removed; the stable transaction lock stays.
        self.assertEqual(sorted(p.name for p in self.root.iterdir()), ["fake-sshd", "sshd_config", "sshd_config.lock"])

    def _fake_tailscale(self, stdout, status=0):
        """tailscale whois --json ADDR stand-in: records its arguments, prints stdout, exits status."""
        calls = self.root / "tailscale-calls"
        answer = self.root / "tailscale-answer"
        answer.write_text(stdout, encoding="utf-8")
        path = self.root / "fake-tailscale"
        path.write_text("#!/bin/sh\n"
                        f'printf "%s\\n" "$*" >>"{calls}"\n'
                        f'cat "{answer}"\n'
                        f"exit {status}\n")
        path.chmod(0o755)
        return path, calls

    def test_tailnet_identity_asks_tailscale_for_tailnet_addresses_only(self):
        whois = json.dumps({"Node": {"ComputedName": "macbook", "Name": "macbook.tail1234.ts.net.",
                                     "Hostinfo": {"Hostname": "MacBook-Pro"}},
                            "UserProfile": {"LoginName": "alice@example.com"}})
        cli, calls = self._fake_tailscale(whois)
        with patch.object(mod, "TAILSCALE_CLI", str(cli)):
            for addr in ("100.64.17.9", "fd7a:115c:a1e0::9", "::ffff:100.101.2.3"):
                with self.subTest(addr=addr):
                    self.assertEqual(mod.tailnet_identity(addr), ("macbook", "alice@example.com"))
            asked = calls.read_text()
            # Loopback, LAN, link-local and addresses just outside the tailnet ranges: unknown,
            # and the CLI is never run for them.
            for addr in ("127.0.0.1", "192.168.1.20", "10.0.0.5", "100.128.0.1", "::1", "fe80::1%eth0",
                         "fd7a:115c:a1e1::1", "not an address", ""):
                with self.subTest(addr=addr):
                    self.assertEqual(mod.tailnet_identity(addr), ("", ""))
            self.assertEqual(calls.read_text(), asked)
        self.assertEqual(asked.splitlines(), ["whois --json 100.64.17.9", "whois --json fd7a:115c:a1e0::9",
                                              "whois --json 100.101.2.3"])

    def test_tailnet_identity_name_fallbacks_and_control_characters(self):
        cases = (
            # No ComputedName: the first label of Node.Name, not Hostinfo.
            ({"Node": {"Name": "laptop.tail1234.ts.net.", "Hostinfo": {"Hostname": "ignored"}},
              "UserProfile": {"LoginName": "bob@example.com"}}, ("laptop", "bob@example.com")),
            # Neither: Hostinfo.Hostname; no login known.
            ({"Node": {"Hostinfo": {"Hostname": "pixel-7"}}, "UserProfile": {}}, ("pixel-7", "")),
            # Tabs and newlines cannot reach the HOST line (no forged fields or extra lines).
            ({"Node": {"ComputedName": "evil\thost\nKEY\tforged"}, "UserProfile": {"LoginName": "eve\t@ex\nample"}},
             ("evilhostKEYforged", "eve@example")),
        )
        for whois, expected in cases:
            cli, _calls = self._fake_tailscale(json.dumps(whois))
            with self.subTest(expected=expected), patch.object(mod, "TAILSCALE_CLI", str(cli)):
                self.assertEqual(mod.tailnet_identity("100.100.1.1"), expected)

    def test_tailnet_identity_is_unknown_when_whois_fails_or_answers_badly(self):
        for stdout, status in (('{"Node": {"ComputedName": "x"}, "UserProfile": {"LoginName": "y"}}', 1),
                               ("not json", 0),
                               ("[]", 0),
                               ('{"Node": "x", "UserProfile": "y"}', 0)):
            cli, calls = self._fake_tailscale(stdout, status)
            with self.subTest(stdout=stdout, status=status), patch.object(mod, "TAILSCALE_CLI", str(cli)):
                self.assertEqual(mod.tailnet_identity("100.64.0.1"), ("", ""))
                self.assertTrue(calls.is_file())  # it was asked, and its answer was refused
        with patch.object(mod, "TAILSCALE_CLI", str(self.root / "no-tailscale")):
            self.assertEqual(mod.tailnet_identity("100.64.0.1"), ("", ""))


if __name__ == "__main__":
    if not shutil.which("ssh-keygen"):
        print("SKIP: ssh-keygen not installed")
        sys.exit(0)
    unittest.main(verbosity=1)
