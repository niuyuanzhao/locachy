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
import re
import shutil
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

_ = gettext.gettext

APPS_DIR = "/var/lib/locachy/apps"
SOURCE_COMMIT_FILE = "/usr/local/lib/locachy/source-commit"
FORMATS = ("1", "2", "3") # format 2 adds host; format 3 adds tor, own_tor, own_tor_port
MAX_BYTES = 16 * 1024
NAME = re.compile(r"[a-z0-9][a-z0-9._-]{0,62}")
COMMIT = re.compile(r"[0-9a-f]{40}")
LINE = re.compile(r'([a-z0-9_]+)="(.*)"')
# No quote, backslash, $, backquote or control character: the shell reads
# these values too (locachy-app).
VALUE = re.compile(r'[^"\\$`\x00-\x1f\x7f]*')
PACKAGE = re.compile(r"[A-Za-z0-9@_+][A-Za-z0-9@._+-]*") # as pacman takes it (locachy-pkg)
DESKTOP = re.compile(r"[A-Za-z0-9][A-Za-z0-9._+-]*\.desktop")
META_KEYS = ("format", "origin", "repo", "branch", "commit", "installed", "system_commit")
ORIGINS = ("repository", "medium", "bootstrap")


class CatalogError(ValueError):
    """Not a catalog this system takes; the message says why."""


def config_helper():
    """locachy_config: the shared locked transactions and writers."""
    import locachy_config
    return locachy_config


def _path(value):
    """An absolute path, no .. in it."""
    return value.startswith("/") and len(value) > 1 and ".." not in value.split("/")


# A preset requests access; saving it in packages grants that access only
# after the user confirms it. Catalog updates never change a granted mode.
GRANT_KEYS = frozenset(("host", "tor", "own_tor"))
_BOOL = (lambda v: v in ("0", "1"), "0 or 1")
CHECKS = {
    "host": _BOOL,
    "package": (lambda v: bool(PACKAGE.fullmatch(v)), "one package name"),
    "extras": (lambda v: all(PACKAGE.fullmatch(w) for w in v.split()), "package names separated by spaces"),
    "command": (lambda v: _path(v) and " " not in v, "an absolute path"),
    "wrapper": (lambda v: not v or (_path(v) and " " not in v), "an absolute path"),
    "arguments": (lambda v: True, ""),
    "network": _BOOL,
    "tor": _BOOL,
    "own_tor": _BOOL,
    "own_tor_port": (lambda v: not v or (v.isdigit() and not v.startswith("0") and 1 <= int(v) <= 65535 and int(v) != 9050),
                     "a TCP port (1-65535, not 9050)"),
    "camera": _BOOL,
    "screencast": _BOOL,
    "x11": _BOOL,
    "directories": (lambda v: not v or all(_path(d) for d in v.split(":")),
                    "absolute paths separated by colons"),
    "desktop": (lambda v: all(DESKTOP.fullmatch(d) for d in v.split()), "desktop file names separated by spaces"),
}
REQUIRED = ("package", "command")


def preset_values(name, data, fmt="3"):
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
        if key in ("host", "wrapper") and fmt == "1":
            raise CatalogError(f"{where}: {key} requires format 2")
        if key in ("tor", "own_tor", "own_tor_port") and fmt in ("1", "2"):
            raise CatalogError(f"{where}: {key} requires format 3")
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


def _presets(directory, extra=(), fmt="3"):
    """NAME -> bytes of the presets in directory, where every entry but extra
    is a valid NAME.conf: the first that is not rejects them all."""
    found = {}
    for entry in sorted(os.listdir(directory)):
        if entry in extra:
            continue
        name = entry[:-5] if entry.endswith(".conf") else ""
        if not NAME.fullmatch(name) or name.startswith("window-"):
            raise CatalogError(f"{entry}: not a preset's name (NAME.conf; NAME of a-z, 0-9, . _ -, not window-*)")
        data = _read(os.path.join(directory, entry))
        preset_values(name, data, fmt)
        found[name] = data
    return found


def validate_tree(tree):
    """(format, NAME -> bytes) of a repository's tree: a FORMAT this system
    reads, and apps/ of valid presets, at least one. CatalogError says what
    is not."""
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
    return fmt, presets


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


def read_catalog(directory):
    """NAME -> path of an installed catalog's presets, validated with its
    CATALOG; {} when there is none."""
    if not os.path.lexists(directory):
        return {}
    if os.path.islink(directory) or not os.path.isdir(directory):
        raise CatalogError(f"{directory}: not a directory")
    meta = read_meta(directory)
    if not meta:
        raise CatalogError(f"{directory}: no CATALOG")
    return {name: os.path.join(directory, name + ".conf") for name in _presets(directory, ("CATALOG",), meta["format"])}


