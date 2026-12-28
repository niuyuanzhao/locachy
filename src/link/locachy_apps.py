#!/usr/bin/env python3
"""The app presets: a catalog from a repository of their own (locachy-apps),
apart from the system's source. Its files are data, parsed and validated,
never sourced or run; a catalog is taken whole or not at all, and switched in
one step, so that a failure keeps the one there was.

A repository has FORMAT (its format: one line, 1, 2 or 3) and its presets in
apps/NAME.conf. Installed, the catalog is APPS_DIR/catalog: NAME.conf, and
CATALOG, where it came from (KEY="VALUE" lines, as rc.conf). The updater
(locachy-pkg) fetches into APPS_DIR/repo.git. A configuration made from a
preset (/etc/locachy/containers/NAME.conf) follows the preset's changes in
what the user left as it was: its base is APPS_DIR/baseline/NAME.conf, the
preset it last followed, else the installed catalog's.

  python3 -I locachy_apps.py validate DIR    DIR, a repository's tree: OK, or why not
  python3 -I locachy_apps.py catalog DIR DEST ORIGIN REPO BRANCH COMMIT
                                             DIR's presets, validated, as a new catalog DEST
  python3 -I locachy_apps.py bootstrap LEGACY
                                             the old system's app presets (LEGACY: its
                                             presets of containers) as the catalog, while
                                             there is none (make.sh)
  python3 -I locachy_apps.py route-job SCRIPT KIND [ARGS ...]
  python3 -I locachy_apps.py generation {build,rollback,recover} CBASE
"""
import gettext
import glob
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
# Its sibling helper modules (link/locachy_*.py, installed together) import
# normally wherever this module was loaded from.
if os.path.dirname(os.path.realpath(__file__)) not in sys.path:
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))

import locachy_config as cfg  # noqa: E402
import locachy_sys as lsys  # noqa: E402

_ = gettext.gettext

APPS_DIR = "/var/lib/locachy/apps"
SOURCE_COMMIT_FILE = "/usr/local/lib/locachy/source-commit"
FORMATS = ("1", "2", "3", "4", "5")
KEY_FORMATS = {"host": "2", "wrapper": "2", "tor": "3", "own_tor": "3", "own_tor_port": "3", "optional": "4", "microphone": "5"} # else 1
MAX_BYTES = 16 * 1024
NAME = re.compile(r"[a-z0-9][a-z0-9._-]{0,62}")
COMMIT = re.compile(r"[0-9a-f]{40}")
LINE = re.compile(r'([a-z0-9_]+)="(.*)"')
# No quote, backslash, $, backquote or control character: the shell reads
# these values too (locachy-app).
VALUE = re.compile(r'[^"\\$`\x00-\x1f\x7f]*')
PACKAGE = lsys.PACKAGE_NAME_RE
DESKTOP = re.compile(r"[A-Za-z0-9][A-Za-z0-9._+-]*\.desktop")
META_KEYS = ("format", "origin", "repo", "branch", "commit", "installed", "system_commit")
ORIGINS = ("repository", "medium", "bootstrap")


class CatalogError(ValueError):
    """Not a catalog this system takes; the message says why."""


