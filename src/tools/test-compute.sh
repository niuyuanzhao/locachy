#!/bin/sh
# Compute CLI, storage and mTLS policy; QEMU and Settings harnesses. The ordinary
# run does not start a compute container. For the real Podman engine test run
# LOCACHY_TEST_ROOTLESS_PODMAN=1 tools/test-compute.sh [fresh-output-dir]
# as root in a disposable Linux VM with a non-root operator (uid 1000 by
# default), Podman/crun, subuid/subgid maps and a writable cgroup v2 root.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ "$(uname -s)" != Linux ]; then
    echo "SKIP: test-compute.sh requires Linux"
    exit 77
fi
# The compute run directories and every socket live under a short directory of
# their own, whatever the output directory's depth: locachy-compute allows
# AF_UNIX socket paths of at most 100 bytes.
run=$(mktemp -d /tmp/lcomp.XXXXXX)
if [ $# -ge 1 ]; then
    mkdir -p "$1"
    out=$(CDPATH= cd -- "$1" && pwd)
    trap 'rm -rf "$run"' EXIT
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-compute-test.XXXXXX")
    trap 'rm -rf "$run" "$out"' EXIT
fi
trap 'exit 1' HUP INT TERM

fails=0
note() {
    echo "$1: $2"
    [ "$1" != FAIL ] || fails=$((fails + 1))
}

cat >"$out/driver.py" <<'PYEOF'
from concurrent.futures import ThreadPoolExecutor
import errno
import hashlib as _hashlib
import importlib.machinery
import importlib.util
from io import BytesIO
import json
import os
from pathlib import Path
import shutil
import socket
import ssl
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
from unittest.mock import patch

OUT = Path(sys.argv[1])
SRC = Path(sys.argv[2])
# The LOCachy Python package (link/locachy_*.py), importable as on an installed system.
sys.path.insert(0, str(SRC / "link"))
# Run directories and sockets: a short path, AF_UNIX's limit whatever OUT's depth.
RUN = Path(sys.argv[3])
# Modes: logic, logic with an isolated network, real-root store, or real Podman.
MODE = sys.argv[4]
PAIR = str(SRC / "link" / "locachy-pair")
COMPUTE = str(SRC / "link" / "locachy-compute")

fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS" if ok else "FAIL") + ": " + name + ("" if ok or not detail else " -- " + detail), flush=True)
    if not ok:
        fails += 1


def skip(name, reason):
    print(f"SKIP: {name} -- {reason}", flush=True)


# Files needed by the guest fixture, not LOCachy's launcher.
ROOTFS_TOOLS = ("sh", "cat", "env", "id", "sleep", "readlink", "stat", "touch")


def make_minimal_rootfs(dest: Path):
    """Build a tiny self-contained Linux rootfs using host /bin/sh + coreutils + their shared libs."""
    for d in ("bin", "usr/bin", "lib", "lib64", "usr/lib", "etc", "tmp", "root", "proc", "sys", "dev", "run", "var"):
        (dest / d).mkdir(parents=True, exist_ok=True)
    bins = []
    for cand in ROOTFS_TOOLS:
        p = shutil.which(cand)
        if p:
            bins.append((cand, Path(p).resolve()))
    missing = sorted(set(ROOTFS_TOOLS) - {name for name, _ in bins})
    check("rootfs: every tool the instance checks run is on this host", not missing,
          f"missing: {' '.join(missing)}")
    copied_libs = set()
    for name, real_bin in bins:
        dst = dest / "usr/bin" / name
        shutil.copy2(real_bin, dst)
        link = dest / "bin" / name
        if not link.exists():
            os.symlink(f"/usr/bin/{name}", link)
        ldd = subprocess.run(["ldd", str(real_bin)], capture_output=True, text=True)
        for line in ldd.stdout.splitlines():
            parts = line.strip().split()
            paths = []
            if "=>" in parts:
                idx = parts.index("=>")
                if parts[0].startswith("/"):
                    paths.append(parts[0])
                if idx + 1 < len(parts) and parts[idx + 1].startswith("/"):
                    paths.append(parts[idx + 1])
            elif parts and parts[0].startswith("/"):
                paths.append(parts[0])
            for lib_path in paths:
                if lib_path not in copied_libs and os.path.exists(lib_path):
                    copied_libs.add(lib_path)
                    rel = lib_path.lstrip("/")
                    target = dest / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(os.path.realpath(lib_path), target)
    (dest / "etc/base-marker").write_text("immutable-base-v1\n", encoding="utf-8")


OPERATOR_UID = os.getuid()


def wait_path(path, seconds=10):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline and not path.exists():
        time.sleep(0.05)
    return path.exists()


def mode_owner(p):
    """(mode bits, owner uid) of p, not following a symlink; None when it is missing."""
    try:
        st = Path(p).lstat()
    except OSError:
        return None
    return (st.st_mode & 0o777, st.st_uid)


def json_of(r):
    try:
        return json.loads(r.stdout) if r.returncode == 0 else {}
    except ValueError:
        return {}


def add_tar_entry(tf, name, *, mode=0o644, kind=tarfile.REGTYPE, data=b"", link=""):
    info = tarfile.TarInfo(name)
    info.mode, info.type, info.size, info.linkname = mode, kind, len(data), link
    tf.addfile(info, BytesIO(data) if data else None)


def load_backend(path=COMPUTE):
    loader = importlib.machinery.SourceFileLoader("compute_fixture", path)
    mod = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(mod)
    return mod


def fixture_image(mod, archive_fn):
    """Use real image metadata/locking with a narrow runtime seam; no image is loaded."""
    def receive(*args, stdin=None, **kwargs):
        if args == ("image", "import", "--quiet", "-"):
            return "sha256:" + _hashlib.sha256(stdin.read()).hexdigest()
        if args == ("image", "load", "--quiet"):
            return "Loaded image: fixture"
        if args == ("image", "inspect", "--format={{.ID}}", "--", "fixture"):
            return "a" * 64
        raise AssertionError(f"unexpected runtime call in image metadata fixture: {args!r}")

    with patch.object(mod, "_podman", side_effect=receive):
        return archive_fn()


def image_metadata(mod, name, archive):
    return fixture_image(mod, lambda: mod.image_import(name, str(archive),
                                                       expected_sha256=_hashlib.sha256(archive.read_bytes()).hexdigest()))


def t_nested_launch(mod, fixture, archive):
    """Exercise the actual launch command construction without a cgroup delegate or Podman."""
    base = fixture / "store"
    cg = fixture / "cgroups"
    graphroot = base / "podman"
    mountinfo = fixture / "mountinfo"
    graphroot.mkdir(parents=True)
    name = "nested-fixture"
    target = mod._podman_name(name)
    cid = "a" * 64
    item = None

    def engine(*args, **kwargs):
        nonlocal item
        if args[:2] == ("container", "exists"):
            return "" if item and args[-1] == target else None
        if args[:2] == ("container", "inspect") and args[-1] in (target, cid):
            return json.dumps([item])
        if args[0] == "run" or args[:2] == ("container", "create") or args[0] == "create":
            labels = dict(args[i + 1].split("=", 1) for i, arg in enumerate(args) if arg == "--label")
            parent = args[args.index("--cgroup-parent") + 1]
            item = {"Config": {"Labels": labels}, "Name": target, "Id": cid, "Image": args[-1],
                    "HostConfig": {}, "State": {"Running": args[0] == "run", "Pid": 12345,
                    "Status": "running" if args[0] == "run" else "created", "Paused": False,
                    "StartedAt": "2026-01-01T00:00:00Z", "ExitCode": 0, "CgroupPath": parent + "/guest"}}
            return cid
        if args[:2] == ("container", "start") and args[-1] in (target, cid) and item is not None:
            item["State"].update(Running=True, Status="running")
            return cid
        raise AssertionError(f"unexpected runtime call in launch fixture: {args!r} {kwargs!r}")

    with patch.dict(os.environ, LOCACHY_COMPUTE_BASE=str(base), LOCACHY_COMPUTE_CGROUP=str(cg),
                    LOCACHY_COMPUTE_RUN=str(RUN / "nested"), LOCACHY_STORAGE_MOUNTINFO=str(mountinfo)):
        image_metadata(mod, "fixture", archive)
        mod.env_create(name, "fixture", net="none")
        mountinfo.write_text(f"1 0 0:1 / / rw - tmpfs tmpfs rw\n2 1 0:2 / {base} rw - tmpfs tmpfs rw\n")
        err, launch = "", {}
        with (patch.object(mod, "_podman", side_effect=engine) as podman,
              patch.object(mod, "_cgroup_direct", return_value=False), patch.object(mod, "_control_request")):
            try:
                launch = mod._instance_start(name, mod.LaunchOverrides())
            except (mod.ComputeError, OSError) as exc:
                err = str(exc)
        calls = [call.args for call in podman.call_args_list]
        create = next((args for args in calls if args[0] in ("run", "create") or args[:2] == ("container", "create")), ())
        check("system container launch: unmasks only /proc, adds userns SYS_ADMIN/NET_ADMIN, and disables app seccomp while keeping other isolation",
              not err and launch.get("id") == cid and "--security-opt=unmask=/proc/*" in create
              and "--security-opt=seccomp=unconfined" in create and "--cap-add=SYS_ADMIN" in create
              and "--cap-add=NET_ADMIN" in create
              and not any(arg.startswith("--security-opt=") and "unmask=" in arg
                          and arg != "--security-opt=unmask=/proc/*" for arg in create)
              and all(arg in create for arg in ("--privileged=false", "--read-only=false", "--userns=host",
                                               "--pid=private", "--ipc=private", "--uts=private", "--cgroupns=private",
                                               "--security-opt=no-new-privileges=false")), err or repr(create))
        for cg_case, avail, want in (("delegates pids when parent offers it", "cpuset cpu memory pids", "+cpu +memory +pids\n"),
                                     ("uses required controllers when parent omits pids", "cpu memory", "+cpu +memory\n")):
            croot = fixture / f"cg-ctrl-{avail.replace(' ', '-')}"
            csub = croot / "locachy-compute"
            csub.mkdir(parents=True)
            (croot / "cgroup.controllers").write_text(avail + "\n")
            (croot / "cgroup.subtree_control").write_text("")
            (csub / "cgroup.controllers").write_text(avail + "\n")
            (csub / "cgroup.subtree_control").write_text("")
            (csub / f"env-{name}/podman").mkdir(parents=True)
            (csub / f"env-{name}/cgroup.subtree_control").write_text("")
            (csub / f"env-{name}/podman/cgroup.subtree_control").write_text("")
            with (patch.dict(os.environ, LOCACHY_COMPUTE_CGROUP=str(csub)),
                  patch.object(mod, "_is_real_host_root", return_value=False),
                  patch.object(mod, "_cgroup_set_limits")):
                mod._delegate_instance(name)
            got = [(csub / p).read_text() for p in ("cgroup.subtree_control",
                                                    f"env-{name}/cgroup.subtree_control",
                                                    f"env-{name}/podman/cgroup.subtree_control")]
            check(f"cgroup delegation: {cg_case}", got == [want, want, want], repr(got))
        ro_run = fixture / "ro-run"
        ro_run.mkdir()
        err = ""
        real_open = mod.os.open
        def deny_missing_lock(p, flags, *a, **kw):
            if str(p) == str(ro_run / "migrate.lock"):
                raise (PermissionError(errno.EACCES, "Permission denied", str(p))
                       if flags & os.O_CREAT else FileNotFoundError(errno.ENOENT, "No such file", str(p)))
            return real_open(p, flags, *a, **kw)
        with (patch.dict(os.environ, LOCACHY_COMPUTE_RUN=str(ro_run)),
              patch.object(mod.os, "geteuid", return_value=1000),
              patch.object(mod.os, "open", side_effect=deny_missing_lock)):
            try:
                with mod._migration_guard():
                    pass
            except mod.ComputeError as exc:
                err = str(exc)
        check("migration lock: non-root missing lock reports actionable repair hint",
              "locachy-compute repair-modes" in err and "reboot" in err, err)


def migration_mount_argv(fixture):
    """Return a fake Podman mount prefix for the real rootfs worker."""
    return [sys.executable, "-c", """
from pathlib import Path
import sys
fixture = Path(sys.argv[1])
verb, cid = [arg for arg in sys.argv[2:] if arg not in ('container', '--')]
root = fixture / cid
if verb not in ('mount', 'unmount', 'umount') or not root.is_dir():
    sys.exit('unexpected fixture runtime call: ' + repr(sys.argv[2:]))
with (fixture / 'mount.log').open('a') as log:
    print(verb if verb == 'mount' else 'unmount', cid, file=log)
if verb == 'mount':
    print(root)
""", str(fixture)]


def t_migration_root_worker(mod, fixture):
    """Fake only mount/umount: tar and the rootfs trees themselves are real."""
    old_id, new_id = "a" * 64, "b" * 64
    old, new = fixture / old_id, fixture / new_id
    old.mkdir(parents=True)
    (old / "usr/bin").mkdir(parents=True)
    new.mkdir()
    tool = old / "usr/bin/helper"
    tool.write_bytes(b"guest helper, not a host program\n")
    tool.chmod(0o6755)
    os.link(tool, old / "usr/bin/helper-hardlink")
    (old / "usr/bin/helper-symlink").symlink_to("helper")
    try:
        os.setxattr(tool, "user.locachy_fixture", b"rootfs metadata")
        have_xattrs = True
    except OSError as exc:
        have_xattrs = False
        skip("migration rootfs: xattr round trip", str(exc))
    (new / "removed-in-guest").write_text("This exists only in the target base image\n")
    staged = fixture / "rootfs-stage"
    mount_argv = migration_mount_argv(fixture)
    err = ""
    try:
        mod._migration_root_worker("export", old_id, staged, mount_argv)
        mod._migration_root_worker("import", new_id, staged, mount_argv)
    except (mod.ComputeError, OSError, subprocess.SubprocessError) as exc:
        err = str(exc)
    copied = new / "usr/bin/helper"
    hardlink = new / "usr/bin/helper-hardlink"
    symlink = new / "usr/bin/helper-symlink"
    log = fixture / "mount.log"
    check("migration rootfs: tar round trip preserves content, set-id modes, numeric ownership and links, and replaces the base tree",
          not err and copied.is_file() and copied.read_bytes() == tool.read_bytes()
          and stat.S_IMODE(copied.stat().st_mode) == 0o6755
          and (copied.stat().st_uid, copied.stat().st_gid) == (tool.stat().st_uid, tool.stat().st_gid)
          and hardlink.is_file() and os.path.samefile(copied, hardlink)
          and symlink.is_symlink() and os.readlink(symlink) == "helper"
          and not (new / "removed-in-guest").exists(), err)
    if have_xattrs:
        check("migration rootfs: xattr round trip",
              not err and copied.is_file() and "user.locachy_fixture" in os.listxattr(copied)
              and os.getxattr(copied, "user.locachy_fixture") == b"rootfs metadata", err)
    check("migration rootfs: both mounts are released after success", log.is_file() and log.read_text().splitlines() ==
          [f"mount {old_id}", f"unmount {old_id}", f"mount {new_id}", f"unmount {new_id}"], err)
    log.write_text("")
    bad = ""
    # A nested mount inside the destination rootfs must be refused before deleting
    # anything, and the worker must still release the Podman mount on failure.
    nested = new / "nested-mount"
    nested.mkdir()
    mi = fixture / "worker-mountinfo"
    mi.write_text(f"1 0 0:1 / / rw - tmpfs tmpfs rw\n2 1 0:2 / {nested.resolve()} rw - tmpfs tmpfs rw\n")
    with patch.dict(os.environ, LOCACHY_STORAGE_MOUNTINFO=str(mi)):
        try:
            mod._migration_root_worker("import", new_id, staged, mount_argv)
        except (mod.ComputeError, OSError, subprocess.SubprocessError) as exc:
            bad = str(exc)
    check("migration rootfs: a nested mount in destination is refused and its mount is released",
          "nested mount" in bad and log.read_text().splitlines() == [f"mount {new_id}", f"unmount {new_id}"], bad)


def t_storage_nosuid(mod, fixture):
    """Use mountinfo records for real existing directories, without mounting anything."""
    base = fixture / "managed-volume" / "locachy-compute"
    graph = base / "podman"
    graph.mkdir(parents=True)
    sibling = fixture / "managed-volume-sibling"
    sibling.mkdir()
    mountinfo = fixture / "mountinfo"
    with patch.dict(os.environ, LOCACHY_STORAGE_MOUNTINFO=str(mountinfo)):
        for options, super_options, expected in (("rw,nosuid,nodev", "rw", True), ("rw,nodev", "rw,nosuid", True),
                                                  ("rw,nodev", "rw", False)):
            mountinfo.write_text(f"1 0 0:1 / / rw - tmpfs tmpfs rw\n"
                                 f"2 1 0:2 / {base.parent} {options} - tmpfs tmpfs {super_options}\n")
            check(f"storage mountinfo: nosuid={expected} for descendants (mount={options}; super={super_options})",
                  all(mod.storage_mod.path_has_nosuid(p) == expected for p in (base.parent, base, graph, graph / "future"))
                  and not mod.storage_mod.path_has_nosuid(sibling))
        mountinfo.write_text(f"1 0 0:1 / / rw - tmpfs tmpfs rw\n"
                             f"2 1 0:2 / {base.parent} rw,nosuid - tmpfs tmpfs rw\n"
                             f"3 2 0:3 / {graph} rw - tmpfs tmpfs rw\n")
        check("storage mountinfo: a nested mount overrides its nosuid ancestor for the graphroot",
              mod.storage_mod.path_has_nosuid(base) and not mod.storage_mod.path_has_nosuid(graph / "future"))


def t_podman_store_mount(mod, fixture):
    """Use real runtime files and mountinfo; stub only mount publication and Podman."""
    base, run_dir, cg = (fixture / name for name in ("store", "run", "cgroups"))
    graph = base / "podman"
    (graph / "vfs").mkdir(parents=True)
    pause = run_dir / "envs/podman/libpod/tmp/pause.pid"
    pause.parent.mkdir(parents=True)
    pause.write_text(f"{os.getpid()}\n")  # use a real live /proc entry owned by the fixture operator
    host_mi, pause_mi = fixture / "host-mountinfo", fixture / "pause-mountinfo"
    backing = f"1 0 0:1 / / rw - tmpfs tmpfs rw\n2 1 0:2 / {base} rw,nosuid,nodev - ext4 /dev/fixture rw\n"
    suid = backing + f"3 2 0:2 /podman {graph} rw,nodev - ext4 /dev/fixture rw\n"
    host_mi.write_text(suid)
    pause_mi.write_text(suid)
    pids = cg / "env-fixture/podman/libpod-instance/cgroup.procs"
    pids.parent.mkdir(parents=True)
    pids.touch()
    owner = (os.getuid(), os.getgid())
    real_read_text = Path.read_text
    deny_pause_read = False

    def read_mountinfo(path, *args, **kwargs):
        if path != Path(f"/proc/{os.getpid()}/mountinfo"):
            return real_read_text(path, *args, **kwargs)
        if deny_pause_read:
            raise PermissionError(errno.EACCES, os.strerror(errno.EACCES), str(path))
        return real_read_text(pause_mi, *args, **kwargs)

    def publish_mount(root, *, owner_uid):
        if root != graph or mode_owner(root) != (0o700, owner_uid):
            raise AssertionError(f"Podman mount called before preparing its private graphroot: {root}")
        changed = host_mi.read_text() != suid
        host_mi.write_text(suid)
        return changed

    lock_states = []

    def migrate(*args, **kwargs):
        if args != ("system", "migrate") or kwargs != {"podman_root": graph}:
            raise AssertionError(f"wrong Podman namespace refresh: {args!r} {kwargs!r}")
        lock_states.append(mod._MIGRATION_LOCK.get().exclusive)
        pause_mi.write_text(suid)
        return ""

    with (patch.dict(os.environ, LOCACHY_COMPUTE_BASE=str(base), LOCACHY_COMPUTE_RUN=str(run_dir),
                     LOCACHY_COMPUTE_CGROUP=str(cg), LOCACHY_COMPUTE_USERNS="operator",
                     LOCACHY_STORAGE_MOUNTINFO=str(host_mi)),
          patch.object(mod, "_is_real_host_root", return_value=True), patch.object(mod, "_operator", return_value=owner),
          patch.object(Path, "read_text", new=read_mountinfo),
          patch.object(mod.storage_mod, "ensure_podman_suid_mount", side_effect=publish_mount) as ensure,
          patch.object(mod, "_podman", side_effect=migrate), patch.object(mod, "_print_notes") as notes):
        check("Podman store status: the graphroot submount overrides its nosuid backing mount",
              mod._podman_pause_pid() == os.getpid() and not mod._podman_store_has_nosuid(base))
        pause_mi.write_text(backing)
        check("Podman store status: the stale pause namespace still reports nosuid", mod._podman_store_has_nosuid(base))
        pause.unlink()
        pause.symlink_to(pause_mi)
        symlink_refused = mod._podman_pause_pid() is None
        pause.unlink()
        os.mkfifo(pause)
        check("Podman pause PID: symlinks and FIFOs are refused", symlink_refused and mod._podman_pause_pid() is None)
        pause.unlink()
        pause.write_text(f"{os.getpid()}\n")
        deny_pause_read = True
        err = ""
        try:
            mod._podman_store_has_nosuid(base)
        except mod.storage_mod.StorageError as exc:
            if isinstance(exc.__cause__, PermissionError) and exc.__cause__.errno == errno.EACCES:
                err = str(exc)
        check("Podman store status: unreadable mountinfo for a live pause PID is reported as an error",
              "cannot read mountinfo" in err, err)
        deny_pause_read = False

        host_mi.write_text(backing)
        changed = mod._ensure_podman_store_mount()
        check("Podman store mount: idle setup publishes the submount and refreshes under the exclusive lock",
              changed and ensure.call_count == 1 and lock_states == [True] and not mod._podman_store_has_nosuid(base))
        pause_mi.write_text(backing)
        pids.write_text("12345\n")
        changed = mod._ensure_podman_store_mount()
        check("Podman store mount: a busy guest prevents namespace refresh and reports the required stop",
              not changed and lock_states == [True] and mod._podman_store_has_nosuid(base)
              and any("stop any running compute envs" in str(call.args) for call in notes.call_args_list))
        pids.write_text("")
        with mod._migration_guard(), mod._store_lock():
            changed = mod._ensure_podman_store_mount()
        check("Podman store mount: a stale namespace refreshes after guests stop without upgrading the shared lock",
              not changed and lock_states == [True, False] and not mod._podman_store_has_nosuid(base))
        pause_mi.write_text(backing)
        notes.reset_mock()
        with (mod._migration_guard(), mod._store_lock(),
              patch.object(mod, "_podman", side_effect=mod.ComputeError("fixture refresh failed"))):
            changed = mod._ensure_podman_store_mount()
        check("Podman store mount: shared-lock refresh failure is reported without failing startup",
              not changed and mod._podman_store_has_nosuid(base)
              and any("fixture refresh failed" in str(call.args) for call in notes.call_args_list))
        ensure.reset_mock()
        with patch.object(mod, "_is_real_host_root", return_value=False), mod._migration_guard(), mod._store_lock():
            pids.write_text("12345\n")
            notes.reset_mock()
            changed = mod._ensure_podman_store_mount()
            check("Podman store mount: the operator does not refresh while an env is running",
                  not changed and lock_states == [True, False] and mod._podman_store_has_nosuid(base)
                  and any("stop any running compute envs" in str(call.args) for call in notes.call_args_list))
            pids.write_text("")
            changed = mod._ensure_podman_store_mount()
        check("Podman store mount: the idle operator refreshes the stale namespace without changing host mounts",
              not changed and lock_states == [True, False, False] and not mod._podman_store_has_nosuid(base)
              and host_mi.read_text() == suid and not ensure.called)


def t_operator_subid_allocation(mod, fixture):
    """Read private shadow-format tables; usermod is observed, never executed."""
    fixture.mkdir()
    subuid, subgid, login_defs = (fixture / name for name in ("subuid", "subgid", "login.defs"))
    login_defs.write_text("SUB_UID_MIN 100000\nSUB_UID_MAX 600100000\nSUB_UID_COUNT 65536\n"
                          "SUB_GID_MIN 100000\nSUB_GID_MAX 600100000\nSUB_GID_COUNT 65536\n")
    user = mod.pwd.getpwuid(OPERATOR_UID).pw_name

    def private_path(path, *parts):
        return {"/etc/subuid": subuid, "/etc/subgid": subgid, "/etc/login.defs": login_defs}.get(
            str(path), Path(path, *parts))

    cg = fixture / "cgroups"
    pids = cg / "env-fixture/podman/libpod-instance/cgroup.procs"
    pids.parent.mkdir(parents=True)
    run_dir = fixture / "run"
    (run_dir / "envs/podman/storage").mkdir(parents=True)
    base = fixture / "store"
    (base / "podman/vfs").mkdir(parents=True)
    short = f"{user}:500000:65536\n"
    for case, uid_lines, gid_lines, live, new, refresh, error in (
        ("provisions 262144 IDs in each table", "other:100000:300000\n", "other:100000:300000\n", False,
         "400000-662143", False, ""),
        ("appends adjacent IDs without --del-subuids and refreshes an existing idle Podman namespace",
         short, short, False, "565536-762143", True, ""),
        ("does not extend while a container cgroup is populated", short, short, True, None, False, ""),
        ("appends the next free block without moving a blocked first range",
         short, short + "other:565536:65536\n", False, "631072-827679", True, ""),
        ("skips extension when SUB_UID_MAX leaves no free block",
         short, short + "other:565536:600000000\n", False, None, False, ""),
        ("leaves sufficiently large ranges alone", f"{user}:500000:262144\n", f"{user}:500000:262144\n",
         False, None, False, ""),
        ("treats multiple entries totaling 262144 IDs as already sufficient",
         f"{user}:500000:65536\n{user}:565536:196608\n", f"{user}:500000:65536\n{user}:565536:196608\n",
         False, None, False, ""),
        ("refuses a first range below the minimum despite a later range", short,
         f"{user}:500000:65535\n{user}:900000:262144\n", False, None, False, "/etc/subgid"),
    ):
        subuid.write_text(uid_lines)
        subgid.write_text(gid_lines)
        pids.write_text("12345\n" if live else "")
        err = ""
        with (patch.dict(os.environ, LOCACHY_COMPUTE_CGROUP=str(cg), LOCACHY_COMPUTE_RUN=str(run_dir),
                         LOCACHY_COMPUTE_BASE=str(base)), patch.object(mod, "Path", side_effect=private_path),
              patch.object(mod.locachy_sys, "Path", side_effect=private_path),
              patch.object(mod, "_operator", return_value=(OPERATOR_UID, os.getgid())),
              patch.object(mod, "_podman", return_value="") as podman,
              patch.object(mod.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, "", "")) as run):
            try:
                mod._ensure_operator_subids()
            except mod.ComputeError as exc:
                err = str(exc)
        edits = [tuple(call.args[0]) for call in run.call_args_list]
        expected = {f"--add-sub{kind}s": new for kind in ("uid", "gid")} if new else {}
        got = {argv[i]: argv[i + 1] for argv in edits for i in range(1, len(argv) - 1, 2)}
        check(f"operator subids: {case}",
              (error in err if error else not err) and got == expected and len(edits) == bool(expected)
              and all(Path(argv[0]).name == "usermod" and argv[-1] == user for argv in edits)
              and not any(arg.startswith("--del-sub") for argv in edits for arg in argv)
              and [call.args for call in podman.call_args_list] == ([("system", "migrate")] if refresh else [])
              and subuid.read_text() == uid_lines and subgid.read_text() == gid_lines, err or repr(edits))


def t_empty_storage_migration(mod, fixture):
    fixture.mkdir()
    rc, src, dst = (fixture / name for name in ("rc.conf", "src", "dst"))
    rc.write_text('compute_storage=""\n')
    (src / "data").mkdir(parents=True)
    mountinfo = fixture / "mountinfo"
    plain = "1 0 0:1 / / rw - tmpfs tmpfs rw\n"
    with patch.dict(os.environ, LOCACHY_COMPUTE_RC=str(rc), LOCACHY_COMPUTE_RUN=str(fixture / "run"),
                    LOCACHY_STORAGE_MOUNTINFO=str(mountinfo)):
        for fs, super_opts, reason in (("vfat", "rw", "non-POSIX filesystem 'vfat'"),
                                       ("btrfs", "rw,nosuid", "nosuid at superblock level")):
            mountinfo.write_text(plain + f"2 1 0:2 / {fixture} rw,nosuid,nodev - {fs} /dev/fixture {super_opts}\n")
            err = ""
            try:
                mod.migrate_storage("new-volume", src_override=src, dst_override=dst)
            except mod.ComputeError as exc:
                err = str(exc)
            check(f"migration: refuses {reason} before copying or changing rc.conf",
                  reason in err and not dst.exists() and rc.read_text() == 'compute_storage=""\n', err)
        noop = mod.migrate_storage("none", src_override=src, dst_override=src)
        check("migration: same configured store is unchanged", not noop["changed"] and not noop["rollback_kept"]
              and list(src.iterdir()) == [src / "data"] and rc.read_text() == 'compute_storage=""\n')
        mountinfo.write_text(plain + f"2 1 0:2 / {fixture} rw,nosuid,nodev - ext4 /dev/fixture rw\n")
        err, moved = "", {}
        try:
            moved = mod.migrate_storage("new-volume", src_override=src, dst_override=dst)
        except mod.ComputeError as exc:
            err = str(exc)
        check("migration: empty source switches to an ext4 store with per-mount nosuid without a rollback copy",
              not err and moved.get("changed") and not moved.get("rollback_kept") and dst.is_dir()
              and mod.config_mod.read_rc(rc).get("compute_storage") == "new-volume", err)