def _directory(path):
    """path, made (0755) when it is not there."""
    if not os.path.isdir(path):
        os.makedirs(path, exist_ok=True)
        os.chmod(path, 0o755)


def write_catalog(presets, dest, meta):
    """A new catalog at dest (which must not exist): presets, then CATALOG."""
    for key, value in meta.items():
        if key not in META_KEYS or not VALUE.fullmatch(value):
            raise CatalogError(f"CATALOG: {key} cannot be {value!r}")
    cfg = config_helper()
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


def _exchange(new, current):
    """new and current change places in one step (renameat2's
    RENAME_EXCHANGE): current is never missing or half written. Without a
    current one, new is renamed."""
    if not os.path.lexists(current):
        os.rename(new, current)
        return
    config_helper().exchange_paths(new, current)


def switch(catalog, presets, meta, before=None):
    """presets and meta as the catalog at path catalog, switched in one step;
    before(), once the new one is complete, before the switch. What an
    interrupted switch left (catalog.new) is removed first."""
    _directory(os.path.dirname(catalog))
    staging = catalog + ".new"
    shutil.rmtree(staging, ignore_errors=True)
    write_catalog(presets, staging, meta)
    if before:
        before()
    _exchange(staging, catalog)
    shutil.rmtree(staging, ignore_errors=True)  # the one before, after an exchange


def copy_catalog(src, dest):
    """An installed catalog (the live installer's) as a new system's (dest),
    validated and written whole. Never one made of nothing: a src that is not
    a catalog (missing, or without its CATALOG) is a CatalogError."""
    presets = {name: _read(path) for name, path in read_catalog(src).items()}
    meta = read_meta(src)
    if not meta:
        raise CatalogError(f"{src}: no catalog")
    switch(dest, presets, dict(meta, installed=time.strftime("%Y-%m-%d %H:%M")))


def fetch(apps_dir, url, branch, net=lambda command: command):
    """BRANCH of URL into APPS_DIR/repo.git (shallow, as the source's): its
    commit. CatalogError when it cannot be fetched."""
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
    """Whether repo.git has commit (a plan's, checked before)."""
    return bool(COMMIT.fullmatch(commit or "")) and subprocess.run(
        ["git", "-C", os.path.join(apps_dir, "repo.git"), "cat-file", "-e", commit + "^{commit}"],
        capture_output=True, text=True).returncode == 0


def verify(apps_dir, commit, signers):
    """As the source's (locachy_transaction.verify_commit, the one verifier):
    when signers (the trusted-signers file) is not empty, require a good SSH
    signature on commit and return True. When signers is absent or empty,
    nothing was checked: warn on stderr and return False, so no caller claims
    the catalog verified."""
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
    """Extract & validate commit from repo.git, load installed catalog and compute merges."""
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
        fmt, presets = validate_tree(tmp)
    catalog = os.path.join(apps_dir, "catalog")
    try:
        old = {name: _read(path) for name, path in read_catalog(catalog).items()}
    except (CatalogError, OSError):
        old = {}
    new = {name: preset_values(name, data, fmt) for name, data in presets.items()}
    todo = []
    for path in sorted(glob.glob(os.path.join(glob.escape(conf_dir), "*.conf"))):
        name = os.path.basename(path)[:-5]
        if name not in new or os.path.islink(path) or not os.path.isfile(path):
            continue
        try:
            with open(path, encoding="utf-8", newline="") as f:
                text = f.read()
        except (OSError, UnicodeDecodeError):
            continue
        base = _preset_base(apps_dir, name, old)
        if base is None:
            continue
        result, keys = merged(text, conf_values(base.decode("utf-8", "replace")), new[name])
        todo.append((name, path, text, result, keys))
    return fmt, presets, old, new, todo


def conf_values(text):
    """KEY -> VALUE of a configuration as locachy-app reads it."""
    return config_helper().parse_conf_text(text)


def packages(values):
    return " ".join((values.get("package", "") + " " + values.get("extras", "")).split())


def merged(text, base, new):
    """(text, keys): the configuration text with each key it has as its
    base preset had it following the new preset (taken out where that has
    none); its comments, other keys and the user's values as they were."""
    current = conf_values(text)
    # host, tor and own_tor are grants, not settings a repository may silently
    # change. Keep their exact spelling (including an absent key) through every
    # new base.
    changes = {key: new.get(key) for key in sorted(set(base) | set(new))
               if key not in GRANT_KEYS and current.get(key) == base.get(key) and new.get(key) != base.get(key)}
    if not changes:
        return text, []
    return config_helper().edit_conf_bytes(text.encode(), changes).decode(), sorted(changes)


