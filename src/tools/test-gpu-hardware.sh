#!/bin/bash
# Device-free tests for GPU hardware assets:
# - machine profiles' GPU power keys, and every driver package under machines/
#   (DKMS form; built against kernel headers when available, with DKMS where it is
#   installed)
# - locachy_drivers.py: driver_packages and gpu_power_driver through one path
#   (registered, built per kernel, skipped, failed, updated, removed, load order),
#   and what locachy-pkg does for them
# - the gpu-unlock recipe (pinned git candidate, adapter, PCI ID patch input) and
#   locachy-gpu-unlock (install through locachy-build --local, set, remove, drop-ins)
# - locachy-gpu-power (profile-declared modules and modes, auto/AC mapping, refused
#   profiles, nvidia-powerd wiring, remove), with the real OMEN profile and a
#   second fake machine with its own driver package and modes
# - locachy-nvidia (exact-version vendor support and mocked driver transactions)
# - make.sh's machines block, run against a temporary prefix
# Usage: test-gpu-hardware.sh [OUTPUT_DIR]
set -euo pipefail

src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-}
cleanup=0
if [ -z "$out" ]; then
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-gpu-hw-XXXXXX")
    cleanup=1
else
    mkdir -p "$out"
fi
trap 'if [ "$cleanup" -eq 1 ]; then rm -rf "$out"; fi' EXIT

python3 -B - "$src" "$out" <<'PY'
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
from unittest import mock

src = Path(sys.argv[1])
out = Path(sys.argv[2])