def t_storage_migration(mod, fixture, archive):
    """Exercise real store copies and rc commits with one stopped Podman container."""
    source = fixture / "source" / "locachy-compute"
    target = fixture / "target"
    rc = fixture / "rc.conf"
    external = fixture / "external"
    managed = source / "data" / "managed"
    external.mkdir(parents=True)
    managed.mkdir(parents=True)
    (source / "podman").mkdir()
    (source / "podman" / "opaque-graphroot").write_text("Not a supported migration format\n")
    payload = managed / "payload"
    payload.write_bytes(b"migration preserves this data\n")
    payload.chmod(0o640)
    os.link(payload, managed / "hardlink")
    (managed / "symlink").symlink_to("payload")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stale_sock:
        stale_sock.bind(str(managed / "stale.sock"))
    sparse = managed / "sparse"
    with sparse.open("wb") as fd:
        fd.seek(4 * 1024 * 1024)
        fd.write(b"end\n")
    try:
        os.setxattr(payload, "user.locachy_fixture", b"store metadata")
        have_xattrs = True
    except OSError as exc:
        have_xattrs = False
        skip("migration store: xattr preservation", str(exc))
    rc.write_text('compute_storage="old-volume"\ncompute_gpu="0"\n')
    name = "kept-env"
    old_id, new_id = "a" * 64, "b" * 64
    old_root, new_root = fixture / old_id, fixture / new_id
    old_root.mkdir()
    new_root.mkdir()
    (old_root / "writable-marker").write_text("Installed in the guest, not in the base image\n")
    real_tar_worker_argv = migration_mount_argv(fixture)
    mountinfo = fixture / "mountinfo"
    src_graph, dst_graph = source / "podman", target / "podman"
    mounts = (f"1 0 0:1 / / rw - tmpfs tmpfs rw\n2 1 0:2 / {fixture} rw,nosuid,nodev - ext4 /dev/fixture rw\n"
              f"3 2 0:3 / {source.parent} rw,nosuid,nodev - btrfs /dev/source rw\n")
    src_mount = f"4 3 0:3 /podman {src_graph} rw,nodev - btrfs /dev/source rw\n"
    dst_mount = f"5 2 0:2 /podman {dst_graph} rw,nodev - ext4 /dev/fixture rw\n"
    mountinfo.write_text(mounts + src_mount)
    fixture_env = {**os.environ, "LOCACHY_COMPUTE_RC": str(rc), "LOCACHY_COMPUTE_RUN": str(RUN / "migrate"),
                   "LOCACHY_COMPUTE_CGROUP": str(fixture / "cgroups"), "LOCACHY_COMPUTE_USERNS": "root",
                   "LOCACHY_STORAGE_MOUNTINFO": str(mountinfo)}
    fixture_env.pop("LOCACHY_COMPUTE_BASE", None)
    with (patch.dict(os.environ, fixture_env, clear=True), patch.object(mod, "_ROOT_STORE", target),
          patch.object(mod.storage_mod, "resolve_compute_volume", return_value=({"name": "old-volume"}, source.parent))):
        image = image_metadata(mod, "fixture", archive)
        # The mock graphroot exists for migration only. Do not let the create path consult a real Podman.
        with patch.object(mod, "_podman", return_value=None):
            mod.env_create(name, "fixture", net="none", mounts=[f"{managed}:/data:rw", f"{external}:/external:ro"])
        saved = (source / "envs" / name / "env.json").read_bytes()
        jobs = source / "jobs"
        jobs.mkdir(exist_ok=True)
        log = jobs / "kept-job.log"
        log.write_text("saved job output\n")
        rec = jobs / "kept-job.json"
        saved_job = json.dumps({"job_id": "kept-job", "state": "succeeded", "log": str(log)})
        rec.write_text(saved_job)
        launch, _, *_ = mod._prepare_instance(name, mod.LaunchOverrides())
        launch["cgroup_parent"] = mod._instance_parent(name)
        launch.pop("net_prefix")
        vm_name, vm_meta = "kept-vm", None
        if qemu_img := shutil.which("qemu-img"):
            disk = managed / "vm-base.qcow2"
            chain_root = managed / "vm-root.qcow2"
            subprocess.run([qemu_img, "create", "-f", "qcow2", str(chain_root), "8M"], check=True, capture_output=True)
            subprocess.run([qemu_img, "create", "-f", "qcow2", "-F", "qcow2", "-b", str(chain_root), str(disk)],
                           check=True, capture_output=True)
            vm_meta = mod.vm_create(vm_name, str(disk), net="none", shares=[f"{managed}:managed:ro"])
        else:
            skip("migration: active VM refusal and VM backing-file rewrite", "qemu-img is not installed")
        podman_name = mod._podman_name(name)
        image_id = image["podman_image"]
        state = {"Status": "exited", "Running": False, "Paused": False, "Pid": 0, "ExitCode": 0,
                 "StartedAt": "2026-01-01T00:00:00Z"}
        old_container = {"Id": old_id, "Name": podman_name, "Image": image_id, "HostConfig": {},
                         "Config": {"Labels": {mod._PODMAN_LABEL: name,
                                               f"{mod._PODMAN_LABEL}.config": json.dumps(launch)}}, "State": state}
        phases, edits = [], []
        new_container = None
        fail_check = False
        rc_conflict = False

        def podman(*args, **kwargs):
            nonlocal new_container
            phases.append((args, kwargs))
            graph = Path(kwargs.get("podman_root") or (mod.compute_base() / "podman"))
            is_source = graph == source / "podman"
            container = old_container if is_source else new_container
            if args[:2] == ("unshare", "--"):
                return run_unshare(args, kwargs)
            if args[:2] in (("container", "exists"), ("image", "exists")):
                return "" if args[0] == "image" or container is not None else None
            if args[:2] == ("container", "inspect") or args[0] == "inspect":
                return json.dumps([container])
            if args[0] == "ps":
                if not container:
                    return "[]"
                return json.dumps([{"Id": container["Id"], "Names": [podman_name], "State": state["Status"],
                                    "Labels": container["Config"]["Labels"]}])
            if args[:2] in (("pod", "ps"), ("volume", "ls")):
                return "[]"
            if args[:2] == ("image", "list"):
                return json.dumps([{"Id": f"sha256:{image_id}"}])
            if args[:2] == ("image", "save"):
                if not is_source or args[-1] != image_id:
                    raise AssertionError(f"not saving the source image: {args!r}")
                kwargs["stdout"].write(b"saved verified preexisting image\n")
                return ""
            if args[:2] == ("image", "load"):
                raw = kwargs["stdin"].read()
                if is_source or raw != b"saved verified preexisting image\n":
                    raise AssertionError(f"not loading the saved image into the target: {args!r}")
                return f"Loaded image: sha256:{image_id}"
            if args[:2] == ("container", "create") or args[0] == "create":
                if is_source:
                    raise AssertionError("migration created a container in the active store")
                shutil.rmtree(new_root)
                new_root.mkdir()
                (new_root / "removed-in-guest").touch()
                labels = dict(args[i + 1].split("=", 1) for i, arg in enumerate(args) if arg == "--label")
                new_container = {**old_container, "Id": new_id, "Config": {"Labels": labels},
                                 "State": {**state, "Status": "created"}}
                return new_id
            if args[:2] == ("system", "check"):
                if is_source:
                    raise AssertionError("checked the source graphroot instead of the destination")
                if mod.storage_mod.path_has_nosuid(dst_graph):
                    raise AssertionError("Podman verification ran before enabling guest set-ID")
                if fail_check:
                    raise mod.ComputeError("fixture system check failed")
                return ""
            if args[:2] == ("container", "stop") and is_source:
                state.update(Running=False, Status="exited", Pid=0)
                return old_id
            raise AssertionError(f"unexpected migration Podman command: {args!r} {kwargs!r}")

        def run_unshare(args, kwargs):
            command = list(args[2:])
            if command[2] != "_storage-root" or command[6:] != ["/usr/bin/podman"]:
                raise AssertionError(f"malformed Podman unshare request: {args!r}")
            action, cid, path = command[3:6]
            expected = (old_id, source / "podman") if action == "export" else (new_id, target / "podman")
            if (cid, kwargs["podman_root"]) != expected:
                raise AssertionError(f"wrong graphroot or container for {action}: {args!r} {kwargs!r}")
            mod._migration_root_worker(action, cid, Path(kwargs["cwd"]) / path, real_tar_worker_argv)
            return ""

        real_update = mod.config_mod.update
        mount_steps, result = [], {}

        def rc_update(path, values, **kwargs):
            if "compute_storage" not in values:
                return real_update(path, values, **kwargs)
            edits.append((mod.config_mod.read_rc(rc).get("compute_storage"), values["compute_storage"]))
            if not any(args[:2] == ("system", "check") for args, _ in phases):
                raise AssertionError("rc.conf changed before Podman system check")
            if rc_conflict:
                real_update(rc, {"compute_gpu": "1"})
            return real_update(path, values, **kwargs)

        def mount_graph(root, *, owner_uid):
            if root != dst_graph or mode_owner(root) != (0o700, owner_uid):
                raise AssertionError(f"migration did not prepare the destination graphroot: {root}")
            mount_steps.append(("mount", root))
            mountinfo.write_text(mounts + src_mount + dst_mount)
            return True

        def unmount_graph(root):
            mount_steps.append(("unmount", root))
            if root == dst_graph:
                if not root.is_dir() or mod.config_mod.read_rc(rc).get("compute_storage") != "old-volume":
                    raise AssertionError("failed destination mount was not removed before rollback")
                mountinfo.write_text(mounts + src_mount)
            elif root == src_graph:
                if mod.config_mod.read_rc(rc).get("compute_storage") != "":
                    raise AssertionError("source mount was removed before switching rc.conf")
                mountinfo.write_text(mounts + dst_mount)
            else:
                raise AssertionError(f"unexpected migration unmount: {root}")
            return True

        def migrate(*, stop_envs=False):
            nonlocal result
            try:
                result = mod.migrate_storage("none", stop_envs=stop_envs)
            except (mod.ComputeError, OSError, mod.storage_mod.StorageError) as exc:
                return str(exc)
            return ""

        # Run the live migration control flow on fixture files without entering a namespace or editing host state.
        with (patch.dict(os.environ, LOCACHY_COMPUTE_USERNS="operator"),
              patch.object(mod, "_podman", side_effect=podman),
              patch.object(mod, "_podman_argv", return_value=["/usr/bin/podman"]) as argv_builder,
              patch.object(mod, "_is_real_host_root", return_value=True),
              patch.object(mod, "_operator", return_value=(os.getuid(), os.getgid())),
              patch.object(mod, "_operator_argv", return_value=[]), patch.object(mod, "_ensure_operator_subids"),
              patch.object(mod.config_mod, "update", side_effect=rc_update),
              patch.object(mod.storage_mod, "volumes_file_path", return_value=fixture / "volumes.json"),
              patch.object(mod.storage_mod, "ensure_podman_suid_mount", side_effect=mount_graph),
              patch.object(mod.storage_mod, "unmount_podman_suid_mount", side_effect=unmount_graph)):
            with mod._migration_guard():
                err = migrate()
            check("migration: an in-progress store operation blocks the exclusive move before Podman or rc changes",
                  bool(err) and not edits and not phases and not target.exists(), err)
            target.mkdir()
            blocker = target / "preexisting"
            blocker.write_text("must not be overwritten\n")
            err = migrate()
            check("migration: nonempty destination is refused before rewriting rc or touching its existing files",
                  "empty" in err.lower() and not edits and blocker.read_text() == "must not be overwritten\n", err)
            blocker.unlink()
            with subprocess.Popen(["sleep", "60"]) as supervisor:
                try:
                    fd = os.pidfd_open(supervisor.pid)
                    try:
                        st = os.fstat(fd)
                        owner = {"pid": supervisor.pid, "identity": [*mod._job_pid_identity(supervisor.pid), st.st_dev, st.st_ino]}
                        rec.write_text(json.dumps({**json.loads(saved_job), "state": "running", "supervisor": owner}))
                    finally:
                        os.close(fd)
                    err = migrate(stop_envs=True)
                    check("migration: live job supervisor prevents migration before Podman is opened",
                          "running jobs: kept-job" in err and not edits and not phases, err)
                finally:
                    supervisor.terminate()
                    rec.write_text(saved_job)
            if vm_meta:
                pid_record = mod._vm_run_dir(vm_name) / "qemu.pid"
                pid_record.parent.mkdir()
                # Test the pidfd path against a harmless child rather than a mocked PID or a real VM.
                with subprocess.Popen(["sleep", "60"]) as helper:
                    try:
                        pid_record.write_text(mod._process_record(helper.pid))
                        phases.clear()
                        err = migrate(stop_envs=True)
                        still_running = helper.poll() is None
                    finally:
                        helper.terminate()
                        pid_record.unlink(missing_ok=True)
                check("migration: --stop-envs never stops an active VM", "running" in err.lower()
                      and vm_name in err and not edits and still_running
                      and not any(args[:2] == ("container", "stop") for args, _ in phases), err)
            state.update(Running=True, Status="running", Pid=12345)
            phases.clear()
            err = migrate()
            check("migration: a running container is refused without consent to stop it",
                  "running" in err.lower() and name in err and not edits
                  and not any(args[:2] == ("container", "stop") for args, _ in phases), err)
            phases.clear()
            fail_check = True
            err = migrate(stop_envs=True)
            check("migration: --stop-envs stops the source; failed destination check keeps rc and source unchanged",
                  "fixture system check failed" in err and not edits and state["Running"] is False
                  and any(args[:2] == ("container", "stop") for args, _ in phases)
                  and (source / "envs" / name / "env.json").read_bytes() == saved
                  and mod.config_mod.read_rc(rc).get("compute_storage") == "old-volume"
                  and target.is_dir() and not list(target.iterdir())
                  and len(list(target.parent.glob(f"{target.name}.failed-*"))) == 1
                  and mount_steps == [("mount", dst_graph), ("unmount", dst_graph)], err)
            new_container = None
            phases.clear()
            fail_check = False
            rc_conflict = True
            err = migrate()
            check("migration: an rc.conf conflict keeps the concurrent edit and leaves the source selected",
                  bool(err) and edits == [("old-volume", "")]
                  and rc.read_text() == 'compute_storage="old-volume"\ncompute_gpu="1"\n'
                  and (source / "envs" / name / "env.json").read_bytes() == saved, err)
            mod.config_mod.update(rc, {"compute_gpu": "0"})
            new_container = None
            phases.clear()
            edits.clear()
            mount_steps.clear()
            rc_conflict = False
            argv_builder.reset_mock()
            err = migrate()

        record = target / "envs" / name / "env.json"
        copied = target / "data" / "managed" / "payload"
        copy_sparse = copied.parent / sparse.name
        moved = json.loads(record.read_text()) if record.is_file() else {}
        check("migration: rewrites only managed bind paths and atomically selects the verified destination",
              not err and edits == [("old-volume", "")] and mod.compute_base() == target
              and rc.read_text() == 'compute_storage=""\ncompute_gpu="0"\n'
              and [mount["host"] for mount in moved.get("mounts", [])] == [str(copied.parent), str(external)]
              and (source / "envs" / name / "env.json").read_bytes() == saved, err or repr(edits))
        moved_job = target / "jobs" / rec.name
        check("migration: reports the effective destination mount and removes the source submount after switching",
              not err and result.get("nosuid") is False and mount_steps == [("mount", dst_graph), ("unmount", src_graph)]
              and mod.storage_mod.path_has_nosuid(src_graph) and not mod.storage_mod.path_has_nosuid(dst_graph), err)
        check("migration: rewrites managed job log paths without changing the source record",
              moved_job.is_file() and json.loads(moved_job.read_text()).get("log") == str(moved_job.with_suffix(".log"))
              and moved_job.with_suffix(".log").read_bytes() == log.read_bytes() and rec.read_text() == saved_job)
        if vm_meta:
            migrated_vm = target / "vms" / vm_name / "vm.json"
            vm = json.loads(migrated_vm.read_text()) if migrated_vm.is_file() else {}
            new_disk = str(copied.parent / "vm-base.qcow2")
            new_overlay = str(migrated_vm.parent / mod.VM_OVERLAY)
            original_info = subprocess.run([qemu_img, "info", "--output=json", vm_meta["overlay_disk"]],
                                           capture_output=True, text=True, timeout=15)
            target_info = subprocess.run([qemu_img, "info", "--output=json", new_overlay],
                                         capture_output=True, text=True, timeout=15)
            base_info = subprocess.run([qemu_img, "info", "--output=json", new_disk],
                                       capture_output=True, text=True, timeout=15)
            check("migration: every backing link of a VM disk chain that named the old store names the new one",
                  not err and json_of(base_info).get("full-backing-filename") == str(copied.parent / "vm-root.qcow2"),
                  err or base_info.stderr)
            check("migration: VM overlay, backing-file header and managed share point into the destination only",
                  not err and vm.get("overlay_disk") == new_overlay and vm.get("base_disk") == new_disk
                  and [share["host"] for share in vm.get("shares", [])] == [str(copied.parent)]
                  and json_of(target_info).get("full-backing-filename") == new_disk
                  and json_of(original_info).get("full-backing-filename") == vm_meta["base_disk"],
                  err or original_info.stderr + target_info.stderr)
        check("migration: keeps numeric owners, modes, sparse allocation, links and contents in managed data",
              not err and copied.is_file() and copied.read_bytes() == payload.read_bytes()
              and stat.S_IMODE(copied.stat().st_mode) == 0o640
              and (copied.stat().st_uid, copied.stat().st_gid) == (payload.stat().st_uid, payload.stat().st_gid)
              and (copied.parent / "hardlink").is_file() and os.path.samefile(copied, copied.parent / "hardlink")
              and (copied.parent / "symlink").is_symlink() and os.readlink(copied.parent / "symlink") == "payload"
              and copy_sparse.is_file() and copy_sparse.read_bytes() == sparse.read_bytes()
              and (sparse.stat().st_blocks * 512 >= sparse.stat().st_size or
                   copy_sparse.stat().st_blocks * 512 < copy_sparse.stat().st_size), err)
        if have_xattrs:
            check("migration store: xattr preservation", not err and copied.is_file() and
                  "user.locachy_fixture" in os.listxattr(copied) and
                  os.getxattr(copied, "user.locachy_fixture") == b"store metadata", err)
        check("migration: recreates a stopped container and verifies its writable root without copying the Podman graphroot",
              not err and new_container is not None and new_container["State"]["Running"] is False
              and (new_root / "writable-marker").is_file()
              and (new_root / "writable-marker").read_bytes() == (old_root / "writable-marker").read_bytes()
              and not (new_root / "removed-in-guest").exists()
              and not (target / "podman" / "opaque-graphroot").exists()
              and (source / "podman" / "opaque-graphroot").is_file()
              and [call.kwargs.get("podman_root") for call in argv_builder.call_args_list] ==
              [source / "podman", target / "podman"]
              and all(call.kwargs.get("operator_child") is True for call in argv_builder.call_args_list)
              and any(args[:2] == ("system", "check") for args, _ in phases)
              and not any(args[:2] == ("container", "start") for args, _ in phases), err)


def t_migration_mount_change(mod, fixture):
    src, dst = fixture / "source" / "locachy-compute", fixture / "target" / "locachy-compute"
    src.mkdir(parents=True)
    dst.parent.mkdir()
    rc, mountinfo = fixture / "rc.conf", fixture / "mountinfo"
    original = 'compute_storage="old-volume"\n'
    base_mounts = (f"1 0 0:1 / / rw - tmpfs tmpfs rw\n"
                   f"2 1 0:2 / {src.parent} rw - ext4 /dev/source rw\n")

    def set_dst_mount(mount_id):
        mountinfo.write_text(base_mounts + f"{mount_id} 1 0:3 / {dst.parent} rw - ext4 /dev/target rw\n")

    fixture_env = {**os.environ, "LOCACHY_COMPUTE_RC": str(rc), "LOCACHY_COMPUTE_RUN": str(RUN / "remount"),
                   "LOCACHY_COMPUTE_USERNS": "root", "LOCACHY_STORAGE_MOUNTINFO": str(mountinfo)}
    fixture_env.pop("LOCACHY_COMPUTE_BASE", None)
    for point, reason in (("stage", "mount changed during staging"),
                          ("switch", "destination mount changed before switching configuration")):
        rc.write_text(original)
        set_dst_mount(3)
        err = ""
        with (patch.dict(os.environ, fixture_env, clear=True), patch.object(mod, "_is_real_host_root", return_value=True),
              patch.object(mod.storage_mod, "resolve_compute_volume", side_effect=lambda name, **kw:
                           ({"name": name}, {"old-volume": src.parent, "new-volume": dst.parent}[name])),
              patch.object(mod.storage_mod, "volumes_file_path", return_value=fixture / "volumes.json"),
              patch.object(mod.config_mod, "update") as update):
            if point == "stage":
                real_records = mod._migration_records

                def remount_after_preflight(*args, **kwargs):
                    recs = real_records(*args, **kwargs)
                    set_dst_mount(4)
                    return recs

                seam = patch.object(mod, "_migration_records", side_effect=remount_after_preflight)
            else:
                real_lock = mod.storage_mod._lock_volumes

                def remount_before_switch(*args, **kwargs):
                    fd = real_lock(*args, **kwargs)
                    set_dst_mount(4)
                    return fd

                seam = patch.object(mod.storage_mod, "_lock_volumes", side_effect=remount_before_switch)
            with seam:
                try:
                    mod.migrate_storage("new-volume")
                except mod.ComputeError as exc:
                    err = str(exc)
        check(f"migration: destination mount ID change before {point} is refused without switching rc.conf",
              reason in err and not update.called and rc.read_text() == original and src.is_dir()
              and dst.exists() == (point == "switch"), err)


def t_recreate_instance_in_place(mod, fixture, archive):
    """Start a stopped old-policy instance; only the Podman engine and cgroups are faked."""
    base, cg = fixture / "store", fixture / "cgroups"
    graph = base / "podman"
    name, old_id, new_id = "existing-env", "a" * 64, "b" * 64
    target = mod._podman_name(name)
    tmp, backup = f"{target}-recreate-tmp", f"{target}-recreate-backup"
    graph.mkdir(parents=True)
    old_root, new_root = fixture / old_id, fixture / new_id
    old_root.mkdir()
    old_root.chmod(0o750)
    payload = old_root / "payload"
    payload.write_bytes(b"kept guest data\n")
    payload.chmod(0o6750)
    os.link(payload, old_root / "hardlink")
    (old_root / "symlink").symlink_to("payload")
    try:
        os.setxattr(payload, "user.locachy_fixture", b"guest metadata")
        os.setxattr(old_root, "user.locachy_fixture", b"root metadata")
        have_xattrs = True
    except OSError as exc:
        have_xattrs = False
        skip("in-place recreation: xattrs", str(exc))
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stale_sock:
        # A relative bind path keeps Linux's socket path limit independent of OUT.
        previous = Path.cwd()
        os.chdir(old_root)
        try:
            stale_sock.bind("stale.sock")
        finally:
            os.chdir(previous)
    mountinfo, mountlog = fixture / "mountinfo", fixture / "mount.log"
    plain = "1 0 0:1 / / rw - tmpfs tmpfs rw\n"
    mountinfo.write_text(plain)
    mount_argv = migration_mount_argv(fixture)
    with patch.dict(os.environ, LOCACHY_COMPUTE_BASE=str(base), LOCACHY_COMPUTE_CGROUP=str(cg),
                    LOCACHY_COMPUTE_RUN=str(RUN / "recreate"), LOCACHY_COMPUTE_USERNS="root",
                    LOCACHY_STORAGE_MOUNTINFO=str(mountinfo)):
        image_metadata(mod, "fixture", archive)
        with patch.object(mod, "_podman", return_value=None):
            mod.env_create(name, "fixture", net="none")
        launch, args, *_ = mod._prepare_instance(name, mod.LaunchOverrides())
        security_opts = launch.pop("security_opts")
        cap_adds = launch.pop("cap_adds")
        launch.pop("net_prefix")
        launch["cgroup_parent"] = mod._instance_parent(name)
        check("runtime security policy is recorded outside the env settings fingerprint",
              security_opts == list(mod._INSTANCE_SECURITY_OPTS) and cap_adds == list(mod._INSTANCE_CAP_ADDS)
              and not any(arg.startswith(("--security-opt=", "--cap-add=")) for arg in args)
              and launch["fingerprint"] == _hashlib.sha256(json.dumps(args, sort_keys=True).encode()).hexdigest())
        cfg_label = f"{mod._PODMAN_LABEL}.config"
        full_policy = {"security_opts": security_opts, "cap_adds": cap_adds}

        for case, reason in (("success", ""), ("missing cap_adds", ""), ("sync failure", "nested mount"),
                             ("rename failure", "fixture second rename failed"),
                             ("fingerprint mismatch", "startup configuration differs"),
                             ("interrupted before swap", ""), ("interrupted after swap", ""),
                             ("matching CreateCommand", ""), ("foreign tmp", "is already in use")):
            interrupted = case.startswith("interrupted")
            old_cfg = {**launch, "fingerprint": "old-settings"} if case == "fingerprint mismatch" else (
                {**launch, "security_opts": security_opts} if case == "missing cap_adds" else launch)
            state = {"Status": "exited", "Running": False, "Paused": False, "Pid": 0, "ExitCode": 0,
                     "StartedAt": "2026-01-01T00:00:00Z"}
            labels = {mod._PODMAN_LABEL: name, cfg_label: json.dumps(old_cfg)}
            cfg = {"Labels": labels}
            if case in ("matching CreateCommand", "interrupted before swap"):
                cfg["CreateCommand"] = ["podman", "create", "--name", target,
                                        *(f"--security-opt={opt}" for opt in security_opts),
                                        *(f"--cap-add={cap}" for cap in cap_adds), launch["podman_image"]]
            elif case == "missing cap_adds":
                cfg["CreateCommand"] = ["podman", "create", "--name", target,
                                        *(f"--security-opt={opt}" for opt in security_opts), launch["podman_image"]]
            items = {old_id: {"Name": backup if interrupted else target, "Id": old_id, "Image": launch["podman_image"],
                              "HostConfig": {}, "State": dict(state), "Config": cfg}}
            if interrupted:
                swapped = case == "interrupted after swap"
                new_cfg = {**launch, **full_policy}
                items[new_id] = {**items[old_id], "Name": target if swapped else tmp, "Id": new_id,
                                 "State": dict(state), "Config": {"Labels": {**labels, cfg_label: json.dumps(new_cfg)}}}
                new_root.mkdir()
                (new_root / "payload").write_bytes(payload.read_bytes())
                # A killed launcher leaves this reservation as well as the incomplete swap.
                mod._instances_dir_ready()
                reservation = {k: launch[k] for k in ("env", "rw_mounts", "raw_rw_mounts")}
                mod._atomic_write_json(mod._mount_reservation(name), {**reservation, "preparing": True}, 0o644)
            elif case == "foreign tmp":
                items[new_id] = {**items[old_id], "Name": tmp, "Id": new_id,
                                 "Config": {"Labels": {mod._PODMAN_LABEL: "another-env"}}}
            steps = []
            mountlog.write_text("")
            mountinfo.write_text(plain)
            if case == "sync failure":
                mountinfo.write_text(plain + f"2 1 0:2 / {new_root / 'nested'} rw - tmpfs tmpfs rw\n")

            def engine(*argv, **kw):
                if argv[:2] in (("container", "exists"), ("container", "inspect")):
                    item = next((item for item in items.values() if item["Name"] == argv[-1]), None)
                    return ("" if item else None) if argv[1] == "exists" else json.dumps([item])
                if argv[0] == "create":
                    new_name = argv[argv.index("--name") + 1]
                    new_labels = dict(argv[i + 1].split("=", 1) for i, arg in enumerate(argv) if arg == "--label")
                    if new_name != tmp or json.loads(new_labels[cfg_label]) != {**launch, **full_policy}:
                        raise AssertionError(f"invalid recreation arguments: {argv!r}")
                    new_root.mkdir()
                    (new_root / "nested").mkdir()
                    (new_root / "base-only").touch()
                    if have_xattrs:
                        os.setxattr(new_root, "user.stale", b"removed root attribute")
                    items[new_id] = {**items[old_id], "Name": new_name, "Id": new_id, "State": dict(state),
                                     "Config": {"Labels": new_labels}}
                    steps.append("create")
                    return new_id
                if argv[:2] == ("unshare", "--"):
                    action, src, dst = argv[5:8]
                    if (argv[4] != "_storage-root" or (action, src, dst) != ("sync", old_id, new_id)
                            or kw["cwd"] != graph or kw["podman_root"] != graph or argv[8:] != ("/usr/bin/podman",)):
                        raise AssertionError(f"invalid recreation unshare request: {argv!r} {kw!r}")
                    steps.append("sync")
                    mod._migration_root_worker(action, src, Path(dst), mount_argv)
                    return ""
                if argv[:2] == ("container", "rename"):
                    cid, new_name = argv[2:]
                    steps.append(("rename", cid, new_name))
                    if new_name not in (target, backup):
                        raise AssertionError(f"old container not renamed to backup: {argv!r}")
                    if cid == new_id and case == "rename failure":
                        raise mod.ComputeError("fixture second rename failed")
                    if any(item["Name"] == new_name for item in items.values()):
                        raise AssertionError(f"container name already in use: {new_name}")
                    items[cid]["Name"] = new_name
                    return ""
                if argv[:2] == ("container", "rm"):
                    cid = argv[-1]
                    steps.append(("rm", cid))
                    del items[cid]
                    if cid == new_id:
                        shutil.rmtree(new_root)
                    return ""
                if argv[:2] == ("container", "start"):
                    cid = argv[-1]
                    steps.append(("start", cid))
                    items[cid]["State"].update(Running=True, Status="running", Pid=12345,
                                               CgroupPath=launch["cgroup_parent"] + "/guest")
                    return cid
                raise AssertionError(f"unexpected recreation Podman call: {argv!r} {kw!r}")

            err, inst = "", {}
            with (patch.object(mod, "_podman", side_effect=engine),
                  patch.object(mod, "_podman_argv", return_value=["/usr/bin/podman"]),
                  patch.object(mod, "_cgroup_direct", return_value=False), patch.object(mod, "_control_request")):
                try:
                    inst = mod.env_start(name)
                except (mod.ComputeError, OSError) as exc:
                    err = str(exc)
            swap = ["create", "sync", ("rename", old_id, backup), ("rename", new_id, target)]
            if interrupted or case == "matching CreateCommand":
                expected, cid = {
                    "interrupted before swap": ([("rename", old_id, target), ("rm", new_id)], old_id),
                    "interrupted after swap": ([("rm", old_id)], new_id),
                    "matching CreateCommand": ([], old_id),
                }[case]
                check(f"in-place recreation: {case} starts the preserved container without creating another root",
                      not err and steps == [*expected, ("start", cid)] and inst.get("id") == cid
                      and set(items) == {cid} and items[cid]["Name"] == target
                      and (fixture / cid / "payload").read_bytes() == b"kept guest data\n"
                      and not mod._mount_reservation(name).exists() and not mountlog.read_text(), err or repr(steps))
                if new_root.exists():
                    shutil.rmtree(new_root)
                continue
            if case == "foreign tmp":
                check("in-place recreation: a different env's temporary name collision is never removed",
                      reason in err and not steps and set(items) == {old_id, new_id}
                      and not mod._mount_reservation(name).exists(), err or repr(steps))
                continue
            if case in ("success", "missing cap_adds"):
                check(f"in-place recreation ({case}) starts the new ID only after swapping names and removing the old container",
                      not err and steps == [*swap, ("rm", old_id), ("start", new_id)] and inst.get("id") == new_id
                      and set(items) == {new_id} and items[new_id]["Name"] == target, err or repr(steps))
                check(f"in-place recreation ({case}) preserves the verified writable root and removes stale base files",
                      not err and mod._migration_manifest(old_root) == mod._migration_manifest(new_root)
                      and not (new_root / "stale.sock").exists() and not (new_root / "base-only").exists(), err)
                shutil.rmtree(new_root, ignore_errors=True)
            else:
                expected = {"sync failure": ["create", "sync", ("rm", new_id)],
                            "rename failure": [*swap, ("rename", old_id, target), ("rm", new_id)],
                            "fingerprint mismatch": []}[case]
                check(f"in-place recreation: {case} leaves the old container under its original name",
                      reason in err and steps == expected and set(items) == {old_id}
                      and items[old_id]["Name"] == target and not new_root.exists()
                      and payload.read_bytes() == b"kept guest data\n" and not mod._mount_reservation(name).exists(),
                      err or repr(steps))
            check(f"in-place recreation: {case} leaves no temporary root mounts",
                  mountlog.read_text().splitlines() == ([] if case == "fingerprint mismatch" else
                  [f"mount {old_id}", f"mount {new_id}", f"unmount {new_id}", f"unmount {old_id}"]))


def t_store_paths(ra, op, compute, renv, root_cli):
    """Real root in the operator's store: images/ and envs/ belong to uid 1000, so
    each case plants there what an unprivileged process of the operator could (a
    symlink, a FIFO, a swapped name), and root must refuse it or never follow it."""
    envs, images, victim = ra / "base" / "envs", ra / "base" / "images", ra / "victim"
    os.environ.update({k: v for k, v in renv.items() if k.startswith("LOCACHY_")})
    cm = load_backend(compute)

    # A symlink planted as envs/NAME, pointing at a directory with a record and a marker.
    (victim / "rlink").mkdir(parents=True)
    (victim / "rlink" / "env.json").write_text('{"version": 1, "name": "rlink", "image": "rimg"}\n')
    (victim / "rlink" / "marker").write_text("keep\n")
    os.symlink(victim / "rlink", envs / "rlink")
    r = root_cli("env", "remove", "rlink")
    check("root: store paths: env remove refuses a symlink planted as envs/NAME with the reason; the directory it "
          "points at keeps its files and gets no lock",
          r.returncode != 0 and "symlink" in r.stderr and (victim / "rlink" / "marker").is_file()
          and not (victim / "rlink" / "env.lock").exists(), f"rc={r.returncode} out={r.stdout + r.stderr!r}")
    (envs / "rlink").unlink()

    # envs/ itself swapped for a symlink (its parent, the base, is the operator's too).
    (victim / "renvs" / "rgone").mkdir(parents=True)
    (victim / "renvs" / "rgone" / "env.json").write_text('{"version": 1, "name": "rgone", "image": "rimg"}\n')
    (victim / "renvs" / "rgone" / "marker").write_text("keep\n")
    envs.rename(ra / "base" / "envs.real")
    os.symlink(victim / "renvs", envs)
    err = ""
    try:
        cm.env_remove("rgone")
    except (cm.ComputeError, OSError) as exc:
        err = str(exc)
    finally:
        envs.unlink()
        (ra / "base" / "envs.real").rename(envs)
    check("root: store paths: with envs/ swapped for a symlink, env remove refuses it with the reason and deletes "
          "nothing through it (no lock made there)",
          "symlink" in err and (victim / "renvs" / "rgone" / "marker").is_file()
          and not (victim / "renvs" / "rgone" / "env.lock").exists(), err or "no error")

    # A FIFO planted as another env's env.json: env create with a writable mount reads
    # every record under the store lock, and must not wait on it (bounded at 20 s).
    (envs / "rfifo").mkdir()
    os.mkfifo(envs / "rfifo" / "env.json")
    dfifo = ra / "data-rfifo"
    dfifo.mkdir()
    os.chown(dfifo, op.pw_uid, op.pw_gid)
    t0 = time.monotonic()
    try:
        r = subprocess.run(["timeout", "-k", "5", "20", "python3", compute, "env", "create", "rfc", "--image", "rimg",
                            "--net", "none", "--mount", f"{dfifo}:/data:rw"],
                           env=renv, capture_output=True, text=True, timeout=60)
        out, rc = r.stdout + r.stderr, r.returncode
    except subprocess.TimeoutExpired:
        out, rc = "still running after 60 s", 124
    finally:
        shutil.rmtree(envs / "rfifo")
    check("root: store paths: a FIFO planted as another env's env.json does not hang env create (bounded at 20 s): "
          "it is refused, saying the record is not a regular file, and nothing is created",
          rc not in (0, 124, 137) and "not a regular file" in out and not os.path.lexists(envs / "rfc"),
          f"rc={rc} after {time.monotonic() - t0:.1f}s out={out!r}")

    # A symlink planted as an env's env.lock: never opened through.
    r_mk = root_cli("env", "create", "rlk", "--image", "rimg", "--net", "none")
    target = victim / "lock-target"
    target.write_text("keep\n")
    os.chmod(target, 0o644)
    lockp = envs / "rlk" / "env.lock"
    lockp.unlink(missing_ok=True)
    os.symlink(target, lockp)
    r = root_cli("env", "remove", "rlk")
    tst = target.stat()
    check("root: store paths: a symlink planted as an env's env.lock is refused with the reason; its target keeps "
          "its content, mode and owner, and the env stays",
          r_mk.returncode == 0 and r.returncode != 0 and "symlink lock file" in r.stderr
          and target.read_text() == "keep\n" and (tst.st_mode & 0o7777, tst.st_uid) == (0o644, 0)
          and (envs / "rlk").is_dir(), f"create={r_mk.stderr!r} rc={r.returncode} out={r.stdout + r.stderr!r}")
    lockp.unlink(missing_ok=True)
    r = root_cli("env", "remove", "rlk")
    check("root: store paths: env remove as real root removes a mapped env through the store's directory fds",
          r.returncode == 0 and not os.path.lexists(envs / "rlk"), f"rc={r.returncode} out={r.stdout + r.stderr!r}")

    # Fetch's staging directory in images/ swapped for a symlink mid-download (the
    # operator renames it away): the download is written and read through its fd.
    archive = ra / "rfetch-src.tar.gz"
    with tarfile.open(archive, "w:gz") as tf:
        info, payload = tarfile.TarInfo("etc/fetch-marker"), b"fetched\n"
        info.size, info.mode = len(payload), 0o644
        tf.addfile(info, BytesIO(payload))
    (victim / "stage").mkdir()
    moved = []

    def swap_download(url, dest, *, progress=False):
        stage = next(p for p in images.iterdir() if p.name.startswith(".fetch-rfetch-"))
        stage.rename(images / ".moved-stage")
        os.symlink(victim / "stage", stage)
        moved.append(stage)
        shutil.copyfile(archive, dest)

    meta, err = {}, ""
    try:
        meta = fixture_image(cm, lambda: cm.image_fetch(None, name="rfetch", url="https://example.invalid/rootfs.tar.gz",
                             sha256=_hashlib.sha256(archive.read_bytes()).hexdigest(), download_fn=swap_download))
    except (cm.ComputeError, OSError, StopIteration) as exc:
        err = f"{type(exc).__name__}: {exc}"
    check("root: store paths: fetch never follows its staging name: swapped for a symlink mid-download, nothing is "
          "written or removed through it, and the image comes from the download it holds by fd",
          bool(moved) and not any((victim / "stage").iterdir()) and moved[0].is_symlink()
          and meta.get("name") == "rfetch" and (images / "rfetch" / "image.json").is_file(),
          err or f"moved={moved} victim={sorted(p.name for p in (victim / 'stage').iterdir())} meta={meta!r}")
    for p in moved:
        p.unlink(missing_ok=True)
    shutil.rmtree(images / ".moved-stage", ignore_errors=True)
    r = root_cli("image", "remove", "rfetch")
    check("root: store paths: image remove as real root removes an unused image through the store's directory fds",
          r.returncode == 0 and not os.path.lexists(images / "rfetch"), f"rc={r.returncode} out={r.stdout + r.stderr!r}")


