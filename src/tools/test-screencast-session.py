#!/usr/bin/env python3
"""Headless packaged portal round-trip. No active user's display or audio graph."""
import contextlib
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import threading
import time

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

SRC = Path(__file__).resolve().parents[1]
DEST = "org.freedesktop.portal.Desktop"
DESKTOP = "/org/freedesktop/portal/desktop"
SCREEN = "org.freedesktop.portal.ScreenCast"
BACKEND = "org.freedesktop.impl.portal.desktop.wlr"


def read_line(pipe, what):
    if not select.select([pipe], [], [], 15)[0]:
        raise RuntimeError("timed out waiting for " + what)
    line = pipe.readline()
    if not line:
        raise RuntimeError("ended waiting for " + what)
    return line.decode().strip()


@contextlib.contextmanager
def running(argv, env, log, **kwargs):
    proc = subprocess.Popen(argv, env=env, stderr=log, **kwargs)
    try:
        yield proc
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def call(bus, dest, path, iface, method, args=None, reply=None):
    return bus.call_sync(dest, path, iface, method, args,
                         GLib.VariantType.new(reply) if reply else None,
                         Gio.DBusCallFlags.NONE, 10000, None)


def bus_wait(bus, name, absent=False):
    loop = GLib.MainLoop()
    timed = GLib.timeout_add_seconds(10, lambda: loop.quit() or False)
    flags = Gio.BusNameWatcherFlags.NONE
    visible = []
    def appeared(*_):
        visible.append(True)
        loop.quit()
    watch = Gio.bus_watch_name_on_connection(bus, name, flags, None if absent else appeared,
                                             appeared if absent else None)
    loop.run()
    Gio.bus_unwatch_name(watch)
    if visible:
        GLib.source_remove(timed)
    else:
        raise RuntimeError(("still on bus: " if absent else "no bus service: ") + name)


def request(bus, serial, method, spec, args, opts):
    token = f"case_{serial}_{method}"
    sender = bus.get_unique_name().removeprefix(":").replace(".", "_")
    rid = f"{DESKTOP}/request/{sender}/{token}"
    result = []
    loop = GLib.MainLoop()
    def response(*event):
        result.extend(event[-1].unpack())
        loop.quit()
    sub = bus.signal_subscribe(DEST, "org.freedesktop.portal.Request", "Response", rid, None,
                               Gio.DBusSignalFlags.NONE, response)
    opts["handle_token"] = GLib.Variant("s", token)
    try:
        got = call(bus, DEST, DESKTOP, SCREEN, method, GLib.Variant(spec, (*args, opts)), "(o)")
        assert got.unpack() == (rid,), got
        timer = GLib.timeout_add_seconds(10, lambda: loop.quit() or False)
        loop.run()
        if result:
            GLib.source_remove(timer)
        assert result and result[0] == 0, (method, result)
        return result[1]
    finally:
        bus.signal_unsubscribe(sub)


def confirm_restore_still_asks(bus, output, asks):
    iface = "org.freedesktop.impl.portal.ScreenCast"
    path = f"{DESKTOP}/session/fixture/restore"
    args = (f"{DESKTOP}/request/fixture/restore", path, "fixture", {})
    assert call(bus, BACKEND, DESKTOP, iface, "CreateSession", GLib.Variant("(oosa{sv})", args)).unpack()[0] == 0
    data = GLib.Variant("(suv)", ("wlroots", 1, GLib.Variant("a{sv}", {"output_name": GLib.Variant("s", output)})))
    options = {"types": GLib.Variant("u", 3), "restore_data": data}
    result = call(bus, BACKEND, DESKTOP, iface, "SelectSources", GLib.Variant("(oosa{sv})", (*args[:-1], options)))
    assert result.unpack()[0] == 0 and asks.read_text() == "asked\n", "backend accepted a saved target without asking"
    call(bus, BACKEND, path, "org.freedesktop.impl.portal.Session", "Close")
    asks.unlink()
    print("PASS host backend asked again when given a saved target", flush=True)


