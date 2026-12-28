#!/usr/bin/env python3
"""Build the live interface from the same source snapshot as its backend.

The live entry calls this after fetching a complete checkout. Builds are staged
beside one another and published only after success; the old process is never
signalled. It switches itself with exec, passing its state through a sealed fd.
A medium's own are built so too, in its root while it is made (--mode medium):
they start as they are for as long as their source and its packages are the same.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path[:0] = [str(Path(__file__).resolve().parents[1] / "link"), "/usr/local/lib/locachy"]
import locachy_config  # noqa: E402
from locachy_sys import arch_info, host_hash  # noqa: E402
from locachy_upstream import tree_digest  # noqa: E402


MEDIUM = Path("/usr/local/lib/locachy/live")  # what --mode medium built (make-installer.sh's hook)
# What make-live.sh reads, beside the baseline architecture and the packages (build()).
LIVE_INPUTS = ("base", "po", "installer/make-live.sh", "installer/live-update.py", "tools/base-library.sh",
               "pkgbuilds/labwc-locachy/locachy-window-owner-v1.xml", "progs/installer.c",
               "progs/installer-session.inc", "progs/term.c", "progs/rescue.c", "progs/keytable.c",
               "progs/clipboard.c", "link/64-locachy-cjk-prefer.conf")


def complete(stage):
    """Whether stage has every program a live build makes, executable."""
    return all(os.access(stage / "usr/local/bin" / name, os.X_OK) for name in ("installer", "term", "rescue"))


def build(source, root=Path("/"), state=Path("/run/locachy-installer/live"), medium=MEDIUM, timeout=600):
    state.mkdir(mode=0o700, parents=True, exist_ok=True)
    # A serial refresh can overlap tty1 startup. Only one process may build
    # and publish for this live root; the lock is closed before the UI exec.
    with locachy_config.file_lock((state / "build.lock").absolute()):
        # A source-identical program must be relinked after the live ABI changes.
        inputs = tree_digest(source, format="installer", names=LIVE_INPUTS) + arch_info()["baseline_march"]
        fingerprint = hashlib.sha256((inputs + host_hash()).encode()).hexdigest()
        # The input hash identifies the binary, while revision identifies the whole
        # repository. A backend-only update need not rebuild the live interface.
        result = subprocess.run(["git", "-C", str(source), "rev-parse", "HEAD"],
                                capture_output=True, text=True, timeout=10)
        if result.returncode == 0:
            revision = result.stdout.strip()
        else:
            # The medium exports source without .git; use its recorded base commit.
            try:
                origin = Path(os.environ.get("LOCACHY_SOURCE_ORIGIN", "/etc/locachy/source-origin.json"))
                revision = str(json.loads(origin.read_text(encoding="utf-8")).get("commit", ""))
            except (OSError, ValueError, AttributeError):
                revision = ""
        stage = next(filter(complete, (medium / fingerprint, state / fingerprint)), None)
        if stage is None:
            stage = state / fingerprint
            temporary = Path(tempfile.mkdtemp(prefix="build-", dir=state))
            try:
                print("Installer: building the live programs from " + (revision[:12] or "the bundled source"),
                      file=sys.stderr, flush=True)
                subprocess.run(["sh", str(source / "installer/make-live.sh"), str(source), str(temporary)],
                               check=True, stdout=sys.stderr, stderr=sys.stderr, timeout=timeout)
                if not complete(temporary):
                    raise RuntimeError("the live build did not produce every program, executable")
                temporary.rename(stage)
            finally:
                if temporary.exists():
                    shutil.rmtree(temporary)
        # Compiled tools and catalogs are published through a same-directory rename.
        # Do not replace the clipboard daemon: its protocol is shared, and it may
        # hold the text a person is copying between this interface and its terminal.
        for path in sorted(stage.rglob("*")):
            target = root / path.relative_to(stage)
            if path.is_file() and not (path.name == "clipboard" and target.exists()):
                locachy_config.atomic_write_bytes(target, path.read_bytes(), mode=path.stat().st_mode & 0o777)
        return {"input_hash": fingerprint, "revision": revision, "source": str(source),
                "frontend": str(stage / "usr/local/bin/installer")}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--mode", required=True, choices=("ui", "refresh", "medium"))
    parser.add_argument("--update-repo")
    parser.add_argument("--update-branch")
    parser.add_argument("--apps-repo")
    parser.add_argument("--apps-branch")
    args = parser.parse_args()
    source = args.source.resolve()
    how = os.environ.get("LOCACHY_SOURCE", "")
    if args.mode == "refresh" and (how.startswith("fetched before:") or
                                  how.startswith("bundled:") and how not in (
                                      "bundled: updates are off", "bundled: local changes over the fetched commit")):
        raise RuntimeError("the source could not be refreshed: " + how)
    if args.mode == "medium":
        build(source, state=MEDIUM, timeout=None)  # an emulated machine may make it: nobody waits at a screen
        return
    data = build(source)
    snapshot = os.environ.get("LOCACHY_INSTALL_SNAPSHOT")
    if snapshot:
        if len(snapshot) != 64 or any(c not in "0123456789abcdef" for c in snapshot):
            raise RuntimeError("invalid live installation snapshot")
        data["snapshot"] = snapshot
    if args.mode == "refresh":
        print(json.dumps(data))
        return
    os.environ["LOCACHY_INSTALL_SNAPSHOT_ROOT"] = str(source.parent if source.name == "src" else source)
    os.environ["LOCACHY_INSTALL_SNAPSHOT_COMMIT"] = data["revision"]
    os.environ["LOCACHY_INSTALLER_INPUT_HASH"] = data["input_hash"]
    os.environ["LOCACHY_INSTALLER_REVISION"] = data["revision"]
    # The new frontend starts in its normal state; installer.c can consume the
    # non-secret resume-info record and offer its stopped page. Never put the
    # record or a secret in argv.
    argv = [data["frontend"]]
    os.execv(argv[0], argv)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as error:
        print("Installer refresh failed: " + str(error), file=sys.stderr)
        sys.exit(1)