def t_vm_job_paths(ra, op, compute, renv, root_cli):
    """Real root in the operator's vms/ and jobs/ (both the operator's, as images/ and
    envs/ are): what an unprivileged process of the operator could plant there (a
    vm.json naming a root file, a symlink as vms/NAME or as a VM's overlay, a FIFO as
    a job record, a symlink as a job's log) is refused or never followed by root.
    No QEMU runs: each refusal comes before one would start."""
    base, victim = ra / "base", ra / "victim"
    vms, jobs = base / "vms", base / "jobs"
    victim.mkdir(exist_ok=True)
    for d in (vms, jobs):
        d.mkdir(mode=0o700, exist_ok=True)
        os.chown(d, op.pw_uid, op.pw_gid)

    def kept(p, text):
        """p as root made it: (content, mode, owner, group)."""
        st = p.lstat()
        return (text, 0o644, st.st_uid, st.st_gid) if p.read_text() == text else None

    def unchanged(p, want):
        st = p.lstat()
        return not p.is_symlink() and (p.read_text(), st.st_mode & 0o7777, st.st_uid, st.st_gid) == want

    # A vm.json the operator rewrote to name a root-owned file as the VM's overlay (and
    # base and seed): vm reset and vm start refuse it before acting on any path in it.
    marker = victim / "vm-marker"
    marker.write_text("keep\n")
    os.chmod(marker, 0o644)
    want = kept(marker, "keep\n")
    bad = vms / "rbad"
    bad.mkdir(mode=0o700)
    (bad / "vm.json").write_text(json.dumps({
        "version": 1, "name": "rbad", "base_disk": str(marker), "overlay_disk": str(marker), "memory_mb": 256,
        "cpus": 1, "shares": [], "volumes": [], "cloud_init": str(marker), "net": "none", "ssh_port": 0,
        "ssh_user": ""}))
    for p in (bad, bad / "vm.json"):
        os.chown(p, op.pw_uid, op.pw_gid)
    r_reset = root_cli("vm", "reset", "rbad")
    r_start = root_cli("vm", "start", "rbad")
    check("root: VM paths: a vm.json whose overlay_disk names a root-owned file is refused by vm reset and vm start "
          "with the reason; the file keeps its content, mode and owner",
          r_reset.returncode != 0 and "overlay_disk" in r_reset.stderr and r_start.returncode != 0
          and "overlay_disk" in r_start.stderr and unchanged(marker, want),
          f"reset={r_reset.stdout + r_reset.stderr!r} start={r_start.stdout + r_start.stderr!r}")
    r_rm = root_cli("vm", "remove", "rbad")
    check("root: VM paths: vm remove removes a VM whose record it refuses, through the store's fds, and leaves the "
          "file that record names", r_rm.returncode == 0 and not os.path.lexists(bad) and unchanged(marker, want),
          f"rc={r_rm.returncode} out={r_rm.stdout + r_rm.stderr!r}")

    # A symlink planted as vms/NAME, pointing at a directory with a record and a marker.
    (victim / "rvlink").mkdir()
    (victim / "rvlink" / "vm.json").write_text('{"version": 1, "name": "rvlink"}\n')
    (victim / "rvlink" / "marker").write_text("keep\n")
    os.symlink(victim / "rvlink", vms / "rvlink")
    r = root_cli("vm", "remove", "rvlink")
    check("root: VM paths: vm remove refuses a symlink planted as vms/NAME with the reason; the symlink, the directory "
          "it points at and its files stay, and no lock is made there",
          r.returncode != 0 and "symlink" in r.stderr and (vms / "rvlink").is_symlink()
          and (victim / "rvlink" / "marker").is_file() and (victim / "rvlink" / "vm.json").is_file()
          and not (victim / "rvlink" / "vm.lock").exists(), f"rc={r.returncode} out={r.stdout + r.stderr!r}")
    (vms / "rvlink").unlink()

    # Real root's vm create through the store's fds (qemu-img as the app uid), then a
    # symlink planted as the VM's overlay: vm reset replaces it, never writing through it.
    if not shutil.which("qemu-img"):
        skip("root: VM paths: vm create, a symlinked overlay at vm reset, and vm remove as real root",
             "qemu-img is not installed")
    else:
        vbase = ra / "rvm-base.qcow2"
        subprocess.run(["qemu-img", "create", "-f", "qcow2", str(vbase), "64M"], check=True, capture_output=True)
        os.chmod(vbase, 0o644)
        good = vms / "rgood"
        over = good / "overlay.qcow2"
        r_mk = root_cli("vm", "create", "rgood", "--disk", str(vbase), "--memory-mb", "256", "--cpus", "1",
                        "--net", "none")
        made = [mode_owner(p) for p in (good, over, good / "vm.json")]
        check(f"root: VM paths: real root's vm create makes the VM directory (0700), its overlay and vm.json (0600) "
              f"the app uid's (uid {op.pw_uid})",
              r_mk.returncode == 0 and made == [(0o700, op.pw_uid), (0o600, op.pw_uid), (0o600, op.pw_uid)],
              f"rc={r_mk.returncode} out={r_mk.stdout + r_mk.stderr!r} modes={made}")
        target = victim / "overlay-target"
        target.write_text("keep\n")
        os.chmod(target, 0o644)
        twant = kept(target, "keep\n")
        over.unlink(missing_ok=True)
        os.symlink(target, over)
        r_rs = root_cli("vm", "reset", "rgood")
        check("root: VM paths: vm reset replaces a symlink planted as the VM's overlay with a fresh overlay of the "
              "app uid's, never writing through it; the file it pointed at keeps its content, mode and owner",
              r_rs.returncode == 0 and not over.is_symlink() and mode_owner(over) == (0o600, op.pw_uid)
              and unchanged(target, twant), f"rc={r_rs.returncode} out={r_rs.stdout + r_rs.stderr!r}")
        r_rm2 = root_cli("vm", "remove", "rgood")
        check("root: VM paths: vm remove as real root removes the VM through the store's fds",
              r_rm2.returncode == 0 and not os.path.lexists(good), f"rc={r_rm2.returncode} out={r_rm2.stdout + r_rm2.stderr!r}")

    # A FIFO planted as a job record: job list reads every record and must not wait on
    # it (bounded at 20 s); it names the record and lists the rest.
    fifo = jobs / "rfifo.json"
    os.mkfifo(fifo)
    t0 = time.monotonic()
    try:
        r = subprocess.run(["timeout", "-k", "5", "20", "python3", compute, "job", "list"],
                           env=renv, capture_output=True, text=True, timeout=60)
        rc, out, err = r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        rc, out, err = 124, "", "still running after 60 s"
    finally:
        fifo.unlink()
    check("root: job paths: a FIFO planted as a job record does not hang job list (bounded at 20 s): it returns and "
          "names the record as not a regular file",
          rc == 0 and "rfifo.json" in err and "not a regular file" in err,
          f"rc={rc} after {time.monotonic() - t0:.1f}s out={out!r} err={err!r}")

    # A symlink planted as a job's log, pointing at a root-only file: job log never reads it.
    secret = victim / "job-secret"
    secret.write_text("root-only-secret\n")
    os.chmod(secret, 0o600)
    (jobs / "rlog.json").write_text(json.dumps({"version": 1, "job_id": "rlog", "env": "r1", "state": "succeeded",
                                                "exit_code": 0, "command": ["true"]}))
    os.symlink(secret, jobs / "rlog.log")
    try:
        r = root_cli("job", "log", "rlog")
    finally:
        (jobs / "rlog.log").unlink()
        (jobs / "rlog.json").unlink()
    check("root: job paths: job log never reads through a symlink planted as a job's log (nothing of the root-only "
          "file it points at is printed)",
          r.returncode == 0 and "root-only-secret" not in r.stdout + r.stderr,
          f"rc={r.returncode} out={r.stdout + r.stderr!r}")


def root_mode():
    """Check store and VM paths as host root, with private subordinate-id fixtures."""
    import pwd
    ra = Path(sys.argv[5])
    op = pwd.getpwuid(int(sys.argv[6]))
    compute = str(ra / "link" / "locachy-compute")
    renv = {k: v for k, v in os.environ.items() if not k.startswith("LOCACHY_")}
    renv.update(LOCACHY_PEERS_DIR=str(ra / "peers"), LOCACHY_COMPUTE_BASE=str(ra / "base"),
                LOCACHY_COMPUTE_RUN=str(ra / "compute-run"), LOCACHY_COMPUTE_CGROUP=str(ra / "unused-cgroups"),
                LOCACHY_COMPUTE_APP_UID=str(op.pw_uid), LOCACHY_COMPUTE_RC=str(ra / "no-rc.conf"), HOME="/")

    def root_cli(*args, extra=None, umask=-1):
        return subprocess.run(["python3", compute, *args], env=dict(renv, **(extra or {})),
                              capture_output=True, text=True, timeout=120, umask=umask)

    archive = ra / "fixture.tar"
    with tarfile.open(archive, "w") as tf:
        add_tar_entry(tf, "usr/bin/mode-probe", mode=0o4755, data=b"fixture\n")
        add_tar_entry(tf, "sbin/init", mode=0o755, data=b"#!/bin/sh\n")  # env create takes the image's own init
    os.environ.update({k: v for k, v in renv.items() if k.startswith("LOCACHY_")})
    run = Path(renv["LOCACHY_COMPUTE_RUN"])
    repair_env = {"LOCACHY_COMPUTE_ALLOW_NO_CGROUP": "1"}
    initialized = root_cli("repair-modes", extra=repair_env, umask=0o077)
    if initialized.returncode:
        raise RuntimeError(initialized.stderr)
    traverse = subprocess.run(["/bin/sh", "-c", 'test -x "$1" && test ! -r "$1" && test ! -w "$1" '
                               '&& test -w "$1/envs"', "sh", str(run)], user=op.pw_uid, group=op.pw_gid,
                              extra_groups=[], capture_output=True, text=True, timeout=10)
    cgroups = Path(renv["LOCACHY_COMPUTE_CGROUP"])
    check("root umask 0077: a fresh 0711 runtime is traversable, but not listable or writable, by the operator",
          mode_owner(run) == (0o711, 0) and mode_owner(run / "envs") == (0o755, op.pw_uid)
          and traverse.returncode == 0,
          f"run={mode_owner(run)} envs={mode_owner(run / 'envs')} operator probe={traverse.returncode}")
    check("root umask 0077: the compute cgroup parent stays root-owned and traversable by the operator",
          mode_owner(cgroups) == (0o755, 0), repr(mode_owner(cgroups)))

    # The root run directory may already be private after an earlier strict-umask command.
    run.chmod(0o700)
    repaired = root_cli("repair-modes", extra=repair_env, umask=0o077)
    check("root umask 0077: an existing root-owned 0700 runtime is restored to 0711",
          repaired.returncode == 0 and mode_owner(run) == (0o711, 0), repaired.stderr)

    victim = ra / "run-target"
    victim.mkdir()
    victim.chmod(0o700)
    for kind, mode, owner in (("symlink", None, 0), ("operator-owned", 0o711, op.pw_uid),
                              ("world-writable", 0o777, 0)):
        unsafe = ra / ("run-" + kind)
        if mode is None:
            unsafe.symlink_to(victim)
        else:
            unsafe.mkdir()
            unsafe.chmod(mode)
            os.chown(unsafe, owner, 0)
        before = mode_owner(unsafe)
        refused = root_cli("repair-modes", extra=dict(repair_env, LOCACHY_COMPUTE_RUN=str(unsafe)), umask=0o077)
        check(f"root: a {kind} runtime is refused without modifying it or creating envs in it",
              refused.returncode != 0 and "root refuses the run directory" in refused.stderr
              and before == mode_owner(unsafe) and (mode is not None or unsafe.is_symlink())
              and mode_owner(victim) == (0o700, 0) and not any(victim.iterdir()) and not (unsafe / "envs").exists(),
              refused.stdout + refused.stderr)
    meta = image_metadata(load_backend(compute), "rimg", archive)
    record = ra / "base/images/rimg/image.json"
    check("root image metadata fixture: the verified archive record belongs to the operator, with no extracted root",
          meta.get("verification") == "user-sha256" and mode_owner(record) == (0o600, op.pw_uid)
          and not (record.parent / "rootfs").exists(), repr(meta))
    made = root_cli("env", "create", "r1", "--image", "rimg", "--net", "none")
    edir = ra / "base/envs/r1"
    want_env = ((0o700, op.pw_uid), (0o600, op.pw_uid))
    env_modes = mode_owner(edir), mode_owner(edir / "env.json")
    check(f"root: env create hands the env directory and env.json to uid {op.pw_uid} with modes 0700/0600",
          made.returncode == 0 and env_modes == want_env, made.stderr + f"want={want_env} got={env_modes}")
    store_modes = {p: mode_owner(ra / "base" / p) for p in ("images", "envs", "images/rimg")}
    check(f"root: modes: the store's images/ and envs/ and each image directory are 0700, owned by the "
          f"operator (uid {op.pw_uid})",
          all(v == (0o700, op.pw_uid) for v in store_modes.values()), f"got={store_modes}")
    t_store_paths(ra, op, compute, renv, root_cli)
    t_vm_job_paths(ra, op, compute, renv, root_cli)


def engine_mode():
    """Disposable Linux VM only: real Podman and a non-root operator, no engine doubles."""
    import pwd

    uid = int(sys.argv[5])
    if os.getuid() != 0 or Path("/proc/self/uid_map").read_text().split() != ["0", "0", "4294967295"]:
        raise RuntimeError("the Podman fixture needs root in the VM's initial user namespace")
    if uid == 0:
        raise RuntimeError("the compute operator must be a non-root account")
    operator = pwd.getpwuid(uid)
    mod = load_backend()
    for binary in ("/usr/bin/podman", "/usr/bin/crun", "newuidmap", "newgidmap", "setpriv", "ldd"):
        if not shutil.which(binary):
            raise RuntimeError(f"the Podman fixture requires {binary}")
    for table in ("/etc/subuid", "/etc/subgid"):
        if mod._subid_start(table, uid) is None:
            raise RuntimeError(f"the Podman fixture needs a first range of at least 65536 ids for uid {uid} in {table}")
    cg = Path("/sys/fs/cgroup") / f"lcomp-test-{os.getpid()}"
    RUN.chmod(0o755)
    fixture = RUN / "engine"
    fixture.mkdir(mode=0o755)
    fixture.chmod(0o755)
    (fixture / "no-cdi").mkdir()
    source, data, readonly = [fixture / d for d in ("rootfs-src", "data", "readonly")]
    make_minimal_rootfs(source)
    data.mkdir()
    readonly.mkdir()
    os.chown(data, uid, operator.pw_gid)
    (readonly / "marker").write_text("read-only data\n")
    (source / "sbin").mkdir()
    (source / "sbin/guest-init").write_text("#!/bin/sh\n"
        "trap 'printf stopped > /data/guest-stop; exit 0' TERM\n"
        "printf '%s\\n' \"$$\" > /data/guest-pid\n"
        "while :; do /bin/sleep .1; done\n")
    (source / "sbin/guest-init").chmod(0o755)
    link = fixture / "link"
    shutil.copytree(SRC / "link", link, symlinks=True, ignore=shutil.ignore_patterns("__pycache__"))
    for p in (link, *link.iterdir()):
        if not p.is_symlink():
            p.chmod(p.stat().st_mode | (0o555 if p.is_dir() else 0o444))
    env = {k: v for k, v in os.environ.items() if not k.startswith("LOCACHY_")}
    env.update(LOCACHY_COMPUTE_BASE=str(fixture / "base"), LOCACHY_COMPUTE_RUN=str(fixture / "run"),
               LOCACHY_COMPUTE_APP_UID=str(uid), LOCACHY_COMPUTE_CGROUP=str(cg),
               LOCACHY_COMPUTE_RC=str(fixture / "no-rc.conf"), LOCACHY_PEERS_DIR=str(fixture / "peers"),
               LOCACHY_COMPUTE_CDI_DIRS=str(fixture / "no-cdi"), WAYLAND_DISPLAY="must-not-leak", DISPLAY=":1")
    launch = [sys.executable, str(link / "locachy-compute")]
    asop = ["setpriv", f"--reuid={uid}", f"--regid={operator.pw_gid}", "--clear-groups", "--", *launch]

    def command(args, *, operator=True, require_ok=True, **kw):
        r = subprocess.run([*(asop if operator else launch), *args], env=env, capture_output=True,
                           text=True, timeout=60, **kw)
        if require_ok and r.returncode:
            raise RuntimeError(f"{args!r} failed ({r.returncode}): {r.stdout}{r.stderr}")
        return r

    name = "engine-test"
    server = None
    cg.mkdir()
    try:
        archive = fixture / "guest.tar"
        with tarfile.open(archive, "w") as tf:
            for entry in source.iterdir():
                tf.add(entry, arcname=entry.name)
        archive.chmod(0o644)
        archive_sha = _hashlib.sha256(archive.read_bytes()).hexdigest()
        # Match a first sudo import over SSH: no service or repair-modes has
        # made the runtime yet, and the CLI inherits a private umask.
        run = fixture / "run"
        result = command(["image", "import", "fixture", str(archive), "--sha256", archive_sha],
                         operator=False, umask=0o077, require_ok=False)
        imported = json_of(result)
        check("Podman engine: the first root image import under umask 0077 reaches real rootless storage",
              imported.get("verification") == "user-sha256" and imported.get("sha256") == archive_sha
              and imported.get("archive_kind") == "rootfs" and len(imported.get("podman_image", "")) == 64
              and mode_owner(run) == (0o711, 0) and mode_owner(run / "envs/podman") == (0o700, uid),
              f"rc={result.returncode} {result.stdout}{result.stderr}; "
              f"run={mode_owner(run)} podman={mode_owner(run / 'envs/podman')}")
        if result.returncode:
            return
        command(["env", "create", name, "--image", "fixture", "--net", "none", "--init", "/sbin/guest-init",
                 "--memory", "256M", "--cpu", "2", "--mount", f"{data}:/data:rw",
                 "--mount", f"{readonly}:/read-only"])
        no_service = command(["env", "start", name], require_ok=False)
        check("Podman engine: operator start without the delegation service fails closed",
              no_service.returncode != 0 and mod.SERVICE_DOWN in no_service.stderr
              and not (cg / f"env-{name}").exists() and not (data / "guest-pid").exists(),
              no_service.stdout + no_service.stderr)
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        server_log = OUT / "podman-serve.log"
        with server_log.open("w") as logs:
            server = subprocess.Popen([*launch, "serve", "--bind", "127.0.0.1", "--allow-loopback-test",
                                       "--port", str(port)], env=env, stdout=logs, stderr=logs)
        if not wait_path(fixture / "run/control", 15):
            raise RuntimeError(f"compute service did not open the control socket: {server_log.read_text()}")
        # Two independent CLI calls request the same instance. One later holds
        # an exec session open while the other starts a second exec.
        with ThreadPoolExecutor(2) as pool:
            starts = list(pool.map(lambda _: json_of(command(["env", "start", name])), range(2)))
        pid = int(starts[0].get("pid") or 0)
        if pid < 2 or not wait_path(data / "guest-pid"):
            raise RuntimeError(f"guest PID 1 did not start: {starts!r}")
        pidfile = Path(f"/proc/{pid}")
        ns = os.readlink(pidfile / "ns/pid")
        cg_line = (pidfile / "cgroup").read_text()
        instance_cg = cg / f"env-{name}"
        check("Podman engine: concurrent starts yield one guest PID 1 mapped to the operator and one limited instance subtree",
              starts[1].get("pid") == pid and (data / "guest-pid").read_text().strip() == "1"
              and pidfile.stat().st_uid == uid and ns != os.readlink("/proc/self/ns/pid")
              and f"/{cg.name}/{instance_cg.name}/" in cg_line
              and (instance_cg / "memory.max").read_text().strip() == str(256 * 1024 * 1024)
              and (instance_cg / "cpu.max").read_text().strip() == "200000 100000",
              f"starts={starts!r} cgroup={cg_line!r}")

        with subprocess.Popen([*asop, "shell", name, "--", "/bin/sh", "-ec",
                               "echo session > /var/persist; echo online > /data/live; "
                               "while [ ! -e /data/release ]; do /bin/sleep .05; done"],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as first:
            try:
                live = wait_path(data / "live")
                other = command(["run", name, "--", "/bin/sh", "-ec",
                                 "test -z \"${WAYLAND_DISPLAY}${DISPLAY}\"; /bin/readlink /proc/self/ns/pid; "
                                 "/bin/cat /var/persist /read-only/marker; "
                                 "if /bin/touch /read-only/unwanted 2>/dev/null; then exit 9; fi"])
                busy = [command(["env", op, name], require_ok=False) for op in ("reset", "remove")]
                check("Podman engine: concurrent run and shell share one PID namespace and writable root; read-only bind stays ro",
                      live and ns in other.stdout and "session" in other.stdout and "read-only data" in other.stdout
                      and not (readonly / "unwanted").exists(), other.stdout + other.stderr)
                check("Podman engine: reset and remove refuse a running guest while a shell is attached",
                      all(r.returncode != 0 and "is running" in r.stderr for r in busy), repr(busy))
            finally:
                (data / "release").touch()
                try:
                    _, err = first.communicate(timeout=10)
                except subprocess.TimeoutExpired:
                    first.kill()
                    _, err = first.communicate()
                check("Podman engine: first shell exits normally after the other exec", first.returncode == 0, err)

        stop = json_of(command(["env", "stop", name]))
        status = json_of(command(["status", "--json"]))
        stopped = next((e.get("instance") for e in status.get("envs", []) if e.get("name") == name), {})
        check("Podman engine: env stop waits for the guest PID 1's clean shutdown",
              stop.get("guest_exit_code") == 0 and stop.get("stopped_pid") == pid
              and waited_marker(data / "guest-stop", "stopped") and stopped.get("running") is False
              and not pidfile.exists(), f"stop={stop!r} instance={stopped!r}")
        persisted = command(["run", name, "--", "/bin/cat", "/var/persist"])
        check("Podman engine: a restart preserves the guest's writable root", persisted.stdout.strip() == "session",
              persisted.stdout + persisted.stderr)
        command(["env", "stop", name])
        command(["env", "reset", name], operator=False)
        clean = command(["run", name, "--", "/bin/sh", "-ec",
                         "test ! -e /var/persist; /bin/cat /etc/base-marker /data/live"])
        check("Podman engine: reset restores the imported root and leaves mounted data intact",
              "immutable-base-v1" in clean.stdout and "online" in clean.stdout, clean.stdout + clean.stderr)
    finally:
        if (fixture / "base/envs" / name).exists():
            for op in ("stop", "remove"):
                r = command(["env", op, name], operator=False, require_ok=False)
                if r.returncode:
                    check(f"Podman fixture cleanup: env {op}", False, r.stdout + r.stderr)
        if server is not None:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait()
        try:
            for d in sorted((p for p in cg.rglob("*") if p.is_dir()), key=lambda p: len(p.parts), reverse=True):
                d.rmdir()
            cg.rmdir()
        except OSError as exc:
            check("Podman fixture cleanup: cgroup subtree", False, str(exc))


def waited_marker(path, value):
    return wait_path(path) and path.read_text().strip() == value


if MODE in ("root", "engine"):
    if MODE == "root":
        root_mode()
    else:
        engine_mode()
        if fails == 0:
            check("real rootless Podman lifecycle", True)
    print("DRIVER-DONE", flush=True)
    sys.exit(0 if fails == 0 else 1)

# These CLI/harness tests use a private store. The root-only section separately
# tests subordinate IDs; no logic command should touch the host compute service.
for key in list(os.environ):
    if key.startswith("LOCACHY_"):
        del os.environ[key]
os.environ.update(LOCACHY_PEERS_DIR=str(OUT / "peers"), LOCACHY_COMPUTE_BASE=str(OUT / "compute-base"),
                  LOCACHY_COMPUTE_RUN=str(RUN / "compute-run"), LOCACHY_COMPUTE_CGROUP=str(OUT / "compute-cgroups"),
                  LOCACHY_COMPUTE_RC=str(OUT / "no-rc.conf"), LOCACHY_COMPUTE_ALLOW_NO_CGROUP="1",
                  LOCACHY_COMPUTE_USERNS="root", LOCACHY_COMPUTE_APP_UID=str(OPERATOR_UID))
env = dict(os.environ)

def run_cli(tool, *args, check_rc=False):
    r = subprocess.run(["python3", tool, *args], env=env, capture_output=True, text=True, timeout=60)
    if check_rc and r.returncode != 0:
        raise RuntimeError(f"{tool} {args} failed ({r.returncode}): {r.stdout} {r.stderr}")
    return r


# Archive logic uses the real tar headers and verified snapshot. The fixture
# intercepts the runtime call only; the opt-in engine test loads its real image.
_cm0 = load_backend()
tar_path = OUT / "fixture.tar.gz"
with tarfile.open(tar_path, "w:gz") as tf:
    add_tar_entry(tf, "etc/base-marker", data=b"immutable-base-v1\n")
    add_tar_entry(tf, "sbin/init", mode=0o755, data=b"#!/bin/sh\n")  # env create takes the image's own init
mini_meta = image_metadata(_cm0, "mini-ubuntu", tar_path)
r = run_cli(COMPUTE, "image", "list", "--json")
check("image metadata fixture: hashes the archive, records its Podman ID, and lists it without extracting a root",
      mini_meta.get("archive_kind") == "rootfs" and mini_meta.get("sha256") == mini_meta.get("podman_image")
      and r.returncode == 0 and mini_meta in json_of(r)
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "images/mini-ubuntu/rootfs").exists(), r.stdout + r.stderr)

oci_archive = OUT / "saved-image.tar"
with tarfile.open(oci_archive, "w") as tf:
    add_tar_entry(tf, "manifest.json", data=b"[]")
oci_meta = image_metadata(_cm0, "saved-image", oci_archive)
run_cli(COMPUTE, "env", "create", "oci-start", "--image", "saved-image", "--net", "none", check_rc=True)
_, oci_args, *_ = _cm0._prepare_instance("oci-start", _cm0.LaunchOverrides())
oci_override = run_cli(COMPUTE, "env", "create", "oci-override", "--image", "saved-image", "--net", "none",
                       "--init", "/sbin/other")
check("Podman launch policy: loaded image uses its own startup, is never pulled, and refuses a guest init override",
      oci_meta.get("archive_kind") == "image" and oci_args[-1] == oci_meta.get("podman_image")
      and "--entrypoint" not in oci_args and "--pull=never" in oci_args
      and oci_override.returncode != 0 and "declared startup" in oci_override.stderr, oci_override.stderr + repr(oci_args))

# The rootfs's own init is read from the verified archive's tar headers at import
# (nothing extracted or run) and is env create's guest init when --init is omitted.
def _init_image(name, members):
    path = OUT / f"{name}.tar"
    with tarfile.open(path, "w") as tf:
        for member, kind, link in members:
            add_tar_entry(tf, member, mode=0o755, kind=kind, link=link,
                          data=b"#!/bin/sh\n" if kind == tarfile.REGTYPE else b"")
    return image_metadata(_cm0, name, path)

init_metas = {
    "init-sbin": _init_image("init-sbin", [("./sbin/init", tarfile.REGTYPE, ""),
                                           ("usr/sbin/init", tarfile.REGTYPE, "")]),
    "init-usr": _init_image("init-usr", [("usr/sbin/init", tarfile.SYMTYPE, "../lib/systemd/systemd")]),
    # A merged /usr: sbin and usr/sbin are the archive's own symlinks to usr/bin.
    "init-merged": _init_image("init-merged", [("sbin", tarfile.SYMTYPE, "/usr/bin"), ("usr/sbin", tarfile.SYMTYPE, "bin"),
                                               ("usr/bin/init", tarfile.SYMTYPE, "../lib/systemd/systemd")]),
    # A directory named init, and a symlinked sbin that would leave the archive root, give none.
    "init-none": _init_image("init-none", [("usr/sbin/init", tarfile.DIRTYPE, ""), ("sbin", tarfile.SYMTYPE, "../../host"),
                                           ("usr/bin/tool", tarfile.REGTYPE, "")]),
}
check("guest init: import records the rootfs's own init (sbin/init before usr/sbin/init, a file or symlink, its "
      "directories resolved through the archive's own symlinks inside the archive root); none for a directory named "
      "init or an OCI archive",
      {k: m.get("guest_init") for k, m in init_metas.items()}
      == {"init-sbin": "/sbin/init", "init-usr": "/usr/sbin/init", "init-merged": "/sbin/init", "init-none": ""}
      and oci_meta.get("guest_init") == "" and mini_meta.get("guest_init") == "/sbin/init",
      repr({k: m.get("guest_init") for k, m in init_metas.items()}) + repr(oci_meta))
r_gi_auto = run_cli(COMPUTE, "env", "create", "init-auto", "--image", "init-sbin", "--net", "none")
r_gi_usr = run_cli(COMPUTE, "env", "create", "init-auto-usr", "--image", "init-usr", "--net", "none")
gi_env = Path(env["LOCACHY_COMPUTE_BASE"]) / "envs"
gi_recs = {n: json.loads((gi_env / n / "env.json").read_text(encoding="utf-8")) if (gi_env / n / "env.json").is_file() else {}
           for n in ("init-auto", "init-auto-usr")}
check("guest init: env create without --init stores the image's own init in env.json as an explicit --init would be",
      r_gi_auto.returncode == 0 and r_gi_usr.returncode == 0 and json_of(r_gi_auto).get("init") == "/sbin/init"
      and gi_recs["init-auto"].get("init") == "/sbin/init" and gi_recs["init-auto-usr"].get("init") == "/usr/sbin/init",
      r_gi_auto.stderr + r_gi_usr.stderr + repr(gi_recs))