# A preset requests access; saving it in packages grants that access only
# after the user confirms it. Catalog updates never change a granted mode,
# nor silently escalate container privileges (0 -> 1 or new directories).
GRANT_KEYS = ("host", "tor", "own_tor")
ESCALATION_BOOL_KEYS = frozenset(("network", "x11", "camera", "screencast", "gamepad", "microphone"))
_BOOL = (lambda v: v in ("0", "1"), "0 or 1")
# Accept slash-led paths with at least one other character and no parent segment.
_PATH = re.compile(r"/(?!$)(?!(?:[^/]*/)*\.\.(?:/|$))[^\n]+")
_COMMAND = (lambda v: " " not in v and _PATH.fullmatch(v), "an absolute path")
CHECKS = {
    "package": (lambda v: bool(PACKAGE.fullmatch(v)), "one package name"),
    **dict.fromkeys(("extras", "optional"),
                    (lambda v: all(PACKAGE.fullmatch(w) for w in v.split()), "package names separated by spaces")),
    "command": _COMMAND,
    "wrapper": (lambda v: not v or _COMMAND[0](v), _COMMAND[1]),
    "arguments": (lambda v: len(v.encode()) <= 1000, "at most 1000 bytes (CONTAINER_ARGUMENTS, config.h)"),
    **dict.fromkeys((*GRANT_KEYS, *ESCALATION_BOOL_KEYS, "seat_stop"), _BOOL),
    "own_tor_port": (lambda v: not v or (v.isdigit() and not v.startswith("0") and 1 <= int(v) <= 65535 and int(v) != 9050),
                     "a TCP port (1-65535, not 9050)"),
    "directories": (lambda v: not v or all(_PATH.fullmatch(d) for d in v.split(":")),
                    "absolute paths separated by colons"),
    "desktop": (lambda v: all(DESKTOP.fullmatch(d) for d in v.split()), "desktop file names separated by spaces"),
}
REQUIRED = ("package", "command")


def preset_values(name, data, fmt=FORMATS[-1]):
    """KEY -> VALUE of preset NAME (its bytes), validated: UTF-8, each line
    empty, a comment or KEY="VALUE", each key known and once, each value of
    its kind; package and command there."""
    if len(data) > MAX_BYTES:
        raise CatalogError(f"{name}.conf: more than {MAX_BYTES} bytes")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        raise CatalogError(f"{name}.conf: not UTF-8") from None
    values = {}
    for number, line in enumerate(text.split("\n"), 1):
        if not line.strip() or line.startswith("#"):
            continue
        where = f"{name}.conf: line {number}"
        match = LINE.fullmatch(line)
        if not match:
            raise CatalogError(f'{where}: not KEY="VALUE"')
        key, value = match.groups()
        if fmt < (needed := KEY_FORMATS.get(key, "1")):
            raise CatalogError(f"{where}: {key} requires format {needed}")
        if key not in CHECKS:
            raise CatalogError(f"{where}: unknown key {key}")
        if key in values:
            raise CatalogError(f"{where}: {key} a second time")
        if not VALUE.fullmatch(value):
            raise CatalogError(f"{where}: {key} has a quote, backslash, $, backquote or control character")
        check, kind = CHECKS[key]
        if not check(value):
            raise CatalogError(f"{where}: {key} is not {kind}")
        values[key] = value
    for key in REQUIRED:
        if key not in values:
            raise CatalogError(f"{name}.conf: no {key}")
    if values.get("own_tor") == "1" and values.get("tor") != "1":
        raise CatalogError(f'{name}.conf: own_tor requires tor="1"')
    return values


def _read(path):
    """The bytes of path: a regular file, not a link, MAX_BYTES at most."""
    name = os.path.basename(path)
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        raise CatalogError(f"no {name}") from None
    if not stat.S_ISREG(st.st_mode):
        raise CatalogError(f"{name}: not a regular file")
    if st.st_size > MAX_BYTES:
        raise CatalogError(f"{name}: more than {MAX_BYTES} bytes")
    with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW), "rb") as f:
        return f.read(MAX_BYTES + 1)


def _presets(directory, extra=(), fmt=FORMATS[-1]):
    """NAME -> (bytes, values) of the presets in directory, where every entry but extra
    is a valid NAME.conf: the first that is not rejects them all."""
    found = {}
    for entry in sorted(os.listdir(directory)):
        if entry in extra:
            continue
        name = entry[:-5] if entry.endswith(".conf") else ""
        if not NAME.fullmatch(name) or name.startswith("window-"):
            raise CatalogError(f"{entry}: not a preset's name (NAME.conf; NAME of a-z, 0-9, . _ -, not window-*)")
        data = _read(os.path.join(directory, entry))
        found[name] = data, preset_values(name, data, fmt)
    return found


