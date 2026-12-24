#!/usr/bin/env python3
"""A machine profile's driver packages: out-of-tree kernel modules in
machines/PKG/, in standard DKMS form (tools/GPU-HARDWARE.md). driver_packages
names them, gpu_power_driver the one locachy-gpu-power sets modes with. sync()
is run by make.sh before the boot image (installation, updates), by locachy-pkg
sync (which installs DKMS and the headers) and by locachy-gpu-power; for a
kernel installed later, DKMS's own pacman hook builds what is registered.

  python3 -I locachy_drivers.py [ROOT]
"""
import os
from pathlib import Path
import re
import shutil
import sys

sys.dont_write_bytecode = True
sys.path[:0] = [d for d in (os.path.dirname(os.path.realpath(__file__)), "/usr/local/lib/locachy") if d not in sys.path]
import locachy_config  # noqa: E402
import locachy_sys as lsys  # noqa: E402

NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$")
DKMS_KEYS = {
    "PACKAGE_NAME": re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+-]{0,63}$"),
    "PACKAGE_VERSION": re.compile(r"^[A-Za-z0-9][A-Za-z0-9._+~-]{0,63}$"),
    "BUILT_MODULE_NAME[0]": re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_-]{0,54}$"),
}
RECORD = "var/lib/locachy/driver-packages"  # what is registered here: NAME/VERSION and its machines/ directory
BARE = RECORD + ".no-headers"  # the kernels said to have no headers
STATUS_RE = re.compile(r"^([^/,\s]+/[^,:\s]+)(?:, ([^,\s]+), [^:]+)?: (\w+)", re.M)  # NAME/VERSION[, KERNEL, ARCH]: STATE
UNFINISHED = Path(".building")  # in a /usr/src copy whose sources not every kernel's module is made from yet


def read_dkms_conf(path):
    """PACKAGE_NAME, PACKAGE_VERSION and BUILT_MODULE_NAME[0] of a dkms.conf (read, never sourced)."""
    found = {}
    for number, raw in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        key, sep, value = raw.strip().partition("=")
        if not sep or key not in DKMS_KEYS:
            continue
        plain = value[1:-1] if len(value) >= 2 and value[0] == value[-1] == '"' else value
        if not DKMS_KEYS[key].fullmatch(plain):
            raise RuntimeError(f"{path}:{number}: {key} is not a plain value: {value!r}")
        if key in found:
            raise RuntimeError(f"{path}:{number}: {key} is set twice")
        found[key] = plain
    missing = [k for k in DKMS_KEYS if k not in found]
    if missing:
        raise RuntimeError(f"{path}: {', '.join(missing)} missing")
    return found


def named(rc):
    """The driver packages (machines/ directories) a layered rc.conf names."""
    gpu = rc.get("gpu_power_driver", "") if rc.get("gpu_power_method") else ""
    return list(dict.fromkeys(f"{rc.get('driver_packages', '')} {gpu}".split()))


def load(name, root="/"):
    """The driver package machines/NAME/ and what its dkms.conf says; RuntimeError when it is none."""
    mdir = lsys.machines_dir(root)
    if not NAME_RE.fullmatch(name):
        raise RuntimeError(f"{name!r} is not a driver package name under {mdir}")
    conf = mdir / name / "dkms.conf"
    if not conf.is_file():
        raise RuntimeError(f"driver package {conf.parent} has no dkms.conf")
    package, version, module = map(read_dkms_conf(conf).get, DKMS_KEYS)
    return dict(driver=name, dir=conf.parent, package=package, module=module, ref=f"{package}/{version}")


def sources(top):
    """The regular files under top by relative path; anything else is left out, and said."""
    found = {}
    for path in sorted(top.rglob("*")):
        if path.is_file() and not path.is_symlink():
            found[path.relative_to(top)] = path.read_bytes()
        elif path.is_symlink() or not path.is_dir():
            print(f"locachy-drivers: {path}: not a regular file, left out", flush=True)
    return found


def dkms(*args, check=True):
    return lsys.capture_tool(["dkms", *args], text=True, check=check, timeout=None)