r_gi_none = run_cli(COMPUTE, "env", "create", "init-missing", "--image", "init-none", "--net", "none")
r_gi_given = run_cli(COMPUTE, "env", "create", "init-given", "--image", "init-none", "--net", "none", "--init", "/opt/init")
check("guest init: env create without --init on a rootfs with no init found is refused, saying to set the guest "
      "init path, and makes no env; an explicit --init still creates one",
      r_gi_none.returncode != 0 and "set the guest init path" in r_gi_none.stderr
      and not (gi_env / "init-missing").exists()
      and r_gi_given.returncode == 0 and json_of(r_gi_given).get("init") == "/opt/init",
      r_gi_none.stderr + r_gi_given.stderr)
r_gi_list = run_cli(COMPUTE, "image", "list", "--json")
gi_list = {im.get("name"): im for im in json_of(r_gi_list)} if r_gi_list.returncode == 0 else {}
r_gi_st = run_cli(COMPUTE, "status", "--tsv")
gi_row = next((l.split("\t") for l in r_gi_st.stdout.splitlines() if l.startswith("image\tinit-usr\t")), [])
check("guest init: image list --json and the status --tsv image row (after the sha256 prefix, then the catalog "
      "product) carry it",
      gi_list.get("init-usr", {}).get("guest_init") == "/usr/sbin/init"
      and gi_list.get("saved-image", {}).get("guest_init") == ""
      and len(gi_row) == 8 and gi_row[6] == "/usr/sbin/init" and gi_row[7] == "",
      f"row={gi_row!r} list={r_gi_list.stdout[:400]!r}")
for gi_name in ("init-auto", "init-auto-usr", "init-given"):
    run_cli(COMPUTE, "env", "remove", gi_name)
for gi_name in init_metas:
    run_cli(COMPUTE, "image", "remove", gi_name)

check("image: static IMAGE_PRESETS and _resolve_preset_manifest are completely removed",
      not hasattr(_cm0, "IMAGE_PRESETS") and not hasattr(_cm0, "_resolve_preset_manifest"))

# Build sample rootfs tarballs (Ubuntu Resolute, Arch Linux, Alpine 3.24, plus a tampered payload)
def _make_sample_tar(fname: str, marker_rel: str, marker_text: str, *, mode: str = "w:xz") -> tuple[Path, str, int]:
    tdir = OUT / f"ss-src-{fname}"
    p = tdir / marker_rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(marker_text, encoding="utf-8")
    tpath = OUT / fname
    with tarfile.open(tpath, mode) as tf:
        for item in sorted(tdir.iterdir()):
            tf.add(item, arcname=item.name)
    raw = tpath.read_bytes()
    return tpath, _hashlib.sha256(raw).hexdigest(), len(raw)

ub_tar, ub_sha, ub_sz = _make_sample_tar("ubuntu-resolute-rootfs.tar.xz", "etc/os-release", "Ubuntu 26.04\n")
arch_tar, arch_sha, arch_sz = _make_sample_tar("arch-current-rootfs.tar.xz", "etc/arch-release", "Arch Linux\n")
alp_tar, alp_sha, alp_sz = _make_sample_tar("alpine-324-rootfs.tar.xz", "etc/alpine-release", "3.24.0\n")
tampered_tar, _, _ = _make_sample_tar("tampered-rootfs.tar.xz", "etc/os-release", "TAMPERED\n")

ss_base_url = "https://catalog.example.test"
ss_index = {
    "format": "index:1.0",
    "index": {
        "images": {
            "datatype": "image-downloads",
            "format": "products:1.0",
            "path": "streams/v1/images.json",
        }
    },
}
ss_images = {
    "content_id": "images",
    "datatype": "image-downloads",
    "format": "products:1.0",
    "products": {
        "ubuntu:resolute:amd64:default": {
            "os": "Ubuntu",
            "release": "resolute",
            "release_title": "26.04 LTS",
            "arch": "amd64",
            "variant": "default",
            "aliases": "ubuntu/26.04,ubuntu/resolute,ubuntu/resolute/default",
            "versions": {
                "20260401_07:42": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/ubuntu/resolute/amd64/default/20260401/rootfs.tar.xz",
                            "sha256": "aa" * 32,
                            "size": 100,
                        }
                    }
                },
                "20260415_07:42": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/ubuntu/resolute/amd64/default/20260415/rootfs.tar.xz",
                            "sha256": ub_sha,
                            "size": ub_sz,
                        },
                        "disk.qcow2": {
                            "path": "images/ubuntu/resolute/amd64/default/20260415/disk.qcow2",
                            "sha256": "12" * 32,
                            "size": 4096,
                        },
                    }
                },
            },
        },
        "ubuntu:resolute:arm64:default": {
            "os": "Ubuntu",
            "release": "resolute",
            "release_title": "26.04 LTS",
            "arch": "arm64",
            "variant": "default",
            "aliases": "ubuntu/26.04",
            "versions": {
                "20260415_07:42": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/ubuntu/resolute/arm64/default/20260415/rootfs.tar.xz",
                            "sha256": ub_sha,
                            "size": ub_sz,
                        }
                    }
                }
            },
        },
        "archlinux:current:amd64:default": {
            "os": "Archlinux",
            "release": "current",
            "release_title": "current",
            "arch": "amd64",
            "variant": "default",
            "aliases": "archlinux/current/default,archlinux,archlinux/current",
            "versions": {
                "20260410_04:18": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/archlinux/current/amd64/default/20260410/rootfs.tar.xz",
                            "sha256": arch_sha,
                            "size": arch_sz,
                        }
                    }
                }
            },
        },
        "alpine:3.24:amd64:default": {
            "os": "Alpine",
            "release": "3.24",
            "release_title": "3.24",
            "arch": "amd64",
            "variant": "default",
            "aliases": "alpine/3.24,alpine/3.24/default",
            "versions": {
                "20260412_13:00": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/alpine/3.24/amd64/default/20260412/rootfs.tar.xz",
                            "sha256": alp_sha,
                            "size": alp_sz,
                        }
                    }
                }
            },
        },
        "evil:traversal:amd64:default": {
            "os": "Evil",
            "release": "1",
            "arch": "amd64",
            "variant": "default",
            "aliases": "evil/1",
            "versions": {
                "20260412_00:00": {
                    "items": {
                        "root.tar.xz": {
                            "path": "../evil/rootfs.tar.xz",
                            "sha256": ub_sha,
                            "size": 100,
                        }
                    }
                }
            },
        },
        "evil:badsha:amd64:default": {
            "os": "Evil",
            "release": "2",
            "arch": "amd64",
            "variant": "default",
            "aliases": "evil/2",
            "versions": {
                "20260412_00:00": {
                    "items": {
                        "root.tar.xz": {
                            "path": "images/evil/rootfs.tar.xz",
                            "sha256": "not-a-valid-sha256",
                            "size": 100,
                        }
                    }
                }
            },
        },
    },
}

parsed_amd64 = _cm0.parse_simplestreams_catalog(ss_base_url, ss_index, ss_images, arch="amd64")
parsed_ids = [e["id"] for e in parsed_amd64]
ub_ent = next((e for e in parsed_amd64 if e["id"] == "ubuntu:resolute:amd64:default"), {})
arch_ent = next((e for e in parsed_amd64 if e["id"] == "archlinux:current:amd64:default"), {})
check("catalog: parses multi-distro Simplestreams v1, picks latest version, filters arch, rejects ../ traversal & bad sha256",
      parsed_ids == ["alpine:3.24:amd64:default", "archlinux:current:amd64:default", "ubuntu:resolute:amd64:default"]
      and ub_ent.get("version") == "20260415_07:42"
      and ub_ent.get("sha256") == ub_sha
      and ub_ent.get("has_vm_disk") is True
      and ub_ent.get("primary_alias") == "ubuntu/26.04"
      and arch_ent.get("primary_alias") == "archlinux"
      and not any("arm64" in i or "evil" in i for i in parsed_ids),
      f"ids={parsed_ids!r} ub={ub_ent!r} arch={arch_ent!r}")

# Reject path traversal in index.json stream path as well
bad_idx_err = ""
try:
    _cm0.parse_simplestreams_catalog(
        ss_base_url,
        {"format": "index:1.0", "index": {"images": {"datatype": "image-downloads", "format": "products:1.0", "path": "../evil/images.json"}}},
        ss_images,
        arch="amd64",
    )
except _cm0.ComputeError as exc:
    bad_idx_err = str(exc)
check("catalog: index.json ../ traversal stream path is rejected",
      "unsafe" in bad_idx_err.lower(), bad_idx_err)

# Cache hit vs --refresh invalidation using injected download_fn
os.environ["LOCACHY_COMPUTE_BASE"] = env["LOCACHY_COMPUTE_BASE"]
dl_calls: list[str] = []
def _ss_dl(url, dest, *, progress=False):
    dl_calls.append(url)
    if url.endswith("/streams/v1/index.json"):
        Path(dest).write_text(json.dumps(ss_index), encoding="utf-8")
    elif url.endswith("/streams/v1/images.json"):
        Path(dest).write_text(json.dumps(ss_images), encoding="utf-8")
    elif url.endswith("/20260415/rootfs.tar.xz"):
        shutil.copyfile(ub_tar, dest)
    elif url.endswith("/20260410/rootfs.tar.xz"):
        shutil.copyfile(arch_tar, dest)
    elif url.endswith("/20260412/rootfs.tar.xz"):
        shutil.copyfile(alp_tar, dest)
    else:
        raise _cm0.ComputeError(f"unexpected URL in fixture: {url}")

cache_file = Path(env["LOCACHY_COMPUTE_BASE"]) / "catalog-cache.json"
cache_file.unlink(missing_ok=True)
cat1 = _cm0.fetch_catalog(catalog_url=ss_base_url, arch="amd64", download_fn=_ss_dl)
calls_after_1 = len(dl_calls)
cat2 = _cm0.fetch_catalog(catalog_url=ss_base_url, arch="amd64", download_fn=_ss_dl)
calls_after_2 = len(dl_calls)
cat3 = _cm0.fetch_catalog(catalog_url=ss_base_url, arch="amd64", refresh=True, download_fn=_ss_dl)
calls_after_3 = len(dl_calls)
check("catalog: caches images.json atomically (0644), serves cache hits without network, and --refresh bypasses cache",
      len(cat1) == 3 and len(cat2) == 3 and len(cat3) == 3
      and calls_after_1 == 2 and calls_after_2 == 2 and calls_after_3 == 4
      and cache_file.is_file() and (cache_file.lstat().st_mode & 0o777) == 0o644,
      f"calls=({calls_after_1},{calls_after_2},{calls_after_3})")

# CLI image catalog --tsv reads from cache cleanly; the old presets alias and per-distro shorthands are gone
r_cat_tsv = subprocess.run(
    ["python3", COMPUTE, "image", "catalog", "--catalog", ss_base_url, "--arch", "amd64", "--tsv"],
    env=env, capture_output=True, text=True, timeout=30,
)
r_pre_tsv = subprocess.run(
    ["python3", COMPUTE, "image", "presets", "--catalog", ss_base_url, "--arch", "amd64", "--tsv"],
    env=env, capture_output=True, text=True, timeout=30,
)
tsv_lines = [ln for ln in r_cat_tsv.stdout.splitlines() if ln.strip()]
check("catalog: CLI image catalog --tsv emits 10-column rows (the first 7 as before, then the catalog's os, "
      "release_title and release_version); 'image presets' no longer exists",
      r_cat_tsv.returncode == 0 and len(tsv_lines) == 3
      and all(len(ln.split("\t")) == 10 for ln in tsv_lines)
      and any(ln.startswith("ubuntu:resolute:amd64:default\tUbuntu 26.04 LTS\tubuntu/26.04\t")
              and ln.endswith("\tUbuntu\t26.04 LTS\t26.04") for ln in tsv_lines)
      and r_pre_tsv.returncode != 0,
      f"cat_rc={r_cat_tsv.returncode} pre_rc={r_pre_tsv.returncode} out={r_cat_tsv.stdout!r}")
shorthand_errs = []
for ref in ("arch-linux", "alpine-stable"):
    try:
        _cm0._resolve_catalog_ref(ref, parsed_amd64)
        shorthand_errs.append(f"{ref} resolved")
    except _cm0.ComputeError as exc:
        if "not found" not in str(exc):
            shorthand_errs.append(str(exc))
check("catalog: no per-distro shorthand names (arch-linux, alpine-stable); ubuntu-26.04 still maps to ubuntu/26.04",
      not shorthand_errs
      and _cm0._resolve_catalog_ref("ubuntu-26.04", parsed_amd64)["id"] == "ubuntu:resolute:amd64:default",
      repr(shorthand_errs))

# Catalog order comes from the source, in the shapes images.json has: a release's
# version is the release when it starts with a digit, else the numeric second segment
# of an alias in the product's own namespace (codename releases); versioned releases
# come first, newest first, and the others follow by name, claiming no age.
def _shape(os_name, key, release, aliases):
    item = {"path": f"images/{key.replace(':', '/')}/rootfs.tar.xz", "sha256": "ab" * 32, "size": 1}
    return key, {"os": os_name, "release": release, "release_title": release, "arch": "amd64", "variant": "default",
                 "aliases": ",".join(aliases), "versions": {"20261201_00:00": {"items": {"root.tar.xz": item}}}}

def _codename(os_name, ns, release, number=None):
    num = [number] if number else []
    return _shape(os_name, f"{ns}:{release}:amd64:default", release,
                  [f"{ns}/{release}/default", *(f"{ns}/{n}/default" for n in num), f"{ns}/{release}", *(f"{ns}/{n}" for n in num)])

def _numbered(os_name, ns, release):
    return _shape(os_name, f"{ns}:{release}:amd64:default", release, [f"{ns}/{release}", f"{ns}/{release}/default"])

shape_products = dict([
    _codename("Ubuntu", "ubuntu", "jammy", "22.04"), _codename("Ubuntu", "ubuntu", "noble", "24.04"),
    _codename("Ubuntu", "ubuntu", "stonking", "26.10"), _codename("Ubuntu", "ubuntu", "resolute", "26.04"),
    _codename("Debian", "debian", "bookworm", "12"), _codename("Debian", "debian", "forky", "14"),
    _codename("Debian", "debian", "trixie", "13"),
    *(_codename("Mint", "mint", r) for r in ("zena", "vanessa", "xia", "vera")),
    # A numeric alias outside the product's own namespace gives no version.
    _shape("Devuan", "devuan:excalibur:amd64:default", "excalibur", ["devuan/excalibur", "other/6"]),
    _codename("Devuan", "devuan", "daedalus"),
    *(_numbered("Alpine", "alpine", r) for r in ("3.21", "edge", "3.24", "3.22")),
    *(_numbered("AlmaLinux", "almalinux", r) for r in ("8", "10", "9")),
    *(_numbered("CentOS", "centos", r) for r in ("9-Stream", "10-Stream")),
    *(_numbered("NixOS", "nixos", r) for r in ("unstable", "26.05", "26.11")),
    _numbered("Archlinux", "archlinux", "current"),
])
shape_entries = _cm0.parse_simplestreams_catalog(ss_base_url, None, {"products": shape_products}, arch="amd64")
shape_order = {}
for e in shape_entries:
    shape_order.setdefault(e["os"], []).append((e["release_version"], e["release"]))
check("catalog order: a version from the release or a numeric alias in the product's namespace, newest first "
      "(codename releases by their alias, 10-Stream before 9-Stream, rolling releases after the numbers), "
      "unversioned releases after by name; release and release_title kept as the source gives them",
      shape_order == {
          "AlmaLinux": [("10", "10"), ("9", "9"), ("8", "8")],
          "Alpine": [("3.24", "3.24"), ("3.22", "3.22"), ("3.21", "3.21"), ("", "edge")],
          "Archlinux": [("", "current")],
          "CentOS": [("10-Stream", "10-Stream"), ("9-Stream", "9-Stream")],
          "Debian": [("14", "forky"), ("13", "trixie"), ("12", "bookworm")],
          "Devuan": [("", "daedalus"), ("", "excalibur")],
          "Mint": [("", "vanessa"), ("", "vera"), ("", "xia"), ("", "zena")],
          "NixOS": [("26.11", "26.11"), ("26.05", "26.05"), ("", "unstable")],
          "Ubuntu": [("26.10", "stonking"), ("26.04", "resolute"), ("24.04", "noble"), ("22.04", "jammy")],
      }
      and [e["os"] for e in shape_entries] == sorted((e["os"] for e in shape_entries), key=str.lower)
      and all(e["release_title"] == e["release"] for e in shape_entries),
      repr(shape_order))

# image_fetch via alias (ubuntu/26.04) and via product ID (archlinux:current:amd64:default)
ub_meta = fixture_image(_cm0, lambda: _cm0.image_fetch("ubuntu/26.04", catalog_url=ss_base_url, arch="amd64", download_fn=_ss_dl))
ub_json = json.loads((Path(env["LOCACHY_COMPUTE_BASE"]) / "images/ubuntu-26.04/image.json").read_text(encoding="utf-8"))
check("image: fetch by catalog alias verifies SHA-256 and records catalog-sha256 + computed sha256 + catalog metadata",
      ub_meta.get("name") == "ubuntu-26.04"
      and ub_json.get("verification") == "catalog-sha256"
      and ub_json.get("sha256") == ub_sha
      and ub_json.get("catalog_product") == "ubuntu:resolute:amd64:default"
      and ub_json.get("catalog_version") == "20260415_07:42"
      and ub_json.get("catalog_url") == ss_base_url
      and ub_meta.get("podman_image") == ub_sha,
      repr(ub_json))

# status --tsv includes verification and sha256_short on image rows, plus host_mem_bytes & host_cpus
r_st_ver = run_cli(COMPUTE, "status", "--tsv")
ub_status_line = next((l for l in r_st_ver.stdout.splitlines() if l.startswith("image\tubuntu-26.04\t")), "")
check("status: --tsv emits host_mem_bytes, host_cpus, and image verification, sha256_short, guest init (none in "
      "this sample) and catalog product columns",
      r_st_ver.returncode == 0
      and "meta\thost_mem_bytes\t" in r_st_ver.stdout
      and "meta\thost_cpus\t" in r_st_ver.stdout
      and ub_status_line.split("\t")[4:] == ["catalog-sha256", ub_sha[:12], "", "ubuntu:resolute:amd64:default"],
      f"line={ub_status_line!r}")
_cm0.image_remove("ubuntu-26.04")

arch_meta = fixture_image(_cm0, lambda: _cm0.image_fetch("archlinux:current:amd64:default", catalog_url=ss_base_url, arch="amd64", download_fn=_ss_dl))
check("image: fetch by exact product ID derives clean default name and records the verified archive",
      arch_meta.get("name") == "archlinux" and arch_meta.get("verification") == "catalog-sha256"
      and arch_meta.get("podman_image") == arch_sha,
      repr(arch_meta))
_cm0.image_remove("archlinux")

# Tampered tarball from catalog MUST be rejected and leave no image behind
def _ss_dl_tampered(url, dest, *, progress=False):
    if url.endswith("/streams/v1/index.json"):
        Path(dest).write_text(json.dumps(ss_index), encoding="utf-8")
    elif url.endswith("/streams/v1/images.json"):
        Path(dest).write_text(json.dumps(ss_images), encoding="utf-8")
    else:
        shutil.copyfile(tampered_tar, dest)

tamper_err = ""
try:
    _cm0.image_fetch("alpine/3.24", catalog_url=ss_base_url, arch="amd64", download_fn=_ss_dl_tampered)
except _cm0.ComputeError as exc:
    tamper_err = str(exc)
check("image: catalog fetch rejects tampered tarball (SHA-256 mismatch) and leaves no partial image",
      "SHA-256 mismatch" in tamper_err
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "images/alpine-3.24").exists(),
      tamper_err)

# Custom downloads without a checksum must be rejected before download/import.
unverified = ""
try:
    _cm0.image_fetch(None, name="url-unverified", url="https://example.invalid/custom.tar.xz", download_fn=_ss_dl)
except _cm0.ComputeError as exc:
    unverified = str(exc)
check("image: fetch --url without --sha256 is refused", "requires --sha256" in unverified, unverified)

userver_meta = fixture_image(_cm0, lambda: _cm0.image_fetch(
    None, name="url-verified", url="https://example.invalid/custom.tar.xz",
    sha256=alp_sha,
    download_fn=lambda url, dest, *, progress=False: shutil.copyfile(alp_tar, dest),
))
userver_json = json.loads((Path(env["LOCACHY_COMPUTE_BASE"]) / "images/url-verified/image.json").read_text(encoding="utf-8"))
check("image: fetch --url with matching --sha256 records verification='user-sha256'",
      userver_meta.get("verification") == "user-sha256" and userver_json.get("verification") == "user-sha256"
      and userver_json.get("sha256") == alp_sha,
      repr(userver_json))
_cm0.image_remove("url-verified")

bad_sha_err = ""
try:
    _cm0.image_fetch(
        None, name="bad-sha-img", url="https://example.invalid/rootfs.tar.xz",
        sha256="00" * 32, download_fn=lambda url, dest, *, progress=False: shutil.copyfile(alp_tar, dest),
    )
except _cm0.ComputeError as exc:
    bad_sha_err = str(exc)
check("image: fetch --url rejects bad --sha256 and leaves no partial image",
      "SHA-256 mismatch" in bad_sha_err
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "images/bad-sha-img").exists(), bad_sha_err)

# image import --sha256 verifies local tarball and rejects mismatch
imp_ok_json = image_metadata(_cm0, "imp-sha-ok", alp_tar)
r_imp_bad = run_cli(COMPUTE, "image", "import", "imp-sha-bad", str(alp_tar), "--sha256", "ff" * 32)
check("image: local import --sha256 records user-sha256 on match and rejects mismatch",
      imp_ok_json.get("verification") == "user-sha256"
      and imp_ok_json.get("sha256") == alp_sha
      and r_imp_bad.returncode != 0 and "SHA-256 mismatch" in r_imp_bad.stderr
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "images/imp-sha-bad").exists(),
      f"ok={imp_ok_json!r} bad={r_imp_bad.stderr!r}")
run_cli(COMPUTE, "image", "remove", "imp-sha-ok", check_rc=True)

http_err = ""
try:
    _cm0.image_fetch(None, name="http-img", url="http://example.invalid/rootfs.tar.xz", download_fn=_ss_dl)
except _cm0.ComputeError as exc:
    http_err = str(exc)
check("image: fetch refuses non-HTTPS URL", "https://" in http_err, http_err)

# _argv_is_compute_serve exact argv check (never substring match on unrelated args)
check("daemon-detect: _argv_is_compute_serve matches real serve argv and rejects unrelated commands mentioning 'serve'",
      _cm0._argv_is_compute_serve(["/usr/local/bin/locachy-compute", "serve", "--port", "27184"])
      and _cm0._argv_is_compute_serve(["python3", "/usr/local/bin/locachy-compute", "serve"])
      and not _cm0._argv_is_compute_serve(["/usr/local/bin/locachy-compute", "run", "env1", "--", "serve"])
      and not _cm0._argv_is_compute_serve(["grep", "locachy-compute", "serve"]))

# Env settings must not discard a writable root. This is a metadata fixture, not a running guest.
r_ng = run_cli(COMPUTE, "env", "create", "edit-me", "--image", "mini-ubuntu", "--no-gpu", "--net", "none")
check("env: create accepts --no-gpu cleanly", r_ng.returncode == 0, r_ng.stderr)
root_keep = Path(env["LOCACHY_COMPUTE_BASE"]) / "envs/edit-me/rootfs/keep.txt"
root_keep.parent.mkdir()
root_keep.write_text("installed-venv\n", encoding="utf-8")
r_set = run_cli(COMPUTE, "env", "set", "edit-me", "--gpu", "--net", "locachy-net",
                "--memory", "16G", "--cpu", "8", "--workdir", "/root")
r_st_tsv = run_cli(COMPUTE, "status", "--tsv")
edit_line = next((l for l in r_st_tsv.stdout.splitlines() if l.startswith("env\tedit-me\t")), "")
check("env: set updates gpu/net/memory/cpu/workdir in place, preserves the writable root, and reports settings in TSV",
      r_set.returncode == r_st_tsv.returncode == 0
      and root_keep.read_text(encoding="utf-8") == "installed-venv\n"
      and edit_line.split("\t") == [
          "env", "edit-me", "mini-ubuntu", "1", "locachy-net", "", "", "16G", "800000 100000", "/root",
          "0", "0", "", "", "",  # running, pid, since, connections, devices
          "0", "", "/sbin/init",  # autostart, autostart_error, guest init (the image's own, taken at create)
      ],
      f"rc={r_set.returncode} err={r_set.stderr!r} line={edit_line!r}")
run_cli(COMPUTE, "env", "remove", "edit-me", check_rc=True)

# 2. Data mount outside /home + security rejection of sensitive host paths
data_dir = OUT / "nvme-dataset"
data_dir.mkdir(parents=True)
(data_dir / "dataset.txt").write_text("train-batch-42\n", encoding="utf-8")

r = run_cli(COMPUTE, "env", "create", "bad-root", "--image", "mini-ubuntu", "--mount", "/:/hostroot:ro")
check("policy: mounting host '/' is refused", r.returncode != 0, r.stdout + r.stderr)

Path(env["LOCACHY_PEERS_DIR"]).mkdir(parents=True, exist_ok=True)
os.chmod(env["LOCACHY_PEERS_DIR"], 0o700)
r_peers = run_cli(COMPUTE, "env", "create", "bad-peers", "--image", "mini-ubuntu",
                  "--mount", f"{env['LOCACHY_PEERS_DIR']}:/stolen:ro")
check("policy: mounting peers directory is refused", r_peers.returncode != 0, r_peers.stdout + r_peers.stderr)
r_proc = run_cli(COMPUTE, "env", "create", "bad-proc", "--image", "mini-ubuntu", "--mount", "/proc:/hostproc:ro")
check("policy: mounting host /proc is refused", r_proc.returncode != 0, r_proc.stdout + r_proc.stderr)

r = run_cli(COMPUTE, "env", "create", "train0", "--image", "mini-ubuntu", "--net", "none",
            "--mount", f"{data_dir}:/data:rw", "--env", "EXP_NAME=run42")
check("env: create with external data mount succeeds", r.returncode == 0, r.stderr)


# An env's directory and record are the operator's alone (here the operator is this
# test's own uid, the one its containers map to root), after create, set and reset.
train0_dir = Path(env["LOCACHY_COMPUTE_BASE"]) / "envs/train0"
want_env = ((0o700, OPERATOR_UID), (0o600, OPERATOR_UID))
modes_create = (mode_owner(train0_dir), mode_owner(train0_dir / "env.json"))
r_mset = run_cli(COMPUTE, "env", "set", "train0", "--workdir", "/")
modes_set = (mode_owner(train0_dir), mode_owner(train0_dir / "env.json"))
r_mreset = run_cli(COMPUTE, "env", "reset", "train0")
modes_reset = (mode_owner(train0_dir), mode_owner(train0_dir / "env.json"))
check("modes: the env directory is 0700 and env.json 0600, both owned by the operator, after env create, "
      "env set and env reset",
      modes_create == want_env and r_mset.returncode == 0 and modes_set == want_env
      and r_mreset.returncode == 0 and modes_reset == want_env,
      f"want={want_env} create={modes_create} set={modes_set} reset={modes_reset} "
      f"err={r_mset.stderr + r_mreset.stderr!r}")

# Limits belong to the instance, not to a run or shell request.
for verb, limit, value in (("run", "--cpu", "2"), ("shell", "--memory", "1G")):
    refused = run_cli(COMPUTE, verb, "train0", limit, value, "--", "/bin/true")
    check(f"policy: {verb} {limit} points to instance settings, before launching Podman",
          refused.returncode != 0 and "apply to the instance" in refused.stderr, refused.stderr)
limit_set = run_cli(COMPUTE, "env", "set", "train0", "--cpu", "50000 100000", "--memory", "1G")
limit_bad = run_cli(COMPUTE, "env", "set", "train0", "--cpu", "0")
check("env: accepts an instance CPU quota and period, rejects zero and preserves the stored quota",
      limit_set.returncode == 0 and limit_bad.returncode != 0 and "cpu" in limit_bad.stderr.lower()
      and json.loads((train0_dir / "env.json").read_text()).get("cpu_max") == "50000 100000",
      limit_set.stderr + limit_bad.stderr)

# autostart: env.json's key is false when the env is created without the option (the
# default is written); --autostart on create and env set, and --no-autostart on env set.
run_cli(COMPUTE, "env", "create", "asdef", "--image", "mini-ubuntu", "--net", "none")
r_as_on = run_cli(COMPUTE, "env", "create", "asflag", "--image", "mini-ubuntu", "--net", "none", "--autostart")


def as_meta(name):
    try:
        return json.loads((Path(env["LOCACHY_COMPUTE_BASE"]) / "envs" / name / "env.json").read_text())
    except (OSError, ValueError):
        return {}


as_def = as_meta("asdef").get("autostart")
as_created = as_meta("asflag").get("autostart")
r_as_off = run_cli(COMPUTE, "env", "set", "asflag", "--no-autostart")
as_off = as_meta("asflag").get("autostart")
r_as_back = run_cli(COMPUTE, "env", "set", "asflag", "--autostart")
as_back = as_meta("asflag").get("autostart")
check("autostart: env.json autostart is false by default, --autostart on create sets it true, and env set "
      "--no-autostart and --autostart change it",
      as_def is False and r_as_on.returncode == 0 and as_created is True
      and r_as_off.returncode == 0 and as_off is False and r_as_back.returncode == 0 and as_back is True,
      f"default={as_def!r} create={r_as_on.stderr!r}:{as_created!r} off={r_as_off.stderr!r}:{as_off!r} "
      f"back={r_as_back.stderr!r}:{as_back!r}")
run_cli(COMPUTE, "env", "remove", "asdef")
run_cli(COMPUTE, "env", "remove", "asflag")

# Host data mounts are read-only unless ':rw' is given; a writable bind of a host path
# that another env already binds writable is refused (a read-only bind is allowed).
shared_rw = OUT / "shared-rw"
shared_rw.mkdir()
r_wa = run_cli(COMPUTE, "env", "create", "wr-a", "--image", "mini-ubuntu", "--net", "none",
               "--mount", f"{shared_rw}:/shared:rw")
r_wb = run_cli(COMPUTE, "env", "create", "wr-b", "--image", "mini-ubuntu", "--net", "none",
               "--mount", f"{shared_rw}:/other:rw")
r_wc = run_cli(COMPUTE, "env", "create", "wr-c", "--image", "mini-ubuntu", "--net", "none",
               "--mount", f"{shared_rw}:/other")
check("mount: a writable bind of a host path another env binds writable is refused; read-only is allowed",
      r_wa.returncode == 0 and r_wb.returncode != 0 and "already mounted writable by env 'wr-a'" in r_wb.stderr
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "envs/wr-b").exists() and r_wc.returncode == 0,
      f"a={r_wa.stderr!r} b_rc={r_wb.returncode} b={r_wb.stderr!r} c={r_wc.stderr!r}")
wc_meta = json.loads(r_wc.stdout) if r_wc.returncode == 0 else {}
check("mount: a host mount without ':rw' defaults to read-only in metadata",
      [m.get("mode") for m in wc_meta.get("mounts", [])] == ["ro"], repr(wc_meta))
for wr_env in ("wr-a", "wr-c"):
    run_cli(COMPUTE, "env", "remove", wr_env, check_rc=True)

# The instance's own /proc and /sys are never mount or device targets.
bad_targets = []
for opt, spec in (("--mount", f"{OUT}:/proc/x"), ("--mount", f"{OUT}:/sys/kernel/x"),
                  ("--mount", f"{OUT}://proc/./x"), ("--device", "/dev/null:/proc/x"),
                  ("--device", "/dev/null:/sys/x"), ("--device", "/dev/null:/sys")):
    r_t = run_cli(COMPUTE, "env", "create", "bad-target", "--image", "mini-ubuntu", "--net", "none", opt, spec)
    target = spec.split(":", 1)[1]
    if r_t.returncode == 0 or target not in r_t.stderr or (Path(env["LOCACHY_COMPUTE_BASE"]) / "envs/bad-target").exists():
        bad_targets.append(f"{opt} {spec}: rc={r_t.returncode} {r_t.stderr.strip()!r}")
        run_cli(COMPUTE, "env", "remove", "bad-target")
check("policy: --mount and --device targets under /proc or /sys are refused with a reason naming them",
      not bad_targets, "; ".join(bad_targets))

# 4c. Per-env device passthrough (env create --device HOST[:CONTAINER]): character
# devices only, bound at instance start with the CDI device-node lines.
r_dev_file = run_cli(COMPUTE, "env", "create", "dev-bad", "--image", "mini-ubuntu", "--net", "none",
                     "--device", f"{tar_path}:/dev/not-a-device")
r_dev_none = run_cli(COMPUTE, "env", "create", "dev-bad", "--image", "mini-ubuntu", "--net", "none",
                     "--device", "/dev/no-such-device")
check("device: a regular file or a missing path is refused as --device and no env is made",
      r_dev_file.returncode != 0 and "not a character device" in r_dev_file.stderr
      and r_dev_none.returncode != 0 and "/dev/no-such-device" in r_dev_none.stderr
      and not (Path(env["LOCACHY_COMPUTE_BASE"]) / "envs/dev-bad").exists(),
      r_dev_file.stderr + r_dev_none.stderr)