def _preset_base(apps_dir, name, old):
    try:
        return _read(os.path.join(apps_dir, "baseline", name + ".conf"))
    except (CatalogError, OSError):
        return old.get(name)


def compare(apps_dir, commit, conf_dir, signers):
    """commit (in repo.git) against the installed catalog, for the plan: None
    when it is the one installed; else old (its short commit or origin),
    label, verified, and the configurations that would follow it.
    CatalogError when it fails verification or validation."""
    verified = verify(apps_dir, commit, signers)
    try:
        meta = read_meta(os.path.join(apps_dir, "catalog"))
    except (CatalogError, OSError):
        meta = {}
    if meta.get("commit") == commit:
        return None
    _fmt, _presets, _old, new, merged_list = _prepare_commit(apps_dir, commit, conf_dir, "locachy-apps-check-")
    preview, reviews, tor_reviews = [], [], []
    for name, _, text, result, keys in merged_list:
        current = conf_values(text)
        if keys:
            preview.append((name, keys, packages(current), packages(conf_values(result))))
        for key in ("host", "tor", "own_tor"):
            before, after = current.get(key) == "1", new[name].get(key) == "1"
            if before != after:
                (reviews.append((name, before, after)) if key == "host"
                 else tor_reviews.append((name, key, before, after)))
    subject = subprocess.run(["git", "-C", os.path.join(apps_dir, "repo.git"), "log", "-1", "--format=%s", commit],
                             capture_output=True, text=True).stdout.strip()
    return {"old": meta.get("commit", "")[:7] or meta.get("origin") or "none", "commit": commit,
            "label": f"{commit[:7]} ({subject[:48]})" if subject else commit[:7],
            "verified": verified, "merges": preview, "reviews": reviews, "tor_reviews": tor_reviews}


def check(apps_dir, url, branch, conf_dir, signers, net=lambda command: command):
    """Fetch BRANCH of URL, then compare (see there)."""
    return compare(apps_dir, fetch(apps_dir, url, branch, net), conf_dir, signers)


def apply(apps_dir, commit, conf_dir, signers, repo, branch):
    """The checked commit (in repo.git: never fetched again) as the catalog,
    verified and validated, switched in one step; then the configurations
    that follow its presets, each written in one step, its baseline the new
    preset. A failure before the switch keeps the old catalog. Returns
    [(name, keys)] of the configurations changed."""
    if not fetched(apps_dir, commit):
        raise CatalogError(f"{(commit or '')[:12] or 'no commit'} is not in {apps_dir}/repo.git: check again")
    verify(apps_dir, commit, signers)
    fmt, presets, old, new, todo = _prepare_commit(apps_dir, commit, conf_dir, "locachy-apps-")
    baseline = os.path.join(apps_dir, "baseline")
    config = config_helper()

    def keep_bases():
        # What each configuration followed stays its base, should the
        # merges after the switch not all be done.
        _directory(baseline)
        for name, *_ in todo:
            path = os.path.join(baseline, name + ".conf")
            if name in old and not os.path.exists(path):
                config.atomic_write_bytes(path, old[name], 0o644)

    switch(os.path.join(apps_dir, "catalog"), presets, new_meta(fmt, "repository", repo, branch, commit), keep_bases)
    changed = []
    runtime = os.environ.get("LOCACHY_APP_RUNTIME", "/run/locachy/apps")
    for name, path, *_ in todo:
        os.makedirs(os.path.join(runtime, name), mode=0o700, exist_ok=True)
        with config.file_lock(os.path.join(runtime, name, "control.lock")):
            base = _preset_base(apps_dir, name, old)
            if base is None:
                continue
            keys = []

            def merge_current(original):
                nonlocal keys
                # The preview is not a grant snapshot. A revoke, another edit
                # or removal since preview must never be overwritten by it.
                try:
                    text = original.decode("utf-8") if original is not None else None
                except UnicodeDecodeError:
                    text = None  # not one this merge reads: left as it is
                if text is None:
                    return config.UNCHANGED
                result, keys = merged(text, conf_values(base.decode("utf-8", "replace")), new[name])
                return result.encode() if keys else config.UNCHANGED

            config.transaction(path, merge_current)
            if keys:
                changed.append((name, keys))
            config.atomic_write_bytes(os.path.join(baseline, name + ".conf"), presets[name], 0o644)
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
        if conf_values(data.decode("utf-8", "replace")).get("host") == "1":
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