def validate_tree(tree, *, with_values=False):
    """(format, NAME -> bytes) of a repository's tree: a FORMAT this system
    reads, and apps/ of valid presets, at least one. CatalogError says what
    is not. With with_values, each entry also carries its validated values."""
    data = _read(os.path.join(tree, "FORMAT")).decode("utf-8", "replace")
    fmt = data[:-1] if data.endswith("\n") else data
    if fmt not in FORMATS:
        raise CatalogError(f"not compatible: format {fmt.strip()[:16]}")
    apps = os.path.join(tree, "apps")
    if os.path.islink(apps) or not os.path.isdir(apps):
        raise CatalogError("no apps directory")
    presets = _presets(apps, fmt=fmt)
    if not presets:
        raise CatalogError("no presets in apps")
    return fmt, presets if with_values else {name: data for name, (data, _) in presets.items()}


def read_meta(directory):
    """KEY -> VALUE of a catalog's CATALOG; {} when there is none."""
    path = os.path.join(directory, "CATALOG")
    if not os.path.lexists(path):
        return {}
    meta = {}
    for line in _read(path).decode("utf-8", "replace").splitlines():
        match = LINE.fullmatch(line)
        if not match or match[1] not in META_KEYS or not VALUE.fullmatch(match[2]):
            raise CatalogError(f"CATALOG: not a line of it: {line[:60]}")
        meta[match[1]] = match[2]
    if meta.get("format") not in FORMATS or meta.get("origin") not in ORIGINS or \
            (meta.get("commit") and not COMMIT.fullmatch(meta["commit"])):
        raise CatalogError("CATALOG: not a catalog this system reads")
    return meta


def _catalog(directory):
    if not os.path.lexists(directory):
        return {}, {}
    if os.path.islink(directory) or not os.path.isdir(directory):
        raise CatalogError(f"{directory}: not a directory")
    meta = read_meta(directory)
    if not meta:
        raise CatalogError(f"{directory}: no CATALOG")
    return _presets(directory, ("CATALOG",), meta["format"]), meta


def read_catalog(directory):
    """NAME -> path of an installed catalog's validated presets."""
    presets, _ = _catalog(directory)
    return {name: os.path.join(directory, name + ".conf") for name in presets}


def write_catalog(presets, dest, meta):
    """A new catalog at dest (which must not exist): presets, then CATALOG."""
    for key, value in meta.items():
        if key not in META_KEYS or not VALUE.fullmatch(value):
            raise CatalogError(f"CATALOG: {key} cannot be {value!r}")
    os.mkdir(dest)
    os.chmod(dest, 0o755)
    for name, data in presets.items():
        cfg.atomic_write_bytes(os.path.join(dest, name + ".conf"), data, 0o644)
    cfg.atomic_write_bytes(os.path.join(dest, "CATALOG"),
                           "".join(f'{key}="{meta[key]}"\n' for key in META_KEYS if key in meta).encode(), 0o644)


def new_meta(fmt, origin, repo="", branch="", commit="", **more):
    if origin not in ORIGINS or (commit and not COMMIT.fullmatch(commit)):
        raise CatalogError(f"not a catalog's origin and commit: {origin} {commit}")
    return dict(format=fmt, origin=origin, repo=repo, branch=branch, commit=commit,
                installed=time.strftime("%Y-%m-%d %H:%M"), **more)


def _directory(path):
    """Ensure path exists with mode 0755 on newly created directories regardless of umask."""
    path = Path(path).absolute()
    for directory in (*reversed(path.parents), path):
        if not os.path.lexists(directory):
            directory.mkdir(0o755, exist_ok=True)
            directory.chmod(0o755)