def load_script(path, mod_name):
    loader = importlib.machinery.SourceFileLoader(mod_name, str(path))
    spec = importlib.util.spec_from_loader(mod_name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod

# 1. Machine profile & installer discovery
profile = src / "machines/hp-omen-17-ck1.conf"
assert profile.is_file(), "hp-omen-17-ck1.conf missing"
ptxt = profile.read_text(encoding="utf-8")
for needle in (
    'brand="HP"',
    'description="HP OMEN 17-ck1xxx',
    'display_card="xe"',
    'extdisplay_card="xe"',
    "i915.force_probe=!4688",
    "xe.force_probe=4688",
    'gpu_power_method="module"',
    'gpu_power_driver="hp-omen-gpu"',
    'gpu_power_modes="full ctgp stock eco"',
    'gpu_power_auto="performance=full balanced=ctgp power=eco ac=ctgp battery=stock"',
    'gpu_power_mode="full"',
    'nvidia_powerd="1"',
):
    assert needle in ptxt, f"missing {needle!r} in hp-omen-17-ck1.conf"
# NVIDIA driver policy is not a machine's: the profile keeps only the device's own parameters.
assert 'boot_cmdline="i915.force_probe=!4688 xe.force_probe=4688"' in ptxt, "boot_cmdline must keep only device options"
assert "nouveau" not in ptxt and "nvidia_drm" not in ptxt, "NVIDIA options belong to locachy-nvidia's drop-in"

install_mod = load_script(src / "link/locachy-install", "locachy_install_mod")
install_mod.SOURCE = src
names = [n for n, _ in install_mod.machine_profiles()]
assert "hp-omen-17-ck1" in names, f"hp-omen-17-ck1 not discovered: {names}"
print("PASS hp-omen-17-ck1.conf syntax and installer discovery")

# 2. The gpu-unlock recipe (pkgbuilds/gpu-unlock, provider "git"): a candidate
# pins the upstream commit (git doubled: nothing fetched or run on the host),
# the adapter sources upstream's recipe with the pinned source, and its
# prepare() adds the PCI IDs of extra-pci-ids.tsv once.
import types
sys.path.insert(0, str(src / "link"))
import locachy_sys as lsys
import locachy_upstream as upstream_mod
recipe_src = src / "pkgbuilds/gpu-unlock"
assert upstream_mod.recipe_outputs(recipe_src, "gpu-unlock") == ["gpu-unlock-dkms", "gpu-unlock-firmware"]
assert not (src / "link/gpu-unlock-upstream.json").exists()
UPSTREAM_PKGBUILD = b"""pkgbase=gpu-unlock
pkgname=(gpu-unlock-dkms gpu-unlock-firmware)
pkgver=2.0.0
pkgrel=1
arch=(x86_64)
_root=${startdir%/packaging/arch}
_commit=$("$_root/packaging/snapshot.sh")
source=("$pkgbase::git+file://${_root}#commit=${_commit}" "https://example.invalid/a.tar.xz")
sha256sums=(SKIP abc)
prepare() { cd $pkgbase; [ "$(cat VERSION)" = "$pkgver" ]; }
package_gpu-unlock-dkms() { :; }
package_gpu-unlock-firmware() { :; }
"""
COMMIT = "c" * 40
git_calls = []

def fake_git(cmd, **kwargs):
    args = cmd[cmd.index("-C") + 2:]
    git_calls.append(args[0])
    if args[0] == "rev-parse":
        return types.SimpleNamespace(returncode=0, stdout=COMMIT + "\n", stderr="")
    if args[0] == "cat-file":
        data = UPSTREAM_PKGBUILD if args[-1].endswith("PKGBUILD") else b"post_install() { :; }\n"
        return types.SimpleNamespace(returncode=0, stdout=data, stderr=b"")
    return types.SimpleNamespace(returncode=0, stdout="", stderr="")

state = out / "gpu-unlock-state"
state.mkdir(mode=0o700)
lock = upstream_mod.prepare_git_candidate("gpu-unlock", recipe_src, state, run=fake_git)
assert "fetch" in git_calls and "checkout" not in git_calls, git_calls
recipe_dir = upstream_mod.activate_git_candidate(lock, "gpu-unlock", recipe_src, state)
assert upstream_mod.effective_recipe("gpu-unlock", recipe_src, state) == recipe_dir
work = out / "gpu-unlock-work"
shutil.copytree(recipe_dir, work)
table = work / "src/gpu-unlock/kernel/gpu_unlock/recipes.c"
table.parent.mkdir(parents=True)
(work / "src/gpu-unlock/VERSION").write_text("2.0.0\n")
table.write_text("static const struct gpu_recipe recipes[] = {\n\tGA103(0x2414),\n\tGA104(0x2482),\n};\n")
shutil.copyfile(work / "extra-pci-ids.tsv", work / "src/extra-pci-ids.tsv")
r = subprocess.run(["bash", "-c", 'set -e; startdir=$PWD; srcdir=$PWD/src; source ./PKGBUILD; '
                    'echo "SRC0=${source[0]} SUMS=${#sha256sums[@]}/${#source[@]}"; '
                    '(cd "$srcdir"; prepare); (cd "$srcdir"; prepare)'], cwd=work, capture_output=True, text=True)
assert r.returncode == 0, r.stdout + r.stderr
assert f"SRC0=gpu-unlock::git+https://github.com/Zagitta/gpu-unlock.git#commit={COMMIT} SUMS=3/3" in r.stdout, r.stdout
rtxt = table.read_text()
assert rtxt.count("0x2460") == 1 and "GA103(0x2414),\n\tGA103(0x2460)," in rtxt, rtxt
print("PASS gpu-unlock recipe: pinned git candidate, upstream recipe with the pinned source, PCI ID patch input once")

# 3. locachy-gpu-unlock install / status / set / remove: the recipe built by
# locachy-build --local (a recording double that installs the outputs), the
# manifest, drop-ins and rc.conf through locachy_config's writers.
root = out / "unlock-root"
(root / "etc/locachy").mkdir(parents=True)
(root / "etc/locachy/packages").write_text("base\nlinux-cachyos\n", encoding="utf-8")
(root / "var/lib/pacman/local").mkdir(parents=True)
shutil.copytree(recipe_src, root / "usr/local/src/locachy/pkgbuilds/gpu-unlock")
shutil.copy2(recipe_src.parent / "adapter-lib.sh", root / "usr/local/src/locachy/pkgbuilds/adapter-lib.sh")
sys_pci = out / "sys-pci"
dev = sys_pci / "0000:01:00.0"
dev.mkdir(parents=True)
(dev / "vendor").write_text("0x10de\n")
(dev / "device").write_text("0x2460\n")
(dev / "class").write_text("0x030000\n")
(dev / "driver").symlink_to("/sys/bus/pci/drivers/nvidia")

fake_bin = out / "fake-bin"
fake_bin.mkdir(parents=True)
call_log = out / "unlock-calls.log"

def write_exec(path, body):
    path.write_text(body, encoding="utf-8")
    os.chmod(path, 0o755)

for name in ("locachy-pkg", "locachy-boot"):
    write_exec(fake_bin / name, f"#!/bin/sh\nprintf '{name} %s\\n' \"$*\" >>\"{call_log}\"\n")
write_exec(fake_bin / "locachy-build", f"""#!/bin/sh
printf 'locachy-build %s\\n' "$*" >>"{call_log}"
for pkg in gpu-unlock-dkms gpu-unlock-firmware; do
    mkdir -p "{root}/var/lib/pacman/local/$pkg-2.0.0-1"
    printf '%%NAME%%\\n%s\\n\\n%%VERSION%%\\n2.0.0-1\\n' "$pkg" >"{root}/var/lib/pacman/local/$pkg-2.0.0-1/desc"
done
""")
write_exec(fake_bin / "pacman", f"""#!/bin/sh
printf 'pacman %s\\n' "$*" >>"{call_log}"
[ "$1" != -Rns ] || rm -rf "{root}"/var/lib/pacman/local/gpu-unlock-*
""")
uenv = dict(os.environ)
uenv.update({
    "PATH": f"{fake_bin}:{os.environ.get('PATH', '')}",
    "LOCACHY_GPU_UNLOCK_ROOT": str(root),
    "LOCACHY_GPU_UNLOCK_SYS_PCI": str(sys_pci),
    "LOCACHY_GPU_UNLOCK_SYS_MODULE": str(out / "no-module"),
    "LOCACHY_GPU_UNLOCK_BOOT": str(fake_bin / "locachy-boot"),
    "LOCACHY_GPU_UNLOCK_PKG": str(fake_bin / "locachy-pkg"),
    "LOCACHY_GPU_UNLOCK_BUILD": str(fake_bin / "locachy-build"),
    "LOCACHY_MACHINES_DIR": str(src / "machines"),
})
unlock = load_script(src / "link/locachy-gpu-unlock", "locachy_gpu_unlock_mod")
for gone in ("resolve_build_user", "ensure_build_deps", "apply_extra_pci_ids", "load_upstream_meta",
             "sync_nvidia_dropin"):
    assert not hasattr(unlock, gone), gone

def run_unlock(*args, expect_ok=True):
    r = subprocess.run([sys.executable, "-B", str(src / "link/locachy-gpu-unlock"), *args],
                       env=uenv, capture_output=True, text=True)
    if expect_ok:
        assert r.returncode == 0, f"locachy-gpu-unlock {args} failed: {r.stderr}\n{r.stdout}"
    else:
        assert r.returncode != 0, f"locachy-gpu-unlock {args} unexpectedly succeeded"
    return r

st0 = json.loads(run_unlock("status", "--json").stdout)
assert st0["installed"] is False and st0["configured_targets"] == "off"
assert len(st0["nvidia_gpus"]) == 1 and st0["nvidia_gpus"][0]["device"] == "0x2460"
run_unlock("set", "all", expect_ok=False)  # not installed yet

# Install, with the upstream candidate synchronization doubled (no network).
with mock.patch.dict(os.environ, uenv, clear=False), \
     mock.patch.object(unlock.locachy_upstream, "sync_git_candidate", return_value=(None, None, {
         "pinned_ref": "", "source_authority": "https://github.com/Zagitta/gpu-unlock.git",
         "branch": "main", "packaging_commit": COMMIT})) as sync, \
     contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as err:
    assert unlock.main(["install", "--target", "all"]) == 0
    sync.assert_called_once_with("gpu-unlock", root / "usr/local/src/locachy/pkgbuilds/gpu-unlock",
                                 root / "var/lib/locachy/local-packages", net=lsys.in_net,
                                 activate=True, repo_url="", branch="")
assert "pins no commit or tag" in err.getvalue()
calls = call_log.read_text()
assert "locachy-pkg kernel headers on" in calls
assert "locachy-build -i --local gpu-unlock" in calls
assert "git clone" not in calls and "makepkg" not in calls and "pacman -U" not in calls and "setpriv" not in calls
st1 = json.loads(run_unlock("status", "--json").stdout)
assert st1["installed"] is True and st1["dkms_version"] == "2.0.0-1", st1
assert st1["configured_targets"] == "all"
assert st1["modload_configured"] is True and st1["modprobe_configured"] is True
ml = (root / "etc/modules-load.d/50-locachy-gpu-unlock.conf").read_text()
mp = (root / "etc/modprobe.d/50-locachy-gpu-unlock.conf").read_text()
assert "gpu_unlock" in ml
# Its own drop-in declares what it needs from nvidia: locachy-nvidia knows nothing of it.
assert "softdep nvidia pre: gpu_unlock" in mp and "options nvidia NVreg_DynamicPowerManagement=0x00" in mp
mf = (root / "etc/locachy/packages").read_text()
assert "gpu-unlock-dkms" in mf and "gpu-unlock-firmware" in mf
assert 'gpu_unlock_targets="all"' in (root / "etc/locachy/rc.conf").read_text()
assert (root / "etc/locachy/packages.lock").exists()  # written under the shared lock

run_unlock("set", "0000:01:00.0")
assert 'gpu_unlock_targets="0000:01:00.0"' in (root / "etc/locachy/rc.conf").read_text()
run_unlock("set", "bad;target", expect_ok=False)
run_unlock("set", "off")
assert "gpu_unlock_targets=" not in (root / "etc/locachy/rc.conf").read_text()
assert not (root / "etc/modules-load.d/50-locachy-gpu-unlock.conf").exists()
assert not (root / "etc/modprobe.d/50-locachy-gpu-unlock.conf").exists()
run_unlock("set", "all")
run_unlock("remove")
st2 = json.loads(run_unlock("status", "--json").stdout)
assert st2["installed"] is False and st2["configured_targets"] == "off"
assert (root / "etc/locachy/packages").read_text() == "base\nlinux-cachyos\n"
assert "pacman -Rns --noconfirm gpu-unlock-dkms gpu-unlock-firmware" in call_log.read_text()
nvidia_text = (src / "link/locachy-nvidia").read_text()
for gone in ("gpu_unlock", "gpu-unlock", "sync-dropin", "595", "615"):
    assert gone not in nvidia_text, gone
print("PASS locachy-gpu-unlock install through locachy-build --local, status, set, remove; nvidia knows nothing of it")

# 4. locachy-gpu-power: the machine profile declares the module, its modes and
# auto; nothing in the tool knows a machine. The real OMEN profile and package,
# then a second fake machine with its own package and modes, refused profiles,
# and remove after a profile change.
mdir = out / "power-machines"
mdir.mkdir()
for conf in (src / "machines").glob("*.conf"):
    shutil.copyfile(conf, mdir / conf.name)
shutil.copytree(src / "machines/hp-omen-gpu", mdir / "hp-omen-gpu")
# A second machine: another package (its dkms.conf names differ from its
# folder), a source subfolder, a symlink that is left out, other modes.
acme = mdir / "acme-gpu"
(acme / "src").mkdir(parents=True)
(acme / "dkms.conf").write_text(
    'PACKAGE_NAME="acme-power"\nPACKAGE_VERSION=0.3\nBUILT_MODULE_NAME[0]="acme_pwr"\n'
    'BUILT_MODULE_LOCATION[0]="src/"\nMAKE[0]="make -C ${kernel_source_dir} M=${dkms_tree}/${PACKAGE_NAME}/${PACKAGE_VERSION}/build"\n'
    'AUTOINSTALL="yes"\n', encoding="utf-8")
(acme / "Makefile").write_text("obj-m += src/acme_pwr.o\n", encoding="utf-8")
(acme / "src/acme_pwr.c").write_text("/* fixture */\n", encoding="utf-8")
(acme / "linked.c").symlink_to("/etc/hostname")
(acme / "modules-load.conf").write_text("# no alias\nacme_pwr\n", encoding="utf-8")
(mdir / "acme-laptop.conf").write_text(
    '# Hardware profile: a fixture machine\n'
    'description="Acme fixture laptop"\n'
    'gpu_power_method="module"\n'
    'gpu_power_driver="acme-gpu"\n'
    'gpu_power_modes="silent boost_2"\n'
    'gpu_power_params_silent="level=1"\n'
    'gpu_power_label_silent="fans off, 35 W"\n'
    'gpu_power_params_boost_2="level=3 boost=on curve=-1,2:3"\n'
    'gpu_power_auto="performance=boost_2 ac=boost_2 battery=silent"\n',
    encoding="utf-8")
# A package whose dkms.conf needs a shell to read: refused, never sourced.
evil = mdir / "evil-gpu"
evil.mkdir()
(evil / "dkms.conf").write_text(
    'PACKAGE_NAME="evil"\nPACKAGE_VERSION=$(touch ' + str(out / "sourced") + ')\nBUILT_MODULE_NAME[0]="evil"\n',
    encoding="utf-8")

proot = out / "power-root"
(proot / "etc/locachy").mkdir(parents=True)
rc_file = proot / "etc/locachy/rc.conf"
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
ps_dir = out / "sys-ps"
(ps_dir / "AC0").mkdir(parents=True)
(ps_dir / "AC0/type").write_text("Mains\n")
(ps_dir / "AC0/online").write_text("1\n")
sys_mod = out / "sys-module"
sys_mod.mkdir()

rm_log = out / "rmmod-calls.log"
busy = out / "rmmod-busy"
busy.mkdir()
# The kernel tools, first on PATH. rmmod refuses a module that has a marker in busy/
# ("in use") and otherwise unloads it by removing its /sys/module directory;
# modprobe only records its call.
hw_bin = out / "hw-bin"
hw_bin.mkdir()
write_exec(hw_bin / "rmmod", f"""#!/bin/sh
set -eu
printf 'rmmod %s\\n' "$*" >>"{rm_log}"
if [ -e "{busy}/$1" ]; then echo "rmmod: ERROR: Module $1 is in use" >&2; exit 1; fi
rm -rf "{sys_mod}/$1"
""")
modprobe_log = out / "modprobe-calls.log"
write_exec(hw_bin / "modprobe", f"#!/bin/sh\nprintf '%s\\n' \"$*\" >>\"{modprobe_log}\"\n")
# modinfo finds a module by its file in that kernel's tree.
write_exec(hw_bin / "modinfo", """#!/bin/sh
[ -f "$LOCACHY_GPU_POWER_ROOT/usr/lib/modules/$2/updates/dkms/$3.ko" ] || { echo "modinfo: ERROR: Module $3 not found." >&2; exit 1; }
""")
# DKMS as 3.5.1 behaves (dkms-project/dkms, dkms.in), its tree in dkms-tree/NAME: VERSION/KERNEL
# is a build, kernel-KERNEL names the version installed for it. A module (.ko) is the text of
# the .c files it was built from. dkms-result/NAME or NAME@KERNEL ("CODE TEXT") makes that
# package's builds end so.
dkms_tree, dkms_result, dkms_log = out / "dkms-tree", out / "dkms-result", out / "dkms-calls.log"
dkms_result.mkdir()
write_exec(hw_bin / "dkms", """#!/usr/bin/env python3
import os, pathlib, re, shutil, sys
out, root = pathlib.Path(os.environ["HW_OUT"]), pathlib.Path(os.environ["LOCACHY_GPU_POWER_ROOT"])
with (out / "dkms-calls.log").open("a", encoding="utf-8") as log:
    log.write(" ".join(sys.argv[1:]) + "\\n")
force = "--force" in sys.argv
command, *args = [a for a in sys.argv[1:] if a != "--force"]
trees = out / "dkms-tree"
copy = lambda ref: root / "usr/src" / ref.replace("/", "-")
broken = lambda ref: (trees / ref).is_dir() and not copy(ref).is_dir()

def die(code, text):
    print(text, file=sys.stderr)
    sys.exit(code)

def active(ref, kernel):
    link = trees / ref.split("/")[0] / f"kernel-{kernel}"
    return link if link.is_file() and link.read_text() == ref else None

def ko(ref, kernel):
    conf = copy(ref) / "dkms.conf"
    if not conf.is_file():
        die(4, "Error! Could not locate dkms.conf file.")
    module = re.search(r'BUILT_MODULE_NAME.0.="(.*)"', conf.read_text(encoding="utf-8"))[1]
    return root / "usr/lib/modules" / kernel / "updates/dkms" / f"{module}.ko"

def build(ref, kernel):
    if not (copy(ref) / "dkms.conf").is_file():
        die(2, "Error! Could not find module source directory.")
    made = trees / ref / kernel
    made.parent.mkdir(parents=True, exist_ok=True)
    if made.is_file() and not force:
        return
    made.unlink(missing_ok=True)
    for rule in (ref.split("/")[0], ref.split("/")[0] + "@" + kernel):
        if (out / "dkms-result" / rule).is_file():
            code, text = (out / "dkms-result" / rule).read_text(encoding="utf-8").split(" ", 1)
            die(int(code), text)
    made.write_text("".join(c.read_text(encoding="utf-8") for c in sorted(copy(ref).rglob("*.c"))), encoding="utf-8")

if command == "status" and not args:
    for ref in sorted(f"{v.parent.name}/{v.name}" for v in trees.glob("*/*") if v.is_dir()):
        kernels = sorted(p.name for p in (trees / ref).iterdir())
        if broken(ref) or not kernels:
            print(f"{ref}: {'broken' if broken(ref) else 'added'}")
            continue
        for kernel in kernels:
            print(f"{ref}, {kernel}, x86_64: {'installed' if active(ref, kernel) else 'built'}")
    sys.exit()
ref, *args = args
if broken(ref):
    die(4, f"Error! {ref} is broken!")
if command == "build" and args[:1] == ["-k"]:
    build(ref, args[1])
elif command == "install" and args[:1] == ["-k"]:
    kernel, made = args[1], trees / ref / args[1]
    if active(ref, kernel) and made.is_file() and not force:
        sys.exit()
    if not made.is_file():
        build(ref, kernel)
    there = ko(ref, kernel)
    if there.is_file() and there.read_text() == made.read_text() and not force:
        die(6, "Error! Installation aborted.")
    link = trees / ref.split("/")[0] / f"kernel-{kernel}"
    if link.is_file():
        if broken(link.read_text()):
            die(6, "Error! Failed to uninstall the version there.")
        ko(link.read_text(), kernel).unlink(missing_ok=True)
    there.parent.mkdir(parents=True, exist_ok=True)
    there.write_text(made.read_text())
    link.write_text(ref)
elif command == "remove" and args == ["--all"]:
    if not (trees / ref).is_dir():
        die(3, f"Error! {ref} is not located in the DKMS tree.")
    for made in (trees / ref).iterdir():
        if link := active(ref, made.name):
            ko(ref, made.name).unlink(missing_ok=True)
            link.unlink()
    shutil.rmtree(trees / ref)
else:
    die(1, f"Unknown action: {sys.argv}")
""")

penv = dict(os.environ)
penv.update({
    "PATH": f"{hw_bin}:{os.environ.get('PATH', '')}",
    "HW_OUT": str(out),
    "LOCACHY_GPU_POWER_ROOT": str(proot),
    "LOCACHY_MACHINES_DIR": str(mdir),
    "LOCACHY_GPU_POWER_NO_SIGNAL": "1",
    "LOCACHY_GPU_POWER_SYS_PS": str(ps_dir),
    "LOCACHY_GPU_POWER_SYS_MODULE": str(sys_mod),
})
# The installed kernels: the running one, another, and one without its headers.
running = os.uname().release
KERNELS = sorted((running, "6.1.0-other"))
for kernel in (*KERNELS, "6.0.0-bare"):
    (proot / "usr/lib/modules" / kernel).mkdir(parents=True)
    (proot / "usr/lib/modules" / kernel / "modules.order").touch()
for kernel in KERNELS:
    (proot / "usr/lib/modules" / kernel / "build").mkdir()

def run_power(*args, expect_ok=True):
    r = subprocess.run([sys.executable, "-B", str(src / "link/locachy-gpu-power"), *args],
                       env=penv, capture_output=True, text=True)
    if expect_ok:
        assert r.returncode == 0, f"locachy-gpu-power {args} failed: {r.stderr}\n{r.stdout}"
    else:
        assert r.returncode != 0, f"locachy-gpu-power {args} unexpectedly succeeded"
    return r

def power_status(expect_ok=True):
    r = run_power("status", "--json", expect_ok=expect_ok)
    return json.loads(r.stdout)

modload_d = proot / "etc/modules-load.d"
modprobe_d = proot / "etc/modprobe.d"
omen_ml = modload_d / "50-locachy-hp-omen-gpu.conf"
omen_mp = modprobe_d / "50-locachy-hp-omen-gpu.conf"
acme_ml = modload_d / "50-locachy-acme-power.conf"
acme_mp = modprobe_d / "50-locachy-acme-power.conf"
HEADER = "# Managed by locachy-gpu-power\n"

# 4a. The OMEN profile as data: exactly the modes and auto of the old built-in table.
pst0 = power_status()
assert pst0["error"] == "", pst0
assert (pst0["method"], pst0["driver"], pst0["module"]) == ("module", "hp-omen-gpu", "hp_omen_gpu")
assert [(m["name"], m["params"]) for m in pst0["modes"]] == [
    ("full", "ctgp=1 ppab=1 dstate=1"),
    ("ctgp", "ctgp=1 ppab=0 dstate=1"),
    ("stock", "ctgp=0 ppab=0 dstate=1"),
    ("eco", "ctgp=0 ppab=0 dstate=2"),
], pst0["modes"]
assert all(m["label"] for m in pst0["modes"])
assert (pst0["mode"], pst0["effective_mode"], pst0["params"]) == ("full", "full", "ctgp=1 ppab=1 dstate=1")
assert pst0["module_loaded"] is False and pst0["modprobe_configured"] is False
assert pst0["nvidia_powerd"] is True and pst0["nvidia_powerd_available"] is False
assert pst0["nvidia_powerd_service"] is False
(sys_mod / "hp_omen_gpu").mkdir()
assert power_status()["module_loaded"] is True
(sys_mod / "hp_omen_gpu").rmdir()

run_power("apply")
dkms_dir = proot / "usr/src/hp-omen-gpu-1.1"
assert sorted(p.name for p in dkms_dir.iterdir()) == sorted(p.name for p in (src / "machines/hp-omen-gpu").iterdir())
for f in dkms_dir.iterdir():
    assert stat.S_IMODE(f.stat().st_mode) == 0o644, f
assert omen_ml.read_text() == (src / "machines/hp-omen-gpu/modules-load.conf").read_text(), omen_ml.read_text()
assert omen_ml.read_text().endswith("\nhp_omen_gpu\n")
assert [p.name for p in sorted((dkms_tree / "hp-omen-gpu/1.1").iterdir())] == KERNELS
assert modprobe_log.read_text() == "hp_omen_gpu ctgp=1 ppab=1 dstate=1\n"
assert omen_mp.read_text() == HEADER + "options hp_omen_gpu ctgp=1 ppab=1 dstate=1\n", omen_mp.read_text()
assert stat.S_IMODE(omen_mp.stat().st_mode) == 0o644
assert "service_nvidia_powerd=" not in rc_file.read_text()
assert power_status()["modprobe_configured"] is True

# Install fake nvidia-powerd binary inside isolated root and toggle on/off.
(proot / "usr/bin").mkdir(parents=True)
write_exec(proot / "usr/bin/nvidia-powerd", "#!/bin/sh\nexit 0\n")
run_power("nvidia-powerd", "on")
rc_txt = rc_file.read_text()
assert 'nvidia_powerd="1"' in rc_txt and 'service_nvidia_powerd="/usr/bin/nvidia-powerd"' in rc_txt
assert power_status()["nvidia_powerd_service"] is True
run_power("nvidia-powerd", "off")
rc_txt = rc_file.read_text()
assert 'nvidia_powerd="0"' in rc_txt and "service_nvidia_powerd=" not in rc_txt

for mode, want in (("ctgp", "ctgp=1 ppab=0 dstate=1"),
                   ("stock", "ctgp=0 ppab=0 dstate=1"),
                   ("eco", "ctgp=0 ppab=0 dstate=2"),
                   ("full", "ctgp=1 ppab=1 dstate=1")):
    run_power("apply", mode)
    assert omen_mp.read_text() == HEADER + f"options hp_omen_gpu {want}\n"
    assert f'gpu_power_mode="{mode}"' in rc_file.read_text()

# A mode this profile does not offer, or no mode name at all: refused, nothing changed.
for bad in ("turbo", "boost_2", "Full", "full;id", ""):
    r = run_power("apply", bad, expect_ok=False)
    assert "locachy-gpu-power:" in r.stderr, r.stderr
assert 'gpu_power_mode="full"' in rc_file.read_text()
assert omen_mp.read_text() == HEADER + "options hp_omen_gpu ctgp=1 ppab=1 dstate=1\n"

# auto mode follows power_profile and AC status, from gpu_power_auto.
for prof, ac, want in (
    ("performance", "1", "ctgp=1 ppab=1 dstate=1"),
    ("balanced", "1", "ctgp=1 ppab=0 dstate=1"),
    ("power", "1", "ctgp=0 ppab=0 dstate=2"),
    ("auto", "1", "ctgp=1 ppab=0 dstate=1"),
    ("auto", "0", "ctgp=0 ppab=0 dstate=1"),
    ("power", "0", "ctgp=0 ppab=0 dstate=2"),
):
    (ps_dir / "AC0/online").write_text(ac + "\n")
    rc_file.write_text(f'machine="hp-omen-17-ck1"\npower_profile="{prof}"\ngpu_power_mode="auto"\n')
    run_power("apply")
    got = omen_mp.read_text()
    assert got == HEADER + f"options hp_omen_gpu {want}\n", f"auto ({prof}, ac={ac}): expected {want!r}, got {got!r}"
    assert power_status()["params"] == want
print("PASS locachy-gpu-power OMEN profile data: modes, drop-ins, auto/AC mapping, nvidia-powerd")

# 4b. A second machine with its own package and modes: nothing is OMEN-bound.
(ps_dir / "AC0/online").write_text("1\n")
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
ast = power_status()
assert ast["error"] == "", ast
assert (ast["driver"], ast["module"]) == ("acme-gpu", "acme_pwr")
assert ast["modes"] == [
    {"name": "silent", "label": "fans off, 35 W", "params": "level=1"},
    {"name": "boost_2", "label": "", "params": "level=3 boost=on curve=-1,2:3"},
], ast["modes"]
assert (ast["mode"], ast["effective_mode"]) == ("auto", "boost_2")
r = run_power("apply")
acme_src = proot / "usr/src/acme-power-0.3"
assert (acme_src / "dkms.conf").is_file() and (acme_src / "Makefile").is_file()
assert (acme_src / "src/acme_pwr.c").is_file() and stat.S_IMODE((acme_src / "src").stat().st_mode) == 0o755
assert not (acme_src / "linked.c").exists() and not (acme_src / "linked.c").is_symlink()
assert "linked.c: not a regular file, left out" in r.stdout, r.stdout
assert acme_ml.read_text() == "# no alias\nacme_pwr\n"
assert acme_mp.read_text() == HEADER + "options acme_pwr level=3 boost=on curve=-1,2:3\n"
# The previous machine's driver is gone: not loaded at the next start, not built for the next kernel.
assert not omen_ml.exists() and not omen_mp.exists()
assert not dkms_dir.exists() and not (dkms_tree / "hp-omen-gpu/1.1").exists()
(ps_dir / "AC0/online").write_text("0\n")
run_power("apply")
assert acme_mp.read_text() == HEADER + "options acme_pwr level=1\n"
run_power("apply", "boost_2")
assert acme_mp.read_text() == HEADER + "options acme_pwr level=3 boost=on curve=-1,2:3\n"
run_power("apply", "full", expect_ok=False)
# /sys/module names a module with underscores.
(acme / "dkms.conf").write_text((acme / "dkms.conf").read_text().replace('"acme_pwr"', '"acme-pwr"'))
(sys_mod / "acme_pwr").mkdir()
assert power_status()["module_loaded"] is True
(sys_mod / "acme_pwr").rmdir()
(acme / "dkms.conf").write_text((acme / "dkms.conf").read_text().replace('"acme-pwr"', '"acme_pwr"'))
print("PASS locachy-gpu-power second machine: its own package, modes, drop-ins; the previous driver's removed")

# 4c. Refused profiles: a clear error, nothing written.
def refused(extra, needle):
    rc_file.write_text('machine="acme-laptop"\ngpu_power_mode="silent"\n' + extra, encoding="utf-8")
    before = acme_mp.read_text()
    st = power_status(expect_ok=False)
    assert needle in st["error"], (extra, st["error"])
    r = run_power("apply", expect_ok=False)
    assert needle in r.stderr, (extra, r.stderr)
    assert acme_mp.read_text() == before
    assert 'gpu_power_mode="silent"' in rc_file.read_text()
    return st

refused('gpu_power_params_silent="level=1 fan=$(id)"\n', "'fan=$(id)' is not name=value")
refused('gpu_power_params_silent="level=1 ;reboot"\n', "';reboot' is not name=value")
refused('gpu_power_params_silent="level=1 level=2"\n', "level is given twice")
st = refused('gpu_power_auto="ac=turbo battery=silent"\n', "'turbo' is not one of gpu_power_modes")
assert st["modes"] == [] and st["effective_mode"] == ""
refused('gpu_power_auto="performance=boost_2 ac=boost_2"\n', "gpu_power_auto has no battery=")
refused('gpu_power_auto="turbo=boost_2 ac=boost_2 battery=silent"\n', "is not KEY=MODE")
refused('gpu_power_modes="silent auto"\n', "'auto' is not a mode name")
refused('gpu_power_modes="silent boost_2 eco"\n', "gpu_power_params_eco is missing")
refused('gpu_power_method="hp-omen-wmi"\n', "unknown gpu_power_method 'hp-omen-wmi'")
refused('gpu_power_driver="../acme-gpu"\n', "is not a driver package name")
refused('gpu_power_driver="no-such-gpu"\n', "has no dkms.conf")
refused('gpu_power_driver="evil-gpu"\n', "PACKAGE_VERSION is not a plain value")
assert not (out / "sourced").exists(), "dkms.conf was run as shell"
rc_file.write_text('machine="acme-laptop"\ngpu_power_mode="eco"\n', encoding="utf-8")
st = power_status(expect_ok=False)
assert "gpu_power_mode 'eco' is not offered" in st["error"] and len(st["modes"]) == 2, st
run_power("apply", expect_ok=False)
print("PASS locachy-gpu-power refuses bad params, unknown auto targets, unknown methods, unreadable dkms.conf")

# 4d. remove after a profile change: every managed drop-in goes (the old OMEN
# header too), another tool's stays; the driver there is goes, whatever the profile.
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
run_power("apply")
assert omen_mp.is_file() and not acme_mp.exists()
old_style = modprobe_d / "50-locachy-old.conf"
old_style.write_text("# Managed by locachy-gpu-power: HP OMEN BIOS dGPU power modes\noptions x y=1\n")
other = modprobe_d / "50-locachy-gpu-unlock.conf"
other.write_text("# Managed by locachy-gpu-unlock\nsoftdep nvidia pre: gpu_unlock\n")
rc_file.write_text('machine="acme-laptop"\nnvidia_powerd="1"\nservice_nvidia_powerd="/usr/bin/nvidia-powerd"\n',
                   encoding="utf-8")
assert dkms_dir.is_dir() and not acme_src.exists()
r = run_power("remove")
assert not omen_ml.exists() and not omen_mp.exists() and not old_style.exists()
assert other.is_file()
assert not dkms_dir.exists() and not (dkms_tree / "hp-omen-gpu/1.1").exists()
rc_txt = rc_file.read_text()
assert 'nvidia_powerd="0"' in rc_txt and "service_nvidia_powerd=" not in rc_txt
assert "removed the GPU power driver and its drop-ins" in r.stdout, r.stdout
# A machine without a method: apply removes managed drop-ins and only syncs nvidia-powerd.
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
run_power("apply")
assert omen_mp.is_file()
rc_file.write_text('machine="x230-agan"\n', encoding="utf-8")
nst = power_status()
assert (nst["method"], nst["modes"], nst["error"]) == ("none", [], "")
run_power("apply", "full", expect_ok=False)
r = run_power("apply")
assert "no machine gpu_power_method" in r.stdout
assert not omen_ml.exists() and not omen_mp.exists() and other.is_file() and not dkms_dir.exists()
run_power("remove")
# A profile whose driver cannot be read: remove needs only its own record.
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
run_power("apply")
rc_file.write_text('machine="acme-laptop"\ngpu_power_driver="no-such-gpu"\nnvidia_powerd="1"\n', encoding="utf-8")
run_power("remove")
assert not omen_ml.exists() and not omen_mp.exists() and 'nvidia_powerd="0"' in rc_file.read_text()
assert not dkms_dir.exists() and not (proot / "var/lib/locachy/driver-packages").exists()
print("PASS locachy-gpu-power remove after a profile change, and apply without a method, clean the driver and managed drop-ins")

# 4f. A profile switch unloads the module the previous profile loaded (rmmod) and
# records what was applied; the old package goes from DKMS; an in-use module
# keeps the record and says why, and the next apply retries; an unreadable record
# is an error, never a guess; a machine without a method unloads it too.
state_file = proot / "var/lib/locachy/gpu-power.json"
omen_dkms = proot / "usr/src/hp-omen-gpu-1.1"
(sys_mod / "hp_omen_gpu").mkdir(exist_ok=True)           # OMEN's module is loaded
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
run_power("apply")
assert json.loads(state_file.read_text()) == {"module": "hp_omen_gpu", "package": "hp-omen-gpu"}, state_file.read_text()
st = power_status()
assert (st["applied_module"], st["applied_module_loaded"], st["stale_module"]) == ("hp_omen_gpu", True, "")

# OMEN -> the second machine: the loaded OMEN module is unloaded; the record says so.
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
r = run_power("apply")
assert "unloaded previously applied module hp_omen_gpu" in r.stdout, r.stdout
assert rm_log.read_text() == "rmmod hp_omen_gpu\n", rm_log.read_text()
assert not (sys_mod / "hp_omen_gpu").exists()
assert json.loads(state_file.read_text()) == {
    "module": "acme_pwr", "package": "acme-power", "unloaded_module": "hp_omen_gpu"}, state_file.read_text()
assert not omen_dkms.exists(), "the profile no longer names the old package"
assert acme_mp.is_file() and not omen_mp.exists()
st = power_status()
assert (st["applied_module"], st["unloaded_module"], st["stale_module"], st["unload_error"]) == (
    "acme_pwr", "hp_omen_gpu", "", "")
assert "unloaded: hp_omen_gpu" in run_power("status").stdout

# In use: the apply fails before anything else changes, the record keeps the module
# and says why; status shows it; once the module is free, the next apply retries.
(sys_mod / "acme_pwr").mkdir()
(busy / "acme_pwr").write_text("", encoding="utf-8")
rc_file.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
r = run_power("apply", expect_ok=False)
assert "could not unload previously applied module acme_pwr" in r.stderr and "in use" in r.stderr, r.stderr
rec = json.loads(state_file.read_text())
assert (rec["module"], rec["package"]) == ("acme_pwr", "acme-power") and "in use" in rec["unload_error"], rec
assert (sys_mod / "acme_pwr").is_dir() and not omen_mp.exists() and acme_mp.is_file() and acme_src.is_dir()
assert 'machine="hp-omen-17-ck1"' in rc_file.read_text() and 'gpu_power_mode=' not in rc_file.read_text()
st = power_status()
assert "in use" in st["unload_error"] and st["stale_module"] == "acme_pwr" and st["applied_module_loaded"] is True
(busy / "acme_pwr").unlink()
run_power("apply")
assert json.loads(state_file.read_text()) == {
    "module": "hp_omen_gpu", "package": "hp-omen-gpu", "unloaded_module": "acme_pwr"}, state_file.read_text()
assert not (sys_mod / "acme_pwr").exists() and omen_mp.is_file()
print("PASS locachy-gpu-power profile switch unloads the previous module, removes its package; in use keeps both and retries")

# remove after a switch: the recorded module is unloaded and its package goes; the
# record names what was unloaded.
(sys_mod / "hp_omen_gpu").mkdir(exist_ok=True)
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
run_power("remove")
assert json.loads(state_file.read_text()) == {"module": "", "package": "", "unloaded_module": "hp_omen_gpu"}, state_file.read_text()
assert not (sys_mod / "hp_omen_gpu").exists() and not acme_src.exists() and not omen_dkms.exists()
assert not acme_mp.exists() and not omen_mp.exists()
st = power_status()
assert (st["applied_module"], st["unloaded_module"], st["error"]) == ("", "hp_omen_gpu", "")
print("PASS locachy-gpu-power remove after a switch: recorded module unloaded, its package removed")

# A machine without a method unloads the recorded module too.
(sys_mod / "acme_pwr").mkdir(exist_ok=True)
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
run_power("apply")
assert json.loads(state_file.read_text())["module"] == "acme_pwr"
rc_file.write_text('machine="x230-agan"\n', encoding="utf-8")
r = run_power("apply")
assert "unloaded previously applied module acme_pwr" in r.stdout and not (sys_mod / "acme_pwr").exists(), r.stdout
assert json.loads(state_file.read_text()) == {"module": "", "package": "", "unloaded_module": "acme_pwr"}
print("PASS locachy-gpu-power apply on a machine without a method unloads the recorded module")

# An unreadable record is reported by status, apply and remove, and never overwritten.
state_file.write_text("{not json", encoding="utf-8")
r = run_power("status", "--json", expect_ok=False)
assert "unreadable applied GPU power state" in json.loads(r.stdout)["error"], r.stdout
r = run_power("apply", expect_ok=False)
assert "unreadable applied GPU power state" in r.stderr, r.stderr
r = run_power("remove", expect_ok=False)
assert "unreadable applied GPU power state" in r.stderr, r.stderr
assert state_file.read_text(encoding="utf-8") == "{not json"
state_file.unlink()
print("PASS locachy-gpu-power unreadable applied-state record: reported by status, apply and remove, not guessed")

# 4g. driver_packages (locachy_drivers.py), through the path gpu_power_driver takes:
# every named package registered and built for each kernel with headers, its
# modules-load.conf in place; nothing built twice; changed sources built again; a
# new version in the old one's place; no longer named, removed; a build DKMS rules
# out is no error; a failed one gives its reason and stops no other.
import locachy_drivers
drivers_record = proot / "var/lib/locachy/driver-packages"

def make_driver(name, version="1.0", load=""):
    (mdir / name).mkdir(exist_ok=True)
    module = name.replace("-", "_")
    (mdir / name / "dkms.conf").write_text(
        f'PACKAGE_NAME="{name}"\nPACKAGE_VERSION="{version}"\nBUILT_MODULE_NAME[0]="{module}"\n', encoding="utf-8")
    (mdir / name / f"{module}.c").write_text("/* fixture */\n", encoding="utf-8")
    if load:
        (mdir / name / "modules-load.conf").write_text(load, encoding="utf-8")

def run_drivers(rc_text, expect_ok=True, **env):
    """locachy_drivers.py as make.sh runs it: the run, and the DKMS calls that change something."""
    rc_file.write_text(rc_text, encoding="utf-8")
    dkms_log.write_text("", encoding="utf-8")
    r = subprocess.run([sys.executable, "-B", str(src / "link/locachy_drivers.py"), str(proot)],
                       env={**penv, **env}, capture_output=True, text=True)
    assert (r.returncode == 0) is expect_ok, (rc_text, r.returncode, r.stdout, r.stderr)
    return r, [line for line in dkms_log.read_text(encoding="utf-8").splitlines() if line != "status"]

def built(ref):
    return sorted(p.name for p in (dkms_tree / ref).glob("*"))

copy = lambda ref: proot / "usr/src" / ref.replace("/", "-")
installs = lambda ref, kernels=None: [f"{step} --force {ref} -k {kernel}" for kernel in kernels or KERNELS for step in ("build", "install")]
module_at = lambda module, kernel: proot / "usr/lib/modules" / kernel / "updates/dkms" / f"{module}.ko"
modules = lambda module: {path.read_text() for kernel in KERNELS if (path := module_at(module, kernel)).is_file()}
uart_ml = modload_d / "50-locachy-acme-uart.conf"
make_driver("acme-uart", load="# before the others\nacme_uart\n")
make_driver("acme-thermal")
TABLET = 'machine="acme-tablet"\n'
(mdir / "acme-tablet.conf").write_text(
    'description="Acme fixture tablet"\ndriver_packages="acme-uart acme-thermal"\n', encoding="utf-8")

# A machine that names none, with nothing registered: DKMS is not even asked.
r, calls = run_drivers('machine="x230-agan"\n')
assert (r.stdout, r.stderr, dkms_log.read_text()) == ("", "", "") and not drivers_record.exists(), r
# Another root's kernels, not the running one's alone: as in the installer's chroot.
r, calls = run_drivers(TABLET)
assert calls == [*installs("acme-thermal/1.0"), *installs("acme-uart/1.0")], calls
assert "no headers, so nothing is built for kernel 6.0.0-bare" in r.stderr, r.stderr
assert drivers_record.read_text() == "acme-thermal/1.0 acme-thermal\nacme-uart/1.0 acme-uart\n", drivers_record.read_text()
assert (copy("acme-uart/1.0") / "acme_uart.c").is_file() and (copy("acme-thermal/1.0") / "dkms.conf").is_file()
assert uart_ml.read_text() == "# before the others\nacme_uart\n" and stat.S_IMODE(uart_ml.stat().st_mode) == 0o644
assert not (modload_d / "50-locachy-acme-thermal.conf").exists()
r, calls = run_drivers(TABLET)
assert calls == [], "an unchanged package was built again"
assert r.stderr == "", f"the missing headers were said again: {r.stderr}"
second = proot / "usr/lib/modules/6.0.1-bare"  # another kernel without them: said, and that one alone
second.mkdir()
(second / "modules.order").touch()
r, calls = run_drivers(TABLET)
assert calls == [] and r.stderr == "locachy-drivers: no headers, so nothing is built for kernel 6.0.1-bare\n", (calls, r.stderr)
shutil.rmtree(second)
print("PASS driver_packages: registered, built for every kernel with headers, modules-load.d drop-in; a second run builds nothing; a kernel without headers is said once")

# An update: other sources of the same version, a new version, a new kernel, a load list taken back.
(mdir / "acme-uart/acme_uart.c").write_text("/* fixed */\n", encoding="utf-8")
(mdir / "acme-uart/modules-load.conf").unlink()
make_driver("acme-thermal", version="1.1")
(proot / "usr/lib/modules/6.0.0-bare/build").mkdir()
KERNELS = sorted((*KERNELS, "6.0.0-bare"))
r, calls = run_drivers(TABLET)
assert calls == [*installs("acme-thermal/1.1"), *installs("acme-uart/1.0"), "remove acme-thermal/1.0 --all"], calls
assert modules("acme_uart") == {"/* fixed */\n"} and modules("acme_thermal") == {"/* fixture */\n"}
assert (copy("acme-uart/1.0") / "acme_uart.c").read_text() == "/* fixed */\n" and not uart_ml.exists()
assert not copy("acme-thermal/1.0").exists() and copy("acme-thermal/1.1").is_dir()
assert drivers_record.read_text() == "acme-thermal/1.1 acme-thermal\nacme-uart/1.0 acme-uart\n"
print("PASS driver_packages: changed sources, a new version and a new kernel are built, the old version goes")

# Both keys. The GPU's driver is locachy-gpu-power's to apply; from then on it is kept
# current here too, and remove takes it alone. What only the last profile named goes.
make_driver("acme-uart", load="acme_uart\n")
run_drivers(TABLET)
assert uart_ml.is_file()
BOTH = 'machine="acme-laptop"\ndriver_packages="acme-thermal"\n'
r, calls = run_drivers(BOTH)
assert calls == ["remove acme-uart/1.0 --all"], calls
assert not copy("acme-uart/1.0").exists() and not uart_ml.exists() and not acme_src.exists(), r.stdout
run_power("apply")
assert built("acme-power/0.3") == built("acme-thermal/1.1") == KERNELS and acme_ml.is_file() and acme_mp.is_file()
(acme / "src/acme_pwr.c").write_text("/* fixed */\n", encoding="utf-8")
r, calls = run_drivers(BOTH)
assert calls == installs("acme-power/0.3"), calls
acme_conf = (acme / "dkms.conf").read_text(encoding="utf-8")
(acme / "dkms.conf").write_text(acme_conf.replace("=0.3", "=0.4"), encoding="utf-8")
assert run_drivers(BOTH)[1] == [*installs("acme-power/0.4"), "remove acme-power/0.3 --all"]
(acme / "dkms.conf").write_text(acme_conf, encoding="utf-8")
assert run_drivers(BOTH)[1] == [*installs("acme-power/0.3"), "remove acme-power/0.4 --all"]
run_power("remove")
assert not acme_src.exists() and not acme_ml.exists() and not acme_mp.exists() and copy("acme-thermal/1.1").is_dir()
assert run_drivers(BOTH)[1] == [], "remove did not last"
r, calls = run_drivers('machine="x230-agan"\n')
assert calls == ["remove acme-thermal/1.1 --all"] and not drivers_record.exists() and not copy("acme-thermal/1.1").exists()
print("PASS driver_packages and gpu_power_driver: one path; the GPU's kept current once applied, removed alone; unnamed ones removed")

# DKMS's exit 77 (BUILD_EXCLUSIVE_*): said, no error. A failed build: its reason, exit 1,
# the other package built all the same; built once it can be.
(dkms_result / "acme-thermal").write_text(
    "77 Warning: dkms.conf for module acme-thermal/1.1 includes BUILD_EXCLUSIVE directives", encoding="utf-8")
r, calls = run_drivers(TABLET)
assert all(f"acme-thermal/1.1: not needed for kernel {kernel}" in r.stdout for kernel in KERNELS), r.stdout
assert r.stderr == "" and built("acme-uart/1.0") == KERNELS and built("acme-thermal/1.1") == [], r.stderr
(dkms_result / "acme-thermal").write_text("10 Error! Bad return status for module build\nConsult make.log", encoding="utf-8")
(copy("acme-uart/1.0") / "acme_uart.c").unlink()
r, calls = run_drivers(TABLET, expect_ok=False)
for kernel in KERNELS:
    assert f"acme-thermal/1.1: build for kernel {kernel} failed: Error! Bad return status for module build\nConsult make.log" in r.stderr, r.stderr
assert built("acme-uart/1.0") == KERNELS and built("acme-thermal/1.1") == []
(dkms_result / "acme-thermal").unlink()
assert run_drivers(TABLET)[1] == installs("acme-thermal/1.1")
# The GPU's: apply gives the reason and sets no options for a module that is not there.
(dkms_result / "acme-power").write_text("10 Error! Bad return status for module build", encoding="utf-8")
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
r = run_power("apply", expect_ok=False)
assert f"acme-power/0.3: build for kernel {running} failed: Error! Bad return status" in r.stderr and not acme_mp.exists(), r.stderr
(dkms_result / "acme-power").unlink()
run_power("remove")
print("PASS driver_packages: a build DKMS rules out is not needed, a failed one says why, stops no other and is tried again")

# Refused before anything changes: a name that is no package, no DKMS.
run_drivers(TABLET)
for extra, env, why in (('driver_packages="acme-gone"\n', {}, "has no dkms.conf"),
                        ('driver_packages="../acme-uart"\n', {}, "is not a driver package name"),
                        ("", {"PATH": str(busy)}, "DKMS is not installed")):
    r, calls = run_drivers(TABLET + extra, expect_ok=False, **env)
    assert why in r.stderr and calls == [] and copy("acme-uart/1.0").is_dir(), (r.stderr, calls)
    assert drivers_record.read_text() == "acme-thermal/1.1 acme-thermal\nacme-uart/1.0 acme-uart\n"
print("PASS driver_packages: a name that is no package and a missing DKMS are refused with the reason, nothing changed")

# A failed build costs nothing that works: a new version replaces the old one kernel by
# kernel, and the old one goes once every kernel has the new; changed sources of one
# version likewise. What failed is tried again.
last = KERNELS[-1]
make_driver("acme-thermal", version="1.2")
(mdir / "acme-thermal/acme_thermal.c").write_text("/* 1.2 */\n", encoding="utf-8")
(dkms_result / f"acme-thermal@{last}").write_text("10 Error! Bad return status", encoding="utf-8")
r, calls = run_drivers(TABLET, expect_ok=False)
assert calls == installs("acme-thermal/1.2")[:-1], calls
assert module_at("acme_thermal", last).read_text() == "/* fixture */\n", "the working module went with the failed build"
assert module_at("acme_thermal", KERNELS[0]).read_text() == "/* 1.2 */\n"
assert "acme-thermal/1.1 acme-thermal\nacme-thermal/1.2 acme-thermal\n" in drivers_record.read_text()
(dkms_result / f"acme-thermal@{last}").unlink()
assert run_drivers(TABLET)[1] == [*installs("acme-thermal/1.2", [last]), "remove acme-thermal/1.1 --all"]
assert modules("acme_thermal") == {"/* 1.2 */\n"}
(mdir / "acme-thermal/acme_thermal.c").write_text("/* 1.2, fixed */\n", encoding="utf-8")
(dkms_result / "acme-thermal").write_text("10 Error! Bad return status", encoding="utf-8")
run_drivers(TABLET, expect_ok=False)
assert modules("acme_thermal") == {"/* 1.2 */\n"}, "the working module went with the failed build"
(dkms_result / "acme-thermal").unlink()
assert run_drivers(TABLET)[1] == installs("acme-thermal/1.2") and modules("acme_thermal") == {"/* 1.2, fixed */\n"}
# A new version of the same sources (DKMS's exit 6 without --force); a run that was interrupted.
make_driver("acme-uart", version="1.1")
assert run_drivers(TABLET)[1] == [*installs("acme-uart/1.1"), "remove acme-uart/1.0 --all"] and uart_ml.is_file()
(copy("acme-uart/1.1") / ".building").touch()
assert run_drivers(TABLET)[1] == installs("acme-uart/1.1") and run_drivers(TABLET)[1] == []
print("PASS driver_packages: a working module stays until its replacement is built, per kernel; a failed or interrupted build is tried again")

# After a kernel update the running kernel's tree is put back with its modules
# (.locachy-preserved) while DKMS's pacman hook has dropped that kernel: nothing to
# build, no failure.
(dkms_tree / "acme-thermal/1.2" / running).unlink()
(dkms_tree / "acme-thermal" / f"kernel-{running}").unlink()
preserved = proot / "usr/lib/modules" / running / ".locachy-preserved"
preserved.touch()
r, calls = run_drivers(TABLET)
assert calls == [] and r.stderr == "" and module_at("acme_thermal", running).is_file(), (calls, r.stderr)
preserved.unlink()
assert run_drivers(TABLET)[1] == installs("acme-thermal/1.2", [running])
print("PASS driver_packages: a running kernel's preserved tree is left alone")

# The /usr/src copy is gone and DKMS says "broken" (exit 4): written back, for a named
# package, for the old version a new one replaces, and for one that is only removed.
shutil.rmtree(copy("acme-uart/1.1"))
assert run_drivers(TABLET)[1] == installs("acme-uart/1.1")
shutil.rmtree(copy("acme-uart/1.1"))
make_driver("acme-uart", version="1.2")
assert run_drivers(TABLET)[1] == [*installs("acme-uart/1.2"), "remove acme-uart/1.1 --all"]
shutil.rmtree(copy("acme-uart/1.2"))
r, calls = run_drivers('machine="x230-agan"\n')
assert calls == ["remove acme-thermal/1.2 --all", "remove acme-uart/1.2 --all"] and not drivers_record.exists(), r.stderr
assert modules("acme_uart") == modules("acme_thermal") == set() and not copy("acme-uart/1.2").exists()
print("PASS driver_packages: a missing /usr/src copy is written back, so DKMS can replace or remove the package")

# A GPU driver registered before there was a record, in an older version: taken over.
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
run_power("apply")
drivers_record.unlink()
(acme / "dkms.conf").write_text(acme_conf.replace("=0.3", "=0.4"), encoding="utf-8")
assert run_drivers('machine="acme-laptop"\n')[1] == [*installs("acme-power/0.4"), "remove acme-power/0.3 --all"]
# A mode change with no module to load for the running kernel: the loaded one is not unloaded.
module_at("acme_pwr", running).unlink()
(sys_mod / "acme_pwr").mkdir()
modprobe_log.write_text("", encoding="utf-8")
options = acme_mp.read_text()
r = run_power("apply", "silent", expect_ok=False)
assert "Module acme_pwr not found" in r.stderr and modprobe_log.read_text() == "" and acme_mp.read_text() == options, r.stderr
(sys_mod / "acme_pwr").rmdir()
run_power("remove")
(acme / "dkms.conf").write_text(acme_conf, encoding="utf-8")
print("PASS GPU driver: an unrecorded older version is replaced; a mode change never unloads what it cannot load again")

# locachy-pkg: DKMS is declared by the profile, installed before the drivers are built
# and purged only after they are removed; another kernel comes with its headers; a
# driver that fails fails the plain sync alone, and is its last line.
pkg_mod = load_script(src / "link/locachy-pkg", "locachy_pkg_mod")
pkg_manifest = out / "pkg-manifest"
pkg_manifest.write_text("base\n", encoding="utf-8")
headers = lsys.arch_info()["default_kernel"] + "-headers"  # with them DKMS can build at all
has_headers = {headers, "linux-lts-headers"}  # the repositories' headers: linux-bare is a kernel without
def pkg_sync(rc_text, installed, source="ready", kernel="linux-lts"):
    rc_file.write_text(rc_text, encoding="utf-8")
    order, db = [], dict.fromkeys(installed, ())
    def pacman(command, *, quiet=False):
        order.append(" ".join(command[1:]))
        if "-Rns" in command:
            db.pop("dkms", None)
        return True
    def drivers():
        order.append("drivers")
        return ["a driver failed"]
    doubles = dict(RC_CONF=str(rc_file), MACHINES_DIR=str(mdir), module_definitions=dict, load_manifest=lambda *_: ["base"],
                   MANIFEST=str(pkg_manifest), LOCAL_DB=str(out / "no-local-db"),
                   transaction_closure=lambda names, *, resolve=False: set(names) <= has_headers,
                   load_installed_db=lambda: (dict(db), {n: [n] for n in db}, {"base"}), baseline_recipes=dict,
                   tracked_recipes=lambda _: {}, local_recipes=lambda build=True: {}, local_names=lambda recipes=None: set(),
                   needed_gpu_packages=lambda *_: [], gpu_packages=lambda *_: [], pacman_names=lambda *_: [], run_pacman=pacman,
                   install_missing=lambda missing, *_: order.append("install " + " ".join(missing)) or db.update(dict.fromkeys(missing, ())) or 0,
                   source_state=lambda: source)
    said = io.StringIO()
    with contextlib.ExitStack() as patches, contextlib.redirect_stdout(said), contextlib.redirect_stderr(said):
        for name, double in doubles.items():
            patches.enter_context(mock.patch.object(pkg_mod, name, double))
        patches.enter_context(mock.patch.object(pkg_mod.locachy_drivers, "sync", drivers))
        assert pkg_mod.cmd_sync() == 0, said.getvalue()
        made = list(order)
        if source != "ready":
            return made, []
        assert pkg_mod.cmd_sync(first_install=True) == 0 and pkg_mod.cmd_sync(strict=True) == 1, said.getvalue()
        assert said.getvalue().endswith("locachy-pkg: driver packages failed: a driver failed\n"), said.getvalue()
        installs_with = []
        patches.enter_context(mock.patch.object(pkg_mod, "kernel_packages", lambda: {
            "linux-lts": ("core", True), "linux-bare": ("own", False)}))
        patches.enter_context(mock.patch.object(pkg_mod, "cmd_install", lambda names: installs_with.extend(names) or 1))
        pkg_mod.cmd_kernel(["select", kernel])
    return made, installs_with
assert pkg_sync(TABLET, ["base"]) == ([f"install dkms {headers}", "drivers"], ["linux-lts", "linux-lts-headers"])
assert pkg_sync('machine="acme-laptop"\n', ["base"])[0] == [f"install dkms {headers}", "drivers"]
# A kernel without headers: none are asked for, neither for the one selected now nor for the next.
assert pkg_sync(TABLET + 'boot_kernel="linux-bare"\n', ["base"]) == (
    ["install dkms linux-bare", "drivers"], ["linux-lts", "linux-lts-headers"])
assert pkg_sync(TABLET, ["base"], kernel="linux-bare")[1] == ["linux-bare"]
assert pkg_sync(TABLET, ["base", "dkms"], source="rebuild")[0] == [f"install {headers}"]  # the machine data is still the old source's
assert pkg_sync('machine="x230-agan"\n', ["base", "dkms"]) == (
    ["drivers", "-D --asdeps dkms", "-Rns --noconfirm dkms"], ["linux-lts"])
print("PASS locachy-pkg: DKMS declared by the profile, installed before the drivers and purged after them; another kernel brings its headers where it has any")

# locachy-gpu-power apply without DKMS: the same sync first, once, then the driver.
power_mod = load_script(src / "link/locachy-gpu-power", "locachy_gpu_power_mod")
steps = []
rc_file.write_text('machine="acme-laptop"\n', encoding="utf-8")
with mock.patch.dict(os.environ, {k: v for k, v in penv.items() if k.startswith("LOCACHY_")}), \
        mock.patch.object(power_mod.shutil, "which", lambda name: None), \
        mock.patch.object(power_mod.lsys, "run_domain_cmd", lambda command, check: steps.append(command)), \
        mock.patch.object(power_mod.lsys, "capture_tool", mock.Mock(side_effect=RuntimeError("no module"))), \
        mock.patch.object(power_mod.locachy_drivers, "sync", lambda root, gpu: steps.append(gpu) or ["not built"]), \
        contextlib.redirect_stderr(io.StringIO()) as said:
    assert power_mod.main(["apply"]) == 1 and "not built; no module" in said.getvalue(), said.getvalue()
assert steps == [["/usr/local/bin/locachy-pkg", "sync"], True], steps
print("PASS locachy-gpu-power apply installs a missing DKMS through locachy-pkg sync")

# Every package a shipped profile names is there, in DKMS form.
for conf in sorted((src / "machines").glob("*.conf")):
    for name in locachy_drivers.named(pkg_mod.locachy_config.read_conf_file(conf)):
        with mock.patch.dict(os.environ, LOCACHY_MACHINES_DIR=str(src / "machines")):
            print(f"PASS machines/{conf.name}: driver package {name} ({locachy_drivers.load(name)['ref']})")

# 4e. End-to-end mocked locachy-nvidia (exact-version vendor PCI support,
# auto/open/580xx/off, GSP drop-in, multilib guard).
nvroot = out / "nv-root"
(nvroot / "etc/locachy").mkdir(parents=True)
(nvroot / "etc/locachy/packages").write_text("base\nlinux-cachyos-bore\n", encoding="utf-8")
(nvroot / "etc/locachy/rc.conf").write_text(
    'boot_kernel="linux-cachyos-bore"\n', encoding="utf-8"
)
nv_db = nvroot / "var/lib/pacman/local"
nv_db.mkdir(parents=True)
nv_bin = out / "nv-bin"
nv_bin.mkdir(parents=True)
nv_log = out / "nv-calls.log"
nv_pci_ids = out / "mock-pci.ids"
nv_pci_ids.write_text(
    "# Mock pci.ids fixture for display names and architecture labels only\n"
    "10de  NVIDIA Corporation\n"
    "\t2b85  GB202 [GeForce RTX 5090]\n"
    "\t2330  GH100 [H100]\n"
    "\t2684  AD102 [GeForce RTX 4090]\n"
    "\t2460  GA103M [GeForce RTX 3080 Ti Laptop GPU]\n"
    "\t2204  GA102 [GeForce RTX 3090]\n"
    "\t1f08  TU106 [GeForce RTX 2060 Rev. A]\n"
    "\t1d81  GV100 [TITAN V]\n"
    "\t1b06  GP102 [GeForce GTX 1080 Ti]\n"
    "\t13c2  GM204 [GeForce GTX 970]\n"
    "\t1004  GK110 [GeForce GTX 780]\n"
    "\t1080  GF110 [GeForce GTX 580]\n"
    "\t0611  G92 [GeForce 8800 GT]\n"
    "\t0290  G71 [GeForce 7900 GTX]\n"
    "8086  Intel Corporation\n"
    "\t4688  AlderLake-S GT1\n",
    encoding="utf-8",
)
nv_ver_map = {
    "nvidia-open-dkms": "620.73.04-1",
    "nvidia-utils": "620.73.04-1",
    "nvidia-580xx-dkms": "580.126.25-1",
    "nvidia-580xx-utils": "580.126.25-1",
    "dkms": "3.1.5-1",
    "linux-cachyos-bore-headers": "6.19.1-1",
}
repo_versions = out / "nv-repo-versions.json"
repo_versions.write_text(json.dumps(nv_ver_map), encoding="utf-8")
nv_support = out / "nv-support"
nv_support.mkdir()
# Vendor-format fixtures, not a catalog: encode both forms of current proprietary
# support (pre-GSP, and GSP explicitly supported), open-only, and legacy rows.
both = [{"devid": devid, "features": ["kernelopen", "gsp_proprietary_supported"]}
        for devid in ("0x2460", "0x2204", "0x2684", "0x1F08", "0x2330")]
blackwell = {"devid": "0x2B85", "features": ["kernelopen"]}
older = ("0x1B06", "0x13C2", "0x1D81")
legacy = [{"devid": devid, "legacybranch": branch}
          for devid, branch in (("0x1004", "470.xx"), ("0x1080", "390.xx"),
                                ("0x0611", "340.xx"), ("0x0290", "304.xx"))]
open_chips = [*both, blackwell, *legacy,
    *({"devid": devid, "legacybranch": "580.xx"} for devid in older),
    {"devid": "0xFF01", "subvendorid": "0x103C", "subdevid": "0x88A1", "features": ["kernelopen"]},
    {"devid": "0xFF02", "features": ["kernelopen"]},
    {"devid": "0xFF02", "subvendorid": "0x103C", "subdevid": "0x88A2",
     "legacybranch": "580.xx", "features": ["kernelopen"]},
]
prop_chips = [*both, blackwell, *legacy, *({"devid": devid} for devid in older)]
for pkg, chips in (("nvidia-open-dkms", open_chips), ("nvidia-580xx-dkms", prop_chips)):
    version = nv_ver_map[pkg].rsplit("-", 1)[0]
    (nv_support / f"{version}.json").write_text(json.dumps({"chips": chips}), encoding="utf-8")

write_exec(
    nv_bin / "pacman",
    f"""#!/usr/bin/env python3
import json, os, pathlib, shutil, sys
log = pathlib.Path({str(nv_log)!r})
db = pathlib.Path({str(nv_db)!r})
vers = json.loads(pathlib.Path({str(repo_versions)!r}).read_text(encoding="utf-8"))
args = sys.argv[1:]
with log.open("a", encoding="utf-8") as f:
    f.write("pacman " + " ".join(args) + "\\n")
if "-Sp" in args:
    for pkg in args[args.index("--") + 1:]:
        if pkg not in vers:
            sys.exit(1)
        version = "999.0-1" if pkg == os.environ.get('MOCK_NVIDIA_CHANGED_PACKAGE') else vers[pkg]
        print(pkg, version)
    sys.exit(0)
if "-Sl" in args:
    for pkg, version in vers.items():
        print("extra", pkg, version)
    sys.exit(0)
if "-Si" in args:
    pkg = args[-1]
    if pkg == "nvidia-580xx-utils":
        print("Name            : nvidia-580xx-utils")
        print("Depends On      : opencl-nvidia-580xx")
        print("                  lib32-nvidia-580xx-utils")
        sys.exit(0)
    print(f"Name            : {{pkg}}")
    print("Depends On      : dkms")
    sys.exit(0)
if "-S" in args:
    if os.environ.get('MOCK_NVIDIA_SIGNING_KEY'):
        assert args[args.index('--ask') + 1] == '68'
        print(':: Import PGP key ' + 'AB' * 20 + ', "Fixture Maintainer"?', file=sys.stderr)
        sys.exit(1)
    pkgs = args[args.index("--") + 1:]
    for d in list(db.iterdir()):
        name = (d / "desc").read_text().splitlines()[1]
        if name.startswith("nvidia-") or name in pkgs:
            shutil.rmtree(d)
    for p in pkgs:
        v = vers[p]
        d = db / f"{{p}}-{{v}}"
        d.mkdir(parents=True, exist_ok=True)
        (d / "desc").write_text(f"%NAME%\\n{{p}}\\n\\n%VERSION%\\n{{v}}\\n", encoding="utf-8")
    sys.exit(0)
if "-Rns" in args:
    pkgs = [a for a in args if not a.startswith("-")]
    for p in pkgs:
        for d in list(db.glob(f"{{p}}-*")):
            shutil.rmtree(d)
    sys.exit(0)
sys.exit(0)
""",
)

write_exec(
    nv_bin / "locachy-pkg",
    f"""#!/usr/bin/env python3
import json, os, pathlib, shutil, sys
log = pathlib.Path({str(nv_log)!r})
db = pathlib.Path({str(nv_db)!r})
mf = pathlib.Path({str(nvroot / "etc/locachy/packages")!r})
vers = json.loads(pathlib.Path({str(repo_versions)!r}).read_text(encoding="utf-8"))
args = sys.argv[1:]
with log.open("a", encoding="utf-8") as f:
    f.write("locachy-pkg " + " ".join(args) + "\\n")
def mf_add(pkgs):
    lines = mf.read_text(encoding="utf-8").splitlines()
    for p in pkgs:
        if p not in lines:
            lines.append(p)
    mf.write_text("\\n".join(lines) + "\\n", encoding="utf-8")
def mf_rm(pkgs):
    s = set(pkgs)
    lines = [l for l in mf.read_text(encoding="utf-8").splitlines() if l.strip() not in s]
    mf.write_text("\\n".join(lines) + "\\n", encoding="utf-8")
if args[:3] == ["kernel", "headers", "on"]:
    v = vers["linux-cachyos-bore-headers"]
    d = db / f"linux-cachyos-bore-headers-{{v}}"
    d.mkdir(parents=True, exist_ok=True)
    (d / "desc").write_text(f"%NAME%\\nlinux-cachyos-bore-headers\\n\\n%VERSION%\\n{{v}}\\n", encoding="utf-8")
    sys.exit(0)
if args and args[0] == "install":
    for p in args[1:]:
        v = vers.get(p, "1.0-1")
        d = db / f"{{p}}-{{v}}"
        d.mkdir(parents=True, exist_ok=True)
        (d / "desc").write_text(f"%NAME%\\n{{p}}\\n\\n%VERSION%\\n{{v}}\\n", encoding="utf-8")
    mf_add(args[1:])
    sys.exit(0)
if args and args[0] == "remove":
    for p in args[1:]:
        for d in list(db.glob(f"{{p}}-*")):
            shutil.rmtree(d)
    mf_rm(args[1:])
    sys.exit(0)
if args == ["sync"] and os.environ.get("MOCK_SYNC_FAILS"):
    sys.exit("locachy-pkg: driver packages failed: other-driver/1.0")
sys.exit(0)
""",
)

write_exec(
    nv_bin / "locachy-boot",
    f"""#!/bin/sh
printf 'locachy-boot %s\\n' "$*" >>"{nv_log}"
""",
)
write_exec(nv_bin / "curl", f"#!/bin/sh\nprintf 'curl %s\\n' \"$*\" >>\"{nv_log}\"\nexit 1\n")

nvenv = dict(os.environ)
nvenv.update({
    "PATH": f"{nv_bin}:{os.environ.get('PATH', '')}",
    "LOCACHY_NVIDIA_ROOT": str(nvroot),
    "LOCACHY_NVIDIA_SYS_PCI": str(sys_pci),
    "LOCACHY_NVIDIA_SYS_MODULE": str(out / "no-nv-mod"),
    "LOCACHY_NVIDIA_PCI_IDS": str(nv_pci_ids),
    "LOCACHY_NVIDIA_DMI_CHASSIS": str(out / "no-dmi-chassis"),
    "LOCACHY_NVIDIA_PKG": str(nv_bin / "locachy-pkg"),
    "LOCACHY_NVIDIA_BOOT": str(nv_bin / "locachy-boot"),
    "LOCACHY_NVIDIA_POWER": str(out / "no-nv-power"),
    "LOCACHY_NVIDIA_NO_NETNS": "1",
    "LOCACHY_NVIDIA_SUPPORT_DIR": str(nv_support),
})

def run_nv(*args, expect_ok=True, extra_env=None):
    env = dict(nvenv)
    if extra_env:
        env.update(extra_env)
    r = subprocess.run([sys.executable, "-B", str(src / "link/locachy-nvidia"), *args],
                       env=env, capture_output=True, text=True)
    if expect_ok:
        assert r.returncode == 0, f"locachy-nvidia {args} failed: {r.stderr}\n{r.stdout}"
    else:
        assert r.returncode != 0, f"locachy-nvidia {args} unexpectedly succeeded"
    return r

def mock_pci_env(name, dev_ids, *, vendor="0x10de", subsystem=None):
    d = out / f"pci-{name}"
    if d.exists():
        shutil.rmtree(d)
    d.mkdir(parents=True)
    for idx, dev_id in enumerate(dev_ids):
        slot = d / f"0000:0{idx + 1}:00.0"
        slot.mkdir(parents=True)
        (slot / "vendor").write_text(vendor + "\n")
        (slot / "device").write_text(f"{dev_id}\n")
        (slot / "class").write_text("0x030000\n")
        if subsystem:
            (slot / "subsystem_vendor").write_text(subsystem[0] + "\n")
            (slot / "subsystem_device").write_text(subsystem[1] + "\n")
    return {"LOCACHY_NVIDIA_SYS_PCI": str(d)}


def nv_status(extra_env=None):
    return json.loads(run_nv("status", "--json", extra_env=extra_env).stdout)


def nv_root_state():
    return {p.relative_to(nvroot): p.read_bytes() if p.is_file() else None for p in nvroot.rglob("*")}

nst0 = nv_status()
assert nst0["branches"] == ["auto", "open", "580xx", "off"]
assert nst0["installed_branch"] == "off" and nst0["configured_branch"] == "off"
assert len(nst0["nvidia_gpus"]) == 1 and nst0["nvidia_gpus"][0]["device"] == "0x2460"
assert "RTX 3080 Ti Laptop" in nst0["gpu_name"]
assert nst0["mobile_note"] is True and nst0["nvidia_gpus"][0]["codename"] == "GA103M"
assert nst0["supported_branches"] == ["open", "580xx"]
assert nst0["recommended_branch"] == "open"
assert "gpu_unlock_active" not in nst0 and "gpu_unlock_advisory" not in nst0

# Changing repositories or refusing an unknown signing key cannot save settings.
state = nv_root_state()
error = run_nv("set", "auto", expect_ok=False, extra_env={"MOCK_NVIDIA_CHANGED_PACKAGE": "nvidia-utils"})
assert "versions changed" in error.stderr and nv_root_state() == state
error = run_nv("set", "auto", expect_ok=False, extra_env={"MOCK_NVIDIA_SIGNING_KEY": "1"})
assert "Fixture Maintainer" in error.stderr and "pacman-key --recv-keys " + 20 * "AB" in error.stderr
assert nv_root_state() == state
print("PASS NVIDIA refuses changed package versions and unknown signing keys before saving driver settings")

# Install open DKMS via `set auto` on an Ampere laptop
run_nv("set", "auto")
nst_open = nv_status()
assert nst_open["installed_branch"] == "open" and nst_open["configured_branch"] == "auto"
assert 'nvidia_driver="auto"' in (nvroot / "etc/locachy/rc.conf").read_text()
assert nst_open["dkms_version"] == "620.73.04-1" and nst_open["kernel_headers_installed"] is True
assert nst_open["gsp_disabled_configured"] is False
assert any("Ampere laptop" in a for a in nst_open["advisories"])
mp_open = (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").read_text()
assert "blacklist nouveau" in mp_open and "options nouveau modeset=0" in mp_open and "options nvidia-drm modeset=1" in mp_open
assert "NVreg_EnableGpuFirmware=0" not in mp_open
nv_log_txt = nv_log.read_text()
nv_install = " ".join(("pacman -S --needed --noconfirm --ask 68", *lsys.assume_installed_args(), "--"))
assert f"{nv_install} nvidia-open-dkms nvidia-utils dkms linux-cachyos-bore-headers" in nv_log_txt

# Explicit `set open` still records nvidia_driver="open"; a sync that failed over
# another driver does not leave it half done, and is reported at the end.
error = run_nv("set", "open", expect_ok=False, extra_env={"MOCK_SYNC_FAILS": "1"})
assert "driver change is in place, but locachy-pkg sync failed" in error.stderr and "other-driver/1.0" in error.stderr
assert nv_log.read_text().split()[-1] == "locachy-boot" and nv_status()["configured_branch"] == "open"
print("PASS an NVIDIA driver change is completed when another package's driver fails, and says so")

# Multilib disabled guard refuses 580xx cleanly before touching installed open driver.
(nvroot / "etc/locachy/rc.conf").write_text(
    (nvroot / "etc/locachy/rc.conf").read_text() + 'repo_multilib="0"\n', encoding="utf-8"
)
before = nv_root_state()
r_no_ml = run_nv("set", "580xx", expect_ok=False)
assert "multilib" in r_no_ml.stderr.lower()
assert nv_status()["installed_branch"] == "open"
assert nv_root_state() == before

# Re-enable multilib and switch open -> 580xx atomically (--ask 4); GSP auto: the driver's default
(nvroot / "etc/locachy/rc.conf").write_text(
    (nvroot / "etc/locachy/rc.conf").read_text().replace('repo_multilib="0"\n', ""), encoding="utf-8"
)
run_nv("set", "580xx")
nst_580 = nv_status()
assert nst_580["installed_branch"] == "580xx" and nst_580["dkms_version"] == "580.126.25-1"
assert nst_580["gsp_disabled_configured"] is False
mp_580 = (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").read_text()
assert "NVreg_EnableGpuFirmware" not in mp_580
mf_580 = (nvroot / "etc/locachy/packages").read_text()
assert "nvidia-580xx-dkms" in mf_580 and "nvidia-580xx-utils" in mf_580
assert "nvidia-open-dkms" not in mf_580 and "nvidia-utils\n" not in mf_580
assert f"{nv_install} nvidia-580xx-dkms nvidia-580xx-utils" in nv_log.read_text()

# TSV status output matches settings.c parser contract
tsv_580 = run_nv("status", "--tsv").stdout
assert "installed\t580xx\n" in tsv_580
assert "recommended\topen\n" in tsv_580
assert f"gpu_family\t{nst_580['gpu_family']}\n" in tsv_580
assert "dkms_version\t580.126.25-1\n" in tsv_580
assert "gsp_disabled\t0\n" in tsv_580 and "mobile_note\t1\n" in tsv_580 and "gpu_unlock" not in tsv_580

# GSP off, on, auto: the 580xx drop-in says it, auto leaves the driver's default
run_nv("gsp", "off")
assert "options nvidia NVreg_EnableGpuFirmware=0" in (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").read_text()
assert nv_status()["gsp_disabled_configured"] is True
run_nv("gsp", "on")
assert "options nvidia NVreg_EnableGpuFirmware=1" in (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").read_text()
run_nv("gsp", "auto")
assert "NVreg_EnableGpuFirmware" not in (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").read_text()
run_nv("sync-dropin", expect_ok=False)  # gone: nothing else rewrites this tool's drop-in

# An Ampere laptop recommends open and keeps the Ampere laptop note
nst_amp = nv_status()
assert nst_amp["recommended_branch"] == "open" and nst_amp["mobile_note"] is True
run_nv("set", "auto")
nst_auto_amp = nv_status()
assert nst_auto_amp["configured_branch"] == "auto"
assert nst_auto_amp["installed_branch"] == "open"
assert 'nvidia_driver="auto"' in (nvroot / "etc/locachy/rc.conf").read_text()

# A removal that cannot take the drop-in away is not recorded as done; the next one finishes it.
dropin_lock = nvroot / "etc/modprobe.d/40-locachy-nvidia.conf.lock"
dropin_lock.unlink()
dropin_lock.symlink_to("no-lock")
run_nv("set", "off", expect_ok=False)
assert 'nvidia_driver="auto"' in (nvroot / "etc/locachy/rc.conf").read_text()
dropin_lock.unlink()

# Remove driver cleanly
run_nv("set", "off")
nst_off = nv_status()
assert nst_off["installed_branch"] == "off" and nst_off["configured_branch"] == "off"
assert not (nvroot / "etc/modprobe.d/40-locachy-nvidia.conf").exists()
# NVIDIA off (no drop-in): nothing blacklists nouveau, and the OMEN boot line keeps only the
# device's own options, so the dGPU gets the ordinary driver choice, not a LOCachy block.
nvoff_rc = out / "nvoff-rc.conf"
nvoff_rc.write_text('machine="hp-omen-17-ck1"\n', encoding="utf-8")
cfg_nv = load_script(src / "link/locachy_config.py", "locachy_config_nvidia")
boot_line = cfg_nv.read_rc(nvoff_rc, machine_dir=src / "machines")["boot_cmdline"]
assert boot_line == "i915.force_probe=!4688 xe.force_probe=4688", boot_line
assert "nouveau" not in boot_line and "nvidia_drm" not in boot_line
print("PASS locachy-nvidia off: no nouveau blacklist or option, and the OMEN boot line keeps only device options")
assert "nvidia-580xx-dkms" not in (nvroot / "etc/locachy/packages").read_text()

# Blackwell is current in both catalogs but its fixture lacks proprietary GSP support.
pci_bw = mock_pci_env("blackwell", ["0x2b85"])
st_bw = nv_status(pci_bw)
assert st_bw["nvidia_gpus"][0]["codename"] == "GB202", st_bw
assert st_bw["recommended_branch"] == "open" and st_bw["supported_branches"] == ["open"], st_bw
r_bw_580 = run_nv("set", "580xx", expect_ok=False, extra_env=pci_bw)
assert "--force" in r_bw_580.stderr, r_bw_580.stderr
run_nv("set", "auto", extra_env=pci_bw)
st_bw_after = nv_status(pci_bw)
assert st_bw_after["configured_branch"] == "auto" and st_bw_after["installed_branch"] == "open"

# A cold status outside the fixture override reads only the empty local cache.
before = nv_root_state()
st_cold = nv_status({**pci_bw, "LOCACHY_NVIDIA_SUPPORT_DIR": ""})
assert st_cold["installed_branch"] == "open" and st_cold["supported_branches"] == [], st_cold
assert nv_root_state() == before

# The previous catalog is still on disk and its driver installed, but pacman now
# advertises a different open release. Never reuse the older support information.
missing_ver = "621.01.02"
repo_versions.write_text(json.dumps({**nv_ver_map, "nvidia-open-dkms": f"{missing_ver}-2",
                                     "nvidia-utils": f"{missing_ver}-2"}), encoding="utf-8")
before = nv_root_state()
log_start = len(nv_log.read_text())
st_missing = nv_status(pci_bw)
assert st_missing["installed_branch"] == "open" and st_missing["configured_branch"] == "auto", st_missing
assert st_missing["recommended_branch"] in ("", "off") and st_missing["supported_branches"] == [], st_missing
assert missing_ver in st_missing["recommend_reason"], st_missing
# Missing open data must not mask known compatibility with the other release.
st_fallback = nv_status()
assert st_fallback["recommended_branch"] in ("", "580xx") and st_fallback["supported_branches"] == ["580xx"], st_fallback
for branch in ("auto", "open"):
    r_missing = run_nv("set", branch, expect_ok=False, extra_env=pci_bw)
    assert missing_ver in r_missing.stderr, r_missing.stderr
assert nv_root_state() == before, "missing catalog changed installed state, settings, or drop-ins"
missing_calls = nv_log.read_text()[log_start:].splitlines()
assert not any(line.startswith(("curl ", "locachy-pkg ", "locachy-boot ", "pacman -S ", "pacman -R"))
               for line in missing_calls), missing_calls
run_nv("set", "open", "--force", extra_env=pci_bw)
assert 'nvidia_driver="open"' in (nvroot / "etc/locachy/rc.conf").read_text()
repo_versions.write_text(json.dumps(nv_ver_map), encoding="utf-8")
run_nv("set", "off", extra_env=pci_bw)
print("PASS locachy-nvidia missing advertised release fails closed without fetching or changing the installed driver")

# Current pre-GSP devices are supported by 580xx; the open catalog lists them as legacy.
for codename, dev_id in (("GP102", "0x1b06"), ("GM204", "0x13c2"), ("GV100", "0x1d81")):
    pci_f = mock_pci_env(codename, [dev_id])
    st_f = nv_status(pci_f)
    assert st_f["nvidia_gpus"][0]["codename"] == codename and st_f["recommended_branch"] == "580xx", st_f
    assert st_f["supported_branches"] == ["580xx"], st_f
    r_open = run_nv("set", "open", expect_ok=False, extra_env=pci_f)
    assert "--force" in r_open.stderr, r_open.stderr

# `set auto` on Pascal installs 580xx; explicit `--force` overrides open refusal.
pci_pascal = mock_pci_env("pascal-auto", ["0x1b06"])
run_nv("set", "auto", extra_env=pci_pascal)
st_pa = nv_status(pci_pascal)
assert st_pa["configured_branch"] == "auto" and st_pa["installed_branch"] == "580xx"
assert 'nvidia_driver="auto"' in (nvroot / "etc/locachy/rc.conf").read_text()
run_nv("set", "open", "--force", extra_env=pci_pascal)
assert nv_status(pci_pascal)["installed_branch"] == "open"
run_nv("set", "off", extra_env=pci_pascal)

# A legacy record is not a current record for either driver.
for codename, dev_id in (("GK110", "0x1004"), ("GF110", "0x1080"), ("G92", "0x0611"), ("G71", "0x0290")):
    pci_l = mock_pci_env(codename, [dev_id])
    st_l = nv_status(pci_l)
    assert st_l["nvidia_gpus"][0]["codename"] == codename and st_l["recommended_branch"] in ("", "off"), st_l
    assert st_l["supported_branches"] == [], st_l
    run_nv("set", "auto", expect_ok=False, extra_env=pci_l)

# Hopper's fixture, unlike Blackwell's, explicitly permits proprietary GSP.
for codename, dev_id in (("AD102", "0x2684"), ("TU106", "0x1f08"), ("GH100", "0x2330")):
    st_m = nv_status(mock_pci_env(codename, [dev_id]))
    assert st_m["nvidia_gpus"][0]["codename"] == codename, st_m
    assert st_m["recommended_branch"] == "open" and st_m["supported_branches"] == ["open", "580xx"], st_m

# DMI changes the Ampere laptop advisory, not compatibility.
dmi_laptop = out / "dmi-laptop-chassis"
dmi_laptop.write_text("10\n", encoding="utf-8")
pci_ga = mock_pci_env("ampere-desktop", ["0x2204"])
st_ga_desk = nv_status(pci_ga)
assert st_ga_desk["nvidia_gpus"][0]["codename"] == "GA102" and st_ga_desk["recommended_branch"] == "open"
assert st_ga_desk["mobile_note"] is False
assert not any("Ampere laptop" in a for a in st_ga_desk["advisories"])
st_ga_lap = nv_status({**pci_ga, "LOCACHY_NVIDIA_DMI_CHASSIS": str(dmi_laptop)})
assert st_ga_lap["supported_branches"] == st_ga_desk["supported_branches"] and st_ga_lap["mobile_note"] is True
assert any("Ampere laptop" in a for a in st_ga_lap["advisories"])

# Subsystem-qualified rows require both IDs. A matching specific legacy record
# takes precedence over a current generic row, even when it follows it in JSON.
for case, devid, subsystem, branches in (
    ("exact-only", "0xff01", ("0x103c", "0x88a1"), ["open"]),
    ("wrong-sv", "0xff01", ("0x1028", "0x88a1"), []),
    ("wrong-sd", "0xff01", ("0x103c", "0x88a2"), []),
    ("no-subsystem", "0xff01", None, []),
    ("specific-legacy", "0xff02", ("0x103c", "0x88a2"), []),
    ("generic-fallback", "0xff02", ("0x103c", "0x88a1"), ["open"]),
):
    st_s = nv_status(mock_pci_env(case, [devid], subsystem=subsystem))
    assert st_s["nvidia_gpus"][0]["codename"] == "" and st_s["supported_branches"] == branches, (case, st_s)
    assert st_s["recommended_branch"] == (branches[0] if branches else "off"), (case, st_s)
print("PASS locachy-nvidia subsystem-only records, specific legacy precedence, and generic fallback")

# Existing pci.ids and codename-prefix heuristics are display-only: they must not
# turn an unknown or stale device into a supported branch.
names = out / "names.ids"
names.write_text("10de  NVIDIA Corporation\n\t9998  GeForce RTX 5090\n\t9997  GA103M [Fixture]\n", encoding="utf-8")
for devid, codename in (("0x9999", ""), ("0x9998", ""), ("0x9997", "GA103M")):
    env = {**mock_pci_env("unknown-" + devid, [devid]), "LOCACHY_NVIDIA_PCI_IDS": str(names)}
    st_n = nv_status(env)
    assert st_n["nvidia_gpus"][0]["codename"] == codename and st_n["supported_branches"] == [], st_n
    assert st_n["recommended_branch"] == "off", st_n
    run_nv("set", "auto", expect_ok=False, extra_env=env)
    run_nv("set", "open", expect_ok=False, extra_env=env)

# An NVIDIA device number from another PCI vendor is not an NVIDIA GPU.
pci_other = mock_pci_env("non-nvidia", ["0x2460"], vendor="0x8086")
st_other = nv_status(pci_other)
assert st_other["nvidia_gpus"] == [] and st_other["supported_branches"] == [], st_other
run_nv("set", "auto", expect_ok=False, extra_env=pci_other)

# Multi-GPU conflict (Blackwell + Pascal): branch support must intersect.
pci_mix = mock_pci_env("conflict", ["0x2b85", "0x1b06"])
st_mix = nv_status(pci_mix)
assert st_mix["recommended_branch"] == "off" and st_mix["supported_branches"] == []
assert "conflict" in st_mix["gpu_conflict"].lower()
r_mix = run_nv("set", "auto", expect_ok=False, extra_env=pci_mix)
assert "conflict" in r_mix.stderr.lower()
assert not any(line.startswith("curl ") for line in nv_log.read_text().splitlines())

# Repository discovery also includes numbered open and older proprietary pairs,
# but not a DKMS package with missing or different-version userspace.
repo_versions.write_text(json.dumps({**nv_ver_map,
    "nvidia-580xx-open-dkms": nv_ver_map["nvidia-580xx-dkms"],
    "nvidia-470xx-dkms": "470.256.02-1", "nvidia-470xx-utils": "470.256.02-2",
    "nvidia-390xx-dkms": "390.157-1", "nvidia-390xx-utils": "390.154-1"}), encoding="utf-8")
(nv_support / "470.256.02.json").write_text(json.dumps({"chips": [{"devid": "0x1004", "features": []}]}))
assert nv_status()["branches"] == ["auto", "open", "580xx-open", "580xx", "470xx", "off"]
gk = mock_pci_env("older-dkms", ["0x1004"])
assert nv_status(gk)["recommended_branch"] == "470xx"
run_nv("set", "auto", extra_env=gk)
assert nv_status(gk)["installed_branch"] == "470xx"
run_nv("gsp", "off", expect_ok=False, extra_env=gk)
run_nv("set", "580xx-open")
assert nv_status()["installed_branch"] == "580xx-open"
run_nv("set", "off")
assert nv_status()["installed_branch"] == "off"
print("PASS NVIDIA exact PCI support, numbered open and proprietary branches, mixed-version refusal, and GSP")
PY

# 5. Every driver package under machines/: its dkms.conf passes the strict reader
# (locachy_drivers.py), and it is built against real kernel headers when there are
# some (no install, no load): with DKMS, which applies its patches and knows which
# kernels it is for; without DKMS, with make where nothing is to be patched.
kver=$(uname -r)
[ -f "/usr/lib/modules/$kver/build/Makefile" ] ||
    kver=$(find /usr/lib/modules -mindepth 3 -maxdepth 3 -path '*/build/Makefile' 2>/dev/null | sed -n '1s|.*/\([^/]*\)/build/Makefile$|\1|p' || true)
for pkg in "$src"/machines/*/; do
    pkg=${pkg%/}
    [ -f "$pkg/dkms.conf" ] || continue
    name=${pkg##*/}
    read -r package version module < <(python3 -B - "$src/link" "$pkg/dkms.conf" <<'PY'
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
import locachy_drivers
conf = locachy_drivers.read_dkms_conf(Path(sys.argv[2]))
print(*map(conf.get, locachy_drivers.DKMS_KEYS))
PY
)
    echo "PASS machines/$name: dkms.conf names module $module"
    log="$out/kbuild-$name.log" rc=0
    for_arch=$(sed -n 's/^BUILD_EXCLUSIVE_ARCH="\(.*\)"$/\1/p' "$pkg/dkms.conf")
    if [ -z "$kver" ]; then
        echo "SKIP machines/$name kernel build (no kernel headers in /usr/lib/modules)"
        continue
    elif command -v dkms >/dev/null; then
        mkdir -p "$out/dkms-sources" "$out/dkms-builds"
        cp -R "$pkg" "$out/dkms-sources/$package-$version"
        dkms build "$package/$version" -k "$kver" --sourcetree "$out/dkms-sources" --dkmstree "$out/dkms-builds" >"$log" 2>&1 || rc=$?
        find "$out/dkms-builds/$package" -name make.log -exec cat {} + >>"$log" 2>/dev/null || true
        built=$(find "$out/dkms-builds/$package" -name "$module.ko*" -print -quit)
    elif grep -q '^PATCH' "$pkg/dkms.conf" || [[ ! $(uname -m) =~ $for_arch ]]; then
        echo "SKIP machines/$name kernel build (it has patches, or is for $for_arch; DKMS is not installed)"
        continue
    else
        cp -R "$pkg" "$out/kbuild-$name"
        make -C "/usr/lib/modules/$kver/build" M="$out/kbuild-$name" modules >"$log" 2>&1 || rc=$?
        built=$(find "$out/kbuild-$name" -name "$module.ko" -print -quit)
    fi
    if [ "$rc" -eq 77 ]; then
        echo "PASS machines/$name: DKMS rules kernel $kver out (BUILD_EXCLUSIVE_* in its dkms.conf)"
    elif [ "$rc" -eq 0 ] && [ -n "$built" ]; then
        echo "PASS machines/$name: $module.ko builds against Linux $kver headers"
    else
        cat "$log"
        echo "FAIL machines/$name: no $module.ko for Linux $kver (exit $rc)"
        exit 1
    fi
done

# 6. make.sh's machines block against a temporary prefix: every profile and
# every driver or device-firmware package (folders 755, files 644), a folder
# without dkms.conf or firmware.conf reported and skipped, a symlink left out.
mcheck() { "$@" || { echo "FAIL make.sh machines block: $*"; exit 1; }; }
msrc="$out/make-src"
mkdir -p "$msrc/machines/acme-gpu/src" "$msrc/machines/acme-fw" "$msrc/machines/notes"
cp "$src"/machines/*.conf "$msrc/machines/"
cp -R "$src/machines/hp-omen-gpu" "$msrc/machines/"
printf 'PACKAGE_NAME="acme"\n' >"$msrc/machines/acme-gpu/dkms.conf"
printf '/* fixture */\n' >"$msrc/machines/acme-gpu/src/acme.c"
chmod 600 "$msrc/machines/acme-gpu/src/acme.c"
chmod 700 "$msrc/machines/acme-gpu/src"
ln -s /etc/hostname "$msrc/machines/acme-gpu/linked.c"
printf 'description="Acme fixture firmware"\nflasher="flash.py"\n' >"$msrc/machines/acme-fw/firmware.conf"
printf '#!/usr/bin/env python3\n' >"$msrc/machines/acme-fw/flash.py"
chmod 600 "$msrc/machines/acme-fw/flash.py"
chmod 700 "$msrc/machines/acme-fw"
ln -s /etc/hostname "$msrc/machines/acme-fw/linked.py"
printf 'not a package\n' >"$msrc/machines/notes/README"
block=$(sed -n '/^machines=\/usr\/local\/share\/locachy\/machines$/,/^fi$/p' "$src/make.sh")
mcheck grep -q 'for pkg in' <<<"$block"
mcheck grep -q 'install_tree "$stage" "$machines"' <<<"$block"
prefix="$out/make-prefix"
mkdir -p "$prefix/machines/stale"
mlog="$out/make-machines.log"
# The block as make.sh runs it: tools/base-library.sh sourced (install_tree,
# install_file), a build directory of its own ($b, where the folder is made
# before it is put in place), src the fixture source.
machines_block() { # BUILD_DIR
    rm -rf "$1" && mkdir -p "$1"
    { printf '%s\n' '. "$LOCACHY_BASE_LIBRARY"'
      printf '%s\n' "$block" | sed "s|^machines=.*|machines=$prefix/machines|"
    } | LOCACHY_BASE_LIBRARY="$src/tools/base-library.sh" src="$msrc" b="$1" sh -eu
}
machines_block "$out/make-b1" 2>"$mlog" || { cat "$mlog"; echo "FAIL make.sh machines block: it failed (its errors above)"; exit 1; }
for f in "$msrc"/machines/*.conf; do
    mcheck cmp -s "$f" "$prefix/machines/${f##*/}"
    mcheck test "$(stat -c %a "$prefix/machines/${f##*/}")" = 644
done
for f in "$src"/machines/hp-omen-gpu/*; do
    mcheck cmp -s "$f" "$prefix/machines/hp-omen-gpu/${f##*/}"
done
mcheck test "$(stat -c %a "$prefix/machines/hp-omen-gpu")" = 755
mcheck test "$(stat -c %a "$prefix/machines/acme-gpu/src")" = 755
mcheck test "$(stat -c %a "$prefix/machines/acme-gpu/src/acme.c")" = 644
mcheck test ! -e "$prefix/machines/acme-gpu/linked.c"
mcheck test ! -L "$prefix/machines/acme-gpu/linked.c"
mcheck test "$(stat -c %a "$prefix/machines/acme-fw")" = 755
mcheck test "$(stat -c %a "$prefix/machines/acme-fw/firmware.conf")" = 644
mcheck test "$(stat -c %a "$prefix/machines/acme-fw/flash.py")" = 644
mcheck cmp -s "$msrc/machines/acme-fw/flash.py" "$prefix/machines/acme-fw/flash.py"
mcheck test ! -e "$prefix/machines/acme-fw/linked.py"
mcheck test ! -L "$prefix/machines/acme-fw/linked.py"
mcheck test ! -e "$prefix/machines/notes"
mcheck test ! -e "$prefix/machines/stale"
mcheck grep -q "make: machines/notes: not a driver package or firmware package" "$mlog"
mcheck grep -q "make: machines/acme-gpu/linked.c: not a regular file; skipped" "$mlog"
mcheck grep -q "make: machines/acme-fw/linked.py: not a regular file; skipped" "$mlog"
# Again with nothing changed: every installed file keeps its inode and ctime
# (install_file), so process 1's update scan sees no change; a changed one is
# replaced.
first=$(find "$prefix/machines" -type f -exec stat -c '%n %i %Z' {} + | sort)
printf '/* changed */\n' >"$msrc/machines/acme-gpu/src/acme.c"
machines_block "$out/make-b2" 2>"$mlog" || { cat "$mlog"; echo "FAIL make.sh machines block: the second run failed"; exit 1; }
second=$(find "$prefix/machines" -type f -exec stat -c '%n %i %Z' {} + | sort)
mcheck test "$(printf '%s\n' "$first" | grep -v '/acme.c ')" = "$(printf '%s\n' "$second" | grep -v '/acme.c ')"
mcheck test "$(printf '%s\n' "$first" | grep '/acme.c ')" != "$(printf '%s\n' "$second" | grep '/acme.c ')"
mcheck cmp -s "$msrc/machines/acme-gpu/src/acme.c" "$prefix/machines/acme-gpu/src/acme.c"
echo "PASS make.sh installs every profile, driver package and firmware package (755/644), skips non-packages and symlinks; an unchanged file keeps its inode"

# Driver packages are built before the boot image is made, whatever becomes of them.
drivers_at=$(sed -n '/^python3 -I "$src\/link\/locachy_drivers.py" ||$/=' "$src/make.sh")
boot_at=$(sed -n '/^    \/usr\/local\/bin\/locachy-boot$/=' "$src/make.sh")
mcheck test -n "$drivers_at" -a -n "$boot_at"
mcheck test "$drivers_at" -lt "$boot_at"
echo "PASS make.sh builds the driver packages before the boot image, and a failure does not stop it"

echo "PASS test-gpu-hardware.sh: all checks passed."
