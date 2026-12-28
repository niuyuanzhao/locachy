#!/usr/bin/python3
"""The network after an install (locachy_network.wait_restored): the old
NetworkManager still answering, the new one on its way up, and every state that
ends the wait without a network. The files, the watch on them, the power socket
and the processes are real; process 1 and NetworkManager are this test.

  test-network-wait.py [OUT]
"""
import os
from pathlib import Path
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "link"))
import locachy_network as network  # noqa: E402
import locachy_sys as lsys  # noqa: E402

SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
LIMIT = 20  # seconds: a step of this test that never comes is a failure

# gdbus: "call" answers from the files nm (and counts the looks) and reach (a connectivity check's result, full
# without the file), "monitor" passes the pipe "events" on.
GDBUS = """#!/bin/sh
cd "${0%/*}"
case $1 in
monitor) echo $$ >monitor.pid; exec cat events ;;
esac
case $* in
*GetNameOwner*) [ ! -s nm ] || { echo "('$(sed -n 1p nm)',)"; exit; }; echo "Error: NameHasNoOwner" >&2 ;;
*GetAll*) sed -n 2p nm ;;
*CheckConnectivity*) echo check >>checks; echo "(uint32 $(cat reach 2>/dev/null || echo 4),)"; exit ;;
esac
echo look >>looks # the last call of one
"""