def switch(catalog, presets, meta):
    """Atomically switch catalog to presets and meta."""
    parent = os.path.dirname(catalog)
    _directory(parent)
    staging = tempfile.mkdtemp(prefix=".apps-", dir=parent)
    try:
        lsys.remove_path(staging)
        write_catalog(presets, staging, meta)
        if os.path.lexists(catalog):
            cfg.exchange_paths(staging, catalog)
            lsys.remove_path(staging)  # the previous catalog
        else:
            os.rename(staging, catalog)
        staging = ""
        # Remove leftover staging directories from earlier interrupted switches.
        for leftover in glob.glob(os.path.join(glob.escape(parent), ".apps-*")):
            lsys.remove_path(leftover)
    finally:
        if staging and os.path.lexists(staging):
            lsys.remove_path(staging)


def copy_catalog(src, dest):
    """Copy a validated installed catalog to dest."""
    presets, meta = _catalog(src)
    if not meta:
        raise CatalogError(f"{src}: no catalog")
    switch(dest, {name: data for name, (data, _) in presets.items()},
           dict(meta, installed=time.strftime("%Y-%m-%d %H:%M")))


def fetch(apps_dir, url, branch, net=lambda command: command):
    """Fetch BRANCH of URL into APPS_DIR/repo.git and return its commit."""
    repo = os.path.join(apps_dir, "repo.git")
    import locachy_transaction as transaction
    _directory(repo)
    try:
        commit = transaction.fetch_branch(repo, url, branch, net=net)
    except (transaction.TransactionError, subprocess.CalledProcessError) as e:
        raise CatalogError(str(e)) from e
    if not commit:
        raise CatalogError(f"could not fetch {url} ({branch}): no commit")
    return commit


def fetched(apps_dir, commit):
    """Whether repo.git has commit."""
    return bool(COMMIT.fullmatch(commit or "")) and subprocess.run(
        ["git", "-C", os.path.join(apps_dir, "repo.git"), "cat-file", "-e", commit + "^{commit}"],
        capture_output=True, text=True).returncode == 0


def verify(apps_dir, commit, signers):
    """Verify commit SSH signature against signers; warn and return False when unconfigured."""
    import locachy_transaction
    try:
        if locachy_transaction.verify_commit(os.path.join(apps_dir, "repo.git"), commit, signers):
            return True
    except RuntimeError as e:
        raise CatalogError(str(e)) from None
    print(f"locachy-apps: warning: commit {commit[:12]} was not signature-checked "
          f"(no trusted signers in {signers})", file=sys.stderr)
    return False


def _prepare_commit(apps_dir, commit, conf_dir, tmp_prefix):
    """Read the two validated catalogs and locate configurations that may follow them."""
    repo = os.path.join(apps_dir, "repo.git")
    with tempfile.TemporaryDirectory(prefix=tmp_prefix) as tmp:
        with subprocess.Popen(["git", "-C", repo, "archive", "--format=tar", commit, "--", "FORMAT", "apps"],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE) as archive:
            tar = subprocess.run(["tar", "-xf", "-", "--no-same-owner", "-C", tmp], stdin=archive.stdout,
                                 capture_output=True)
            archive.stdout.close()
            error = archive.stderr.read().decode(errors="replace").strip()
        if archive.returncode != 0 or tar.returncode != 0:
            raise CatalogError(f"{commit[:12]}: not an app presets repository (FORMAT, apps): "
                               + (error.splitlines() or ["tar failed"])[-1])
        fmt, new = validate_tree(tmp, with_values=True)
    catalog = os.path.join(apps_dir, "catalog")
    try:
        old, _ = _catalog(catalog)
    except (CatalogError, OSError):
        old = {}
    todo = [(name, path) for path in sorted(glob.glob(os.path.join(glob.escape(conf_dir), "*.conf")))
            if (name := os.path.basename(path)[:-5]) in new and not os.path.islink(path) and os.path.isfile(path)]
    return fmt, old, new, todo


def packages(values):
    return " ".join(((values.get("package") or "") + " " + (values.get("extras") or "")).split())