def route_job(script, kind, args):
    """Route a fixed application job, returning 100 for the caller's inline path."""
    from locachy_sys import load_helper
    try:
        jobs = load_helper("locachy_jobs", script)
    except RuntimeError as exc:
        sys.exit(_("locachy-app: {error}").format(error=exc))
    try:
        if jobs.execution_mode() in ("job", "offline"):
            return 100
        return jobs.submit(kind, args)
    except (OSError, RuntimeError) as exc:
        msg = str(exc)
        if isinstance(exc, RuntimeError) and msg.startswith("job service: "):
            sys.exit(_("locachy-app: {kind}: refused: {error}").format(kind=kind, error=msg[len("job service: "):]))
        sys.exit(_("locachy-app: {kind}: {error}; not run outside the job queue").format(kind=kind, error=exc))


def _gen_ino(cbase, name):
    try:
        return str(os.lstat(os.path.join(cbase, name)).st_ino)
    except FileNotFoundError:
        return "-"


def _recover_generation(cbase, state, cfg, sync_directory):
    try:
        with open(state, encoding="ascii") as f:
            fields = f.read().split()
    except FileNotFoundError:
        return
    def _rm(name):
        path = os.path.join(cbase, name)
        if os.path.isdir(path) and not os.path.islink(path):
            shutil.rmtree(path)
        elif os.path.lexists(path):
            os.unlink(path)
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
        sync_directory(cbase)
        for part in ("upper", "built"):
            old = os.path.join(cbase, part + ".old")
            if os.path.lexists(old):
                _rm(part + ".prev")
                os.rename(old, os.path.join(cbase, part + ".prev"))
        _rm("work.old")
    elif len(fields) == 5 and fields[0] == "rollback":
        upper, upper_prev, built, built_prev = fields[1:]
        if (_gen_ino(cbase, "upper"), _gen_ino(cbase, "upper.prev")) == (upper, upper_prev):
            (os.rename if upper == "-" else cfg.exchange_paths)(
                os.path.join(cbase, "upper.prev" if upper == "-" else "upper"),
                os.path.join(cbase, "upper" if upper == "-" else "upper.prev"))
        elif _gen_ino(cbase, "upper") != upper_prev:
            raise RuntimeError(_("upper does not match the pending rollback"))
        cur_built = (_gen_ino(cbase, "built"), _gen_ino(cbase, "built.prev"))
        if cur_built == (built, built_prev) and cur_built != (built_prev, built):
            b, bp = os.path.join(cbase, "built"), os.path.join(cbase, "built.prev")
            if built != "-" and built_prev != "-":
                cfg.exchange_paths(b, bp)
            else:
                os.rename(b if built != "-" else bp, bp if built != "-" else b)
        elif cur_built != (built_prev, built):
            raise RuntimeError(_("build record does not match the pending rollback"))
        _rm("work")
        os.mkdir(os.path.join(cbase, "work"), 0o700)
    else:
        raise RuntimeError(_("unknown pending generation state"))
    sync_directory(cbase)
    os.unlink(state)
    sync_directory(cbase)


def generation(operation, cbase):
    """Publish or recover a generation while the caller holds the app lock."""
    import ctypes
    from locachy_sys import sync_directory
    if operation not in ("build", "rollback", "recover"):
        raise ValueError(_("unknown generation operation"))
    cfg = config_helper()
    state = os.path.join(cbase, "generation.state")
    _recover_generation(cbase, state, cfg, sync_directory)
    if operation == "recover":
        return
    if operation == "build":
        if not all(os.path.lexists(os.path.join(cbase, part + ".new")) for part in ("upper", "work", "built")):
            raise RuntimeError(_("the new build is incomplete"))
        fd = os.open(cbase, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
        try:
            if ctypes.CDLL(None, use_errno=True).syncfs(fd) != 0:
                error = ctypes.get_errno()
                raise OSError(error, os.strerror(error), cbase)
            sync_directory(fd)
        finally:
            os.close(fd)
        cfg.atomic_write_bytes(state, b"build\n", 0o600)
    else:
        if not os.path.isdir(os.path.join(cbase, "upper.prev")):
            raise RuntimeError(_("no previous build"))
        cfg.atomic_write_bytes(state, f"rollback {_gen_ino(cbase, 'upper')} {_gen_ino(cbase, 'upper.prev')} {_gen_ino(cbase, 'built')} {_gen_ino(cbase, 'built.prev')}\n".encode(), 0o600)
    _recover_generation(cbase, state, cfg, sync_directory)


def main(argv):
    if argv[1:2] == ["route-job"] and len(argv) >= 4:
        return route_job(argv[2], argv[3], argv[4:])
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