r_dev = run_cli(COMPUTE, "env", "create", "dev-env", "--image", "mini-ubuntu", "--net", "none",
                "--device", "/dev/zero:/dev/compute-test-zero")
check("device: --device /dev/zero:/dev/compute-test-zero persists the requested host and guest nodes",
      r_dev.returncode == 0
      and json_of(r_dev).get("devices") == [{"host": "/dev/zero", "path": "/dev/compute-test-zero"}],
      r_dev.stdout + r_dev.stderr)
run_cli(COMPUTE, "env", "remove", "dev-env", check_rc=True)

# /etc/subuid-format files read by the same code the launcher's checks use.
idmod = _cm0
me = str(os.getuid())
big, small = OUT / "subuid-big", OUT / "subuid-small"
big.write_text(f"someone-else:100000:65536\n{me}:200000:131072\n{me}:400000:65536\n", encoding="utf-8")
small.write_text(f"{me}:300000:1000\n{me}:500000:65536\n", encoding="utf-8")
outside = ""
try:
    idmod._container_to_host(131073, 1000, 200000, 131072)
except idmod.ComputeError as exc:
    outside = str(exc)
check("subids: the first range is used whole (131072 ids), a too small first range is refused, container ids "
      "map up to the range's size",
      idmod._subid_range(str(big), os.getuid()) == (200000, 131072)
      and idmod._subid_start(str(big), os.getuid()) == 200000
      and idmod._subid_range(str(small), os.getuid()) == (300000, 1000)
      and idmod._subid_start(str(small), os.getuid()) is None
      and idmod._container_to_host(70000, 1000, 200000, 131072) == 269999
      and "0-131072" in outside,
      f"big={idmod._subid_range(str(big), os.getuid())} small={idmod._subid_range(str(small), os.getuid())} {outside!r}")

# 5. GPU passthrough through CDI specs (vendor-neutral): parsing, precedence, selection, injection
import importlib.machinery as _imach
import importlib.util as _iutil
_cloader = _imach.SourceFileLoader("locachy_compute_mod", COMPUTE)
_cmod = _iutil.module_from_spec(_iutil.spec_from_loader("locachy_compute_mod", _cloader))
_cloader.exec_module(_cmod)

cdi_lo = OUT / "cdi-etc"
cdi_hi = OUT / "cdi-run"
cdi_lo.mkdir()
cdi_hi.mkdir()
fake_lib_dir = OUT / "fake-gpu-host/lib"
fake_lib_dir.mkdir(parents=True)
(fake_lib_dir / "libfakegpu.so.1").write_text("FAKE-GPU-LIB\n", encoding="utf-8")
(OUT / "fake-gpu-host/share").mkdir()
(OUT / "fake-gpu-host/share/profile.txt").write_text("FAKE-GPU-DATA\n", encoding="utf-8")
spec_lo = {
    "cdiVersion": "0.6.0",
    "kind": "example.test/gpu",
    "containerEdits": {"env": ["FAKE_GPU_SPEC=low"]},
    "devices": [
        {"name": "0", "containerEdits": {"deviceNodes": [{"path": "/dev/fakegpu0", "hostPath": "/dev/null"}]}},
        {"name": "all", "containerEdits": {"deviceNodes": [{"path": "/dev/fakegpu0", "hostPath": "/dev/null"}],
                                           "env": ["FAKE_GPU_ALL=low"]}},
    ],
}
(cdi_lo / "example.json").write_text(json.dumps(spec_lo), encoding="utf-8")
# The same device names in the higher-priority directory replace /etc/cdi's (CDI spec).
spec_hi_yaml = f"""cdiVersion: "0.6.0"
kind: example.test/gpu
containerEdits:
  env:
    - FAKE_GPU_SPEC=high
  mounts:
    - hostPath: {fake_lib_dir}/libfakegpu.so.1
      containerPath: /usr/lib/fakegpu/libfakegpu.so.1
      options: [ro, nosuid, nodev, bind]
    - hostPath: {OUT}/fake-gpu-host/share
      containerPath: /usr/share/fakegpu
      options: [ro, rbind]
    - hostPath: {OUT}/fake-gpu-host/share/profile.txt
      containerPath: /var/run/fakegpu/profile.txt
      options: [ro, bind]
    - hostPath: {OUT}/fake-gpu-host/share
      containerPath: /run/fakegpu/share
      options: [ro, rbind]
  hooks:
    - hookName: createContainer
      path: /usr/bin/fake-cdi-hook
      args: [fake-cdi-hook, update-ldcache]
devices:
  - name: all
    containerEdits:
      deviceNodes:
        - path: /dev/fakegpu0
          hostPath: /dev/zero
        - path: /dev/fakegpu-ctl
          hostPath: /dev/null
      env:
        - FAKE_GPU_ALL=high
"""
(cdi_hi / "example.yaml").write_text(spec_hi_yaml, encoding="utf-8")
(cdi_hi / "other.json").write_text(json.dumps({
    "cdiVersion": "0.6.0", "kind": "example.test/nic",
    "devices": [{"name": "eth", "containerEdits": {"env": ["NOT_A_GPU=1"]}}]}), encoding="utf-8")
(cdi_hi / "broken.json").write_text("{not json", encoding="utf-8")

os.environ["LOCACHY_COMPUTE_CDI_DIRS"] = f"{cdi_lo}:{cdi_hi}"
try:
    have_yaml = True
    try:
        import yaml  # noqa: F401
    except ImportError:
        have_yaml = False
    found = _cmod.discover_cdi_devices()
    names = [d["name"] for d in found["devices"]]
    chosen = [d["name"] for d in _cmod.select_gpu_devices(found["devices"])]
    if have_yaml:
        check("cdi: JSON and YAML specs parse; a later directory's device replaces an earlier one; broken spec reported",
              names == ["example.test/gpu=0", "example.test/gpu=all", "example.test/nic=eth"]
              and chosen == ["example.test/gpu=all"]
              and any("broken.json" in e for e in found["errors"])
              and next(d for d in found["devices"] if d["name"] == "example.test/gpu=all")["origin"].endswith("example.yaml"),
              f"names={names} chosen={chosen} errors={found['errors']}")
        edits = _cmod.resolve_gpu_edits()
        check("cdi diagnostics: merge spec-level and device edits (the runtime owns application and hooks)",
              sorted(edits["env"]) == ["FAKE_GPU_ALL=high", "FAKE_GPU_SPEC=high"]
              and {d["path"]: d["host"] for d in edits["devices"]} == {"/dev/fakegpu0": "/dev/zero", "/dev/fakegpu-ctl": "/dev/null"}
              and {m["path"]: (m["ro"], m["rbind"]) for m in edits["mounts"]}
              == {"/usr/lib/fakegpu/libfakegpu.so.1": (True, False), "/usr/share/fakegpu": (True, True),
                  "/var/run/fakegpu/profile.txt": (True, False), "/run/fakegpu/share": (True, True)}
              and any("broken.json" in x for x in edits["skipped"]),
              repr(edits))
    else:
        print("SKIP: cdi YAML spec: python-yaml not installed", flush=True)
    bad_errs = []
    for bad in ({"cdiVersion": "0.6.0", "kind": "nokind", "devices": [{"name": "0"}]},
                {"cdiVersion": "0.6.0", "kind": "a.b/gpu", "devices": [{"name": "0", "containerEdits": {
                    "mounts": [{"hostPath": "/x", "containerPath": "/../etc", "options": ["bind"]}]}}]},
                {"cdiVersion": "0.6.0", "kind": "a.b/gpu", "devices": [{"name": "0", "containerEdits": {
                    "deviceNodes": [{"path": "relative"}]}}]}):
        try:
            _cmod.parse_cdi_spec(bad, "bad")
            bad_errs.append(f"accepted {bad}")
        except _cmod.ComputeError:
            pass
    check("cdi: invalid kind, '..' container paths and relative device paths are refused", not bad_errs, repr(bad_errs))

    for kind, edit, key, source, allowed, target in (
        ("mounts", "mounts", "containerPath", "/sys/kernel", "/sys-data", "/sys/x"),
        ("deviceNodes", "devices", "path", "/proc/self/fd/0", "/dev/example", "/proc"),
    ):
        item = {"hostPath": source, key: allowed}
        dev = {"name": "0", "containerEdits": {kind: [item]}}
        spec = {"cdiVersion": "0.6.0", "kind": "a.b/gpu", "devices": [dev]}
        edits = _cmod.parse_cdi_spec(spec)[0]["edits"][edit]
        check(f"cdi: {kind} host paths are not subject to the container target policy",
              len(edits) == 1 and edits[0]["host"] == source and edits[0]["path"] == allowed, repr(edits))
        item[key] = target
        err = ""
        try:
            _cmod.parse_cdi_spec(spec)
        except _cmod.ComputeError as exc:
            err = str(exc)
        check(f"cdi: {kind} refuses reserved container target {target}", target in err and "stay as mounted" in err, err)

    os.environ["LOCACHY_COMPUTE_CDI_DIRS"] = str(OUT / "no-such-cdi")
    nospec_err = ""
    try:
        _cmod.resolve_gpu_edits()
    except _cmod.ComputeError as exc:
        nospec_err = str(exc)
    check("cdi: --gpu without any CDI GPU spec fails closed and says where specs go (no vendor path guessed)",
          "CDI GPU specification" in nospec_err and "no-such-cdi" in nospec_err, nospec_err)
    stale = OUT / "cdi-stale"
    stale.mkdir()
    (stale / "s.json").write_text(json.dumps({"cdiVersion": "0.6.0", "kind": "example.test/gpu", "devices": [
        {"name": "all", "containerEdits": {"deviceNodes": [{"path": "/dev/gone0", "hostPath": "/dev/no-such-gpu"}]}}]}),
        encoding="utf-8")
    os.environ["LOCACHY_COMPUTE_CDI_DIRS"] = str(stale)
    stale_err = ""
    try:
        _cmod.resolve_gpu_edits()
    except _cmod.ComputeError as exc:
        stale_err = str(exc)
    check("cdi: a spec device node missing on the host fails the launch with its path (never a silent CPU run)",
          "/dev/no-such-gpu" in stale_err and "missing" in stale_err, stale_err)
finally:
    os.environ.pop("LOCACHY_COMPUTE_CDI_DIRS", None)

# Launch policy without executing Podman. See the separate engine check for real
# namespaces, the guest PID 1, and the actual mounted/writable root.
run_cli(COMPUTE, "env", "set", "train0", "--init", "/sbin/guest-init", check_rc=True)
launch, launch_argv, *_ = _cmod._prepare_instance("train0", _cmod.LaunchOverrides())
check("Podman launch policy: explicit guest init, isolated network, local image and data bind",
      json.loads(launch_argv[launch_argv.index("--entrypoint") + 1]) == ["/sbin/guest-init"]
      and launch_argv[launch_argv.index("--network") + 1] == "none"
      and launch_argv[-1] == mini_meta["podman_image"] and "--pull=never" in launch_argv
      and f"{data_dir}:/data:rw,rprivate" in launch_argv and "EXP_NAME=run42" in launch_argv
      and launch["rw_mounts"] == [str(data_dir)], repr(launch_argv))
run_cli(COMPUTE, "env", "create", "no-init", "--image", "mini-ubuntu", "--net", "none", check_rc=True)
# A rootfs env whose guest init was cleared afterwards (env set --init '') is refused at start.
run_cli(COMPUTE, "env", "set", "no-init", "--init", "", check_rc=True)
for name, overrides, expected in (
        ("no-init", _cmod.LaunchOverrides(), "--init"),
        ("train0", _cmod.LaunchOverrides(net="locachy-net"), "lcomp-missing-net is not active")):
    os.environ["LOCACHY_COMPUTE_NETNS"] = "lcomp-missing-net"
    error = ""
    try:
        _cmod._prepare_instance(name, overrides)
    except _cmod.ComputeError as exc:
        error = str(exc)
    finally:
        os.environ.pop("LOCACHY_COMPUTE_NETNS")
    check(f"Podman launch policy: refuses {name} with {expected}", expected in error, error)

wildcard = run_cli(COMPUTE, "serve", "--bind", "0.0.0.0", "--port", "27189")
check("serve: wildcard bind 0.0.0.0 is refused",
      wildcard.returncode != 0 and "wildcard" in wildcard.stderr, wildcard.stderr)

# 6. KVM micro-VM overlay + QEMU argv generation (virtiofs is the only share transport)
if shutil.which("qemu-img"):
    base_qcow = OUT / "base.qcow2"
    subprocess.run(["qemu-img", "create", "-f", "qcow2", str(base_qcow), "64M"], check=True, capture_output=True)
    r = run_cli(COMPUTE, "vm", "create", "expvm", "--disk", str(base_qcow), "--memory-mb", "1024", "--cpus", "2",
                "--share", f"{data_dir}:datasets", "--net", "user")
    check("vm: create qcow2 CoW overlay succeeds", r.returncode == 0, r.stderr)
    r_cmd = run_cli(COMPUTE, "vm", "cmd", "expvm", "--json")
    argv = json.loads(r_cmd.stdout) if r_cmd.returncode == 0 else []
    argv_s = " ".join(argv)
    check("vm: default share backend uses virtiofs (memfd share=on + vhost-user-fs-pci) with q35, virtio disk, no display",
          "-display" in argv and "none" in argv
          and "memory-backend-memfd,id=mem,size=1024M,share=on" in argv_s
          and "memory-backend=mem" in argv_s
          and "vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=datasets" in argv_s,
          str(argv))
    r_9p = run_cli(COMPUTE, "vm", "create", "expvm9p", "--disk", str(base_qcow), "--memory-mb", "512", "--cpus", "1",
                   "--share", f"{data_dir}:datasets:ro", "--share-backend", "9p", "--net", "none")
    check("vm: one share mechanism only: --share-backend (9p) is not accepted",
          r_9p.returncode != 0 and "--share-backend" in r_9p.stderr and not (OUT / "compute-base" / "vms" / "expvm9p").exists(),
          r_9p.stdout + r_9p.stderr)
    r_rst = run_cli(COMPUTE, "vm", "reset", "expvm")
    check("vm: reset recreates clean qcow2 overlay", r_rst.returncode == 0, r_rst.stderr)
    # vm start creates the VM's run directory 0700 whatever the umask; a stub QEMU that
    # exits at once leaves the directory behind to inspect. The cgroup root is the test's.
    r_sv = run_cli(COMPUTE, "vm", "create", "startvm", "--disk", str(base_qcow), "--memory-mb", "256", "--cpus", "1",
                   "--net", "none")
    stub_dir = OUT / "qemu-exit-stub"
    stub_dir.mkdir(exist_ok=True)
    (stub_dir / "qemu-system-x86_64").write_text("#!/bin/sh\nexit 3\n", encoding="utf-8")
    os.chmod(stub_dir / "qemu-system-x86_64", 0o755)
    old_umask = os.umask(0)
    try:
        r_st = subprocess.run(["python3", COMPUTE, "vm", "start", "startvm"], capture_output=True, text=True,
                              timeout=60, env=dict(env, PATH=f"{stub_dir}:{env.get('PATH', '')}",
                                                   LOCACHY_COMPUTE_CGROUP=str(OUT / "vm-cgroup")))
    finally:
        os.umask(old_umask)
    start_rdir = RUN / "compute-run" / "vm-startvm"
    start_mode = start_rdir.stat().st_mode & 0o777 if start_rdir.is_dir() else None
    check("vm: vm start creates the VM's run directory 0700",
          r_sv.returncode == 0 and r_st.returncode != 0 and "exited immediately" in r_st.stderr
          and start_mode == 0o700,
          f"create={r_sv.returncode} start={r_st.returncode} mode={start_mode} err={r_sv.stderr + r_st.stderr}")
else:
    print("SKIP: qemu-img not installed; skipping VM overlay test", flush=True)

# 7. mTLS HTTPS Control Plane: fail-closed -> paired OK -> wrong scope rejected -> unpaired rejected -> revoked rejected
# Start server BEFORE any peer is paired (should fail closed!)
ready_file = OUT / "serve-ready.json"
port = 27400 + (os.getpid() % 1000)
srv = subprocess.Popen(
    ["python3", COMPUTE, "serve", "--port", str(port), "--bind", "127.0.0.1", "--allow-loopback-test", "--ready-file", str(ready_file)],
    env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)
try:
    check("mtls: server binds and writes ready marker", wait_path(ready_file, 5))

    # Create rogue client cert (NOT paired)
    rogue_dir = OUT / "rogue-creds"
    rogue_dir.mkdir()
    subprocess.run([
        "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
        "-nodes", "-days", "1", "-subj", "/CN=rogue",
        "-keyout", str(rogue_dir / "client-key.pem"), "-out", str(rogue_dir / "client-cert.pem"),
    ], check=True, capture_output=True)
    shutil.copy2(Path(env["LOCACHY_PEERS_DIR"]) / "host-cert.pem", rogue_dir / "host-cert.pem")
    host_meta = json.loads((Path(env["LOCACHY_PEERS_DIR"]) / "host.json").read_text())
    (rogue_dir / "peer.json").write_text(json.dumps({"host_cert_sha256": host_meta["host_cert_sha256"]}))

    # With 0 paired peers, rogue MUST fail closed
    r = run_cli(COMPUTE, "remote", "--creds-dir", str(rogue_dir), "--host", "127.0.0.1", "--port", str(port), "health")
    check("mtls: fails closed when 0 peers paired", r.returncode != 0, r.stdout + r.stderr)

    # Pair an extdisplay-only peer (has cert, wrong scope) -> MUST be rejected for compute
    ext_only_dir = OUT / "ext-only-creds"
    r = run_cli(PAIR, "add", "--yes", "--name", "DisplayOnly", "--scope", "extdisplay", "--cert-file", str(rogue_dir / "client-cert.pem"), "--out-dir", str(ext_only_dir))
    shutil.copy2(rogue_dir / "client-key.pem", ext_only_dir / "client-key.pem")
    r_ext = run_cli(COMPUTE, "remote", "--creds-dir", str(ext_only_dir), "--host", "127.0.0.1", "--port", str(port), "health")
    check("mtls: extdisplay-only peer is refused by compute API", r_ext.returncode != 0, r_ext.stdout + r_ext.stderr)

    # Pair a real compute peer
    mac_dir = OUT / "mac-creds"
    r = run_cli(PAIR, "add", "--yes", "--name", "WorkMac", "--scope", "compute", "--out-dir", str(mac_dir), check_rc=True)

    # Paired peer succeeds!
    r_h = run_cli(COMPUTE, "remote", "--creds-dir", str(mac_dir), "--host", "127.0.0.1", "--port", str(port), "health")
    hdata = json.loads(r_h.stdout) if r_h.returncode == 0 else {}
    env_count = len(json_of(run_cli(COMPUTE, "env", "list", "--json")) or [])
    check("mtls: paired compute peer authenticates and reads /v1/health (its env count is the node's)",
          r_h.returncode == 0 and hdata.get("peer_name") == "WorkMac" and env_count > 0
          and hdata.get("envs") == env_count,
          f"envs={env_count} " + r_h.stdout + r_h.stderr)

    # Unpaired rogue STILL rejected even now that a valid peer exists
    r_rogue = run_cli(COMPUTE, "remote", "--creds-dir", str(rogue_dir), "--host", "127.0.0.1", "--port", str(port), "health")
    check("mtls: unpaired client cert is rejected", r_rogue.returncode != 0, r_rogue.stdout + r_rogue.stderr)

    # This TLS fixture does not execute a guest. Exercise the authenticated env
    # reset on a stopped instance and check requests refused before engine launch.
    rr = run_cli(COMPUTE, "remote", "--creds-dir", str(mac_dir), "--host", "127.0.0.1", "--port", str(port),
                 "reset", "train0")
    check("mtls: a paired peer can reset a stopped env", rr.returncode == 0, rr.stdout + rr.stderr)

    # A peer never sets what the instance is: its gpu and net must match the env's own
    # settings (refused before anything starts) or the running instance's.
    def peer_job(body):
        try:
            return _cm0.remote_request(mac_dir, "127.0.0.1", port, "POST", "/v1/jobs", body)
        except (OSError, ssl.SSLError, _cm0.ComputeError) as exc:
            return 0, {"error": f"request failed: {exc}"}

    run_cli(COMPUTE, "env", "create", "netsys", "--image", "mini-ubuntu", "--net", "locachy-net", check_rc=True)
    p_net = peer_job({"env": "netsys", "command": ["/bin/true"], "net": "none"})
    p_gpu = peer_job({"env": "netsys", "command": ["/bin/true"], "gpu": True})
    p_mount = peer_job({"env": "netsys", "command": ["/bin/true"], "mounts": [str(data_dir)]})
    check("peer: a peer's net or gpu that differs from a stopped env's settings, or peer host mounts, are refused",
          all(res[0] == 400 for res in (p_net, p_gpu, p_mount))
          and all("must match" in str(res[1].get("error")) for res in (p_net, p_gpu))
          and "node operator" in str(p_mount[1].get("error")),
          f"net={p_net!r} gpu={p_gpu!r} mounts={p_mount!r}")


    # Revoke peer -> subsequent mTLS request MUST fail immediately (without restarting server!)
    run_cli(PAIR, "revoke", "WorkMac", check_rc=True)
    r_after = run_cli(COMPUTE, "remote", "--creds-dir", str(mac_dir), "--host", "127.0.0.1", "--port", str(port), "health")
    check("mtls: revoked peer is rejected immediately without daemon restart", r_after.returncode != 0, r_after.stdout + r_after.stderr)
finally:
    srv.terminate()
    try:
        srv.wait(timeout=10)
    except subprocess.TimeoutExpired:
        srv.kill()
        srv.wait()
# A stopped service leaves no control socket: a later run never asks a dead one.
check("serve: SIGTERM ends the service and removes its control socket",
      srv.returncode == 0 and not (RUN / "compute-run" / "control").exists(),
      f"exit={srv.returncode} socket={(RUN / 'compute-run' / 'control').exists()}")