def _is_privilege_escalation(key, current_val, new_val):
    """Return True if changing key from current_val to new_val widens access."""
    if key in ESCALATION_BOOL_KEYS:
        enabled = ("1", None) if key == "microphone" else ("1",)
        return new_val in enabled and current_val not in enabled
    if key == "directories":
        old_dirs = {d for d in (current_val or "").split(":") if d}
        new_dirs = {d for d in (new_val or "").split(":") if d}
        return bool(new_dirs - old_dirs)
    return False


def merge_changes(current, base, new):
    """Updates for keys still following their base preset; never change grants
    or silently escalate container privileges."""
    return {key: new.get(key) for key in sorted(set(base) | set(new))
            if key not in GRANT_KEYS and current.get(key) == base.get(key) and new.get(key) != base.get(key)
            and not _is_privilege_escalation(key, current.get(key), new.get(key))}


def _preset_base(path, old):
    try:
        data = _read(path)
    except (CatalogError, OSError):
        return old
    return old if old is not None and old[0] == data else (data, cfg.parse_conf_text(data.decode("utf-8", "replace")))


def compare(apps_dir, commit, conf_dir, signers):
    """Compare commit in repo.git against the installed catalog for planning."""
    verified = verify(apps_dir, commit, signers)
    try:
        meta = read_meta(os.path.join(apps_dir, "catalog"))
    except (CatalogError, OSError):
        meta = {}
    if meta.get("commit") == commit:
        return None
    _, old, new, todo = _prepare_commit(apps_dir, commit, conf_dir, "locachy-apps-check-")
    preview, reviews, tor_reviews = [], [], []
    for name, path in todo:
        base = _preset_base(os.path.join(apps_dir, "baseline", name + ".conf"), old.get(name))
        if base is None:
            continue
        try:
            current = cfg.parse_conf_text(Path(path).read_bytes().decode("utf-8"))
        except (OSError, UnicodeDecodeError):
            continue
        values = new[name][1]
        if changes := merge_changes(current, base[1], values):
            preview.append((name, list(changes), packages(current), packages(current | changes)))
        for key in GRANT_KEYS:
            before, after = current.get(key) == "1", values.get(key) == "1"
            if before != after:
                (reviews.append((name, before, after)) if key == "host"
                 else tor_reviews.append((name, key, before, after)))
    subject = subprocess.run(["git", "-C", os.path.join(apps_dir, "repo.git"), "log", "-1", "--format=%s", commit],
                             capture_output=True, text=True).stdout.strip()
    return {"old": meta.get("commit", "")[:7] or meta.get("origin") or "none", "commit": commit,
            "label": f"{commit[:7]} ({subject[:48]})" if subject else commit[:7],
            "verified": verified, "merges": preview, "reviews": reviews, "tor_reviews": tor_reviews}


def check(apps_dir, url, branch, conf_dir, signers, net=lambda command: command):
    """Fetch BRANCH of URL, then compare."""
    return compare(apps_dir, fetch(apps_dir, url, branch, net), conf_dir, signers)


