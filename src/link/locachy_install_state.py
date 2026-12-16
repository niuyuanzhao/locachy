#!/usr/bin/env python3
"""Content-addressed successful installation stages, never a disk-layout journal.

Old installations without this file repeat software stages. Failed work loses
its completion record before it starts. Only success records are reusable; the
install-id and partition/ESP checks remain the installer's responsibility.
"""
import argparse
from functools import partial, partialmethod
import hashlib
import os
from pathlib import Path
import stat
import subprocess
import sys
import time
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import locachy_config  # noqa: E402  (also run directly under -I)
import locachy_upstream  # noqa: E402

SCHEMA = 1
# Account creation and hardware enrollment are separate, once-only operations:
# a source update must not change passwords or consume another TPM keyslot.
DEPENDENTS = {
    "sources": (),  # other stages hash their relevant source inputs; a copy alone is not their input
    "packages": ("system", "configuration", "boot", "publish"),
    "system": ("configuration", "boot", "publish"),
    "configuration": ("boot", "publish"),
    "boot": ("publish",),
    "publish": (),
    "account": (),
    "tpm": (),
    "secure-boot-keys": (),
    "secure-boot-enroll": (),
    "extra-volumes": (),
    "winmaint": (),
}
PACKAGE_INPUTS = ("packages", "link/modules.json", "link/declare-packages", "link/declared-packages-baseline.json",
                  "link/install-pkg-tools", "link/locachy-build", "link/locachy-pkg", "link/locachy-repos",
                  "link/locachy_upstream.py", "link/locachy_transaction.py", "link/locachy_stack.py",
                  "link/local-package-gate", "pkgbuilds", "aur-patches", "make-root.sh")
SYSTEM_INPUTS = ("base", "init", "progs", "edit", "link", "po", "make.sh", "tools/base-library.sh", "rc.conf")
SOURCE_INPUTS = SYSTEM_INPUTS + ("tools", "containers", "pkgbuilds", "aur-patches", "machines", "packages", "make-root.sh")
BUILD_ENV = ("WITH_IME", "WITH_FEATURES", "WITH_EXTRA_PACKAGES", "WITH_REPOS", "LOCACHY_INSTALLER")


def digest(value):
    return hashlib.sha256(locachy_config.json_bytes(value, indent=None, compact=True, newline=False)).hexdigest()


def files_digest(root, names):
    """Hash names and bytes, not timestamps, git commits or cache outputs."""
    return locachy_upstream.tree_digest(root, format="installer", names=names)


def build_input(source, root, stage, level, cpu):
    names = {"sources": SOURCE_INPUTS, "packages": PACKAGE_INPUTS, "system": SYSTEM_INPUTS}[stage]
    result = {"files": files_digest(source, names), "level": level, "cpu": cpu,
              "selection": {name: os.environ.get(name, "") for name in BUILD_ENV}}
    if stage != "sources":
        from locachy_stack import parse_desc_file
        # Target ABI/toolchain: package identities, not pacman's timestamps.
        paths = sorted((Path(root) / "var/lib/pacman/local").glob("*/desc"))
        result["installed"] = digest([[f.get("NAME", []), f.get("VERSION", [])] for f in map(parse_desc_file, paths)])
    if stage == "packages":
        result["manifest"] = files_digest(root, ("etc/locachy/packages",))
    return digest(result)


def _write_state(path, value, *, as_json):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    if path.is_symlink() or path.parent.is_symlink():
        raise ValueError(f"installation state must not be a symlink: {path}")
    if as_json:
        locachy_config.write_json_record(path, value, locked=False, indent=1, parent_nofollow=True)
    else:
        locachy_config.atomic_write_bytes(path, value.encode("utf-8"), 0o600, parent_nofollow=True)


write_json = partial(_write_state, as_json=True)
write_text = partial(_write_state, as_json=False)