# The live compute-client bind check requires the isolated network fixture.
if MODE == "network":
    # 8. compute-client (the service launcher): nsenter --net enters locachy-net and keeps
    # the mount namespace (so the host /sys/fs/cgroup is unchanged); it serves on tailscale0.
    mnt_here = os.readlink("/proc/self/ns/mnt")
    nsenter_mnt = subprocess.run(["nsenter", "--net=/run/netns/locachy-net", "readlink", "/proc/self/ns/mnt"],
                                 capture_output=True, text=True, timeout=20)
    check("compute-client: nsenter --net keeps the mount namespace (host /sys/fs/cgroup preserved)",
          nsenter_mnt.returncode == 0 and nsenter_mnt.stdout.strip() == mnt_here, nsenter_mnt.stdout + nsenter_mnt.stderr)
    nsenter_net = subprocess.run(["nsenter", "--net=/run/netns/locachy-net", "readlink", "/proc/self/ns/net"],
                                 capture_output=True, text=True, timeout=20)
    check("compute-client: /run/netns/locachy-net is the namespace the service enters",
          nsenter_net.returncode == 0 and nsenter_net.stdout.strip() == os.readlink("/proc/self/ns/net"), nsenter_net.stdout)

    r_cc = run_cli(PAIR, "add", "--yes", "--name", "ClusterMac", "--scope", "compute", "--out-dir", str(OUT / "cluster-creds"), check_rc=True)
    cc_env = dict(env)
    cc_env.update({
        "LOCACHY_COMPUTE_NETNS": "locachy-net",
        "LOCACHY_COMPUTE_BIN": COMPUTE,
        "LOCACHY_COMPUTE_BASE": str(OUT / "cc-base"),
        "LOCACHY_COMPUTE_RUN": str(RUN / "cc-run"),
        "LOCACHY_COMPUTE_RC": str(OUT / "no-rc.conf"),
    })
    cc_env["LOCACHY_COMPUTE_CGROUP"] = str(OUT / "cc-cgroups")
    cc = subprocess.Popen(["bash", str(SRC / "link" / "compute-client")], env=cc_env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        health = None
        for _ in range(100):
            if cc.poll() is not None:
                break
            rh = run_cli(COMPUTE, "remote", "--creds-dir", str(OUT / "cluster-creds"), "--host", "100.64.0.1",
                         "--port", "27184", "health")
            if rh.returncode == 0:
                health = json.loads(rh.stdout)
                break
            time.sleep(0.1)
        check("compute-client: serves mTLS health on tailscale0 inside locachy-net",
              health is not None and health.get("peer_name") == "ClusterMac",
              f"exit={cc.poll()} err={cc.stderr.read() if cc.poll() is not None else ''}")
        check("compute-client: wildcard is never bound (only the tailscale0 address answers)",
              run_cli(COMPUTE, "remote", "--creds-dir", str(OUT / "cluster-creds"), "--host", "127.0.0.1",
                      "--port", "27184", "health").returncode != 0)
        cc_run_mode = (RUN / "cc-run").stat().st_mode & 0o777 if (RUN / "cc-run").is_dir() else None
        check("compute-client: the run directory is 0711 (a VM app's uid reaches its own vm-NAME)",
              cc_run_mode == 0o711, f"mode={oct(cc_run_mode) if cc_run_mode is not None else 'missing'}")
    finally:
        cc.terminate()
        try:
            cc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            cc.kill()
            cc.wait()

# 9. Storage volume binding (--volume) and compute_storage routing (fail-closed)
storage_root = OUT / "srv-storage"
volumes_file = OUT / "volumes.json"
rc_storage = OUT / "storage-rc.conf"
for vname in ("vol-shared", "vol-compute", "vol-data"):
    mp = storage_root / vname
    mp.mkdir(parents=True, exist_ok=True)
    (mp / "marker.txt").write_text(f"from-{vname}\n", encoding="utf-8")

volumes_file.write_text(
    json.dumps(
        {
            "schema": 1,
            "volumes": [
                {
                    "name": "vol-shared",
                    "topology": "single",
                    "fs": "ext4",
                    "raid": "",
                    "role": "shared",
                    "encrypt": "none",
                    "auto_mount": True,
                    "fs_uuid": "11111111-1111-1111-1111-111111111111",
                    "members": [{"part_uuid": "aaaa1111-1111-1111-1111-111111111111", "luks_uuid": "", "mapper": "", "keyfile": ""}],
                    "mount_options": "",
                    "created_at": "2026-11-24T00:00:00Z",
                },
                {
                    "name": "vol-compute",
                    "topology": "single",
                    "fs": "btrfs",
                    "raid": "",
                    "role": "compute",
                    "encrypt": "none",
                    "auto_mount": True,
                    "fs_uuid": "22222222-2222-2222-2222-222222222222",
                    "members": [{"part_uuid": "aaaa2222-2222-2222-2222-222222222222", "luks_uuid": "", "mapper": "", "keyfile": ""}],
                    "mount_options": "",
                    "created_at": "2026-11-24T00:00:00Z",
                },
                {
                    "name": "vol-data",
                    "topology": "single",
                    "fs": "ext4",
                    "raid": "",
                    "role": "data",
                    "encrypt": "none",
                    "auto_mount": True,
                    "fs_uuid": "33333333-3333-3333-3333-333333333333",
                    "members": [{"part_uuid": "aaaa3333-3333-3333-3333-333333333333", "luks_uuid": "", "mapper": "", "keyfile": ""}],
                    "mount_options": "",
                    "created_at": "2026-11-24T00:00:00Z",
                },
            ],
        },
        indent=2,
    ),
    encoding="utf-8",
)

vol_env = dict(env)
vol_env["LOCACHY_VOLUMES_FILE"] = str(volumes_file)
vol_env["LOCACHY_STORAGE_ROOT"] = str(storage_root)
mountinfo = OUT / "storage.mountinfo"


def set_mounted_volumes(*names):
    # The real storage parser reads these mount records. This only asserts
    # routing, validation and VM configuration; it does not mount volumes.
    def escape(path):
        return str(path).replace("\\", r"\134").replace(" ", r"\040").replace("\t", r"\011")

    mountinfo.write_text("1 0 0:1 / / rw - tmpfs tmpfs rw\n" + "".join(
        f"{i} 1 0:{i} / {escape(storage_root / name)} rw,nosuid,nodev - tmpfs tmpfs rw\n"
        for i, name in enumerate(names, 20)), encoding="utf-8")


set_mounted_volumes("vol-shared", "vol-compute", "vol-data")
vol_env["LOCACHY_STORAGE_MOUNTINFO"] = str(mountinfo)


def run_vol_cli(*args, extra_env=None):
    e = dict(vol_env)
    if extra_env:
        e.update(extra_env)
    return subprocess.run(["python3", COMPUTE, *args], env=e, capture_output=True, text=True, timeout=60)

# --volume rejects data-only volume at env create AND at run time AND via raw --mount
r_data_env = run_vol_cli("env", "create", "bad-data-vol", "--image", "mini-ubuntu", "--net", "none", "--volume", "vol-data")
check("storage: --volume refuses data-only volume at env create",
      r_data_env.returncode != 0 and "data" in r_data_env.stderr, r_data_env.stdout + r_data_env.stderr)

# Run-time option resolution is exercised without starting a guest.
volume_error = ""
with patch.dict(os.environ, vol_env):
    try:
        _cmod._prepare_instance("train0", _cmod.LaunchOverrides(volumes=["vol-data:/v:ro"]))
    except _cmod.ComputeError as exc:
        volume_error = str(exc)
check("storage fixture: launch option resolution refuses a data-only volume",
      "role" in volume_error and "vol-data" in volume_error, volume_error)

r_data_mnt = run_vol_cli("env", "create", "bad-data-mnt", "--image", "mini-ubuntu", "--net", "none",
                         "--mount", f"{storage_root / 'vol-data'}:/stolen:ro")
check("storage: raw --mount into data-only /srv/storage volume is refused",
      r_data_mnt.returncode != 0 and "data-only" in r_data_mnt.stderr, r_data_mnt.stdout + r_data_mnt.stderr)

# --volume succeeds for shared (default target /volumes/<name>) and compute (custom target + ro)
r_sv = run_vol_cli("env", "create", "volenv", "--image", "mini-ubuntu", "--net", "none",
                   "--volume", "vol-shared", "--volume", "vol-compute:/scratch:ro")
check("storage: env create with shared + compute --volume succeeds", r_sv.returncode == 0, r_sv.stderr)

vol_set = run_vol_cli("env", "set", "volenv", "--init", "/sbin/guest-init")
with patch.dict(os.environ, vol_env):
    vol_launch, vol_args, *_ = _cmod._prepare_instance("volenv", _cmod.LaunchOverrides())
check("storage fixture: launch plan uses shared rw and compute ro mounts at their declared targets",
      vol_set.returncode == 0 and str(storage_root / "vol-shared") in vol_launch["rw_mounts"]
      and f"{storage_root / 'vol-shared'}:/volumes/vol-shared:rw,rprivate" in vol_args
      and f"{storage_root / 'vol-compute'}:/scratch:ro,rprivate" in vol_args,
      vol_set.stderr + repr(vol_args))


# compute_storage routes compute_base() onto the mounted volume and FAILS CLOSED when unmounted
rc_storage.write_text('compute_storage="vol-compute"\n', encoding="utf-8")
cs_env = dict(vol_env)
cs_env.pop("LOCACHY_COMPUTE_BASE", None)
cs_env["LOCACHY_COMPUTE_RC"] = str(rc_storage)

r_cs_info = subprocess.run(["python3", COMPUTE, "storage", "--json"], env=cs_env, capture_output=True, text=True, timeout=30)
cs_data = json.loads(r_cs_info.stdout) if r_cs_info.returncode == 0 else {}
expected_cs_base = str(storage_root / "vol-compute" / "locachy-compute")
check("storage: compute_storage routes compute_base() to mounted compute volume",
      r_cs_info.returncode == 0
      and cs_data.get("storage_volume") == "vol-compute"
      and cs_data.get("compute_base") == expected_cs_base
      and (storage_root / "vol-compute" / "locachy-compute" / "images").is_dir(),
      r_cs_info.stdout + r_cs_info.stderr)

with patch.dict(os.environ, cs_env, clear=True):
    vol_img = image_metadata(_cm0, "vol-img", tar_path)
check("storage fixture: verified image metadata is stored on the configured compute volume",
      vol_img.get("name") == "vol-img" and (Path(expected_cs_base) / "images/vol-img/image.json").is_file(),
      repr(vol_img))

# status --json and status --tsv summarize mounted storage, images, envs, GPU, and SSH prefix
r_st_m = subprocess.run(["python3", COMPUTE, "status", "--json"], env=cs_env, capture_output=True, text=True, timeout=30)
st_m = json.loads(r_st_m.stdout) if r_st_m.returncode == 0 else {}
r_st_tsv = subprocess.run(["python3", COMPUTE, "status", "--tsv"], env=cs_env, capture_output=True, text=True, timeout=30)
check("status: mounted compute_storage reports inventory and nosuid in JSON and TSV",
      r_st_m.returncode == 0
      and st_m.get("storage", {}).get("volume") == "vol-compute"
      and st_m.get("storage", {}).get("mounted") is True and st_m.get("storage", {}).get("nosuid") is True
      and any(im.get("name") == "vol-img" for im in st_m.get("images", []))
      and r_st_tsv.returncode == 0
      and "meta\tstorage_mounted\t1" in r_st_tsv.stdout and "meta\tstorage_nosuid\t1\n" in r_st_tsv.stdout
      and "\nimage\tvol-img\t" in r_st_tsv.stdout,
      f"json_rc={r_st_m.returncode} tsv_rc={r_st_tsv.returncode} tsv={r_st_tsv.stdout[:240]!r} err={r_st_m.stderr!r}")

# Unmount vol-compute -> compute_base() MUST FAIL CLOSED (never fall back to root!)
set_mounted_volumes("vol-shared", "vol-data")
r_cs_unmounted = subprocess.run(["python3", COMPUTE, "image", "list", "--json"],
                                env=cs_env, capture_output=True, text=True, timeout=30)
check("storage: compute_storage fails closed when configured volume is unmounted",
      r_cs_unmounted.returncode != 0 and "not mounted" in r_cs_unmounted.stderr,
      r_cs_unmounted.stdout + r_cs_unmounted.stderr)

# status must still succeed when compute_storage is unmounted so Settings TUI can show UNMOUNTED + mount action
r_st_u = subprocess.run(["python3", COMPUTE, "status", "--json"], env=cs_env, capture_output=True, text=True, timeout=30)
st_u = json.loads(r_st_u.stdout) if r_st_u.returncode == 0 else {}
r_st_u_tsv = subprocess.run(["python3", COMPUTE, "status", "--tsv"], env=cs_env, capture_output=True, text=True, timeout=30)
check("status: unmounted compute_storage succeeds and reports storage_mounted=0",
      r_st_u.returncode == 0
      and st_u.get("storage", {}).get("volume") == "vol-compute"
      and st_u.get("storage", {}).get("mounted") is False
      and "not mounted" in (st_u.get("storage", {}).get("error") or "")
      and r_st_u_tsv.returncode == 0
      and "meta\tstorage_mounted\t0" in r_st_u_tsv.stdout,
      f"json_rc={r_st_u.returncode} tsv_rc={r_st_u_tsv.returncode} out={r_st_u.stdout[:240]!r} err={r_st_u.stderr!r}")

r_sv_clean = run_vol_cli("env", "remove", "volenv")
check("storage: env with volume bindings removes cleanly", r_sv_clean.returncode == 0, r_sv_clean.stderr)

# 10. VM display/QMP argv, virtiofs --volume shares, export-app, foreground vm run
import importlib.machinery as _ilm
import importlib.util as _ilu
_mloader = _ilm.SourceFileLoader("locachy_compute_mod", COMPUTE)
_mspec = _ilu.spec_from_file_location("locachy_compute_mod", COMPUTE, loader=_mloader)
lc = _ilu.module_from_spec(_mspec)
_mspec.loader.exec_module(lc)


def after_flag(argv, flag):
    return argv[argv.index(flag) + 1]


gfx_meta = {"name": "gfx", "memory_mb": 512, "cpus": 1, "overlay_disk": str(OUT / "gfx.qcow2"),
            "shares": [], "volumes": [], "cloud_init": "", "net": "none"}
gfx = lc.vm_build_argv(gfx_meta, kvm=False, display="gtk", qmp_sock="/tmp/locachy-qmp.sock")
check("vm-argv: display gtk adds virtio-vga, qemu-xhci, usb-tablet and the gtk backend with window-close=off",
      after_flag(gfx, "-display") == "gtk,window-close=off" and "virtio-vga" in gfx and "qemu-xhci" in gfx
      and "usb-tablet" in gfx,
      str(gfx))
sdl = lc.vm_build_argv(gfx_meta, kvm=False, display="sdl")
check("vm-argv: display sdl is the sdl backend with window-close=off",
      after_flag(sdl, "-display") == "sdl,window-close=off" and "virtio-vga" in sdl, str(sdl))
check("vm-argv: -name is the window tag locachy-compute[NAME]",
      after_flag(gfx, "-name") == "locachy-compute[gfx]" and after_flag(sdl, "-name") == "locachy-compute[gfx]",
      str(gfx))
check("vm-argv: --qmp-sock becomes unix:PATH,server=on,wait=off",
      after_flag(gfx, "-qmp") == "unix:/tmp/locachy-qmp.sock,server=on,wait=off", str(gfx))
headless = lc.vm_build_argv(gfx_meta, kvm=False)
check("vm-argv: headless keeps -display none, no GPU device, no memfd when no shares, default qmp.sock",
      after_flag(headless, "-display") == "none" and "virtio-vga" not in headless
      and "memory-backend-memfd" not in " ".join(headless)
      and after_flag(headless, "-qmp") == "unix:" + str(lc.compute_run() / "vm-gfx" / "qmp.sock") + ",server=on,wait=off",
      str(headless))
for bad in ("vnc", "gtk,gl=on"):
    try:
        lc.vm_build_argv(gfx_meta, kvm=False, display=bad)
        check(f"vm-argv: refuses display {bad!r}", False, "accepted")
    except lc.ComputeError:
        check(f"vm-argv: refuses display {bad!r}", True)
disk_argv = lc.vm_build_argv(gfx_meta, kvm=False, display="none")
check("vm-disk: base overlay on virtio-blk-pci with an iothread, aio=io_uring, cache=none, discard=unmap; no NVMe",
      "-object" in disk_argv and "iothread,id=iothread0" in disk_argv
      and f"file={gfx_meta['overlay_disk']},format=qcow2,if=none,id=hd0,cache=none,aio=io_uring,discard=unmap" in disk_argv
      and "virtio-blk-pci,drive=hd0,iothread=iothread0" in disk_argv
      and not any("nvme" in a.lower() for a in disk_argv),
      str(disk_argv))
try:
    lc.vm_build_argv(gfx_meta, kvm=False, qmp_sock="/tmp/a,b.sock")
    check("vm-argv: refuses a QMP socket path containing a comma", False, "accepted")
except lc.ComputeError:
    check("vm-argv: refuses a QMP socket path containing a comma", True)

# virtiofsd argv: rw vs ro (--readonly), --sandbox=namespace, --cache=auto
vfs_rw = lc.virtiofsd_build_argv({"host": str(data_dir), "tag": "ds", "mode": "rw"}, Path("/tmp/v0.sock"), binary="/usr/lib/virtiofsd")
vfs_ro = lc.virtiofsd_build_argv({"host": str(data_dir), "tag": "ds", "mode": "ro"}, Path("/tmp/v1.sock"), binary="/usr/lib/virtiofsd")
check("vm-virtiofs: virtiofsd_build_argv sets socket-path, shared-dir, sandbox=namespace, cache=auto, readonly only on ro",
      "--socket-path=/tmp/v0.sock" in vfs_rw
      and f"--shared-dir={data_dir}" in vfs_rw
      and "--sandbox=namespace" in vfs_rw
      and "--cache=auto" in vfs_rw
      and "--readonly" not in vfs_rw
      and "--readonly" in vfs_ro,
      f"rw={vfs_rw} ro={vfs_ro}")

# Reintroduce the compute volume in mountinfo for the VM storage API checks.
set_mounted_volumes("vol-shared", "vol-compute", "vol-data")

if shutil.which("qemu-img"):
    vmbase = OUT / "vmbase.qcow2"
    subprocess.run(["qemu-img", "create", "-f", "qcow2", str(vmbase), "64M"], check=True, capture_output=True)
    r_vv_data = run_vol_cli("vm", "create", "volvm-bad", "--disk", str(vmbase), "--net", "none", "--volume", "vol-data")
    check("vm-volume: vm create refuses a data-only volume",
          r_vv_data.returncode != 0 and "data" in r_vv_data.stderr, r_vv_data.stdout + r_vv_data.stderr)
    r_vv = run_vol_cli("vm", "create", "volvm", "--disk", str(vmbase), "--memory-mb", "512", "--cpus", "1",
                       "--net", "none", "--volume", "vol-shared", "--volume", "vol-compute:cstore:ro")
    check("vm-volume: vm create accepts shared and compute volumes as virtiofs shares",
          r_vv.returncode == 0, r_vv.stdout + r_vv.stderr)
    r_vc = run_vol_cli("vm", "cmd", "volvm", "--display", "gtk", "--qmp-sock", str(RUN / "volvm-qmp.sock"), "--json")
    vargv = json.loads(r_vc.stdout) if r_vc.returncode == 0 else []
    vargv_s = " ".join(vargv)
    check("vm-volume: vm cmd binds vol-shared and vol-compute (tag cstore) over virtiofs with memfd share=on",
          "memory-backend-memfd,id=mem,size=512M,share=on" in vargv_s
          and "memory-backend=mem" in vargv_s
          and "vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=vol-shared" in vargv_s
          and "vhost-user-fs-pci,queue-size=1024,chardev=vfs1,tag=cstore" in vargv_s
          and "virtio-vga" in vargv
          and after_flag(vargv, "-display") == "gtk,window-close=off",
          r_vc.stdout + r_vc.stderr)

    # Missing virtiofsd fails clearly before launching QEMU
    r_novfs = run_vol_cli("vm", "run", "volvm", "--display", "none",
                          extra_env={"LOCACHY_VIRTIOFSD": "/nonexistent/virtiofsd", "LOCACHY_COMPUTE_KVM": "0"})
    check("vm-virtiofs: missing virtiofsd fails cleanly before launching QEMU",
          r_novfs.returncode != 0 and "LOCACHY_VIRTIOFSD" in r_novfs.stderr, r_novfs.stdout + r_novfs.stderr)

    r_ex = run_vol_cli("vm", "export-app", "volvm", "--app-name", "volvm-app", "--display", "gtk",
                       "--freeze", "qmp", "--network", "1",
                       extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    conf_path = OUT / "containers" / "volvm-app.conf"
    conf_text = conf_path.read_text(encoding="utf-8") if conf_path.is_file() else ""
    check("vm-app: export-app writes APP.conf (0644) with vm, vm_kind, vm_name, vm_display, vm_freeze, network",
          r_ex.returncode == 0
          and all(s in conf_text for s in ['vm="1"', 'vm_kind="compute"', 'vm_name="volvm"',
                                           'vm_display="gtk"', 'vm_freeze="qmp"', 'network="1"'])
          and (conf_path.stat().st_mode & 0o777) == 0o644,
          r_ex.stdout + r_ex.stderr + conf_text)
    r_ex_none = run_vol_cli("vm", "export-app", "volvm", "--display", "none",
                            extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    check("vm-app: export-app refuses a windowless display (an app needs a window)",
          r_ex_none.returncode != 0, r_ex_none.stdout + r_ex_none.stderr)
    r_ex_bad = run_vol_cli("vm", "export-app", "no-such-vm", "--app-name", "ghost",
                           extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    check("vm-app: export-app refuses an unknown VM", r_ex_bad.returncode != 0, r_ex_bad.stdout + r_ex_bad.stderr)
    # Re-export: the shared locked transaction keeps the app's other lines and the values not given.
    with open(conf_path, "a", encoding="utf-8") as fh:
        fh.write('# kept comment\nvm_extra_note="kept"\n')
    r_ex2 = run_vol_cli("vm", "export-app", "volvm", "--app-name", "volvm-app", "--freeze", "none",
                        extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    conf2 = conf_path.read_text(encoding="utf-8")
    check("vm-app: re-export updates only the given keys and keeps every other line",
          r_ex2.returncode == 0 and 'vm_freeze="none"' in conf2 and 'vm_display="gtk"' in conf2
          and 'network="1"' in conf2 and "# kept comment" in conf2 and 'vm_extra_note="kept"' in conf2,
          r_ex2.stderr + conf2)
    foreign = OUT / "containers" / "taken.conf"
    foreign.write_text('vm="1"\nvm_kind="custom"\nvm_disk="/x.qcow2"\n', encoding="utf-8")
    r_ex3 = run_vol_cli("vm", "export-app", "volvm", "--app-name", "taken",
                        extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    r_ex4 = run_vol_cli("vm", "export-app", "volvm", "--app-name", "window-volvm",
                        extra_env={"LOCACHY_CONTAINERS_DIR": str(OUT / "containers")})
    check("vm-app: export-app refuses another app's conf and window-* or over-long names",
          r_ex3.returncode != 0 and "not the Home app" in r_ex3.stderr
          and foreign.read_text(encoding="utf-8") == 'vm="1"\nvm_kind="custom"\nvm_disk="/x.qcow2"\n'
          and r_ex4.returncode != 0 and "invalid app name" in r_ex4.stderr,
          r_ex3.stderr + r_ex4.stderr)

    # Real QEMU run through vm run (a VM without shares needs no virtiofsd): QMP handshake + query-status + quit,
    # then SIGTERM forwarding
    r_qvm = run_vol_cli("vm", "create", "qmpvm", "--disk", str(vmbase), "--memory-mb", "256", "--cpus", "1", "--net", "none")
    check("vm-run: create VM for live QEMU QMP test succeeds", r_qvm.returncode == 0, r_qvm.stderr)
    if shutil.which("qemu-system-x86_64"):
        qmp_sock = RUN / "real-qmp.sock"
        p = subprocess.Popen(
            ["python3", COMPUTE, "vm", "run", "qmpvm", "--display", "none", "--qmp-sock", str(qmp_sock)],
            env=dict(vol_env, LOCACHY_COMPUTE_KVM="0"), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            for _ in range(100):
                if qmp_sock.exists() or p.poll() is not None:
                    break
                time.sleep(0.05)
            qmp_ok, qmp_err = False, ""
            if qmp_sock.exists():
                try:
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as qs:
                        qs.settimeout(5.0)
                        qs.connect(str(qmp_sock))
                        f = qs.makefile("rwb", buffering=0)
                        greet = json.loads(f.readline().decode("utf-8"))
                        f.write(b'{"execute":"qmp_capabilities"}\n')
                        cap = json.loads(f.readline().decode("utf-8"))
                        f.write(b'{"execute":"query-status"}\n')
                        st = json.loads(f.readline().decode("utf-8"))
                        f.write(b'{"execute":"quit"}\n')
                        qmp_ok = "QMP" in greet and "return" in cap and "return" in st
                except (OSError, ValueError) as exc:  # report it; later checks must still run
                    qmp_err = f"QMP: {exc}"
            try:
                rc = p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                rc = None
            check("vm-run: foreground QEMU answers QMP and exits cleanly on quit",
                  qmp_ok and rc == 0, f"qmp_ok={qmp_ok} rc={rc} {qmp_err} err={'' if rc is None else p.stderr.read()}")
        finally:
            if p.poll() is None:
                p.kill()
                p.wait()
        # SIGTERM to vm run forwards to QEMU
        qmp_sock2 = RUN / "real-qmp2.sock"
        p2 = subprocess.Popen(
            ["python3", COMPUTE, "vm", "run", "qmpvm", "--display", "none", "--qmp-sock", str(qmp_sock2)],
            env=dict(vol_env, LOCACHY_COMPUTE_KVM="0"), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            # Wait until QEMU's main loop answers QMP (not just socket bind), so its
            # SIGTERM handler is installed before we signal vm run.
            for _ in range(200):
                if p2.poll() is not None:
                    break
                if qmp_sock2.exists():
                    try:
                        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                        s.settimeout(2.0)
                        s.connect(str(qmp_sock2))
                        f = s.makefile("rwb", buffering=0)
                        f.readline()
                        f.write(b'{"execute":"qmp_capabilities"}\r\n')
                        f.readline()
                        f.write(b'{"execute":"query-status"}\r\n')
                        f.readline()
                        s.close()
                        break
                    except OSError:
                        pass
                time.sleep(0.05)
            p2.terminate()
            try:
                rc2 = p2.wait(timeout=10)
            except subprocess.TimeoutExpired:
                rc2 = None
            check("vm-run: SIGTERM forwards to QEMU and exits cleanly", rc2 == 0,
                  f"rc={rc2} err={'' if rc2 is None else p2.stderr.read()}")
        finally:
            if p2.poll() is None:
                p2.kill()
                p2.wait()
    else:
        print("SKIP: qemu-system-x86_64 not installed; skipping real QEMU vm run test", flush=True)

    # 10b. virtiofs lifecycle: stub $LOCACHY_VIRTIOFSD + QEMU shim. The sockets must exist before QEMU
    # starts, --readonly only for ro shares, and SIGTERM to vm run stops QEMU and then virtiofsd.
    vfs_dir = OUT / "vfs-life"
    shim_dir = vfs_dir / "shim"
    shim_dir.mkdir(parents=True, exist_ok=True)
    stub_vfsd = vfs_dir / "stub-virtiofsd.py"
    stub_vfsd.write_text(
        "#!/usr/bin/env python3\n"
        "import os, signal, socket, sys, time\n"
        "from pathlib import Path\n"
        "args = sys.argv[1:]\n"
        "here = Path(os.path.dirname(os.path.abspath(__file__)))\n"
        "sock_path = next(a.split('=', 1)[1] for a in args if a.startswith('--socket-path='))\n"
        "with open(here / 'vfsd-args.log', 'a', encoding='utf-8') as fh:\n"
        "    fh.write(' '.join(args) + '\\n')\n"
        "with open(here / f'vfsd-{os.getpid()}.pid', 'w', encoding='utf-8') as fh:\n"
        "    fh.write(str(os.getpid()) + '\\n')\n"
        "srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
        "srv.bind(sock_path)\n"
        "srv.listen(4)\n"
        "def _term(signum, frame):\n"
        "    with open(here / 'vfsd-term.txt', 'a', encoding='utf-8') as fh:\n"
        "        fh.write(f'term {time.time_ns()}\\n')\n"
        "    try:\n"
        "        os.unlink(sock_path)\n"
        "    except OSError:\n"
        "        pass\n"
        "    os._exit(0)\n"
        "signal.signal(signal.SIGTERM, _term)\n"
        "while True:\n"
        "    time.sleep(0.05)\n",
        encoding="utf-8",
    )
    os.chmod(stub_vfsd, 0o755)
    qemu_shim = shim_dir / "qemu-system-x86_64"
    qemu_shim.write_text(
        "#!/bin/sh\n"
        "d=$(dirname \"$0\")\n"
        "printf '%s\\n' \"$@\" >\"$d/argv.txt\"\n"
        "present=yes\n"
        "for p in $(sed -n 's/^socket,id=[^,]*,path=//p' \"$d/argv.txt\"); do\n"
        "    [ -S \"$p\" ] || present=no\n"
        "done\n"
        "printf '%s' \"$present\" >\"$d/vfs-present.txt\"\n"
        "trap 'printf term >\"$d/term.txt\"; date +%s%N >\"$d/term-time.txt\"; exit 0' TERM INT\n"
        ": >\"$d/ready\"\n"
        "while :; do sleep 0.05; done\n",
        encoding="utf-8",
    )
    os.chmod(qemu_shim, 0o755)
    r_vfs_vm = run_vol_cli("vm", "create", "vfsvm", "--disk", str(vmbase), "--memory-mb", "256", "--cpus", "1",
                           "--net", "none", "--share", f"{data_dir}:datasets:ro", "--volume", "vol-shared")
    check("vm-virtiofs: create VM with a ro directory share and a rw volume share (virtiofs default)",
          r_vfs_vm.returncode == 0, r_vfs_vm.stdout + r_vfs_vm.stderr)
    life_env = dict(vol_env, LOCACHY_COMPUTE_KVM="0", LOCACHY_VIRTIOFSD=str(stub_vfsd),
                    PATH=f"{shim_dir}:{os.environ.get('PATH', '')}")
    for stale in shim_dir.glob("*"):
        if stale.is_file() and stale.name != "qemu-system-x86_64":
            stale.unlink()
    p3 = subprocess.Popen(["python3", COMPUTE, "vm", "run", "vfsvm", "--display", "none"],
                          env=life_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        for _ in range(200):
            if (shim_dir / "ready").exists() or p3.poll() is not None:
                break
            time.sleep(0.05)
        ready3 = (shim_dir / "ready").exists()
        p3.terminate()
        rc3 = p3.wait(timeout=20)
    finally:
        if p3.poll() is None:
            p3.kill()
            p3.wait()
    err3 = p3.stderr.read()
    vfsd_log = (vfs_dir / "vfsd-args.log").read_text(encoding="utf-8") if (vfs_dir / "vfsd-args.log").is_file() else ""
    vfs_present = (shim_dir / "vfs-present.txt").read_text(encoding="utf-8") if (shim_dir / "vfs-present.txt").is_file() else ""
    term_count = (vfs_dir / "vfsd-term.txt").read_text(encoding="utf-8").count("term") if (vfs_dir / "vfsd-term.txt").is_file() else 0
    stub_pids = [int(p.read_text().strip()) for p in vfs_dir.glob("vfsd-*.pid")]
    dead = True
    for pid in stub_pids:
        try:
            os.kill(pid, 0)
            dead = False
        except OSError:
            pass
    left_socks = [s.name for s in (RUN / "compute-run" / "vm-vfsvm").glob("vfs-*.sock")]
    check("vm-virtiofs: one virtiofsd per share starts before QEMU, sockets exist when QEMU starts",
          ready3 and vfs_present == "yes" and len(stub_pids) == 2,
          f"ready={ready3} present={vfs_present!r} pids={stub_pids} err={err3}")
    check("vm-virtiofs: virtiofsd argv has --socket-path, --shared-dir, --sandbox=namespace, --cache=auto, and --readonly only for ro",
          vfsd_log.count("--sandbox=namespace") == 2 and vfsd_log.count("--cache=auto") == 2
          and any(f"--shared-dir={data_dir}" in ln and "--readonly" in ln for ln in vfsd_log.splitlines())
          and any(f"--shared-dir={os.path.realpath(str(storage_root / 'vol-shared'))}" in ln and "--readonly" not in ln
                  for ln in vfsd_log.splitlines()),
          vfsd_log)
    # The order, on one clock: QEMU's TERM (its shim) before every virtiofsd's TERM.
    try:
        qemu_term_ns = int((shim_dir / "term-time.txt").read_text().strip())
    except (OSError, ValueError):
        qemu_term_ns = None
    vfsd_term_ns = [int(ln.split()[1]) for ln in ((vfs_dir / "vfsd-term.txt").read_text().splitlines()
                                                  if (vfs_dir / "vfsd-term.txt").is_file() else [])
                    if len(ln.split()) == 2 and ln.split()[1].isdigit()]
    check("vm-virtiofs: SIGTERM to vm run stops QEMU first, then every virtiofsd (in that order); no sockets or pids "
          "left behind",
          rc3 == 0 and term_count == 2 and dead and left_socks == [] and qemu_term_ns is not None
          and len(vfsd_term_ns) == 2 and qemu_term_ns < min(vfsd_term_ns),
          f"rc={rc3} terms={term_count} dead={dead} socks={left_socks} qemu_term={qemu_term_ns} "
          f"virtiofsd_terms={vfsd_term_ns} err={err3}")

    # Real QEMU parse check: memfd + vhost-user-fs-pci with -S -display none, stub listeners at the chardev paths
    if shutil.which("qemu-system-x86_64"):
        import threading
        parse_name = "vm-virtiofs: real qemu parses -S -display none, the memfd object and vhost-user-fs-pci with stub sockets"
        (RUN / "compute-run" / "vm-vfsvm").mkdir(parents=True, exist_ok=True)
        cmd_res = run_vol_cli("vm", "cmd", "vfsvm", "--json", extra_env={"LOCACHY_COMPUTE_KVM": "0"})
        try:
            real_argv = json.loads(cmd_res.stdout) if cmd_res.returncode == 0 else []
        except ValueError:
            real_argv = []
        if not real_argv:
            check(parse_name, False,
                  f"QEMU never started: vm cmd --json gave no argv (rc={cmd_res.returncode}) "
                  f"{(cmd_res.stdout + cmd_res.stderr).strip()[:600]!r}")
        else:
            paths = [a.split(",path=", 1)[1] for a in real_argv if a.startswith("socket,id=vfs")]
            listeners = []
            held = []
            for sp_path in paths:
                Path(sp_path).unlink(missing_ok=True)
                ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                ls.bind(sp_path)
                ls.listen(4)
                listeners.append(ls)

                def _accept_forever(sock=ls):
                    while True:
                        try:
                            conn, _ = sock.accept()
                            held.append(conn)
                        except OSError:
                            return

                threading.Thread(target=_accept_forever, daemon=True).start()
            qparse = subprocess.Popen([real_argv[0], "-S", *real_argv[1:]],
                                      stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            time.sleep(2.0)
            alive = qparse.poll() is None
            if alive:
                qparse.kill()
            qout, qerr = qparse.communicate(timeout=10)
            for conn in held:
                try:
                    conn.close()
                except OSError:
                    pass
            for ls in listeners:
                ls.close()
            for sp_path in paths:
                Path(sp_path).unlink(missing_ok=True)
            parse_bad = any(w in qerr.lower() for w in ("invalid option", "unknown option", "is unexpected",
                                                          "unknown property", "invalid parameter", "requires a value",
                                                          "io_uring", "iothread", "aio"))
            check(parse_name,
                  not parse_bad and (alive or "vhost" in qerr.lower() or "socket" in qerr.lower() or qerr == ""),
                  f"alive_at_2s={alive} stderr={qerr.strip()[:600]!r}")
else:
    print("SKIP: qemu-img not installed; skipping vm --volume and export-app tests", flush=True)

# VM loopback SSH forwarding and OpenSSH ProxyJump config generator.
r_sh_missing = run_cli(COMPUTE, "shell", "no-such-target")
check("shell: unknown target fails clearly", r_sh_missing.returncode != 0, r_sh_missing.stdout + r_sh_missing.stderr)

if shutil.which("qemu-img"):
    # Note: expvm (created earlier with --net user) already took auto port 2222.
    expvm_meta = json.loads((Path(env["LOCACHY_COMPUTE_BASE"]) / "vms" / "expvm" / "vm.json").read_text(encoding="utf-8"))
    check("vm-ssh: first --net user VM auto-allocates loopback SSH port 2222",
          expvm_meta.get("ssh_port") == 2222, repr(expvm_meta))

    r_vm2 = run_cli(COMPUTE, "vm", "create", "sshvm2", "--disk", str(base_qcow), "--memory-mb", "512", "--cpus", "1",
                    "--net", "user", "--ssh-user", "ubuntu")
    vm2_meta = json.loads(r_vm2.stdout) if r_vm2.returncode == 0 else {}
    check("vm-ssh: second --net user VM auto-allocates 2223 and persists --ssh-user",
          r_vm2.returncode == 0 and vm2_meta.get("ssh_port") == 2223 and vm2_meta.get("ssh_user") == "ubuntu",
          r_vm2.stdout + r_vm2.stderr)

    r_vm3 = run_cli(COMPUTE, "vm", "create", "sshvm3", "--disk", str(base_qcow), "--memory-mb", "512", "--cpus", "1",
                    "--net", "user", "--ssh-port", "2350", "--ssh-user", "admin")
    vm3_meta = json.loads(r_vm3.stdout) if r_vm3.returncode == 0 else {}
    check("vm-ssh: explicit --ssh-port 2350 succeeds",
          r_vm3.returncode == 0 and vm3_meta.get("ssh_port") == 2350 and vm3_meta.get("ssh_user") == "admin",
          r_vm3.stdout + r_vm3.stderr)

    r_vm_dup = run_cli(COMPUTE, "vm", "create", "sshvm-dup", "--disk", str(base_qcow), "--net", "user", "--ssh-port", "2350")
    check("vm-ssh: duplicate --ssh-port is rejected",
          r_vm_dup.returncode != 0 and "already assigned" in r_vm_dup.stderr, r_vm_dup.stdout + r_vm_dup.stderr)

    r_vm_none_port = run_cli(COMPUTE, "vm", "create", "sshvm-nonebad", "--disk", str(base_qcow), "--net", "none", "--ssh-port", "2250")
    check("vm-ssh: --net none with explicit --ssh-port is rejected",
          r_vm_none_port.returncode != 0 and "--net user" in r_vm_none_port.stderr, r_vm_none_port.stdout + r_vm_none_port.stderr)

    r_vm_zero = run_cli(COMPUTE, "vm", "create", "sshvm-off", "--disk", str(base_qcow), "--net", "user", "--ssh-port", "0")
    r_vm_zero_cmd = run_cli(COMPUTE, "vm", "cmd", "sshvm-off", "--json")
    zero_argv = json.loads(r_vm_zero_cmd.stdout) if r_vm_zero_cmd.returncode == 0 else []
    check("vm-ssh: --ssh-port 0 disables hostfwd while keeping user net",
          r_vm_zero.returncode == 0 and "user,model=virtio-net-pci" in zero_argv
          and not any("hostfwd=" in a for a in zero_argv),
          f"create={r_vm_zero.stderr} argv={zero_argv}")

    r_vm2_cmd = run_cli(COMPUTE, "vm", "cmd", "sshvm2", "--json")
    vm2_argv = json.loads(r_vm2_cmd.stdout) if r_vm2_cmd.returncode == 0 else []
    nic_val = after_flag(vm2_argv, "-nic") if "-nic" in vm2_argv else ""
    check("vm-ssh: vm cmd emits loopback-only hostfwd=tcp:127.0.0.1:2223-:22 (never 0.0.0.0 or bare :port)",
          nic_val == "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:2223-:22"
          and "0.0.0.0" not in " ".join(vm2_argv)
          and "hostfwd=tcp::" not in " ".join(vm2_argv),
          f"nic={nic_val!r} argv={vm2_argv}")

    r_vmlist = run_cli(COMPUTE, "vm", "list")
    check("vm-ssh: vm list prints ssh=127.0.0.1:<port> for VMs with SSH forwarding",
          r_vmlist.returncode == 0
          and "sshvm2" in r_vmlist.stdout and "\tssh=127.0.0.1:2223" in r_vmlist.stdout
          and "\tssh=127.0.0.1:2350" in r_vmlist.stdout,
          r_vmlist.stdout + r_vmlist.stderr)

    # ssh-config: rc.conf ssh_port integration, plain text + JSON structure
    rc_ssh = OUT / "ssh-rc.conf"
    rc_ssh.write_text('ssh_port="22022"\n', encoding="utf-8")
    ssh_cfg_env = dict(env, LOCACHY_COMPUTE_RC=str(rc_ssh))

    r_cfg_txt = subprocess.run(
        ["python3", COMPUTE, "ssh-config", "--host", "100.64.0.1", "--prefix", "gpu01", "--user", "alice"],
        env=ssh_cfg_env, capture_output=True, text=True, timeout=30,
    )
    cfg_txt = r_cfg_txt.stdout
    check("ssh-config: jump host uses rc.conf ssh_port; only VMs use ProxyJump, no container RemoteCommand",
          r_cfg_txt.returncode == 0
          and "Host gpu01\n    HostName 100.64.0.1\n    User alice\n    Port 22022" in cfg_txt
          and "Host gpu01-train0" not in cfg_txt and "RemoteCommand" not in cfg_txt
          and "Host gpu01-expvm\n    HostName 127.0.0.1\n    Port 2222\n    ProxyJump gpu01" in cfg_txt
          and "Host gpu01-sshvm2\n    HostName 127.0.0.1\n    Port 2223\n    User ubuntu\n    ProxyJump gpu01" in cfg_txt
          and "Host gpu01-sshvm3\n    HostName 127.0.0.1\n    Port 2350\n    User admin\n    ProxyJump gpu01" in cfg_txt
          and "Host gpu01-sshvm-off" not in cfg_txt,
          cfg_txt + r_cfg_txt.stderr)

    # shell into a VM: stopped VM rejected, running VM invokes ssh to 127.0.0.1:<port>, --console proxies and detaches on Ctrl+]
    r_vmsh_stopped = run_cli(COMPUTE, "shell", "sshvm2")
    check("shell: stopped VM fails clearly",
          r_vmsh_stopped.returncode != 0 and "not running" in r_vmsh_stopped.stderr,
          r_vmsh_stopped.stdout + r_vmsh_stopped.stderr)

    vmsh_rdir = Path(env["LOCACHY_COMPUTE_RUN"]) / "vm-sshvm2"
    vmsh_rdir.mkdir(parents=True, exist_ok=True)
    ssh_stub_dir = OUT / "ssh-stub"
    ssh_stub_dir.mkdir(exist_ok=True)
    (ssh_stub_dir / "ssh").write_text("#!/bin/sh\nprintf '%s\\n' \"$@\"\nexit 5\n", encoding="utf-8")
    os.chmod(ssh_stub_dir / "ssh", 0o755)
    vm_sentinel = subprocess.Popen(["sleep", "30"])
    try:
        (vmsh_rdir / "qemu.pid").write_text(lc._process_record(vm_sentinel.pid), encoding="utf-8")
        r_vmsh_ssh = subprocess.run(
            ["python3", COMPUTE, "shell", "sshvm2", "-i", "/tmp/test-key", "--", "uname", "-a"],
            env=dict(env, PATH=f"{ssh_stub_dir}:{env.get('PATH', '')}"),
            capture_output=True, text=True, timeout=30,
        )
        check("shell: VM SSH mode invokes ssh -p 2223 -l ubuntu -i /tmp/test-key 127.0.0.1 <cmd> and returns exit code",
              r_vmsh_ssh.returncode == 5
              and r_vmsh_ssh.stdout.splitlines() == ["-p", "2223", "-l", "ubuntu", "-i", "/tmp/test-key", "127.0.0.1", "uname", "-a"],
              f"rc={r_vmsh_ssh.returncode} out={r_vmsh_ssh.stdout!r} err={r_vmsh_ssh.stderr!r}")

        # --console over Unix serial socket: echoes payload and detaches cleanly on Ctrl+] (0x1d)
        import threading
        ser_sock = vmsh_rdir / "serial.sock"
        ser_sock.unlink(missing_ok=True)
        ser_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        ser_srv.bind(str(ser_sock))
        ser_srv.listen(1)
        received_box = []
        stop_ser = threading.Event()

        def _serial_echo():
            try:
                conn, _ = ser_srv.accept()
                with conn:
                    conn.settimeout(5.0)
                    conn.sendall(b"welcome-serial\n")
                    data = conn.recv(1024)
                    received_box.append(data)
                    conn.sendall(b"echo:" + data + b"\n")
                    # Keep socket open until the client detaches on Ctrl+].
                    stop_ser.wait(5.0)
            except OSError:
                pass

        ser_th = threading.Thread(target=_serial_echo, daemon=True)
        ser_th.start()
        p_con = subprocess.Popen(
            ["python3", COMPUTE, "shell", "sshvm2", "--console"],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            assert p_con.stdin is not None and p_con.stdout is not None and p_con.stderr is not None
            line1 = p_con.stdout.readline()
            p_con.stdin.write(b"hi-vm")
            p_con.stdin.flush()
            line2 = p_con.stdout.readline()
            p_con.stdin.write(b"\x1dignored-after-detach")
            p_con.stdin.flush()
            rc_con = p_con.wait(timeout=10)
            con_err = p_con.stderr.read()
        finally:
            stop_ser.set()
            if p_con.poll() is None:
                p_con.kill()
                p_con.wait(timeout=5)
            ser_srv.close()
            ser_th.join(timeout=2)
            ser_sock.unlink(missing_ok=True)
        check("shell: VM --console connects to serial.sock, proxies bidirectionally, and detaches cleanly on Ctrl+]",
              rc_con == 0
              and line1 == b"welcome-serial\n"
              and line2 == b"echo:hi-vm\n"
              and b"Ctrl+]" in con_err
              and received_box == [b"hi-vm"],
              f"rc={rc_con} line1={line1!r} line2={line2!r} err={con_err!r} recv={received_box!r}")
    finally:
        (vmsh_rdir / "qemu.pid").unlink(missing_ok=True)
        vm_sentinel.terminate()
        vm_sentinel.wait(timeout=5)

    # A qemu.pid record whose process identity no longer matches (a reused PID) is neither
    # running nor signalled: vm stop must leave the unrelated live process alone.
    reuse = subprocess.Popen(["sleep", "15"])
    try:
        boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        (vmsh_rdir / "qemu.pid").write_text(f"{reuse.pid} {boot} 1\n", encoding="utf-8")
        r_list = run_cli(COMPUTE, "vm", "list")
        r_stop = run_cli(COMPUTE, "vm", "stop", "sshvm2")
        check("vm: a pid record of a reused PID is not running and vm stop never signals that process",
              "sshvm2\tstopped" in r_list.stdout and r_stop.returncode == 0 and reuse.poll() is None,
              f"list={r_list.stdout!r} stop={r_stop.stdout + r_stop.stderr!r} alive={reuse.poll() is None}")
        (vmsh_rdir / "qemu.pid").write_text(lc._process_record(reuse.pid), encoding="utf-8")
        r_stop2 = run_cli(COMPUTE, "vm", "stop", "sshvm2")
        try:
            reuse.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        check("vm: vm stop ends the process its identity-checked record names (pidfd SIGTERM)",
              r_stop2.returncode == 0 and reuse.poll() is not None, r_stop2.stdout + r_stop2.stderr)
    finally:
        if reuse.poll() is None:
            reuse.kill()
            reuse.wait()

    # vm stop: QEMU first (it has exited) and only then each virtiofsd its record lists.
    # Stub processes stand for both, logging TERM and exit with one clock (QEMU lingers
    # 0.3 s after TERM, as a guest flushing its writes would).
    order_log = OUT / "vm-stop-order.log"
    stub = ("import pathlib, signal, sys, time\n"
            "label, log, ready, linger = sys.argv[1], sys.argv[2], sys.argv[3], float(sys.argv[4])\n"
            "def term(_sig, _frame):\n"
            "    with open(log, 'a') as fh:\n"
            "        fh.write(f'{label}-term {time.monotonic_ns()}\\n')\n"
            "    time.sleep(linger)\n"
            "    with open(log, 'a') as fh:\n"
            "        fh.write(f'{label}-exit {time.monotonic_ns()}\\n')\n"
            "    sys.exit(0)\n"
            "signal.signal(signal.SIGTERM, term)\n"
            "pathlib.Path(ready).touch()\n"
            "while True:\n"
            "    time.sleep(0.05)\n")
    stubs = []
    try:
        for label, linger in (("qemu", 0.3), ("virtiofsd", 0.0), ("virtiofsd", 0.0)):
            ready = OUT / f"vm-stop-stub-{len(stubs)}.ready"
            stubs.append(subprocess.Popen([sys.executable, "-c", stub, label, str(order_log), str(ready), str(linger)]))
            wait_path(ready, 10)
        (vmsh_rdir / "qemu.pid").write_text(lc._process_record(stubs[0].pid), encoding="utf-8")
        (vmsh_rdir / "virtiofsd.pids").write_text("".join(lc._process_record(s.pid) for s in stubs[1:]),
                                                  encoding="utf-8")
        r_ostop = run_cli(COMPUTE, "vm", "stop", "sshvm2")
        for s in stubs:
            try:
                s.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        events = {}
        for ln in (order_log.read_text().splitlines() if order_log.is_file() else []):
            ev, _, t = ln.partition(" ")
            events.setdefault(ev, []).append(int(t))
        check("vm: vm stop stops QEMU first (it has exited) and only then every virtiofsd its record lists",
              r_ostop.returncode == 0 and all(s.poll() is not None for s in stubs)
              and len(events.get("qemu-exit", [])) == 1 and len(events.get("virtiofsd-term", [])) == 2
              and min(events["virtiofsd-term"]) > events["qemu-exit"][0],
              f"stop={r_ostop.returncode} {r_ostop.stdout + r_ostop.stderr!r} events={events}")
    finally:
        for s in stubs:
            if s.poll() is None:
                s.kill()
                s.wait()
        (vmsh_rdir / "virtiofsd.pids").unlink(missing_ok=True)

    r_cfg_json = subprocess.run(
        ["python3", COMPUTE, "ssh-config", "--host", "100.64.9.9", "--user", "bob", "--port", "2222",
         "--prefix", "node9", "--json"],
        env=ssh_cfg_env, capture_output=True, text=True, timeout=30,
    )
    cfg_data = json.loads(r_cfg_json.stdout) if r_cfg_json.returncode == 0 else {}
    vm_entries = {v["name"]: v for v in cfg_data.get("vms", [])}
    check("ssh-config: --json returns jump, no host-routed envs, VMs, config text and respects --port",
          r_cfg_json.returncode == 0
          and cfg_data.get("jump") == {"host_alias": "node9", "hostname": "100.64.9.9", "user": "bob", "port": 2222}
          and cfg_data.get("envs") == []
          and vm_entries.get("sshvm2", {}).get("hostname") == "127.0.0.1"
          and vm_entries.get("sshvm2", {}).get("port") == 2223
          and vm_entries.get("sshvm2", {}).get("user") == "ubuntu"
          and vm_entries.get("sshvm2", {}).get("proxy_jump") == "node9"
          and "RemoteCommand" not in cfg_data.get("config", ""),
          r_cfg_json.stdout + r_cfg_json.stderr)
else:
    # Still validate ssh-config when qemu-img is absent
    rc_ssh = OUT / "ssh-rc.conf"
    rc_ssh.write_text('ssh_port="22022"\n', encoding="utf-8")
    ssh_cfg_env = dict(env, LOCACHY_COMPUTE_RC=str(rc_ssh))
    r_cfg_json = subprocess.run(
        ["python3", COMPUTE, "ssh-config", "--prefix", "gpu01", "--user", "alice", "--json"],
        env=ssh_cfg_env, capture_output=True, text=True, timeout=30,
    )
    cfg_data = json.loads(r_cfg_json.stdout) if r_cfg_json.returncode == 0 else {}
    check("ssh-config: jump uses rc.conf ssh_port without generating host-routed env entries",
          r_cfg_json.returncode == 0
          and cfg_data.get("jump", {}).get("port") == 22022 and cfg_data.get("envs") == []
          and "RemoteCommand" not in cfg_data.get("config", ""),
          r_cfg_json.stdout + r_cfg_json.stderr)

# Strict host umask (0077) must not hide image root or change private metadata modes.
import io as _io
um_base = OUT / "umask077-base"
um_tar = OUT / "umask077-img.tar.gz"
with tarfile.open(um_tar, "w:gz") as tf:
    # Include a file whose parent directory has no explicit tar directory entry.
    info = tarfile.TarInfo("usr/share/demo/hello.txt")
    payload = b"ok\n"
    info.size = len(payload)
    info.mode = 0o644
    tf.addfile(info, _io.BytesIO(payload))
    add_tar_entry(tf, "sbin/init", mode=0o755, data=b"#!/bin/sh\n")  # env create takes the image's own init
um_env = dict(env, LOCACHY_COMPUTE_BASE=str(um_base))
old_um = os.umask(0o077)
try:
    with patch.dict(os.environ, um_env):
        um_img = image_metadata(_cm0, "umimg", um_tar)
    r_ue = subprocess.run(["python3", COMPUTE, "env", "create", "umenv", "--image", "umimg"],
                          env=um_env, capture_output=True, text=True, timeout=30)
    r_ur = subprocess.run(["python3", COMPUTE, "env", "reset", "umenv"],
                          env=um_env, capture_output=True, text=True, timeout=30)
finally:
    os.umask(old_um)

def _mode(p):
    return (p.lstat().st_mode & 0o777) if p.exists() else None

check("umask 0077: image import, env create and env reset: the store's images/ and envs/ and each image and env "
      "directory are 0700 and metadata is 0600, owned by the operator; LOCachy does not extract the root",
      um_img.get("verification") == "user-sha256" and r_ue.returncode == 0 and r_ur.returncode == 0
      and _mode(um_base) == 0o755
      and mode_owner(um_base / "images") == (0o700, OPERATOR_UID)
      and mode_owner(um_base / "images/umimg") == (0o700, OPERATOR_UID)
      and _mode(um_base / "images/umimg/image.json") == 0o600
      and not (um_base / "images/umimg/rootfs").exists()
      and mode_owner(um_base / "envs") == (0o700, OPERATOR_UID)
      and mode_owner(um_base / "envs/umenv") == (0o700, OPERATOR_UID)
      and mode_owner(um_base / "envs/umenv/env.json") == (0o600, OPERATOR_UID)
      and not (um_base / "envs/umenv/rootfs").exists(),
      f"img={um_img!r} rc=({r_ue.returncode},{r_ur.returncode}) "
      f"modes=base:{_mode(um_base)},img:{_mode(um_base / 'images/umimg')},"
      f"rootfs:{_mode(um_base / 'images/umimg/rootfs')},"
      f"env:{mode_owner(um_base / 'envs/umenv')},envjson:{mode_owner(um_base / 'envs/umenv/env.json')},"
      f"err={r_ue.stderr + r_ur.stderr}")

# Read-only commands (status, image list) MUST NOT mutate file modes; explicit
# repair-modes normalizes a store an older version left: the store's images/ and envs/
# and each image directory become 0700 owned by the operator, the image's rootfs and
# image.json private (0755/0600), and an env directory and env.json the operator's alone.
old_store = OUT / "oldmode-base"
oimg = old_store / "images" / "oldimg"
oenv = old_store / "envs" / "oldenv"
(oimg / "rootfs").mkdir(parents=True)
(oenv / "upper").mkdir(parents=True)
(oenv / "merged").mkdir(parents=True)
(oenv / "work").mkdir(parents=True)
(oimg / "image.json").write_text('{"name": "oldimg", "version": 1}\n', encoding="utf-8")
(oenv / "env.json").write_text('{"name": "oldenv", "image": "oldimg", "version": 1}\n', encoding="utf-8")
for p, m in ((old_store / "images", 0o755), (old_store / "envs", 0o755),
             (oimg, 0o700), (oimg / "rootfs", 0o700), (oimg / "image.json", 0o600),
             (oenv, 0o755), (oenv / "upper", 0o700), (oenv / "merged", 0o700),
             (oenv / "work", 0o700), (oenv / "env.json", 0o644)):
    os.chmod(p, m)

old_env = dict(env, LOCACHY_COMPUTE_BASE=str(old_store))
r_ro_st = subprocess.run(["python3", COMPUTE, "status", "--json"],
                         env=old_env, capture_output=True, text=True, timeout=30)
r_ro_il = subprocess.run(["python3", COMPUTE, "image", "list", "--json"],
                         env=old_env, capture_output=True, text=True, timeout=30)
check("read-only: status and image list do not mutate existing directory/file modes",
      r_ro_st.returncode == 0 and r_ro_il.returncode == 0
      and _mode(oimg) == 0o700 and _mode(oimg / "rootfs") == 0o700 and _mode(oimg / "image.json") == 0o600
      and _mode(oenv) == 0o755 and _mode(oenv / "upper") == 0o700 and _mode(oenv / "env.json") == 0o644,
      f"modes=img:{_mode(oimg)},imgjson:{_mode(oimg / 'image.json')},env:{_mode(oenv)},envjson:{_mode(oenv / 'env.json')}")

# A fixture ownership repair is a root operation. The other checks in this
# block still run when the namespace could not be created or caller is non-root.
if os.geteuid() == 0:
    r_rep = subprocess.run(["python3", COMPUTE, "repair-modes"], env=old_env,
                           capture_output=True, text=True, timeout=30)
    r_old = subprocess.run(["python3", COMPUTE, "status", "--json"], env=old_env,
                           capture_output=True, text=True, timeout=30)
    old_json = json_of(r_old)
    check("repair-modes: normalizes private metadata and preserves legacy layers without modifying them",
          r_rep.returncode == 0 and r_old.returncode == 0
          and mode_owner(old_store / "images") == (0o700, OPERATOR_UID) and mode_owner(oimg) == (0o700, OPERATOR_UID)
          and mode_owner(old_store / "envs") == (0o700, OPERATOR_UID)
          and mode_owner(oenv) == (0o700, OPERATOR_UID) and mode_owner(oenv / "env.json") == (0o600, OPERATOR_UID)
          and _mode(oimg / "rootfs") == 0o755 and _mode(oimg / "image.json") == 0o600
          and all(_mode(oenv / d) == 0o700 for d in ("upper", "merged", "work"))
          and [i.get("name") for i in old_json.get("images", [])] == ["oldimg"]
          and [e.get("name") for e in old_json.get("envs", [])] == ["oldenv"],
          f"rep_rc={r_rep.returncode} rc={r_old.returncode} modes=images:{mode_owner(old_store / 'images')},"
          f"img:{mode_owner(oimg)},rootfs:{_mode(oimg / 'rootfs')},"
          f"env:{mode_owner(oenv)},upper:{_mode(oenv / 'upper')} err={r_rep.stderr + r_old.stderr!r}")
else:
    skip("repair-modes: normalizes private metadata", "the fixture CLI is not root")


# image remove fails closed when an env record is unreadable/malformed
bad_env_dir = old_store / "envs" / "corrupt-env"
bad_env_dir.mkdir(parents=True, exist_ok=True)
(bad_env_dir / "env.json").write_text("{broken-json", encoding="utf-8")
r_rm_corrupt = subprocess.run(["python3", COMPUTE, "image", "remove", "oldimg"],
                              env=old_env, capture_output=True, text=True, timeout=30)
check("image: remove fails closed when an env.json record is malformed",
      r_rm_corrupt.returncode != 0 and "cannot confirm" in r_rm_corrupt.stderr and oimg.is_dir(),
      r_rm_corrupt.stdout + r_rm_corrupt.stderr)
shutil.rmtree(bad_env_dir)

# Isolated fixtures for nested namespaces, subordinate IDs and store migrations.
t_nested_launch(_cm0, OUT / "nested-launch", tar_path)
t_storage_nosuid(_cm0, OUT / "nosuid")
t_podman_store_mount(_cm0, OUT / "podman-store-mount")
t_operator_subid_allocation(_cm0, OUT / "subid-allocation")
t_migration_root_worker(_cm0, OUT / "migration-root-worker")
t_empty_storage_migration(_cm0, OUT / "empty-storage-migration")
t_storage_migration(_cm0, OUT / "storage-migration", tar_path)
t_migration_mount_change(_cm0, OUT / "migration-mount-change")
t_recreate_instance_in_place(_cm0, OUT / "recreate-instance", tar_path)

print("DRIVER-DONE", flush=True)
sys.exit(0 if fails == 0 else 1)
PYEOF

report_driver() {
    log=$1
    rc=$2
    grep -E '^(PASS|FAIL|SKIP): ' "$log" || cat "$log"
    sub_fails=$(grep -c '^FAIL: ' "$log" || :)
    fails=$((fails + sub_fails))
    if ! grep -qx 'DRIVER-DONE' "$log" || { [ "$rc" -ne 0 ] && [ "$sub_fails" -eq 0 ]; }; then
        note FAIL "compute: $(basename "$log") did not finish cleanly (status $rc): $(tail -n 12 "$log" | tr '\n' ' ')"
    fi
}

# The test named locachy-net must never replace or modify a live network. Where
# user/net/mount namespaces are unavailable, run the logic checks without it.
logic_rc=0
if command -v ip >/dev/null && ns_error=$(unshare --user --map-root-user --net --mount true 2>&1); then
    unshare --user --map-root-user --net --mount --propagation private \
        bash -ec '
            ip link set lo up
            mount -t tmpfs tmpfs /run
            mkdir -p /run/netns
            : >/run/netns/locachy-net
            mount --bind /proc/self/ns/net /run/netns/locachy-net
            ip link add tailscale0 type veth peer name tailscale-peer
            ip addr add 100.64.0.1/32 dev tailscale0
            ip link set tailscale0 up
            ip link set tailscale-peer up
            exec python3 "$1" "$2" "$3" "$4" network
        ' bash "$out/driver.py" "$out" "$src" "$run" >"$out/run.log" 2>&1 || logic_rc=$?
else
    note SKIP "compute-client: isolated tailscale0 bind -- ${ns_error:-ip is not installed}"
    if [ "$(id -u)" = 0 ]; then
        # Preserve VM pidfd and mode assertions: real host root deliberately
        # behaves differently. Use a short fixture readable by the test uid.
        chmod 0755 "$run"
        mkdir "$run/logic" "$run/link"
        cp -a "$src/link/." "$run/link/"
        cp "$out/driver.py" "$run/logic-driver.py"
        chmod -R a+rX "$run/link" "$run/logic-driver.py"
        chown 65534:65534 "$run/logic"
        setpriv --reuid=65534 --regid=65534 --clear-groups -- \
            python3 "$run/logic-driver.py" "$run/logic" "$run" "$run/logic" logic \
            >"$out/run.log" 2>&1 || logic_rc=$?
    else
        python3 "$out/driver.py" "$out" "$src" "$run" logic >"$out/run.log" 2>&1 || logic_rc=$?
    fi
fi
report_driver "$out/run.log" "$logic_rc"

# This suite tests ownership and VM/store paths as host root, not cgroups. Give
# it private copies of the subid files, never run the host's usermod from a test.
op_uid=${LOCACHY_TEST_COMPUTE_UID:-1000}
root_reason=""
if [ "$(id -u)" != 0 ] || ! grep -qE '^ *0 +0 +4294967295 *$' /proc/self/uid_map; then
    root_reason="requires root in the initial user namespace"
elif [ "$op_uid" = 0 ] || ! getent passwd "$op_uid" >/dev/null; then
    root_reason="no non-root compute operator account for uid $op_uid"
elif [ ! -f /etc/subuid ] || [ ! -f /etc/subgid ]; then
    root_reason="/etc/subuid and /etc/subgid must exist so the driver can bind private copies over them"
elif ! root_error=$(unshare --mount true 2>&1); then
    root_reason="cannot make a private mount namespace: $root_error"
fi
if [ -n "$root_reason" ]; then
    note SKIP "root store/VM paths and owner/mode assertions -- $root_reason"
else
    rdir="$run/root"
    chmod 0755 "$run"
    mkdir -p "$rdir/etc" "$rdir/link"
    cp -a "$src/link/." "$rdir/link/"
    op_name=$(getent passwd "$op_uid" | cut -d: -f1)
    for f in subuid subgid; do
        # Use only fixture entries, as this arm maps ownership but does not enter
        # Podman or run subordinate-UID programs.
        printf '%s:4000000:262144\n' "$op_name" >"$rdir/etc/$f"
    done
    chmod -R a+rX "$rdir"
    rrc=0
    unshare --mount --propagation private bash -ec '
        mount --bind "$1/etc/subuid" /etc/subuid
        mount --bind "$1/etc/subgid" /etc/subgid
        exec python3 "$2" "$3" "$4" "$1/run" root "$1" "$5"
    ' bash "$rdir" "$out/driver.py" "$out" "$src" "$op_uid" >"$out/run-root.log" 2>&1 || rrc=$?
    report_driver "$out/run-root.log" "$rrc"
fi

if [ "${LOCACHY_TEST_ROOTLESS_PODMAN:-0}" = 1 ]; then
    erc=0
    python3 "$out/driver.py" "$out" "$src" "$run" engine "$op_uid" >"$out/run-podman.log" 2>&1 || erc=$?
    report_driver "$out/run-podman.log" "$erc"
else
    note SKIP "real rootless Podman lifecycle -- set LOCACHY_TEST_ROOTLESS_PODMAN=1 only in a disposable Linux VM"
fi

# Foreground vm run as a non-root uid (the uid locachy-app runs a compute VM as):
# no root on its run path. Only this shell's own uid is used, never a privileged one.
uid=$(id -u)
echo "vm-run uid: $uid"
if [ "$uid" != 0 ]; then
    nr="$out/vmnr"
    nr_run="$run/nr-run"
    nr_locked="$run/nr-locked"
    mkdir -p "$nr/compute-base/vms/nrvm" "$nr_run" "$nr/shim" "$nr_locked"
    cat >"$nr/shim/qemu-system-x86_64" <<'SHIM'
#!/bin/sh
d=$(dirname "$0")
printf '%s\n' "$@" >"$d/argv.txt"
trap 'printf term >"$d/term.txt"; exit 0' TERM INT
: >"$d/ready"
while :; do sleep 0.05; done
SHIM
    chmod 755 "$nr/shim/qemu-system-x86_64"
    python3 - "$nr" <<'PYEOF'
import json, os, sys
nr = sys.argv[1]
vdir = os.path.join(nr, "compute-base", "vms", "nrvm")
vm = {"version": 1, "name": "nrvm", "base_disk": os.path.join(nr, "base.qcow2"),
      "overlay_disk": os.path.join(vdir, "overlay.qcow2"), "memory_mb": 512, "cpus": 1,
      "shares": [], "volumes": [], "cloud_init": "", "net": "none",
      "created_at": "2026-11-24T00:00:00Z", "reset_at": "2026-11-24T00:00:00Z"}
with open(os.path.join(vdir, "vm.json"), "w", encoding="utf-8") as fh:
    json.dump(vm, fh)
os.chmod(os.path.join(vdir, "vm.json"), 0o600)
open(os.path.join(vdir, "overlay.qcow2"), "wb").close()
PYEOF
    # Refused with a clear error when this uid cannot create the run directory
    chmod 0500 "$nr_locked"
    rc_locked=0
    env LOCACHY_COMPUTE_BASE="$nr/compute-base" LOCACHY_COMPUTE_RUN="$nr_locked" LOCACHY_COMPUTE_KVM=0 \
        PATH="$nr/shim:$PATH" python3 "$src/link/locachy-compute" vm run nrvm >"$nr/locked.out" 2>&1 || rc_locked=$?
    chmod 0700 "$nr_locked"
    if [ "$rc_locked" -ne 0 ] && grep -q "cannot be created by uid $uid" "$nr/locked.out"; then
        note PASS "vm-run: uid $uid refuses an unwritable run directory with a clear error"
    else
        note FAIL "vm-run: unwritable run dir: rc=$rc_locked $(cat "$nr/locked.out")"
    fi
    # Foreground run: QEMU (the shim) gets -display gtk and -qmp, SIGTERM is forwarded, the status comes back
    env LOCACHY_COMPUTE_BASE="$nr/compute-base" LOCACHY_COMPUTE_RUN="$nr_run" LOCACHY_COMPUTE_KVM=0 \
        PATH="$nr/shim:$PATH" python3 "$src/link/locachy-compute" vm run nrvm --display gtk \
        --qmp-sock "$run/nr-qmp.sock" >"$nr/run.out" 2>&1 &
    run_pid=$!
    i=0
    while [ ! -e "$nr/shim/ready" ] && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
    kill -TERM "$run_pid" 2>/dev/null || true
    rc_run=0
    wait "$run_pid" || rc_run=$?
    if [ "$rc_run" -eq 0 ] && [ -f "$nr/shim/term.txt" ] \
        && grep -qx -- '-display' "$nr/shim/argv.txt" && grep -qx -- 'gtk,window-close=off' "$nr/shim/argv.txt" \
        && grep -qxF -- 'locachy-compute[nrvm]' "$nr/shim/argv.txt" \
        && grep -q -- '^unix:.*nr-qmp.sock' "$nr/shim/argv.txt" \
        && [ ! -e "$nr_run/vm-nrvm/qemu.pid" ]; then
        note PASS "vm-run: uid $uid runs the VM in the foreground, forwards SIGTERM, returns its status, removes its pid file"
    else
        note FAIL "vm-run: foreground run: rc=$rc_run term=$(cat "$nr/shim/term.txt" 2>/dev/null) out=$(cat "$nr/run.out" 2>/dev/null)"
    fi
    # virtiofs as this uid: the stub virtiofsd logs the uid it runs as, the sockets exist before QEMU starts,
    # and SIGTERM to vm run stops QEMU and then virtiofsd, leaving no sockets or pids
    mkdir -p "$nr/compute-base/vms/nrvfs" "$nr/data"
    cat >"$nr/stub-virtiofsd.py" <<'VFSD'
#!/usr/bin/env python3
import os, signal, socket, sys, time
from pathlib import Path
args = sys.argv[1:]
here = Path(os.path.dirname(os.path.abspath(__file__)))
sock_path = next(a.split("=", 1)[1] for a in args if a.startswith("--socket-path="))
with open(here / "vfsd-args.log", "a", encoding="utf-8") as fh:
    fh.write(f"uid={os.getuid()} " + " ".join(args) + "\n")
with open(here / f"vfsd-{os.getpid()}.pid", "w", encoding="utf-8") as fh:
    fh.write(str(os.getpid()) + "\n")
srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
srv.bind(sock_path)
srv.listen(4)
def _term(signum, frame):
    with open(here / "vfsd-term.txt", "a", encoding="utf-8") as fh:
        fh.write("term\n")
    try:
        os.unlink(sock_path)
    except OSError:
        pass
    os._exit(0)
signal.signal(signal.SIGTERM, _term)
while True:
    time.sleep(0.05)
VFSD
    chmod 755 "$nr/stub-virtiofsd.py"
    python3 - "$nr" "$nr/data" <<'PYEOF'
import json, os, sys
nr, data = sys.argv[1], sys.argv[2]
vdir = os.path.join(nr, "compute-base", "vms", "nrvfs")
vm = {"version": 1, "name": "nrvfs", "base_disk": os.path.join(nr, "base.qcow2"),
      "overlay_disk": os.path.join(vdir, "overlay.qcow2"), "memory_mb": 256, "cpus": 1,
      "shares": [{"host": data, "tag": "ds", "mode": "ro"}], "volumes": [],
      "cloud_init": "", "net": "none", "created_at": "2026-11-24T00:00:00Z", "reset_at": "2026-11-24T00:00:00Z"}
with open(os.path.join(vdir, "vm.json"), "w", encoding="utf-8") as fh:
    json.dump(vm, fh)
os.chmod(os.path.join(vdir, "vm.json"), 0o600)
open(os.path.join(vdir, "overlay.qcow2"), "wb").close()
PYEOF
    rm -f "$nr/shim/ready" "$nr/shim/term.txt" "$nr/shim/vfs-present.txt"
    cat >"$nr/shim/qemu-system-x86_64" <<'SHIM'
#!/bin/sh
d=$(dirname "$0")
printf '%s\n' "$@" >"$d/argv.txt"
present=yes
for p in $(sed -n 's/^socket,id=[^,]*,path=//p' "$d/argv.txt"); do
    [ -S "$p" ] || present=no
done
printf '%s' "$present" >"$d/vfs-present.txt"
trap 'printf term >"$d/term.txt"; exit 0' TERM INT
: >"$d/ready"
while :; do sleep 0.05; done
SHIM
    chmod 755 "$nr/shim/qemu-system-x86_64"
    env LOCACHY_COMPUTE_BASE="$nr/compute-base" LOCACHY_COMPUTE_RUN="$nr_run" LOCACHY_COMPUTE_KVM=0 \
        LOCACHY_VIRTIOFSD="$nr/stub-virtiofsd.py" PATH="$nr/shim:$PATH" \
        python3 "$src/link/locachy-compute" vm run nrvfs --display none >"$nr/vfs-run.out" 2>&1 &
    vfs_pid=$!
    i=0
    while [ ! -e "$nr/shim/ready" ] && [ "$i" -lt 100 ]; do sleep 0.1; i=$((i + 1)); done
    vfs_ready=no
    [ -e "$nr/shim/ready" ] && vfs_ready=yes
    kill -TERM "$vfs_pid" 2>/dev/null || true
    rc_vfs=0
    wait "$vfs_pid" || rc_vfs=$?
    present=$(cat "$nr/shim/vfs-present.txt" 2>/dev/null || true)
    if [ "$vfs_ready" = yes ] && [ "$rc_vfs" -eq 0 ] && [ "$present" = yes ] \
        && grep -q "^uid=$uid " "$nr/vfsd-args.log" && grep -q -- '--readonly' "$nr/vfsd-args.log" \
        && [ "$(cat "$nr/vfsd-term.txt" 2>/dev/null | wc -l)" -eq 1 ] \
        && [ -z "$(ls "$nr_run/vm-nrvfs"/vfs-*.sock 2>/dev/null || true)" ]; then
        note PASS "vm-virtiofs: uid $uid runs virtiofsd with the sockets ready before QEMU; SIGTERM stops QEMU then virtiofsd; no sockets left"
    else
        note FAIL "vm-virtiofs: non-root lifecycle: ready=$vfs_ready rc=$rc_vfs present=$present log=$(cat "$nr/vfsd-args.log" 2>/dev/null) out=$(cat "$nr/vfs-run.out" 2>/dev/null)"
    fi
    chmod -R u+rwX "$nr" 2>/dev/null || true
else
    note SKIP "vm-run: non-root check skipped (this run is uid 0)"
fi

# The base library (tools/base-library.sh), which every C program and test here links.
. "$src/tools/base-library.sh"
if ! base_for_tests "$out/base-lib" >"$out/base-build.log" 2>&1; then
    note FAIL "settings-compute.inc base library did not build: $(tail -n 12 "$out/base-build.log")"
    exit 1
fi
cc="gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$BASE_TEST_PROTO"

# 12. C harness for settings-compute.inc: dynamic catalog TSV parsing (zero static presets),
#     honest UI state when status fails (loaded==0), paired_peers<0, daemon not running,
#     ssh-config error handling (no fabricated config), and host-derived RAM/CPU presets.
cat >"$out/test-settings-compute.c" <<'CEOF'
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define WINMAINT_STATE_FILE "/tmp/nonexistent-winmaint-compute-test.json"
static char fake_vm_conf_dir[256] = "/tmp/nonexistent-vm-conf";
static char fake_vm_disks_dir[256] = "/tmp/nonexistent-vm-disks";
#define VM_CONF_DIR fake_vm_conf_dir
#define VM_DISKS_DIR fake_vm_disks_dir
#define SETTINGS_COMMAND_OUTPUT
#define SETTINGS_SSH_ADMIN
#define SETTINGS_COMPUTE_RUN
#define SETTINGS_COMPUTE_SPLIT
int settings_access(const char *path, int mode);
int settings_kill(pid_t pid, int sig);
struct passwd *settings_getpwuid(uid_t uid);
#define access settings_access
#define kill settings_kill
#define getpwuid settings_getpwuid
#define main settings_main
#include "settings.c"
#undef main
#undef getpwuid
#undef kill
#undef access
#include "i18n-stub.h"
#include "jobs-double.h"
/* The base library's configuration reader and transaction (conf_read,
 * conf_update, base_valid_app_name); rc.conf itself stays the test's double. */
#define rc_read harness_unused_rc_read
#define rc_set harness_unused_rc_set
#include "rc.c"
#undef rc_set
#undef rc_read
/* The base library's pickers and forms (ui_pick_run, ui_form_run), compiled here
 * so that the keys they read and the text they draw are the harness's doubles
 * (the -D renames below reach only this file, not the library's own ui-form.o). */
#include "ui-form.c"

int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    (void)action;
    (void)name;
    snprintf(why, size, "no desktop session");
    return -1;
}

static char drawn[16384];
static size_t drawn_len;
static void reset_drawn(void) { drawn[0] = '\0'; drawn_len = 0; }

static const char *fake_status_tsv = "";
static const char *fake_catalog_tsv = "";
static const char *fake_catalog_err = "";
static int fake_catalog_rc;
static const char *fake_ssh_cfg = "";
static const char *fake_ssh_err = "";
static int fake_ssh_rc;
static int fake_keys[128];
static int nfake_keys, fake_key_pos;
static int term_calls;
static char term_last[512];

static void set_keys(const int *ks, int n)
{
    nfake_keys = n < 128 ? n : 128;
    fake_key_pos = 0;
    for (int i = 0; i < nfake_keys; i++) fake_keys[i] = ks[i];
}

void test_key_close_kept(void) {}
int test_key_get(void)
{
    assert(fake_key_pos < nfake_keys);
    return fake_keys[fake_key_pos++];
}
void say(const char *fmt, ...) { (void)fmt; }

struct passwd *settings_getpwuid(uid_t uid)
{
    static struct passwd pw = { .pw_name = "testuser", .pw_uid = 1000, .pw_gid = 1000 };
    return uid == 1000 ? &pw : NULL;
}

/* SETTINGS_SSH_ADMIN: SSH is not under test here; the admin helper is unavailable. */
static int ssh_admin_run(char *const argv[], const char *stdin_text, char *out, size_t out_size)
{
    (void)argv;
    (void)stdin_text;
    if (out && out_size > 0) snprintf(out, out_size, "ssh admin helper not available in this harness");
    return 1;
}

static char exec_last[1024];
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size)
{
    if (out && out_size) out[0] = '\0';
    if (err && err_size) err[0] = '\0';
    exec_last[0] = '\0';
    for (int i = 0; argv[i]; i++) {
        size_t l = strlen(exec_last);
        snprintf(exec_last + l, sizeof exec_last - l, "%s%s", l ? " " : "", argv[i]);
    }
    if (argv[1] && strcmp(argv[1], "image") == 0 && argv[2] && strcmp(argv[2], "catalog") == 0) {
        if (fake_catalog_rc == 0) {
            if (out && out_size) snprintf(out, out_size, "%s", fake_catalog_tsv);
        } else {
            if (err && err_size) snprintf(err, err_size, "%s", fake_catalog_err);
        }
        return fake_catalog_rc;
    }
    if (argv[1] && strcmp(argv[1], "ssh-config") == 0) {
        if (fake_ssh_rc == 0) {
            if (out && out_size) snprintf(out, out_size, "%s", fake_ssh_cfg);
        } else {
            if (err && err_size) snprintf(err, err_size, "%s", fake_ssh_err);
        }
        return fake_ssh_rc;
    }
    return 0;
}

static int compute_exec(char *const argv[], char *out, size_t out_size)
{
    char ebuf[128] = "";
    int rc = compute_exec_split(argv, out, out_size, ebuf, sizeof ebuf);
    if (rc != 0 && out && out_size && !out[0] && ebuf[0]) snprintf(out, out_size, "%s", ebuf);
    return rc;
}

static void command_output(char *const argv[], char *buf, size_t size)
{
    buf[0] = '\0';
    if (argv[0] && strcmp(argv[0], LOCACHY_COMPUTE) == 0 && argv[1] && strcmp(argv[1], "status") == 0) {
        snprintf(buf, size, "%s", fake_status_tsv);
    }
}

int rc_set(const char *name, const char *value) { (void)name; (void)value; return 0; }
int rc_read(void (*fn)(const char *, const char *, void *), void *arg) { (void)fn; (void)arg; return 0; }
int settings_access(const char *path, int mode)
{
    if (strcmp(path, LOCACHY_COMPUTE) == 0) return 0;
    return access(path, mode);
}
int settings_kill(pid_t pid, int sig) { (void)pid; (void)sig; return 0; }
int test_base_call(char *const argv[])
{
    term_last[0] = '\0';
    for (int i = 1; argv[i]; i++) {
        size_t l = strlen(term_last);
        snprintf(term_last + l, sizeof term_last - l, "%s%s", l ? " " : "", argv[i]);
    }
    term_calls++;
    return 0;
}
int test_monitor_internal(const char *name) { (void)name; return 0; }
int test_monitor_profiles_connected(struct monitor_identity *out, int max) { (void)out; (void)max; abort(); }
int test_monitor_profiles_save(const struct monitor_profile_entry *entries, int n) { (void)entries; (void)n; abort(); }
double uptime(void) { static double t; return t += 10; }
int test_screen_cols(void) { return 120; }
int test_screen_rows(void) { return 32; }
int ui_cells(const char *s) { return (int)strlen(s); }
const char *ui_pad(char *out, size_t size, const char *s, int cells)
{
    size_t n = strlen(s);
    if (n >= size) n = size - 1;
    memcpy(out, s, n);
    while ((int)n < cells && n + 1 < size) out[n++] = ' ';
    out[n] = '\0';
    return out;
}
void test_screen_fill(int x, int y, int w, int h, uint32_t color) { (void)x; (void)y; (void)w; (void)h; (void)color; }
void test_screen_text(int x, int y, const char *text, uint32_t fg, uint32_t bg)
{
    (void)x; (void)y; (void)fg; (void)bg;
    if (!text) return;
    size_t n = strlen(text);
    if (drawn_len + n + 2 < sizeof drawn) {
        memcpy(drawn + drawn_len, text, n);
        drawn_len += n;
        drawn[drawn_len++] = '\n';
        drawn[drawn_len] = '\0';
    }
}
void test_screen_flush(void) {}
void test_screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
void ui_hits_clear(void) {}
void ui_hit(int col, int row, int ncols, int nrows, int id) { (void)col; (void)row; (void)ncols; (void)nrows; (void)id; }
int ui_hit_at(int col, int row) { (void)col; (void)row; return -1; }
int ui_button(int col, int row, const char *label, int id) { (void)col; (void)row; (void)label; (void)id; return 0; }
int test_key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; abort(); }
int test_key_poll_many(struct pollfd *extra, size_t count, int timeout) { (void)extra; (void)count; (void)timeout; abort(); }
int test_screen_rescale(void) { abort(); }
int test_open_candidates(const char *type, char names[][OPEN_NAME], int max) { (void)type; (void)names; (void)max; abort(); }
int test_open_set_rule(const char *type, const char *value) { (void)type; (void)value; abort(); }
int test_open_containers(char names[][OPEN_NAME], int max) { (void)names; (void)max; abort(); }
int test_open_host(const char *name) { (void)name; return 0; }
void test_open_label(const char *name, const char *type, char *label, size_t size) { (void)type; snprintf(label, size, "%s", name ? name : ""); }
const char *test_keys_layout_name(const char *field) { (void)field; return "us"; }
/* The base library's line editor and list scroll (base/ui.c): no test here types into a prompt. */
int ui_line_edit_key(int key, int mods, char *text, size_t size, size_t *pos, int *all, unsigned flags,
                     void (*copy)(const char *text, int cut))
{ (void)key; (void)mods; (void)text; (void)size; (void)pos; (void)all; (void)flags; (void)copy; return 0; }
void ui_paste_line(char *text, size_t size, size_t *pos, int primary, const char *forbid)
{ (void)text; (void)size; (void)pos; (void)primary; (void)forbid; }
void ui_scroll_to_entry(int k, int n, int rows, int *scroll, int (*is_title)(int i))
{ (void)k; (void)n; (void)rows; (void)scroll; (void)is_title; }

int main(void)
{
    /* 1. Dynamic catalog TSV parsing (no static preset table). */
    fake_catalog_rc = 0;
    fake_catalog_tsv =
        "ubuntu:resolute:amd64:default\tUbuntu 26.04 LTS\tubuntu/26.04\t134217728\t20260415_07:42\t0123456789abcdef\timages.linuxcontainers.org\n"
        "alpine:3.24:amd64:default\tAlpine 3.24\talpine/3.24\t4194304\t20260412_13:00\tfedcba9876543210\timages.linuxcontainers.org\n";
    int ncat = compute_load_catalog(0);
    assert(ncat == 2);
    assert(strcmp(compute_catalog[0].id, "ubuntu:resolute:amd64:default") == 0);
    assert(strcmp(compute_catalog[0].alias, "ubuntu/26.04") == 0);
    assert(compute_catalog[0].size_bytes == 134217728ULL);
    assert(strcmp(compute_catalog[1].label, "Alpine 3.24") == 0);
    /* 7-column rows (no os): grouped under the product id's first segment. */
    assert(strcmp(compute_catalog[0].os, "ubuntu") == 0 && strcmp(compute_catalog[1].os, "alpine") == 0 &&
           !compute_catalog[0].release_title[0]);

    /* 10-column rows add the catalog's own os, release_title and release_version, which
     * group the picker: level 1 is one row per os in the catalog's order, level 2 that os's
     * entries in the catalog's order (versioned releases newest first); an imported one is marked. */
    fake_catalog_tsv =
        "ubuntu:resolute:amd64:default\tUbuntu 26.04 LTS\tubuntu/26.04\t134217728\t20260415_07:42\t0123456789abcdef\timages.linuxcontainers.org\tUbuntu\t26.04 LTS\t26.04\n"
        "ubuntu:noble:amd64:default\tUbuntu 24.04 LTS\tubuntu/24.04\t125829120\t20260410_07:42\t1123456789abcdef\timages.linuxcontainers.org\tUbuntu\t24.04 LTS\t24.04\n"
        "alpine:3.24:amd64:default\tAlpine 3.24\talpine/3.24\t4194304\t20260412_13:00\tfedcba9876543210\timages.linuxcontainers.org\tAlpine\t3.24\t3.24\n"
        "alpine:3.23:amd64:default\tAlpine 3.23\talpine/3.23\t4194304\t20260301_13:00\tedcba98765432100\timages.linuxcontainers.org\tAlpine\t3.23\t3.23\n";
    assert(compute_load_catalog(0) == 4);
    assert(strcmp(compute_catalog[1].os, "Ubuntu") == 0 && strcmp(compute_catalog[1].release_title, "24.04 LTS") == 0);
    fake_status_tsv =
        "meta\tdaemon_running\t1\n"
        "image\tnoble\t2026-04-10\thttps://x/rootfs.tar.xz\tcatalog-sha256\t1123456789ab\t/usr/sbin/init\tubuntu:noble:amd64:default\n";
    load_compute_status();
    assert(compute_snap.nimages == 1 && strcmp(compute_snap.images[0].guest_init, "/usr/sbin/init") == 0 &&
           strcmp(compute_snap.images[0].catalog_product, "ubuntu:noble:amd64:default") == 0);
    {
        struct compute_cat_ctx cx;
        memset(&cx, 0, sizeof cx);
        cx.level = 1;
        compute_cat_rows(&cx);
        assert(cx.nos == 2 && cx.os_count[0] == 2 && cx.os_count[1] == 2 &&
               strcmp(compute_catalog[cx.os_first[1]].os, "Alpine") == 0);
        /* Level 1 filters os rows by name; the action rows stay. */
        assert(compute_cat_match(1, "alp", &cx) && !compute_cat_match(0, "alp", &cx) &&
               compute_cat_match(cx.nos + CAT_LOCAL, "alp", &cx));
        cx.level = 2;
        snprintf(cx.open_os, sizeof cx.open_os, "Alpine");
        compute_cat_rows(&cx);
        assert(cx.nrows == 2 && cx.rows[0] == 2 && cx.rows[1] == 3);
        assert(compute_cat_match(1, "3.23", &cx) && !compute_cat_match(0, "3.23", &cx));
    }

    /* Level 1 shows one row per os with its count and, where its releases carry a version, the newest; then the actions,
     * under the honest header (never "SHA-256 verified"); no release is listed flat. */
    char want26[128], want24[128], wantos[128];
    snprintf(wantos, sizeof wantos, "%-24.24s  %-12s  newest: %.40s", "Ubuntu", "2 versions", "26.04 LTS");
    reset_drawn();
    int esc_only[] = { 27 };
    set_keys(esc_only, 1);
    compute_fetch_image_screen(NULL, 0);
    assert(strstr(drawn, wantos) != NULL);
    snprintf(wantos, sizeof wantos, "%-24.24s  %-12s  newest: %.40s", "Alpine", "2 versions", "3.24");
    assert(strstr(drawn, wantos) != NULL);
    assert(strstr(drawn, "24.04") == NULL && strstr(drawn, "ubuntu/26.04") == NULL);
    assert(strstr(drawn, "[ Search all images... ]") && strstr(drawn, "[ Import from local image archive... ]"));
    assert(strstr(drawn, "custom images require a SHA-256") != NULL);
    assert(strstr(drawn, "SHA-256 verified") == NULL);

    /* Enter opens the first os: only its releases, newest first, the imported one marked;
     * Esc goes back to level 1 (one more Esc leaves the downloader). */
    snprintf(want26, sizeof want26, "%-24.24s  %-22.22s", "26.04 LTS", "ubuntu/26.04");
    snprintf(want24, sizeof want24, "%-24.24s  %-22.22s", "24.04 LTS", "ubuntu/24.04");
    reset_drawn();
    int open_first[] = { '\n', 27, 27 };
    set_keys(open_first, 3);
    compute_fetch_image_screen(NULL, 0);
    assert(fake_key_pos == 3);
    const char *p26 = strstr(drawn, want26), *p24 = strstr(drawn, want24);
    assert(p26 && p24 && p26 < p24);
    const char *eol26 = strchr(p26, '\n'), *eol24 = strchr(p24, '\n');
    const char *imp26 = strstr(p26, "  (imported)"), *imp24 = strstr(p24, "  (imported)");
    assert(imp24 && imp24 < eol24 && (!imp26 || imp26 > eol26));
    assert(strstr(drawn, "alpine/3.2") == NULL);

    /* [ Search all images... ] lists every entry flat, as before, with the marker. */
    reset_drawn();
    int search_all[] = { K_DOWN, K_DOWN, '\n', 27, 27 };
    set_keys(search_all, 5);
    compute_fetch_image_screen(NULL, 0);
    assert(fake_key_pos == 5);
    assert(strstr(drawn, "Ubuntu 24.04 LTS") && strstr(drawn, "Alpine 3.23") && strstr(drawn, "(imported)"));

    /* Codename releases, in the CLI's order: a version read from an alias leads the title
     * ("14 (forky)"), so level 1 claims the newest; an os whose releases carry no version
     * gets its count and no "newest" (no age is claimed for it); level 2 shows the version
     * next to each title where known. 9-column rows (no version) claim nothing either. */
    fake_catalog_tsv =
        "debian:forky:amd64:default\tDebian forky\tdebian/forky\t1\t20261201_05:24\t0000000000000001\th\tDebian\tforky\t14\n"
        "debian:trixie:amd64:default\tDebian trixie\tdebian/trixie\t1\t20261201_05:24\t0000000000000002\th\tDebian\ttrixie\t13\n"
        "debian:bookworm:amd64:default\tDebian bookworm\tdebian/bookworm\t1\t20261201_05:24\t0000000000000003\th\tDebian\tbookworm\t12\n"
        "mint:vanessa:amd64:default\tMint vanessa\tmint/vanessa\t1\t20261201_05:24\t0000000000000004\th\tMint\tvanessa\t\n"
        "mint:vera:amd64:default\tMint vera\tmint/vera\t1\t20261201_05:24\t0000000000000005\th\tMint\tvera\t\n"
        "ubuntu:stonking:amd64:default\tUbuntu stonking\tubuntu/26.10\t1\t20261201_05:24\t0000000000000006\th\tUbuntu\tstonking\t26.10\n"
        "nixos:unstable:amd64:default\tNixOS unstable\tnixos/unstable\t1\t20261201_05:24\t0000000000000007\th\tNixOS\tunstable\n";
    assert(compute_load_catalog(0) == 7);
    assert(strcmp(compute_catalog[0].release_version, "14") == 0 && !compute_catalog[3].release_version[0] &&
           !compute_catalog[6].release_version[0]);
    char wantl1[160];
    reset_drawn();
    set_keys(esc_only, 1);
    compute_fetch_image_screen(NULL, 0);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %-12s  newest: %.40s", "Debian", "3 versions", "14 (forky)");
    assert(strstr(drawn, wantl1) != NULL);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %-12s  newest: %.40s", "Ubuntu", "1 version", "26.10 (stonking)");
    assert(strstr(drawn, wantl1) != NULL);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %s\n", "Mint", "2 versions");
    assert(strstr(drawn, wantl1) != NULL);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %s\n", "NixOS", "1 version");
    assert(strstr(drawn, wantl1) != NULL);
    reset_drawn();
    set_keys(open_first, 3); /* Debian: its releases, newest first, each led by its version */
    compute_fetch_image_screen(NULL, 0);
    const char *v14 = strstr(drawn, "14 (forky)  "), *v13 = strstr(drawn, "13 (trixie)  "),
               *v12 = strstr(drawn, "12 (bookworm)  ");
    assert(fake_key_pos == 3 && v14 && v13 && v12 && v14 < v13 && v13 < v12);
    reset_drawn();
    int open_mint[] = { K_DOWN, '\n', 27, 27 }; /* Mint: by release name, no version shown */
    set_keys(open_mint, 4);
    compute_fetch_image_screen(NULL, 0);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %-22.22s", "vanessa", "mint/vanessa");
    const char *pva = strstr(drawn, wantl1);
    snprintf(wantl1, sizeof wantl1, "%-24.24s  %-22.22s", "vera", "mint/vera");
    const char *pve = strstr(drawn, wantl1);
    assert(fake_key_pos == 4 && pva && pve && pva < pve);

    /* Offline catalog error is shown honestly and still offers custom URL / local import. */
    fake_catalog_rc = 1;
    fake_catalog_err = "download failed (6): https://images.linuxcontainers.org/streams/v1/index.json";
    compute_catalog_loaded = 0;
    reset_drawn();
    set_keys(esc_only, 1);
    compute_fetch_image_screen(NULL, 0);
    assert(ncompute_catalog == 0);
    assert(strstr(drawn, "download failed (6)") != NULL);
    assert(strstr(drawn, "custom HTTPS URL") != NULL);
    assert(strstr(drawn, "Import from local image archive") != NULL);
    assert(strstr(drawn, "or directory") == NULL); /* directories are refused, so never offered */

    /* 2. compute_snap.loaded == 0 renders explicit unavailable state, never [MOUNTED] / Paired: 0 / ON / starting. */
    fake_status_tsv = "";
    compute_on = 1;
    snprintf(compute_storage_cfg, sizeof compute_storage_cfg, "data");
    reset_drawn();
    set_keys(esc_only, 1);
    manage_compute_node();
    assert(compute_snap.loaded == 0);
    assert(strstr(drawn, "Status unavailable (locachy-compute status failed)") != NULL);
    assert(strstr(drawn, "[MOUNTED]") == NULL);
    assert(strstr(drawn, "Paired: 0") == NULL);
    assert(strstr(drawn, "ON / starting") == NULL);

    /* 3. paired_peers == -1 renders "unknown (root required)", daemon_running==0 renders "ON (daemon not running)",
     *    and image verification badge appears in images list. */
    fake_status_tsv =
        "meta\tservice_enabled\t1\n"
        "meta\tdaemon_running\t0\n"
        "meta\tport\t27184\n"
        "meta\tstorage_volume\tdata\n"
        "meta\tstorage_mounted\t1\n"
        "meta\tstorage_base\t/srv/storage/fixture/locachy-compute\n"
        "meta\tstorage_free\t10737418240\n"
        "meta\tstorage_total\t21474836480\n"
        "meta\thost_mem_bytes\t17179869184\n"
        "meta\thost_cpus\t8\n"
        "meta\tpaired_peers\t-1\n"
        "meta\tssh_prefix\tgpu01\n"
        "meta\tssh_port\t22\n"
        "image\tubuntu-26.04\t2026-04-15\thttps://images.linuxcontainers.org/x\tcatalog-sha256\t0123456789ab\n"
        "image\tlocal-img\t2026-04-15\t/tmp/a.tar.gz\tunverified\tabcdef012345\n";
    reset_drawn();
    set_keys(esc_only, 1);
    manage_compute_node();
    assert(compute_snap.loaded == 1);
    assert(strstr(drawn, "Paired: unknown (root required)") != NULL);
    assert(strstr(drawn, "Paired: 0") == NULL);
    assert(strstr(drawn, "ON (daemon not running)") != NULL);
    assert(strstr(drawn, "ON / starting") == NULL);
    assert(strstr(drawn, "[catalog-sha256]") != NULL);
    assert(strstr(drawn, "[unverified    ]") != NULL);

    /* 4. ssh-config failure reports real stderr error and does NOT fabricate a Host stanza. */
    fake_ssh_rc = 1;
    fake_ssh_err = "compute_storage volume 'data' unavailable: not mounted";
    notice[0] = '\0';
    compute_view_ssh_config();
    assert(strstr(notice, "not mounted") != NULL);

    /* 5. Dynamic host RAM/CPU preset generation respects reported host hardware (16 GiB / 8 CPUs). */
    char mem_p[MAX_DYN_PRESETS][16];
    int nmp = compute_build_mem_presets(mem_p, MAX_DYN_PRESETS);
    assert(nmp >= 2 && mem_p[0][0] == '\0');
    assert(strcmp(mem_p[nmp - 1], "16G") == 0);
    for (int i = 1; i < nmp; i++) assert(atoi(mem_p[i]) <= 16);

    char cpu_p[MAX_DYN_PRESETS][24];
    int ncp = compute_build_cpu_presets(cpu_p, MAX_DYN_PRESETS);
    assert(ncp >= 2 && cpu_p[0][0] == '\0');
    assert(strcmp(cpu_p[ncp - 1], "800000 100000") == 0);

    int vm_m[MAX_DYN_PRESETS], vm_c[MAX_DYN_PRESETS];
    int nvmm = compute_build_vm_mem_presets(vm_m, MAX_DYN_PRESETS);
    int nvmc = compute_build_vm_cpu_presets(vm_c, MAX_DYN_PRESETS);
    assert(nvmm >= 2 && vm_m[nvmm - 1] == 16384);
    assert(nvmc >= 2 && vm_c[nvmc - 1] == 8);

    /* 6. Container form: each volume keeps its name:target:mode from status (a read-only bind
     *    at a custom target stays so); a volume storage no longer lists is kept, not dropped;
     *    r turns one volume's mode. The fixed rows can grow; locate the volumes
     *    after them rather than counting the fields (an edit starts at row 2). */
    fake_status_tsv =
        "meta\tdaemon_running\t1\n"
        "meta\tport\t27184\n"
        "image\tbase\t2026-11-28\t/tmp/b.tar\tunverified\t\n"
        "env\tvolenv\tbase\t0\tnone\tvol-a:/scratch:ro,vol-gone:/data:rw\t\t\t\t/root\n";
    load_compute_status();
    nstorage_vols = 1;
    memset(&storage_vols[0], 0, sizeof storage_vols[0]);
    snprintf(storage_vols[0].name, sizeof storage_vols[0].name, "vol-a");
    snprintf(storage_vols[0].role, sizeof storage_vols[0].role, "compute");
    storage_vols[0].mounted = 1;
    struct compute_vol_choice vc[MAX_VOL_CHOICES];
    int nvc = compute_vol_choices(compute_snap.envs[0].volumes, vc, MAX_VOL_CHOICES);
    assert(nvc == 2 && vc[0].on && !strcmp(vc[0].target, "/scratch") && !strcmp(vc[0].mode, "ro") &&
           vc[0].storage_idx == 0 && vc[1].on && vc[1].storage_idx < 0 && !strcmp(vc[1].target, "/data"));
    {
        int ks[16], n = 0;
        for (int i = 2; i < COMPUTE_ENV_VOL_ROW + nvc + 2; i++) ks[n++] = K_DOWN; /* edit -> Save */
        ks[n++] = '\n';
        set_keys(ks, n);
        struct compute_env_row er = compute_snap.envs[0];
        exec_last[0] = '\0';
        assert(compute_env_form(&er) == 1);
        assert(!exec_last[0] && strstr(notice, "Nothing changed"));
        n = 0;
        for (int i = 2; i < COMPUTE_ENV_VOL_ROW; i++) ks[n++] = K_DOWN;
        ks[n++] = 'r';
        for (int i = 0; i < nvc + 2; i++) ks[n++] = K_DOWN; /* first volume -> Save */
        ks[n++] = '\n';
        set_keys(ks, n);
        er = compute_snap.envs[0];
        assert(compute_env_form(&er) == 1);
        assert(strstr(exec_last, "--volume vol-a:/scratch:rw") && strstr(exec_last, "--volume vol-gone:/data:rw"));
    }
    puts("PASS: container form keeps each volume's target and mode, keeps unlisted volumes, r turns the mode");

    /* 6b. New container: the base image defaults to the first verified import (an
     *     unverified record cannot be used and is skipped), its guest init is
     *     pre-filled from the image's own (status image rows: guest init after the
     *     sha256 prefix), and cycling the image row skips unverified ones and
     *     pre-fills again; an image without one sends no --init. */
    fake_status_tsv =
        "meta\tdaemon_running\t1\n"
        "image\tlegacy\t2026-01-01\t/tmp/l.tar\tunverified\t\t/sbin/init\t\n"
        "image\tbase-a\t2026-11-28\thttps://x/a.tar.xz\tcatalog-sha256\taaaaaaaaaaaa\t/sbin/init\tx:a:amd64:default\n"
        "image\tbase-b\t2026-11-28\t/tmp/b.tar\tuser-sha256\tbbbbbbbbbbbb\t\t\n"
        "image\tbase-c\t2026-11-28\t/tmp/c.tar\tuser-sha256\tcccccccccccc\t/usr/sbin/init\n"; /* older row: no product */
    load_compute_status();
    nstorage_vols = 0;
    assert(compute_snap.nimages == 4 && compute_snap.nenvs == 0 && !compute_snap.images[3].catalog_product[0]);
    {
        int save_now[] = { K_EOL, '\n' };
        set_keys(save_now, 2);
        exec_last[0] = '\0';
        assert(compute_env_form(NULL) == 1);
        assert(strstr(exec_last, "env create compute --image base-a ") && strstr(exec_last, "--init /sbin/init"));
        int next_b[] = { K_DOWN, K_RIGHT, K_EOL, '\n' };
        set_keys(next_b, 4);
        exec_last[0] = '\0';
        assert(compute_env_form(NULL) == 1);
        assert(strstr(exec_last, "--image base-b ") && !strstr(exec_last, "--init"));
        int next_c[] = { K_DOWN, K_RIGHT, K_RIGHT, K_EOL, '\n' };
        set_keys(next_c, 5);
        exec_last[0] = '\0';
        assert(compute_env_form(NULL) == 1);
        assert(strstr(exec_last, "--image base-c ") && strstr(exec_last, "--init /usr/sbin/init"));
        int back_past_legacy[] = { K_DOWN, K_LEFT, K_EOL, '\n' }; /* base-a <- legacy (skipped) <- base-c */
        set_keys(back_past_legacy, 4);
        exec_last[0] = '\0';
        assert(compute_env_form(NULL) == 1);
        assert(strstr(exec_last, "--image base-c ") && strstr(exec_last, "--init /usr/sbin/init"));
    }
    puts("PASS: new container form defaults to a verified image, pre-fills its own guest init, and cycling skips unverified images");

    /* 7. VM apps: a new Windows VM leaves disk bus, NIC, TPM, UEFI and hardware unset (auto: locachy-app
     *    decides); an edit writes only the changed key and keeps every other line (vm_attach, vm_detach). */
    char vmtmp[] = "/tmp/locachy-compute-vm-XXXXXX";
    assert(mkdtemp(vmtmp) != NULL);
    snprintf(fake_vm_conf_dir, sizeof fake_vm_conf_dir, "%s/containers", vmtmp);
    snprintf(fake_vm_disks_dir, sizeof fake_vm_disks_dir, "%s/vm-disks", vmtmp);
    {
        int ks[24], n = 0;
        for (int i = 0; i < 16; i++) ks[n++] = K_DOWN;
        ks[n++] = '\n';
        set_keys(ks, n);
        vm_new_app_row();
        char path[400], text[2048] = "";
        snprintf(path, sizeof path, "%s/win11.conf", fake_vm_conf_dir);
        FILE *f = fopen(path, "r");
        assert(f != NULL);
        size_t got = fread(text, 1, sizeof text - 1, f);
        text[got] = '\0';
        fclose(f);
        assert(strstr(text, "vm=\"1\"") && strstr(text, "vm_kind=\"custom\"") && strstr(text, "vm_os=\"windows\"") &&
               strstr(text, "vm_disk=\"") && !strstr(text, "vm_disk_bus") && !strstr(text, "vm_nic") &&
               !strstr(text, "vm_tpm") && !strstr(text, "vm_uefi") && !strstr(text, "vm_memory") &&
               !strstr(text, "vm_cpus") && !strstr(text, "vm_gpu"));
        load_vm_apps();
        assert(nvm_apps == 1 && vm_apps[0].vm_tpm == -1 && vm_apps[0].vm_uefi == -1 &&
               !vm_apps[0].vm_disk_bus[0] && !vm_apps[0].vm_nic[0]);

        snprintf(path, sizeof path, "%s/winmaint.conf", fake_vm_conf_dir);
        f = fopen(path, "w");
        assert(f != NULL);
        fputs("# winmaint's own lines\nvm=\"1\"\nvm_kind=\"winmaint\"\n"
              "vm_attach=\"/usr/local/lib/locachy/locachy-winmaint attach\"\nvm_detach=\"detach now\"\n", f);
        fclose(f);
        n = 0;
        ks[n++] = K_UP;      /* edit starts at vCPUs (row 1): to Memory */
        ks[n++] = K_RIGHT;   /* another memory preset */
        for (int i = 0; i < 9; i++) ks[n++] = K_DOWN;
        ks[n++] = '\n';
        set_keys(ks, n);
        winmaint_conf_row();
        f = fopen(path, "r");
        assert(f != NULL);
        got = fread(text, 1, sizeof text - 1, f);
        text[got] = '\0';
        fclose(f);
        assert(strstr(text, "# winmaint's own lines") &&
               strstr(text, "vm_attach=\"/usr/local/lib/locachy/locachy-winmaint attach\"") &&
               strstr(text, "vm_detach=\"detach now\"") && strstr(text, "vm_memory=\"") &&
               !strstr(text, "vm_disk_bus") && !strstr(text, "vm_nic") && !strstr(text, "vm_display"));
    }
    puts("PASS: VM apps leave unset keys unset (auto) and a save keeps the conf's other lines (vm_attach, vm_detach)");

    puts("PASS: settings-compute.inc C harness (dynamic catalog, honest status/errors, host-derived presets)");
    return 0;
}
CEOF
# The harness's doubles of base library functions: each is test_NAME, and the
# harness's own references to NAME are renamed to it when it is compiled
# (-DNAME=test_NAME), while the library's modules that define NAME are linked
# for their other functions. (The linker's --wrap does not reach LTO code.)
settings_doubles=""
for s in screen_text screen_rows screen_rescale screen_flush screen_fill screen_cols screen_bar open_set_rule open_label open_host open_containers open_candidates monitor_profiles_save monitor_profiles_connected monitor_internal keys_layout_name key_poll_timeout key_poll_many key_get key_close_kept base_call base_app_action ui_hits_clear ui_hit ui_hit_at ui_button ui_cells ui_pad ui_line_edit_key ui_paste_line ui_scroll_to_entry; do
    settings_doubles="$settings_doubles -D$s=test_$s"
done
# As make.sh builds settings: with json-c's parsers whenever json-c is installed.
settings_json_cflags=""
settings_json_libs=""
if pkg-config --exists json-c; then
    settings_json_cflags="-DSETTINGS_HAVE_JSONC $(pkg-config --cflags json-c)"
    settings_json_libs="$(pkg-config --libs json-c)"
fi
if $cc -g $settings_doubles $settings_json_cflags -I"$src/tools" -I"$src/progs" "$out/test-settings-compute.c" \
    $BASE_TEST_LINK $settings_json_libs -o "$out/test-settings-compute" 2>"$out/c-build.err"; then
    if "$out/test-settings-compute" >"$out/c-run.out" 2>&1; then
        cat "$out/c-run.out"
    else
        note FAIL "settings-compute.inc C harness failed: $(cat "$out/c-run.out")"
    fi
else
    note FAIL "settings-compute.inc C harness did not compile: $(cat "$out/c-build.err")"
fi

echo "compute tests: $fails failed"
[ "$fails" -eq 0 ]