def apply(apps_dir, commit, conf_dir, signers, repo, branch):
    """Switch catalog to checked commit and merge presets into tracking configs."""
    if not fetched(apps_dir, commit):
        raise CatalogError(f"{(commit or '')[:12] or 'no commit'} is not in {apps_dir}/repo.git: check again")
    verify(apps_dir, commit, signers)
    fmt, old, new, todo = _prepare_commit(apps_dir, commit, conf_dir, "locachy-apps-")
    baseline = os.path.join(apps_dir, "baseline")

    # Keep the bases a configuration followed if the post-switch merge is interrupted.
    _directory(baseline)
    for name, _ in todo:
        path = os.path.join(baseline, name + ".conf")
        if name in old and not os.path.exists(path):
            cfg.atomic_write_bytes(path, old[name][0], 0o644)
    switch(os.path.join(apps_dir, "catalog"), {name: data for name, (data, _) in new.items()},
           new_meta(fmt, "repository", repo, branch, commit))
    changed = []
    runtime = os.environ.get("LOCACHY_APP_RUNTIME", "/run/locachy/apps")
    for name, path in todo:
        os.makedirs(os.path.join(runtime, name), mode=0o700, exist_ok=True)
        with cfg.file_lock(os.path.join(runtime, name, "control.lock")):
            base_path = os.path.join(baseline, name + ".conf")
            base = _preset_base(base_path, old.get(name))
            if base is None:
                continue

            data, values = new[name]
            read_current = False

            def merge_current(original):
                # A revoke or edit since preview must not be overwritten.
                nonlocal read_current
                if original is not None:
                    try:
                        current = cfg.parse_conf_text(original.decode("utf-8"))
                    except UnicodeDecodeError:
                        return cfg.UNCHANGED
                    read_current = True
                    if changes := merge_changes(current, base[1], values):
                        changed.append((name, list(changes)))
                        return cfg.edit_conf_bytes(original, changes)
                return cfg.UNCHANGED

            cfg.transaction(path, merge_current)
            if read_current:
                cfg.atomic_write_bytes(base_path, data, 0o644)
    return changed


def bootstrap(legacy_dir, apps_dir=APPS_DIR, source_commit_file=SOURCE_COMMIT_FILE):
    """The first system update after the split: the old system's app presets
    (legacy_dir, host programs left out) become the catalog, until one from
    the apps repository replaces it. A catalog there is never touched."""
    catalog = os.path.join(apps_dir, "catalog")
    if os.path.lexists(catalog):
        return "app presets: the catalog is there; left as it is"
    presets = {}
    for path in sorted(glob.glob(os.path.join(glob.escape(legacy_dir), "*.conf"))):
        data = _read(path)
        name = os.path.basename(path)[:-5]
        if cfg.parse_conf_text(data.decode("utf-8", "replace")).get("host") == "1":
            continue
        if not NAME.fullmatch(name):
            raise CatalogError(f"{name}.conf: not a preset's name")
        preset_values(name, data)
        presets[name] = data
    if not presets:
        return "app presets: none to keep from before"
    try:
        with open(source_commit_file, encoding="utf-8") as f:
            system = f.read().strip()
    except OSError:
        system = ""
    switch(catalog, presets, new_meta(FORMATS[-1], "bootstrap", system_commit=system if COMMIT.fullmatch(system) else ""))
    return f"app presets: the {len(presets)} of the system before are the catalog until one from the apps repository"