def update(root, gpu):
    """sync()'s work; yields why a package failed."""
    rc = lsys.read_rc_layered(root=root)
    always = rc.get("driver_packages", "").split()
    names = always if gpu is False else named(rc)
    known = dict(line.partition(" ")[::2] for line in lsys.read_text_or(root / RECORD).splitlines() if "/" in line)
    have, installed, wanted, failing = shutil.which("dkms"), {}, {}, set()
    for ref, kernel, state in STATUS_RE.findall(dkms("status").stdout if have else ""):
        installed.setdefault(ref, set()).update({kernel} if state == "installed" else ())
    there = {ref.split("/")[0] for ref in {**known, **installed}}
    for pkg in [load(name, root) for name in names]:
        if gpu or pkg["driver"] in always or pkg["package"] in there:
            wanted[pkg["package"]] = pkg
            known |= {ref: pkg["driver"] for ref in (pkg["ref"], *installed) if ref.split("/")[0] == pkg["package"]}
    if not known:
        return
    if not have:
        raise RuntimeError(f"DKMS is not installed (locachy-pkg {'sync' if wanted else 'install dkms'} installs it), "
                           f"so {' '.join(sorted(known))} stay as they are")
    os.umask(0o022)
    copy_of = lambda ref: root / "usr/src" / ref.replace("/", "-")
    record = lambda: locachy_config.write_dropin(
        root / RECORD, "".join(f"{ref} {driver}\n" for ref, driver in sorted(known.items())) or None)
    record()
    # Not a preserved tree: the running kernel's, put back with its modules when its package went (locachy-modules-preserve).
    trees = sorted(p.parent for p in (root / "usr/lib/modules").glob("*/modules.order")
                   if not (p.parent / ".locachy-preserved").exists())
    bare = {tree.name for tree in trees if not (tree / "build").is_dir()}
    if wanted and (new := bare - set(lsys.read_text_or(root / BARE).split())):
        print(f"locachy-drivers: no headers, so nothing is built for kernel {' '.join(sorted(new))}", file=sys.stderr, flush=True)
    locachy_config.write_dropin(root / BARE, "".join(f"{kernel}\n" for kernel in sorted(bare)) if wanted and bare else None)
    current = {pkg["ref"] for pkg in wanted.values()}
    for ref in sorted(known, key=lambda ref: (ref not in current, ref)):  # old versions last: in use until then
        package, copy = ref.split("/")[0], copy_of(ref)
        dropin = root / "etc/modules-load.d" / f"50-locachy-{package}.conf"
        try:
            # Without its sources DKMS neither replaces nor removes a version ("broken").
            for old in installed.keys() & known.keys() - current:
                if package == old.split("/")[0] and not (copy_of(old) / "dkms.conf").is_file():
                    copy_of(old).mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(load(known[old], root)["dir"] / "dkms.conf", copy_of(old) / "dkms.conf")
            if ref not in current:
                if package in wanted and (package in failing or installed.get(ref, set()) & bare):
                    continue
                if ref in installed:
                    dkms("remove", ref, "--all")
                lsys.remove_path(copy)
                if package not in wanted and dropin.exists():
                    locachy_config.write_dropin(dropin, None)
                del known[ref]
                print(f"locachy-drivers: {ref}: removed", flush=True)
                continue
            files = sources(wanted[package]["dir"])
            if changed := files != sources(copy):
                lsys.remove_path(copy)
                for path, data in {UNFINISHED: b"", **files}.items():
                    (copy / path).parent.mkdir(parents=True, exist_ok=True)
                    (copy / path).write_bytes(data)
            order = files.get(Path("modules-load.conf"))
            if order or dropin.exists():
                locachy_config.write_dropin(dropin, order.decode("utf-8") if order else None)
            for kernel in (tree.name for tree in trees if tree.name not in bare):
                if not changed and kernel in installed.get(ref, ()):
                    continue
                print(f"locachy-drivers: {ref}: building for kernel {kernel}", flush=True)
                done = dkms("build", "--force", ref, "-k", kernel, check=False)
                if not done.returncode:  # --force: in place of what is installed, which has stayed until now
                    done = dkms("install", "--force", ref, "-k", kernel, check=False)
                if done.returncode == 77:  # BUILD_EXCLUSIVE_* rules this kernel out
                    print(f"locachy-drivers: {ref}: not needed for kernel {kernel} (its dkms.conf)", flush=True)
                elif done.returncode:
                    failing.add(package)
                    yield f"{ref}: {done.args[1]} for kernel {kernel} failed: {lsys.command_detail(done)}"
            (copy / UNFINISHED).unlink(missing_ok=True)
        except (OSError, RuntimeError, ValueError) as exc:
            failing.add(package)
            yield f"{ref}: {exc}"
    record()


def sync(root="/", gpu=None):
    """Register and build the driver packages the profile names for every installed
    kernel, and remove those it no longer names. The GPU power driver is taken when
    gpu is true, never when it is False, and by default only once it is there.
    Returns why anything failed, one line each, said here in full."""
    failed, record = [], Path(root) / RECORD
    try:
        if not record.exists() and not named(lsys.read_rc_layered(root=root)):
            return failed
        record.parent.mkdir(parents=True, exist_ok=True)
        with lsys.flock_at(None, f"{record}.running", lsys.LockSpec()):  # .lock is the record's own, for its writes
            for why in update(Path(root), gpu):
                failed.append(why)
    except (OSError, RuntimeError, ValueError) as exc:
        failed.append(str(exc))
    for why in failed:
        print(f"locachy-drivers: {why}", file=sys.stderr, flush=True)
    return [" ".join(why.split()) for why in failed]


if __name__ == "__main__":
    sys.exit(bool(sync(*sys.argv[1:2])))