class Stages:
    def __init__(self, directory):
        self.path = Path(directory) / "stages.json"
        self.stages = {}
        if self.path.exists():
            if self.path.is_symlink() or not stat.S_ISREG(self.path.stat().st_mode):
                raise ValueError("installation stage record is not a regular file")
            data = locachy_config.read_json_record(self.path)
            if data.get("schema") != SCHEMA or not isinstance(data.get("stages"), dict):
                raise ValueError("unsupported installation stage record")
            self.stages = data["stages"]

    def needed(self, stage, fingerprint):
        entry = self.stages.get(stage, {})
        return entry.get("input") != fingerprint or entry.get("success") is not True

    def _transition(self, stage, fingerprint=None, *, success):
        if stage not in DEPENDENTS:
            raise ValueError("unknown installation stage: " + stage)
        if success:
            self.stages[stage] = {"input": fingerprint, "success": True, "generation": uuid.uuid4().hex,
                                  "completed": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}
        else:
            for name in (stage,) + DEPENDENTS[stage]:
                self.stages.pop(name, None)
            if fingerprint is not None:
                self.stages[stage] = {"input": fingerprint, "success": False}
        write_json(self.path, {"schema": SCHEMA, "stages": self.stages})

    begin = partialmethod(_transition, success=False)
    complete = partialmethod(_transition, success=True)

    def run(self, stage, inputs, action, *, present=True):
        fingerprint = digest(inputs)
        if present and not self.needed(stage, fingerprint):
            print(f"Installer stage {stage}: unchanged successful inputs, reused", flush=True)
            return False
        print(f"Installer stage {stage}: new, changed or unfinished inputs, running", flush=True)
        self.begin(stage)
        action()
        self.complete(stage, fingerprint)
        return True


def rebuild_patches(source, root):
    """A changed installer overlay is not satisfied by an old same-version AUR package."""
    source, root = Path(source), Path(root)
    path = root / ".locachy-installer/aur-patches.json"
    if path.is_symlink():
        raise ValueError("AUR patch record must not be a symlink")
    before = locachy_config.read_json_record(path, default={})
    if not isinstance(before, dict):
        raise ValueError("invalid AUR patch record")
    current = {p.stem: files_digest(source, (str(p.relative_to(source)),))
               for p in sorted((source / "aur-patches").glob("*.sed"))}
    changed = []
    for name in sorted(set(before) | set(current)):
        if before.get(name) == current.get(name):
            continue
        installed = subprocess.run(["chroot", str(root), "pacman", "-Q", name], stdout=subprocess.DEVNULL,
                                   stderr=subprocess.DEVNULL).returncode == 0
        if installed:
            changed.append(name)
    if changed:
        print("Installer AUR patches changed: rebuilding " + " ".join(changed), flush=True)
        cmd = ["chroot", str(root), "/usr/local/bin/locachy-build", "-i", "-r"] + changed
        r = subprocess.run(cmd)
        if r.returncode in (3, 4):
            return r.returncode
        if r.returncode != 0:
            raise subprocess.CalledProcessError(r.returncode, cmd)
    write_json(path, current)
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("fingerprint", "needed", "begin", "complete", "rebuild-patches"))
    parser.add_argument("directory")
    parser.add_argument("stage")
    parser.add_argument("extra", nargs="*")
    args = parser.parse_args()
    if args.command == "fingerprint":
        if len(args.extra) != 3:
            parser.error("fingerprint SOURCE STAGE TARGET LEVEL CPU")
        print(build_input(args.directory, args.extra[0], args.stage, args.extra[1], args.extra[2]))
        return 0
    if args.command == "rebuild-patches":
        if len(args.extra) != 1 or args.stage != "packages":
            parser.error("rebuild-patches SOURCE packages TARGET")
        return rebuild_patches(args.directory, args.extra[0])
    state = Stages(args.directory)
    if args.command == "needed":
        if len(args.extra) != 1:
            parser.error("needed DIRECTORY STAGE FINGERPRINT")
        # A known reusable success has its own code: parse/read errors must
        # never look like a successful stage that can be skipped.
        return 0 if state.needed(args.stage, args.extra[0]) else 10
    if args.command == "begin":
        state.begin(args.stage)
    else:
        if len(args.extra) != 1:
            parser.error("complete DIRECTORY STAGE FINGERPRINT")
        state.complete(args.stage, args.extra[0])
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError) as error:
        raise SystemExit("installation state: " + str(error))