def generation(operation, cbase):
    """Publish or recover a generation while the caller holds the app lock.

    upper, work and built cannot be renamed as one unit, so a durable
    generation.state is written before the first visible rename. Recovery is
    idempotent: build rolls forward from complete *.new stages; rollback
    compares recorded inodes, so a crash between an exchange and the next
    state write is never guessed. locachy-app starts nothing with a pending state."""
    import ctypes
    if operation not in ("build", "rollback", "recover"):
        raise ValueError(_("unknown generation operation"))
    state = os.path.join(cbase, "generation.state")
    ino = lambda name: (str(os.lstat(p).st_ino) if os.path.lexists(p := os.path.join(cbase, name)) else "-")
    for request in (None, operation) if operation != "recover" else (None,):
        if request is not None:
            if request == "build":
                if not all(os.path.lexists(os.path.join(cbase, part + ".new")) for part in ("upper", "work", "built")):
                    raise RuntimeError(_("the new build is incomplete"))
                with lsys.owned_fd(os.open(cbase, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)) as fd:
                    if ctypes.CDLL(None, use_errno=True).syncfs(fd) != 0:
                        error = ctypes.get_errno()
                        raise OSError(error, os.strerror(error), cbase)
                    lsys.sync_directory(fd)
                cfg.atomic_write_bytes(state, b"build\n", 0o600)
            else:
                if not os.path.isdir(os.path.join(cbase, "upper.prev")):
                    raise RuntimeError(_("no previous build"))
                identities = " ".join(ino(part) for part in ("upper", "upper.prev", "built", "built.prev"))
                cfg.atomic_write_bytes(state, f"rollback {identities}\n".encode(), 0o600)
        try:
            with open(state, encoding="ascii") as f:
                fields = f.read().split()
        except FileNotFoundError:
            continue
        if fields == ["build"]:
            for part in ("upper", "work", "built"):
                cur, new, old = (os.path.join(cbase, part + suf) for suf in ("", ".new", ".old"))
                if os.path.lexists(new):
                    if os.path.lexists(cur):
                        if os.path.lexists(old):
                            raise RuntimeError(_("{part}: current and old generations both exist").format(part=part))
                        os.rename(cur, old)
                    os.rename(new, cur)
            if not all(os.path.lexists(os.path.join(cbase, part)) for part in ("upper", "work", "built")):
                raise RuntimeError(_("the pending build is incomplete"))
            lsys.sync_directory(cbase)
            for part in ("upper", "built"):
                old = os.path.join(cbase, part + ".old")
                if os.path.lexists(old):
                    lsys.remove_path(os.path.join(cbase, part + ".prev"))
                    os.rename(old, os.path.join(cbase, part + ".prev"))
            lsys.remove_path(os.path.join(cbase, "work.old"))
        elif len(fields) == 5 and fields[0] == "rollback":
            for part, (current, previous) in zip(("upper", "built"), (fields[1:3], fields[3:5])):
                other = part + ".prev"
                seen = (ino(part), ino(other))
                if seen == (current, previous) and (part == "upper" or seen != (previous, current)):
                    a, b = (os.path.join(cbase, name) for name in (part, other))
                    if current == "-":
                        os.rename(b, a)
                    elif part == "built" and previous == "-":
                        os.rename(a, b)
                    else:
                        cfg.exchange_paths(a, b)
                elif seen[0] != previous or (part == "built" and seen[1] != current):
                    raise RuntimeError(_("build record does not match the pending rollback") if part == "built"
                                       else _("upper does not match the pending rollback"))
            lsys.remove_path(os.path.join(cbase, "work"))
            os.mkdir(os.path.join(cbase, "work"), 0o700)
        else:
            raise RuntimeError(_("unknown pending generation state"))
        lsys.sync_directory(cbase)
        os.unlink(state)
        lsys.sync_directory(cbase)


def main(argv):
    if argv[1:2] == ["route-job"] and len(argv) >= 4:
        script, kind, args = argv[2], argv[3], argv[4:]
        try:
            jobs = lsys.load_helper("locachy_jobs", script)
        except RuntimeError as exc:
            sys.exit(_("locachy-app: {error}").format(error=exc))
        try:
            return jobs.route_application(kind, args)
        except (OSError, RuntimeError) as exc:
            msg = str(exc)
            if isinstance(exc, RuntimeError) and msg.startswith("job service: "):
                sys.exit(_("locachy-app: {kind}: refused: {error}").format(kind=kind, error=msg[len("job service: "):]))
            sys.exit(_("locachy-app: {kind}: {error}; not run outside the job queue").format(kind=kind, error=exc))
    if argv[1:2] == ["generation"] and len(argv) == 4:
        generation(*argv[2:])
        return 0
    try:
        if argv[1:2] == ["validate"] and len(argv) == 3:
            fmt, presets = validate_tree(argv[2])
            print(f"OK {len(presets)} app presets, format {fmt}")
        elif argv[1:2] == ["catalog"] and len(argv) == 8:
            tree, dest, origin, repo, branch, commit = argv[2:]
            fmt, presets = validate_tree(tree)
            write_catalog(presets, dest, new_meta(fmt, origin, repo, branch, commit))
        elif argv[1:2] == ["bootstrap"] and len(argv) == 3:
            print(bootstrap(argv[2]))
        else:
            print(__doc__, file=sys.stderr)
            return 2
    except (CatalogError, OSError) as e:
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