def pixels_with_peer(bus, env, session, node, frame_tool, change, peers):
    args = GLib.Variant("(oa{sv})", (session, {}))
    ret, fdlist = bus.call_with_unix_fd_list_sync(DEST, DESKTOP, SCREEN, "OpenPipeWireRemote", args,
        GLib.VariantType.new("(h)"), Gio.DBusCallFlags.NONE, 10000, None, None)
    fd = fdlist.get(ret.unpack()[0])
    try:
        # A screen that does not change sends its one frame at the start, maybe before the reader is linked.
        reader = subprocess.Popen([frame_tool, str(fd), str(node)], env=env, pass_fds=(fd,))
        until = time.monotonic() + 15
        while reader.poll() is None and time.monotonic() < until:
            change()
        if reader.poll() is None:
            reader.kill()
        assert reader.wait() == 0, "no frame with the window's colours"
        outputs = []
        if peers:
            host_graph = json.loads(subprocess.check_output(["pw-dump"], env=env, text=True, timeout=8))
            outputs = [obj["id"] for obj in host_graph if obj["type"].endswith(":Port") and
                       str(obj["info"]["props"].get("node.id")) == str(node) and obj["info"]["direction"] == "output"]
            assert outputs, "test needs an actual output port for the capture node"
        for i, peer in enumerate(peers):
            graph = subprocess.check_output(["pw-dump"], env=peer, text=True, timeout=8)
            assert node not in {obj["id"] for obj in json.loads(graph)}, "second app sees the selected node"
            links = [obj for obj in json.loads(graph) if obj.get("type", "").endswith(":Link") and
                     node in (obj.get("info", {}).get("output-node-id"), obj.get("info", {}).get("input-node-id"))]
            assert not links, f"second app sees a link to the selected video node: {links}"
            assert "Video/Source" not in graph, "second app sees another app's video source"
            check = subprocess.run(["pw-cli", "info", str(node)], env=peer, capture_output=True, text=True, timeout=8)
            assert "xdpw-stream-" not in check.stdout, "second app could bind the selected node by ID"
            if i == 0:
                assert "fixture-video-metadata" not in graph, "ordinary-app client allow-list also admitted a non-audio node"
            # Check the standard link factory rejects the hidden output before
            # resolving input. This graph has only synthetic fixture content.
            denied = subprocess.run(["pw-cli", "create-link", str(node), str(outputs[0]), "0", "0"],
                                    env=peer, capture_output=True, text=True, timeout=8)
            assert any(msg in denied.stdout + denied.stderr for msg in ("unknown output port", "unknown factory name")), denied
        if peers:
            print("PASS both peer remotes refuse direct links to the capture output", flush=True)
    finally:
        os.close(fd)