class Wait(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="network-wait-", dir=SCRATCH)
        self.addCleanup(tmp.cleanup)
        self.run_dir = Path(tmp.name)
        (self.run_dir / "jobs").mkdir()
        self.bin = self.run_dir / "bin"
        self.bin.mkdir()
        (self.bin / "gdbus").write_text(GDBUS)
        (self.bin / "gdbus").chmod(0o755)
        os.mkfifo(self.bin / "events")
        self.events = os.open(self.bin / "events", os.O_RDWR | os.O_CLOEXEC)  # there before its reader
        self.addCleanup(lambda: self.events is None or os.close(self.events))
        self.rc = self.run_dir / "rc.conf"
        self.rc.write_text('service_network="network-client"\n')
        for patch in (mock.patch.dict(os.environ, PATH=f"{self.bin}:{os.environ['PATH']}"),
                      mock.patch.object(network, "RC", self.rc)):
            patch.start()
            self.addCleanup(patch.stop)
        self.state = self.run_dir / "update-state"
        self.since = time.time() - 5
        self.manager(":1.5", 70, 4)
        self.asked = threading.Event()
        ready = threading.Event()

        def process_1():
            with lsys.seqpacket_listen(self.run_dir / "power.sock", 0o600, timeout=LIMIT) as listener:
                ready.set()
                try:
                    conn, _ = listener.accept()
                except OSError:
                    return
                with conn:
                    self.request = conn.recv(64)
                    conn.sendall(b"ok")
                    self.asked.set()
        threading.Thread(target=process_1, daemon=True).start()
        self.assertTrue(ready.wait(LIMIT))

    def manager(self, owner, state=0, connectivity=0, startup=False):
        """What NetworkManager is from now on; owner "": there is none."""
        said = (f"({{'State': <uint32 {state}>, 'ConnectivityCheckEnabled': <true>, 'Connectivity': <uint32 {connectivity}>, "
                f"'Startup': <{str(startup).lower()}>}},)")
        new = self.bin / "nm.new"
        new.write_text(f"{owner}\n{said}\n" if owner else "")
        new.rename(self.bin / "nm")

    def reach(self, connectivity, startup=False):
        """All connections are up, and this is what a check of how far they reach finds."""
        (self.bin / "reach").write_text(str(connectivity))
        self.manager(":1.9", 60, 3, startup=startup)

    def looks(self):
        path = self.bin / "looks"
        return path.read_text().count("\n") if path.exists() else 0

    def until(self, condition, what):
        end = time.monotonic() + LIMIT
        while not condition():
            self.assertLess(time.monotonic(), end, what)
            self.assertTrue(self.thread.is_alive() or condition(), f"the wait ended ({self.result}) before: {what}")
            time.sleep(0.01)

    def start(self, before=None):
        self.result = []
        before = network.nm_state() if before is None else before
        self.thread = threading.Thread(
            target=lambda: self.result.append(network.wait_restored(before, str(self.state), self.since)), daemon=True)
        self.thread.start()

    def scanned(self, restarted):
        """Process 1 has looked, and says what it restarted."""
        new = self.run_dir / "update-state.new"
        new.write_text(f"state=services\nrestarted={restarted}\nstale_programs=\nblockers=\nerror=\n")
        new.rename(self.state)

    def event(self, line="PropertiesChanged"):
        """A signal of NetworkManager's: the wait looks again, and goes on waiting (the next one does the same)."""
        seen = self.looks()
        os.write(self.events, f"{line}\n".encode())
        self.until(lambda: self.looks() > seen, f"a look after {line}")

    def ended(self, why):
        self.thread.join(LIMIT)
        self.assertEqual(self.result, [why])
        if (self.bin / "monitor.pid").exists():  # else it was over before the monitor ran
            pid = int((self.bin / "monitor.pid").read_text())
            self.assertRaises(ProcessLookupError, os.kill, pid, 0)  # it went with the wait

    def restart(self):
        """As far as the new instance's name on the bus, with the old one answering meanwhile."""
        self.start()
        self.assertTrue(self.asked.wait(LIMIT))
        self.assertEqual(self.request, b"update-scan")
        at = self.looks()
        os.write(self.events, b"The name is owned by :1.5\n")
        time.sleep(0.2)
        self.assertEqual((self.looks(), self.result), (at, []))  # process 1 has not looked yet: nothing else counts
        self.scanned("udev,network,jobs")
        self.until(lambda: self.looks() > at, "a look after process 1's")
        self.event()  # the old instance still says 70: not the network that comes
        self.manager("")
        self.event("The name does not have an owner")
        self.manager(":1.9", 20, 0, startup=True)
        self.event("The name is owned by :1.9")

    def test_the_new_instance_is_waited_for_until_it_is_as_far_as_the_old_one_was(self):
        self.restart()
        self.manager(":1.9", 40, 1, startup=True)
        self.event()
        self.manager(":1.9", 60, 3, startup=True)  # another device may still bring the internet: not asked
        self.event()
        self.manager(":1.9", 60, 3)  # all are up, and the check that says how far they reach is still to come
        self.event()
        self.manager(":1.9", 60, 3)
        self.event()  # it was a full one: State 70 follows
        self.manager(":1.9", 70, 4)
        os.write(self.events, b"StateChanged (uint32 70,)\n")
        self.ended("")
        self.assertEqual((self.bin / "checks").read_text().count("\n"), 2)

    def test_a_cable_without_an_answer_beside_it_does_not_matter(self):
        self.restart()
        self.manager(":1.9", 70, 4, startup=True)  # another device is still at it
        os.write(self.events, b"StateChanged (uint32 70,)\n")
        self.ended("")

    def test_nothing_restarted_is_no_wait(self):
        self.start()
        self.assertTrue(self.asked.wait(LIMIT))
        self.scanned("jobs")
        self.ended("")

    def test_what_an_earlier_look_restarted_counts(self):
        """make.sh asked first: that look was over before this one, which finds nothing more to restart."""
        self.scanned("network")
        self.start()
        self.assertTrue(self.asked.wait(LIMIT))
        at = self.looks()
        self.scanned("")
        self.until(lambda: self.looks() > at, "a look after process 1's")
        self.event()
        self.manager(":1.9", 70, 4)
        os.write(self.events, b"The name is owned by :1.9\n")
        self.ended("")

    def test_one_from_before_the_install_does_not(self):
        self.scanned("network")
        self.since = time.time() + 5
        self.start()
        self.assertTrue(self.asked.wait(LIMIT))
        self.scanned("")
        self.ended("")

    def test_a_network_as_limited_as_before_will_do(self):
        self.manager(":1.5", 60, 3)
        self.restart()
        self.manager(":1.9", 60, 3)
        os.write(self.events, b"StateChanged (uint32 60,)\n")
        self.ended("")

    def test_what_ends_the_wait_without_a_network(self):
        ends = (("the network did not come back", lambda: self.manager(":1.9", 20, 1)),
                ("the network asks for a login first", lambda: self.manager(":1.9", 60, network.NM_PORTAL, startup=True)),
                ("the network asks for a login first", lambda: self.reach(network.NM_PORTAL)),
                ("the network is back, but not the internet", lambda: self.reach(3)),
                ("the network service is off", lambda: (self.rc.write_text('service_network=""\n'), self.manager(""))))
        for why, change in ends:
            with self.subTest(why):
                self.restart()
                change()
                os.write(self.events, b"PropertiesChanged\n")
                self.ended(why)
            self.doCleanups()
            self.setUp()

    def test_a_cable_without_an_answer_says_nothing_about_the_internet(self):
        """With one plugged in NetworkManager is never done starting, before the install as after it."""
        self.manager(":1.5", 70, 4, startup=True)
        self.restart()
        self.manager(":1.9", 60, 3, startup=True)
        self.event()  # the check says that it is there: State 70 follows
        self.reach(3, startup=True)
        os.write(self.events, b"PropertiesChanged\n")
        self.ended("the network is back, but not the internet")

    def test_a_shutdown_ends_the_wait(self):
        self.restart()
        (self.run_dir / "jobs/drain.new").write_text("17\n")
        (self.run_dir / "jobs/drain.new").rename(self.run_dir / "jobs/drain")  # as the job service writes it
        self.ended("the computer is being shut down")

    def test_a_shutdown_asked_for_before_process_1_has_looked_ends_it_too(self):
        self.start()
        self.assertTrue(self.asked.wait(LIMIT))
        (self.run_dir / "jobs/drain").write_text("17\n")
        self.ended("the computer is being shut down")

    def test_no_signals_of_networkmanager_is_said(self):
        self.restart()
        os.kill(int((self.bin / "monitor.pid").read_text()), 15)
        self.ended("NetworkManager cannot be watched")

    def test_a_refusal_of_process_1_is_said(self):
        with mock.patch.object(lsys, "seqpacket_request", return_value=b"error unknown command"):
            self.start()
            self.thread.join(LIMIT)
        self.assertEqual(self.result, ["process 1 did not look at what was installed"])

    def test_nothing_to_wait_for(self):
        self.assertEqual(network.wait_restored({}, str(self.state), self.since), "")
        self.manager(":1.5", 40, 1, startup=True)
        self.assertEqual(network.wait_restored(network.nm_state(), str(self.state), self.since),
                         "there was no network before either")
        self.assertFalse(self.asked.is_set())

    def test_the_state_as_gdbus_gives_it(self):
        self.manager(":1.17", 70, 4, startup=True)
        self.assertEqual(network.nm_state(), {"owner": ":1.17", "State": 70, "Connectivity": 4, "Startup": True})
        self.manager("")
        self.assertEqual(network.nm_state(), {})
        with mock.patch.dict(os.environ, PATH=str(self.run_dir)):
            self.assertEqual(network.nm_state(), {})


if __name__ == "__main__":
    unittest.main(verbosity=2)