def main(out, broker, frame_tool, window_tool, mode):
    plain = mode == "host-baseline"
    scoped = mode == "isolated"
    assert mode in ("isolated", "host-candidate", "host-baseline"), mode
    out = Path(out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    backend = os.environ.get("LOCACHY_TEST_PORTAL_WLR", "/usr/lib/xdg-desktop-portal-wlr")
    with tempfile.TemporaryDirectory(prefix="cast-", dir="/tmp") as temp, contextlib.ExitStack() as stack:
        root = Path(temp)
        config, data, pw = (root / name for name in ("config", "data", "pw"))
        for d in (config / "xdg-desktop-portal", config / "pipewire/pipewire.conf.d",
                  config / "wireplumber/wireplumber.conf.d", data / "wireplumber/scripts", pw):
            d.mkdir(parents=True)
        for name in ("host", "restricted", "isolated", "playback"):
            (pw / name).mkdir()
        for src, dst in [("portals.conf", config / "xdg-desktop-portal/portals.conf"),
                         ("50-locachy-sockets.conf", config / "pipewire/pipewire.conf.d/50-locachy-sockets.conf"),
                         ("50-locachy-access.conf", config / "wireplumber/wireplumber.conf.d/50-locachy-access.conf"),
                         ("50-locachy-cameras.conf", config / "wireplumber/wireplumber.conf.d/50-locachy-cameras.conf"),
                         ("playback-only.lua", data / "wireplumber/scripts/playback-only.lua"),
                         ("screencast-access.lua", data / "wireplumber/scripts/screencast-access.lua")]:
            dst.write_bytes((SRC / "link" / src).read_bytes())
        (config / "wireplumber/wireplumber.conf.d/no-devices.conf").write_text(
            "wireplumber.profiles = { main = { monitor.alsa = disabled monitor.bluez = disabled } }\n")
        (config / "pipewire/pipewire.conf.d/90-test-video.conf").write_text('''context.objects = [
          { factory = spa-node-factory args = { factory.name = support.node.driver
              object.path = "fixture-video-metadata" application.name = "Fixture Video" } }
        ]\n''')
        env = dict(os.environ, XDG_RUNTIME_DIR=temp, XDG_CONFIG_HOME=str(config), XDG_DATA_HOME=str(data),
                   XDG_STATE_HOME=str(root / "state"), PIPEWIRE_RUNTIME_DIR=str(pw), WLR_BACKENDS="headless",
                   WLR_RENDERER="pixman", WLR_HEADLESS_OUTPUTS="1")
        for key in ("WAYLAND_SOCKET", "WAYLAND_DISPLAY", "DISPLAY", "PIPEWIRE_REMOTE", "DBUS_SESSION_BUS_ADDRESS"):
            env.pop(key, None)
        logs = {name: stack.enter_context((out / (name + ".log")).open("wb"))
                for name in ("labwc", "dbus", "window", "pipewire", "wireplumber", "backend", "frontend", "peer")}
        (root / "rc.xml").write_text("<labwc_config/>\n")
        r, w = os.pipe()
        with os.fdopen(r, "rb") as ready:
            stack.enter_context(running(["labwc", "-C", temp, "-c", str(root / "rc.xml"), "-s",
                f"sh -c 'echo \"$WAYLAND_DISPLAY\" >&{w}'"], env, logs["labwc"], pass_fds=(w,)))
            os.close(w)
            env["WAYLAND_DISPLAY"] = read_line(ready, "headless compositor")
        window = stack.enter_context(running([window_tool, "--striped"], env, logs["window"], stdout=subprocess.PIPE))
        assert read_line(window.stdout, "test window") == "activated"

        def change():
            with running([window_tool, "--striped"], env, logs["window"], stdout=subprocess.PIPE) as another:
                assert read_line(another.stdout, "another window") == "activated"

        dbus = stack.enter_context(running(["dbus-daemon", "--session", "--nofork", "--print-address=1"],
                                           env, logs["dbus"], stdout=subprocess.PIPE))
        env["DBUS_SESSION_BUS_ADDRESS"] = read_line(dbus.stdout, "private session bus")
        bus = Gio.DBusConnection.new_for_address_sync(env["DBUS_SESSION_BUS_ADDRESS"],
            Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT | Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
        # Ask the compositor for its actual output name. This chooser is a
        # stand-in for the person's click, not an automatic production fallback.
        outputs = subprocess.check_output(["wayland-info"], env=env, text=True, timeout=8)
        names = [line.split("'", 2)[1] for line in outputs.splitlines() if line.lstrip().startswith("name: '")]
        assert names and all(c.isalnum() or c in "-_" for c in names[0]), (names, outputs)
        chooser = root / "chooser.conf"
        asks = root / "asks"
        chooser.write_text(f"[screencast]\nchooser_type=simple\nchooser_cmd=printf '%s\\n' asked >>{asks} && printf '%s\\n' 'Monitor: {names[0]}'\n")
        remote, provider, manager = root / "remote", root / "producer", pw / "pipewire-0-manager"
        peer_remote, peer_provider = root / "peer-remote", root / "peer-producer"
        port = [backend, "--config", str(chooser)]
        if not plain:
            port += ["--no-restore"]
        rounds = 1 if plain else 2
        with contextlib.ExitStack() as lifecycle:
            for i in range(rounds):
                with contextlib.ExitStack() as sound:
                    r, w = os.pipe()
                    with os.fdopen(r, "rb") as ready:
                        sound.enter_context(running(["pipewire"], dict(env, PIPEWIRE_NOTIFICATION_FD=str(w)),
                                                     logs["pipewire"], pass_fds=(w,)))
                        os.close(w)
                        read_line(ready, "PipeWire socket")
                    sound.enter_context(running(["wireplumber", "-p", "main-systemwide"], env, logs["wireplumber"]))
                    peer = dict(env, PIPEWIRE_REMOTE=str(pw / "isolated/pipewire-0"))
                    second = dict(env, PIPEWIRE_REMOTE=str(peer_remote))
                    if scoped:
                        # A second independently labeled capture endpoint is also
                        # unable to read the first app, even after connecting later.
                        second_ready = root / "second-ready"
                        os.mkfifo(second_ready, 0o600)
                        marker = os.open(second_ready, os.O_RDWR | os.O_CLOEXEC)
                        with os.fdopen(marker, "rb") as ready:
                            sound.enter_context(running([broker, str(pw), str(manager), str(peer_remote), str(peer_provider),
                                "second", "other-instance", "/bin/sh", "-c", 'printf "ready\\n" >"$1"; exec sleep infinity',
                                "fixture", str(second_ready)], env, logs["peer"]))
                            assert read_line(ready, "second capture listener") == "ready"
                        second_ready.unlink()
                    seen = []
                    if scoped:
                        before = sound.enter_context(running(["stdbuf", "-oL", "pw-dump", "-m"], peer, logs["peer"],
                                                             stdout=subprocess.PIPE))
                        seen.append(read_line(before.stdout, "peer registry"))
                        thread = threading.Thread(target=lambda: seen.extend(s.decode() for s in before.stdout), daemon=True)
                        thread.start()
                    if i == 0:
                        if plain:
                            lifecycle.enter_context(running(port, env, logs["backend"]))
                        else:
                            lifecycle.enter_context(running([broker, str(pw), str(manager), str(remote), str(provider),
                                "fixture", "test-instance", *port], env, logs["backend"]))
                    bus_wait(bus, BACKEND)
                    if i == 0 and mode == "host-candidate":
                        confirm_restore_still_asks(bus, names[0], asks)
                    if i == 0:
                        front_env = env if plain else dict(env, PIPEWIRE_REMOTE=str(remote))
                        lifecycle.enter_context(running(["/usr/lib/xdg-desktop-portal"], front_env, logs["frontend"]))
                    bus_wait(bus, DEST)
                    values = request(bus, i, "CreateSession", "(a{sv})", (),
                                     {"session_handle_token": GLib.Variant("s", f"test_{i}")})
                    session = values["session_handle"]
                    request(bus, i, "SelectSources", "(oa{sv})", (session,), {"types": GLib.Variant("u", 3)})
                    values = request(bus, i, "Start", "(osa{sv})", (session, ""), {})
                    node, _ = values["streams"][0]
                    pixels_with_peer(bus, env, session, node, frame_tool, change, (peer, second) if scoped else ())
                    assert asks.read_text().splitlines() == ["asked"] * (i + 1), "one real chooser invocation per request"
                    call(bus, DEST, session, "org.freedesktop.portal.Session", "Close")
                    if not plain:
                        graph = subprocess.check_output(["pw-dump"], env=dict(env, PIPEWIRE_REMOTE=str(remote)),
                                                        text=True, timeout=8)
                        assert node not in {obj["id"] for obj in json.loads(graph)}, "closed session left the captured node"
                        assert "xdpw-stream-" not in "".join(seen), "already-connected peer saw a later capture node"
                    print(f"PASS {mode} portal round {i + 1}", flush=True)
                if not plain:
                    bus_wait(bus, BACKEND, absent=True)


if __name__ == "__main__":
    main(*sys.argv[1:5], sys.argv[5] if len(sys.argv) > 5 else "isolated")
