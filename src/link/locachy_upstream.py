#!/usr/bin/env python3
"""Pinned stable distro recipes plus a small, package-specific local overlay.

This module never executes PKGBUILD or edits the source checkout. Recipe code
is opaque data until makepkg runs it as the isolated build user. Candidate
creation is separate from promotion: a compiler success is not a passed gate.
"""
import gettext
import hashlib
from functools import partial
from itertools import chain
import json
import os
import posixpath
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import urllib.parse

# Its sibling helper modules (link/locachy_*.py, installed together) import
# normally wherever this module was loaded from.
_HERE = os.path.dirname(os.path.realpath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

import locachy_config  # noqa: E402
import locachy_sys as lsys  # noqa: E402

_ = gettext.gettext
SCHEMA = 1
MAX_FILE_BYTES = 8 * 1024 * 1024
MAX_TREE_BYTES = 32 * 1024 * 1024
NETWORK_TIMEOUT = 25
NAME_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9@._+\-]*")
COMMIT_RE = re.compile(r"[0-9a-f]{40}|[0-9a-f]{64}")
HASH_RE = re.compile(r"[0-9a-f]{64}")
VERSION_RE = re.compile(r"(?:(\d+):)?([A-Za-z0-9_.+~]+)-(\d+(?:\.\d+)*)")
REPO_URL_RE = re.compile(r"^https://[A-Za-z0-9._~:/?#\[\]@!$&'()*+,;=-]+$")
BRANCH_RE = re.compile(r"^[A-Za-z0-9._/-]{1,128}$")
TAG_RE = re.compile(r"^[A-Za-z0-9._/-]{1,128}$")
ALGORITHMS = ("md5", "sha1", "sha224", "sha256", "sha384", "sha512", "b2")
ADAPTER_LIB = "adapter-lib.sh"
RECIPE_ARCH = "x86_64"  # what Arch's own recipes (provider arch-gitlab) and their tags are for
# upstream.json "jobserver": a build tool that joins the shared job pool, or "none" (no build step).
JOBSERVER_KINDS = ("make", "ninja", "cargo", "none")
class UpstreamError(RuntimeError):
    pass


DEPENDENCY_ARRAY = re.compile(r"^(?:depends|makedepends|checkdepends)=\(([^)]*)\)", re.M)


def recipe_dependencies(path):
    """The packages a recipe builds and runs against: read from .SRCINFO when
    available (including arch-specific and split-package fields), plus the
    literal names in the depends, makedepends and checkdepends arrays of
    PKGBUILD / .locachy-upstream.PKGBUILD, never executed; plus base-devel."""
    import locachy_stack
    names = {"base-devel"}
    arch = os.uname().machine
    kinds = ("depends", "makedepends", "checkdepends")
    for srcinfo, pkgbuild in ((".SRCINFO", "PKGBUILD"), (".locachy-upstream.SRCINFO", ".locachy-upstream.PKGBUILD")):
        try:
            fields = read_srcinfo(Path(path, srcinfo).read_bytes())
        except (OSError, UpstreamError):
            fields = {}
        words = [word for kind in kinds for key in (kind, f"{kind}_{arch}") for word in fields.get(key, ())]
        try:
            text = Path(path, pkgbuild).read_text(encoding="utf-8")
        except FileNotFoundError:
            text = ""
        words.extend(word for body in DEPENDENCY_ARRAY.findall(text) for line in body.splitlines()
                     for word in line.split("#", 1)[0].split())
        names.update(name for word in words if NAME_RE.fullmatch(name := locachy_stack.dep_name(word.strip("'\""))))
    return names


def module_definitions(source, arch=None, *, missing_ok=False):
    """Read modules.json for arch (this machine by default); only an absent file may be optional."""
    arch = arch or os.uname().machine
    path = Path(source, "link/modules.json")
    try:
        modules = locachy_config.read_json(path, {} if missing_ok else locachy_config.RAISE_IF_MISSING)
    except ValueError as e:
        raise ValueError(f"{path}: {e}") from e
    if not isinstance(modules, dict) or any(not isinstance(entry, dict) or (
            "arch" in entry and not isinstance(entry["arch"], list)) for entry in modules.values()):
        raise ValueError(f"{path}: invalid module definitions or architecture list")
    return {name: entry for name, entry in modules.items() if arch in entry.get("arch", (arch,))}


def ime_packages(modules):
    """Leaves owned by any IME choice, not by its independently selectable requirements."""
    return {p for module in modules.values() if module.get("choice") == "ime" for p in module.get("packages", ())}


def module_selection(modules, roots, ime) -> tuple[list[str], dict[str, str]]:
    """Selected modules' ordered package leaves and rc keys, including IME requirements."""
    choice = {"en": "ime", "zh": "ime-zh", "1": "ime-zh"}.get(ime)
    resolved = dict.fromkeys([*roots, *([choice] if choice else [])])
    chosen = list(resolved)
    for name in chosen:
        if name not in modules:
            raise ValueError("Unknown selected module: " + name)
        for other in modules[name].get("requires", ()):
            if other not in resolved:
                resolved[other] = None
                chosen.append(other)
    packages = dict.fromkeys(p for name in chosen for p in modules[name].get("packages", ()))
    rc = {k: v for name in chosen for k, v in (modules[name].get("rc") or {}).items()}
    return list(packages), rc


def machine_module_packages(modules, leaves, rc):
    """Per-module hardware driver packages from a machine profile (or rc.conf):
    module_packages_<module>="PKG..." for every declared module in leaves."""
    return list(dict.fromkeys(pkg for name, entry in modules.items() if (entry.get("packages") or [None])[0] in leaves
                              for pkg in str(rc.get(f"module_packages_{name}", "") or "").split() if NAME_RE.fullmatch(pkg)))


def build_fingerprint(path, local_names=(), db_path="/var/lib/pacman/local"):
    """What a local package's build depends on: the installed versions of its
    recipe's dependencies and all they depend on. Installing an unrelated
    package leaves it as it was; an update of a library or tool in that
    closure changes it. Local packages are never part of it: installing one
    must not invalidate its own build."""
    import locachy_stack
    packages, providers, _ = locachy_stack.load_local_db_graph(db_path)
    # Resolve before excluding local packages: an excluded provider is a leaf,
    # not a reason to select another provider or hash its dependencies.
    resolve = lambda dep: dep if dep in packages else min(providers.get(dep, ()), default=None)
    remote = {name: [resolve(dep) for dep in deps] for name, deps in packages.items() if name not in local_names}
    seen = locachy_stack.transitive_closure(map(resolve, recipe_dependencies(path)), remote, {})
    records = locachy_stack.local_db_records(db_path)
    if seen - records.keys():
        raise UpstreamError("local package database changed while fingerprinting the build")
    text = "".join(f"{name} {records[name]['version']}\n" for name in sorted(seen))
    return hashlib.sha256(text.encode()).hexdigest()


def _relative(value):
    if any(x in ("", ".", "..") for x in value.split("/")):
        raise UpstreamError(f"unsafe recipe path: {value}")


def regular_files(path, *, error=UpstreamError):
    """Sorted top-down walk, rejecting symlinks and special files."""
    path = Path(path)
    if path.is_symlink() or not path.is_dir():
        raise error(f"not an ordinary directory: {path}")
    for base, dirs, files in os.walk(path, followlinks=False):
        dirs.sort()
        for name in dirs:
            if Path(base, name).is_symlink():
                raise error(f"symlink in recipe or transaction inputs: {Path(base, name)}")
        for name in sorted(files):
            full = Path(base, name)
            info = full.lstat()
            if not stat.S_ISREG(info.st_mode):
                raise error(f"symlink or non-file in recipe or transaction inputs: {full}")
            yield full.relative_to(path).as_posix(), full, info.st_size


def _files(path):
    total, result = 0, {}
    for name, full, size in regular_files(path):
        if size > MAX_FILE_BYTES:
            raise UpstreamError("recipe file exceeds the input budget")
        data = full.read_bytes()
        total += len(data) + len(name.encode()) + 128
        if total > MAX_TREE_BYTES:
            raise UpstreamError("recipe tree exceeds the input budget")
        result[name] = data
    return result


def tree_digest(path, *, format="recipe", names=None, error=UpstreamError):
    """Hash a tree using the entry order and markers of its persisted format."""
    h = hashlib.sha256()
    root = path if isinstance(path, dict) and format == "recipe" else Path(path)
    if format == "recipe":
        files = root if isinstance(root, dict) else _files(root)
        entries = ((name, data, None) for name, data in sorted(files.items()))
    elif format == "transaction":
        entries = ((name, full, None) for name, full, _ in regular_files(root, error=error))
    elif format == "source":
        if not root.is_dir():
            return ""
        entries = []
        for base, dirs, files in os.walk(root):
            dirs[:] = sorted(d for d in dirs if d not in {".git", "__pycache__", "out"} and not d.startswith(".mc-"))
            base = Path(base)
            entries.extend(((base / name).relative_to(root).as_posix(), base / name, directory)
                           for names_in_dir, directory in ((dirs, True), (sorted(files), False))
                           for name in names_in_dir if directory or name != ".DS_Store")
    elif format == "installer":
        entries = ((rel.as_posix(), p, None) for source in (root / name for name in sorted(set(names)))
                   for p in (sorted(source.rglob("*")) if source.is_dir() else [source])
                   if "__pycache__" not in (rel := p.relative_to(root)).parts and p.suffix != ".pyc" and not p.name.startswith("._"))
    else:
        raise ValueError(f"unknown tree digest format: {format}")
    for name, data, directory in entries:
        linked = missing = False
        if format == "source":
            linked = data.is_symlink()
            if not linked and (directory or not data.is_file()):
                continue
            h.update(b"L\0" if linked else b"X\0" if data.stat().st_mode & 0o111 else b"F\0")
        elif format == "installer":
            try:
                mode = data.lstat().st_mode
            except (FileNotFoundError, NotADirectoryError):
                missing = True
            else:
                linked = stat.S_ISLNK(mode)
                if not linked and not stat.S_ISREG(mode):
                    continue
        h.update(name.encode() + b"\0")
        if linked:
            target = os.readlink(data)
            if format == "installer":
                if not (data.parent / target).resolve().is_relative_to(root.resolve()):
                    raise ValueError(f"installation input symlink leaves source: {data}")
                h.update(b"symlink\0")
            h.update(target.encode())
        elif missing:
            h.update(b"missing\0")
            continue
        elif isinstance(data, bytes):
            h.update(data)
        else:
            with data.open("rb") as stream:
                for chunk in iter(lambda: stream.read(1 << 20), b""):
                    h.update(chunk)
        h.update(b"\0")
    return h.hexdigest()


def read_srcinfo(data):
    """Read repeated .SRCINFO / .PKGINFO fields without shell evaluation.

    makepkg writes an empty field as "key = " (a PKGBUILD without url gives
    "url = " in .PKGINFO). Each line is stripped before it is split, so the
    trailing space is gone and "key =" must be read as an empty value too."""
    try:
        text = data.decode("utf-8") if isinstance(data, bytes) else data
    except UnicodeError as e:
        raise UpstreamError("invalid metadata encoding") from e
    fields = {}
    for number, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if " = " in line:
            key, value = line.split(" = ", 1)
        elif line.endswith(" ="):
            key, value = line[:-2], ""
        else:
            raise UpstreamError(f"invalid metadata line {number}: {line!r}")
        if not re.fullmatch(r"[A-Za-z0-9_]+", key):
            raise UpstreamError(f"invalid metadata key {key!r} on line {number}")
        fields.setdefault(key, []).append(value)
    return fields


def _selected_srcinfo(data, package):
    """The selected split output inherits base fields, not its siblings'."""
    text = data.decode("utf-8") if isinstance(data, bytes) else data
    sections = re.split(r"(?m)^\s*pkgname = ([^\n]+)\n?", text)
    fields = read_srcinfo(sections[0])
    matches = [body for name, body in zip(sections[1::2], sections[2::2]) if name == package]
    if len(matches) != 1:
        raise UpstreamError("selected stable package is missing or repeated")
    fields.update(read_srcinfo(matches[0]))
    fields["pkgname"] = [package]
    return fields


def _ref(value, pattern, what, *, tag=False, optional=False):
    """value as pattern takes it, never .. in it (nor a leading - for a tag);
    optional: "" is no pin at all."""
    if optional and value == "":
        return value
    if not isinstance(value, str) or not pattern.fullmatch(value) or ".." in value or (tag and value.startswith("-")):
        raise UpstreamError(f"invalid {what}: {value!r}")
    return value


def _config(name, baseline_dir, provider=None):
    """upstream.json validated (provider: the one it must name, when given)."""
    if not NAME_RE.fullmatch(name):
        raise UpstreamError("invalid local package name")
    try:
        cfg = recipe_declaration(baseline_dir, strict=True)
    except (OSError, ValueError) as e:
        raise UpstreamError("upstream tracking configuration is unavailable") from e
    if cfg.get("schema") != SCHEMA or cfg.get("name") != name:
        raise UpstreamError("unsupported upstream overlay")
    if cfg.get("provider") not in ("arch-gitlab", "git"):
        raise UpstreamError("unsupported source provider or adapter")
    if provider is not None and cfg["provider"] != provider:
        raise UpstreamError(f"{name}: expected provider {provider!r}, got {cfg['provider']!r}")
    adapter = cfg.get("adapter")
    if adapter != "adapter.sh" or Path(baseline_dir, adapter).is_symlink() or not Path(baseline_dir, adapter).is_file():
        raise UpstreamError("unsupported package adapter inputs")
    if not isinstance(cfg.get("patch_revision"), int) or cfg["patch_revision"] < 1:
        raise UpstreamError("invalid local patch revision")
    if "jobserver" in cfg and cfg["jobserver"] not in JOBSERVER_KINDS:
        raise UpstreamError(f"unsupported jobserver declaration (one of: {', '.join(JOBSERVER_KINDS)})")
    inputs = cfg.get("inputs", [] if cfg["provider"] == "git" else None)
    if not isinstance(inputs, list) or any(not isinstance(item, str) for item in inputs):
        raise UpstreamError("unsupported package adapter inputs")
    for index, item in enumerate(inputs):
        _relative(item)
        if item == ADAPTER_LIB or item in inputs[:index]:
            raise UpstreamError("duplicate package adapter input")
        if Path(baseline_dir, item).is_symlink() or not Path(baseline_dir, item).is_file():
            raise UpstreamError("local overlay input is missing")
    valid_names = lambda vs: isinstance(vs, list) and bool(vs) and all(isinstance(p, str) and NAME_RE.fullmatch(p) for p in vs)
    check_gate = lambda gate, pkgs: (
        isinstance(gate, str) and bool(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{2,127}", gate))
        and gate.startswith(name + "-")
        and not any(gate.startswith(p + "-") for p in pkgs if p != name and p.startswith(name))
    )
    is_git = cfg["provider"] == "git"
    package = cfg.get("package")
    packages = cfg.get("packages", None if is_git else [package])
    if not valid_names(packages):
        raise UpstreamError("unsupported upstream package selection")
    gate = cfg.get("gate")
    if (not is_git or gate is not None) and not check_gate(gate, packages):
        raise UpstreamError("missing required package contract gate")
    if is_git:
        repo = cfg.get("repository", "")
        if not isinstance(repo, str) or not REPO_URL_RE.fullmatch(repo):
            raise UpstreamError("unrecognized git upstream repository URL")
        branch = _ref(cfg.get("branch", "main"), BRANCH_RE, "git upstream branch")
        pkgbuild_rel = cfg.get("pkgbuild")
        files = cfg.get("upstream_files", [pkgbuild_rel])
        if (not isinstance(pkgbuild_rel, str) or not isinstance(files, list) or pkgbuild_rel not in files or
                any(not isinstance(f, str) for f in files)):
            raise UpstreamError("unsupported git upstream recipe files")
        basenames = set()
        for item in files:
            _relative(item)
            base = posixpath.basename(item)
            if item != pkgbuild_rel:
                if base in basenames or base in ("PKGBUILD", ".SRCINFO"):
                    raise UpstreamError("git upstream recipe files collide")
                basenames.add(base)
        if basenames & (set(inputs) | {adapter, ADAPTER_LIB}):
            raise UpstreamError("upstream file conflicts with local adapter inputs")
        return dict(cfg, repository=repo, branch=branch, pkgbuild=pkgbuild_rel, upstream_files=files,
                    inputs=inputs, commit=_ref(str(cfg.get("commit") or "").strip().lower(), COMMIT_RE,
                                               "pinned commit in upstream metadata", optional=True),
                    tag=_ref(str(cfg.get("tag") or "").strip(), TAG_RE, "pinned tag in upstream metadata",
                             tag=True, optional=True))
    # A recipe is named after the package it replaces, or that name with
    # "-locachy" for an output renamed beside it (labwc-locachy).
    pkgbase = cfg.get("pkgbase", package)
    if not isinstance(package, str) or package not in (name, name.removesuffix("-locachy")) or \
            not valid_names([package, pkgbase]) or package not in packages:
        raise UpstreamError("unsupported upstream package selection")
    if cfg.get("source_directory") != pkgbase:
        raise UpstreamError("unsupported source provider or adapter")
    expected_api = "https://gitlab.archlinux.org/api/v4/projects/archlinux%2Fpackaging%2Fpackages%2F" + pkgbase
    expected_repo = "https://gitlab.archlinux.org/archlinux/packaging/packages/" + pkgbase + ".git"
    if cfg.get("api") != expected_api or cfg.get("repository") != expected_repo:
        raise UpstreamError("unrecognized stable recipe authority")
    # Every file of the recipe directory but its metadata, adapter and
    # documents is an input: none can be left out of the checked set.
    present = {rel for rel in _files(baseline_dir)
               if rel not in ("upstream.json", adapter) and not rel.endswith(".md")}
    if present != set(inputs):
        raise UpstreamError("unsupported package adapter inputs")
    source_repo = cfg.get("source_repository", "extra")
    if not isinstance(source_repo, str) or not re.fullmatch(r"[a-z][a-z0-9-]*", source_repo):
        raise UpstreamError("unsupported upstream source repository")
    return dict(cfg, pkgbase=pkgbase, packages=packages, source_repository=source_repo)


def recipe_declaration(baseline_dir, *, strict=False):
    """baseline_dir/upstream.json as it is, unvalidated; {} when unreadable."""
    p = Path(baseline_dir, "upstream.json")
    try:
        cfg = locachy_config.read_json(p, locachy_config.RAISE_IF_MISSING) if strict or p.is_file() else {}
    except (OSError, ValueError):
        if strict:
            raise
        cfg = {}
    return cfg if isinstance(cfg, dict) else {}


def recipe_outputs(baseline_dir, name, *, metadata=None):
    """The packages a recipe directory builds for the host: a provider "git"
    recipe's declared packages, else the recipe's own name."""
    cfg = recipe_declaration(baseline_dir) if metadata is None else metadata
    names = [n for n in cfg.get("packages") or () if isinstance(n, str) and NAME_RE.fullmatch(n)] \
        if cfg.get("provider") == "git" and isinstance(cfg.get("packages"), list) else []
    return names or [name]


def recipe_build_metadata(directory, name):
    """The jobserver kind and ordered output packages of a reviewed recipe."""
    cfg = recipe_declaration(directory)
    kind = cfg.get("jobserver", "")
    return kind if kind in JOBSERVER_KINDS else "", recipe_outputs(directory, name, metadata=cfg)


def recipe_inventory(root):
    """Recipe names and directories, without evaluating their contents."""
    return {path.name: str(path) for path in Path(root).glob("*")
            if NAME_RE.fullmatch(path.name) and not path.is_symlink() and
            any((path / marker).is_file() for marker in ("upstream.json", "PKGBUILD"))}


def recipe_aliases(recipes):
    return {out: name for name, path in recipes.items() for out in recipe_outputs(path, name) if out != name}


def recipe_record_names(directory):
    return {path.stem for path in Path(directory).glob("*.json")
            if NAME_RE.fullmatch(path.stem) and not path.stem.endswith(".build")}


def is_git_tracked(baseline_dir):
    """True when baseline_dir/upstream.json follows a git upstream (provider "git")."""
    return recipe_declaration(baseline_dir).get("provider") == "git"


def prepare_git_candidate(name, baseline_dir, state_dir, *, repo_url="", branch="", net=None, run=None):
    """The immutable candidate of a provider "git" recipe: the upstream recipe
    files at one fetched commit, LOCachy's adapter and inputs, and a generated
    PKGBUILD that pins the commit. Nothing is executed on the host. Returns the
    candidate's lock.json Path."""
    cfg = _config(name, baseline_dir, "git")
    local = _local_inputs(cfg, baseline_dir)
    repo = repo_url or cfg["repository"]
    if not REPO_URL_RE.fullmatch(repo):
        raise UpstreamError(f"unsupported repository URL: {repo!r}")
    ref_branch = _ref(branch or cfg["branch"], BRANCH_RE, "branch name")
    want_commit, want_tag = cfg["commit"], cfg["tag"]
    ref = want_commit or (f"refs/tags/{want_tag}" if want_tag else f"refs/heads/{ref_branch}")
    # Fetch shallowly into a private bare repository and read paths; no checkout or hooks.
    env = dict(os.environ, GIT_TERMINAL_PROMPT="0", GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null")
    with tempfile.TemporaryDirectory(prefix="locachy-git-upstream-") as tmp:
        resolved, fetched = None, {}
        commands = [("init", ["--bare", "--quiet"]),
                    ("fetch", ["--depth=1", "--no-tags", "--quiet", "--", repo, ref]),
                    ("rev-parse", ["FETCH_HEAD^{commit}"])]
        for action, args in chain(commands, (("cat-file", path) for path in cfg["upstream_files"])):
            blob = action == "cat-file"
            cmd = ["git", "-C", tmp, action, *(["blob", f"{resolved}:{args}"] if blob else args)]
            if action == "fetch" and net is not None:
                cmd = net(cmd)
            timeout = NETWORK_TIMEOUT * 4
            result = (lsys.capture_command(cmd, text=not blob, env=env, timeout=timeout,
                                           check=False, stderr_limit=sys.maxsize)
                      if run is None else run(cmd, capture_output=True, text=not blob, env=env, timeout=timeout))
            if result.returncode:
                detail = lsys.command_detail(result).splitlines()[-1] if result.stderr and result.stderr.strip() else result.returncode
                raise UpstreamError(f"git {action} failed for {repo}: {detail}")
            if action == "rev-parse":
                resolved = result.stdout.strip().lower()
                if not COMMIT_RE.fullmatch(resolved):
                    raise UpstreamError(f"{repo} {ref} names no commit")
            elif blob:
                data = result.stdout
                if not isinstance(data, bytes) or len(data) > MAX_FILE_BYTES:
                    raise UpstreamError(f"upstream {args} is missing or exceeds the input budget")
                fetched[args] = data
    if want_commit and resolved != want_commit:
        raise UpstreamError(f"fetched commit {resolved} is not the pinned commit {want_commit}")
    recipe = [(".locachy-upstream.PKGBUILD" if path == cfg["pkgbuild"] else posixpath.basename(path), data)
              for path, data in fetched.items()]
    head = ["# Generated from a pinned upstream commit; evaluated only by isolated makepkg.",
            ("_locachy_git_url", repo), ("_locachy_git_commit", resolved),
            ("_locachy_packages", tuple(cfg["packages"]))]
    lock = {
        "provider": "git", "packages": cfg["packages"], "source_authority": repo, "branch": ref_branch,
        "packaging_commit": resolved,
        "pinned_ref": f"commit:{want_commit}" if want_commit else (f"tag:{want_tag}" if want_tag else "")}
    if cfg.get("gate"):
        lock["gate"] = cfg["gate"]
    return _seal_candidate(name, baseline_dir, state_dir, cfg, local, fetched.items(), recipe, head, lock)


def _activate_git_lock(name, state_dir, lock):
    locachy_config.write_json_record(_state(name, state_dir) / "active.json", {
        "schema": SCHEMA, "provider": "git", "candidate_id": lock["candidate_id"],
        "packaging_commit": lock["packaging_commit"]}, locked=False, indent=None, compact=True)


def activate_git_candidate(lock_path, name, baseline_dir, state_dir):
    """Make a validated git candidate the effective recipe (locachy-build --local builds it)."""
    _activate_git_lock(name, state_dir, validate_git_candidate(lock_path, name, baseline_dir, state_dir))
    return Path(lock_path).parent / "recipe"


def sync_git_candidate(name, baseline_dir, state_dir, *, net=None, activate=False, **origin):
    """Resolve an active git recipe or pin a fresh candidate (from origin, prepare_git_candidate's
    repo_url and branch, when given); builds may activate it."""
    if not activate:
        try:
            recipe = Path(effective_recipe(name, baseline_dir, state_dir))
            lock_path = recipe.parent / "lock.json"
            if recipe.resolve() == Path(baseline_dir).resolve() or not lock_path.is_file():
                raise UpstreamError("no active git candidate")
            return recipe, lock_path, validate_git_candidate(lock_path, name, baseline_dir, state_dir)
        except UpstreamError:
            pass
    lock_path = prepare_git_candidate(name, baseline_dir, state_dir, net=net, **origin)
    lock = validate_git_candidate(lock_path, name, baseline_dir, state_dir)
    if activate:
        _activate_git_lock(name, state_dir, lock)
    return lock_path.parent / "recipe", lock_path, lock


def stable_source_version(version):
    """An official Arch stable version, never inferred from a rebuild's pkgrel."""
    m = VERSION_RE.fullmatch(version)
    if not m:
        raise UpstreamError("unsupported stable source version")
    epoch, pkgver, pkgrel = m.groups()
    return {"epoch": epoch or "0", "pkgver": pkgver, "pkgrel": pkgrel, "tag": f"{pkgver}-{pkgrel}"}


def fetch_bytes(url, *, max_bytes=MAX_FILE_BYTES, timeout=NETWORK_TIMEOUT):
    """HTTPS via hardened curl, bounded reads, no redirects or authority change."""
    parts = urllib.parse.urlsplit(url)
    if parts.scheme != "https" or parts.netloc != "gitlab.archlinux.org":
        raise UpstreamError("upstream request outside its authority")
    import locachy_network
    policy = locachy_network.HttpsPolicy(max_bytes=max_bytes, max_time=timeout, max_redirs=0,
                                        netns_policy=lsys.in_net, cwd="/",
                                        transfer=("--user-agent", "LOCachy-upstream/1"))
    try:
        return locachy_network.fetch_https(url, policy=policy)
    except locachy_network.TransferTooLarge as e:
        raise UpstreamError("upstream response exceeded the input budget") from e
    except locachy_network.TransferError as e:
        raise UpstreamError(f"stable upstream did not answer: {e}") from e


def _fetch(fetch, url, max_bytes=MAX_FILE_BYTES, *, as_json=False):
    data = fetch(url, max_bytes=max_bytes, timeout=NETWORK_TIMEOUT)
    if not isinstance(data, bytes) or len(data) > max_bytes:
        raise UpstreamError("invalid or oversized upstream response")
    if not as_json:
        return data
    try:
        return json.loads(data)
    except (ValueError, UnicodeError) as e:
        raise UpstreamError("stable authority returned invalid metadata") from e


def _state(name, state_dir):
    if not NAME_RE.fullmatch(name):
        raise UpstreamError("invalid local package name")
    path = Path(state_dir)
    policy = dict(forbidden_mode=0o022, err_cls=UpstreamError)
    for directory in (path, path / "upstream", path / "upstream" / name):
        locachy_config.ensure_private_dir(directory, **policy)
    return directory


def _local_inputs(cfg, baseline_dir):
    """Read and hash the complete local overlay before fetching upstream."""
    inputs = _files(baseline_dir)
    defaults = Path(__file__).resolve().parents[1] / "pkgbuilds"
    parent = Path(baseline_dir).parent
    # A detached baseline (for example a checker fixture) uses this source tree.
    library = (parent if parent.name == "pkgbuilds" else defaults) / ADAPTER_LIB
    if library.is_symlink() or not library.is_file() or library.stat().st_size > MAX_FILE_BYTES:
        raise UpstreamError("shared package adapter is unavailable or invalid")
    inputs[ADAPTER_LIB] = library.read_bytes()
    extras = {path: inputs[path] for path in cfg["inputs"] if path in inputs}
    if len(extras) != len(cfg["inputs"]) or cfg["adapter"] not in inputs:
        raise UpstreamError("local overlay input is missing")
    return {name: inputs[name] for name in (ADAPTER_LIB, cfg["adapter"])}, extras, tree_digest(inputs)


def _seal_candidate(name, baseline_dir, state_dir, cfg, local, upstream, recipe, head, lock):
    """Build and atomically store a validated candidate directory and its lock.json."""
    adapters, extras, local_hash = local
    parts = [v for item in head if not isinstance(item, str) for v in (item[1] if isinstance(item[1], tuple) else (item[1],))] + list(extras)
    if any("\n" in v or "\r" in v or "\0" in v for v in parts):
        raise UpstreamError("invalid shell metadata")
    q = lambda val: "'" + val.replace("'", "'\\''") + "'"
    pkgbuild = [
        line if isinstance(line, str) else
        f"{line[0]}=({' '.join(q(x) for x in line[1])})" if isinstance(line[1], tuple) else
        f"{line[0]}={q(line[1])}"
        for line in head
    ] + [
        "_locachy_patch_revision=" + str(cfg["patch_revision"]),
        "_locachy_extra_sources=(" + " ".join(q(x) for x in extras) + ")"]
    for algorithm in ALGORITHMS:
        make_hash = hashlib.blake2b if algorithm == "b2" else lambda data, a=algorithm: hashlib.new(a, data)
        pkgbuild.append(f"_locachy_extra_{algorithm}sums=(" +
                        " ".join(q(make_hash(data).hexdigest()) for data in extras.values()) + ")")
    pkgbuild.extend(f'source "$startdir/{name}" || return' for name in adapters)
    if cfg.get("jobserver") == "none":
        # Checked where makepkg reads the recipe: a build() or check() fails it.
        pkgbuild.append("_locachy_forbid build check || return")
    recipe = [*recipe, *adapters.items(), *extras.items(),
              ("PKGBUILD", ("\n".join(pkgbuild) + "\n").encode())]
    candidates = locachy_config.ensure_private_dir(_state(name, state_dir) / "candidates", forbidden_mode=0o022, err_cls=UpstreamError)
    temp = Path(tempfile.mkdtemp(prefix=".new-", dir=candidates))
    try:
        for top, files in (("upstream", upstream), ("recipe", recipe)):
            for path, data in files:
                target = temp / top / path
                target.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                with target.open("xb") as stream:
                    stream.write(data)
                target.chmod(0o600)
        lock = dict(lock, schema=SCHEMA, name=name, patch_revision=cfg["patch_revision"],
                    local_input_hash=local_hash, upstream_tree_hash=tree_digest(temp / "upstream"),
                    effective_recipe_hash=tree_digest(temp / "recipe"),
                    input_hashes={k: hashlib.sha256(v).hexdigest() for k, v in extras.items()}, recipe="recipe")
        lock["candidate_id"] = identity = hashlib.sha256(locachy_config.json_bytes(lock, indent=None, compact=True)).hexdigest()
        locachy_config.write_json_record(temp / "lock.json", lock, locked=False,
                                        indent=None, compact=True, exclusive=True)
        destination = candidates / identity
        if destination.exists():
            validate_candidate(destination / "lock.json", name, baseline_dir, state_dir)
            shutil.rmtree(temp)
        else:
            temp.rename(destination)
        return destination / "lock.json"
    except BaseException:
        if temp.exists():
            shutil.rmtree(temp)
        raise


def _intact_candidate(path):
    """Return lock dict when candidate record, identity, and protected trees are intact."""
    policy = locachy_config.RecordPolicy(MAX_FILE_BYTES, frozenset({os.geteuid()}), 0o022)
    try:
        with lsys.owned_fd(os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)) as fd:
            lock = locachy_config.read_json_record(path.name, dir_fd=fd, policy=policy)
    except (OSError, ValueError) as e:
        raise UpstreamError(_("candidate lock is unreadable: {error}").format(error=e)) from e
    if not isinstance(lock, dict) or lock.get("schema") != SCHEMA:
        raise UpstreamError("invalid candidate identity")
    identity = lock.get("candidate_id", "")
    if not HASH_RE.fullmatch(identity) or identity != path.parent.name:
        raise UpstreamError("candidate identifier mismatch")
    body = {k: v for k, v in lock.items() if k != "candidate_id"}
    if hashlib.sha256(locachy_config.json_bytes(body, indent=None, compact=True)).hexdigest() != identity:
        raise UpstreamError("candidate lock was changed")
    for sub in ("recipe", "upstream"):
        for base, dirs, files in os.walk(path.parent / sub, followlinks=False):
            for full in [Path(base)] + [Path(base, n) for n in dirs + files]:
                st = full.lstat()
                if stat.S_ISLNK(st.st_mode) or st.st_uid != os.geteuid() or st.st_mode & 0o022:
                    raise UpstreamError("candidate tree is not protected")
    if tree_digest(path.parent / "upstream") != lock.get("upstream_tree_hash"):
        raise UpstreamError("upstream recipe tree changed")
    return lock


def prepare_candidate(name, baseline_dir, repo_name, repo_version, state_dir, *, stable_version, fetch=None, arch=None):
    """Return the immutable candidate lock.json Path; do not promote/install.
    arch: what it is built for, this machine's by default."""
    arch = arch or os.uname().machine
    cfg = _config(name, baseline_dir, "arch-gitlab")
    src_repo = cfg["source_repository"]
    local = _local_inputs(cfg, baseline_dir)
    requested = stable_source_version(stable_version)
    fetch = fetch or fetch_bytes
    if arch != RECIPE_ARCH and "." in requested["pkgrel"]:
        # A port's own rebuild of Arch's X-1 is X-1.1. Arch's tag has that number
        # only when Arch rebuilt it too; else the recipe is X-1's.
        query = urllib.parse.urlencode({"search": "^" + requested["tag"]})
        tags = _fetch(fetch, cfg["api"] + "/repository/tags?" + query, as_json=True)
        if not isinstance(tags, list) or not all(isinstance(entry, dict) for entry in tags):
            raise UpstreamError("invalid upstream tag listing")
        if requested["tag"] not in [entry.get("name") for entry in tags]:
            requested = stable_source_version(re.sub(r"\.[\d.]+$", "", stable_version))
    tag = _fetch(fetch, cfg["api"] + "/repository/tags/" + urllib.parse.quote(requested["tag"], safe=""), as_json=True)
    if not isinstance(tag, dict) or tag.get("name") != requested["tag"]:
        raise UpstreamError(f"stable packaging tag does not match official {src_repo} version")
    commit = tag.get("commit", {}).get("id", "")
    if not COMMIT_RE.fullmatch(commit):
        raise UpstreamError("stable packaging tag lacks an immutable commit")
    root = locachy_config.ensure_private_dir(state_dir, forbidden_mode=0o022, err_cls=UpstreamError)
    inventory = locachy_config.ensure_private_dir(root / "upstream", forbidden_mode=0o022, err_cls=UpstreamError)
    remote = None
    for path in sorted(inventory.glob("*/candidates/*/lock.json")):
        try:
            lock = _intact_candidate(path)
            if (lock.get("source_authority"), lock.get("upstream_tag"), lock.get("packaging_commit")) == (
                    cfg["repository"], requested["tag"], commit):
                remote = _files(path.parent / "upstream")
                break
        except (UpstreamError, OSError):
            continue
    if remote is None:
        files, total, page, seen = {}, 0, 1, set()
        raw_url = lambda rel: cfg["api"] + f"/repository/files/{urllib.parse.quote(rel, safe='')}/raw?ref={commit}"
        while True:
            url = cfg["api"] + "/repository/tree?" + urllib.parse.urlencode({
                "ref": commit, "recursive": "true", "per_page": 100, "page": page})
            entries = _fetch(fetch, url, as_json=True)
            if not isinstance(entries, list):
                raise UpstreamError("invalid upstream tree listing")
            if not entries:
                break
            fingerprint = hashlib.sha256(locachy_config.json_bytes(entries, indent=None, compact=True)).hexdigest()
            if fingerprint in seen:
                raise UpstreamError("upstream tree pagination did not advance")
            seen.add(fingerprint)
            for entry in entries:
                ename, mode, kind = entry.get("path", ""), entry.get("mode"), entry.get("type")
                _relative(ename)
                if kind == "tree" and mode == "040000":
                    continue
                if kind == "blob" and mode == "120000":
                    try:
                        target_text = _fetch(fetch, raw_url(ename), 1024).decode("utf-8").strip()
                    except UnicodeDecodeError as e:
                        raise UpstreamError("upstream symlink target is not text") from e
                    if target_text.startswith("/") or not target_text or "\n" in target_text or "\0" in target_text:
                        raise UpstreamError("upstream symlink target is unsafe")
                    source = posixpath.normpath(posixpath.join(posixpath.dirname(ename), target_text))
                    _relative(source)
                    target_entry = next((x for x in entries if x.get("path") == source), None)
                    if not target_entry or target_entry.get("mode") not in ("100644", "100755"):
                        raise UpstreamError("upstream symlink does not target a regular recipe file")
                elif kind == "blob" and mode in ("100644", "100755"):
                    if ename in files:
                        raise UpstreamError("duplicate upstream file")
                    source = ename
                else:
                    raise UpstreamError("upstream submodules and special files are unsupported")
                raw = _fetch(fetch, raw_url(source))
                total += len(raw) + len(ename.encode()) + 128
                if total > MAX_TREE_BYTES:
                    raise UpstreamError("upstream recipe tree exceeds the input budget")
                files[ename] = raw
            if len(entries) < 100:
                break
            page += 1
            if len(files) * 128 > MAX_TREE_BYTES:
                raise UpstreamError("upstream recipe has too many file names for its input budget")
        if "PKGBUILD" not in files or ".SRCINFO" not in files:
            raise UpstreamError("stable recipe lacks PKGBUILD or .SRCINFO")
        remote = dict(sorted(files.items()))
    info = read_srcinfo(remote[".SRCINFO"])
    if len(info.get("pkgbase", ())) != 1:
        raise UpstreamError("expected one pkgbase in .SRCINFO")
    if info["pkgbase"][0] != cfg["pkgbase"] or info.get("pkgname") != cfg["packages"]:
        raise UpstreamError("split or renamed stable recipe requires adapter review")
    selected = _selected_srcinfo(remote[".SRCINFO"], cfg["package"])
    actual = {}
    for key, default in (("pkgver", []), ("pkgrel", []), ("epoch", ["0"])):
        values = selected.get(key, default)
        if len(values) != 1:
            raise UpstreamError(f"expected one {key} in .SRCINFO")
        actual[key] = values[0]
    if actual != {key: requested[key] for key in actual}:
        raise UpstreamError(f"stable .SRCINFO version does not match the official {src_repo} package")
    # A port builds the recipes Arch wrote for its own architecture (locachy-build: --ignorearch).
    if selected.get("arch") != ["any"] and not {RECIPE_ARCH} <= set(selected.get("arch", ())) <= {*lsys.ARCH_TABLE}:
        raise UpstreamError(f"stable recipe does not target {RECIPE_ARCH}")
    if not actual["epoch"].isdigit() or int(actual["epoch"]) >= 2**31 - 1:
        raise UpstreamError("unsupported stable epoch")
    adapters, extras, _ = local
    if any(x in remote for x in {*adapters, *extras, ".locachy-upstream.PKGBUILD", ".locachy-upstream.SRCINFO"}):
        raise UpstreamError("upstream file conflicts with local adapter inputs")
    descriptions = selected.get("pkgdesc", [cfg["name"]])
    if len(descriptions) != 1:
        raise UpstreamError("expected one pkgdesc in .SRCINFO")
    description, = descriptions
    recipe = [(path, data) for path, data in remote.items() if path not in ("PKGBUILD", ".SRCINFO")]
    recipe += [(".locachy-upstream.PKGBUILD", remote["PKGBUILD"]), (".locachy-upstream.SRCINFO", remote[".SRCINFO"])]
    head = ["# Generated from a locked stable recipe; evaluated only by isolated makepkg.",
            ("pkgname", cfg["name"]), ("pkgbase", cfg["name"]),
            ("pkgver", actual["pkgver"]), ("pkgrel", actual["pkgrel"]),
            "epoch=" + str(int(actual["epoch"]) + 1), ("pkgdesc", description),
            ("_locachy_upstream_pkgver", actual["pkgver"]),
            ("_locachy_upstream_pkgrel", actual["pkgrel"]),
            ("_locachy_upstream_epoch", actual["epoch"])]
    return _seal_candidate(name, baseline_dir, state_dir, cfg, local, remote.items(), recipe, head, {
        "upstream_package": cfg["package"], "upstream_pkgbase": cfg["pkgbase"], "repository": repo_name,
        "repository_version": repo_version, "source_repository": src_repo,
        "source_version": ((actual["epoch"] + ":") if actual["epoch"] != "0" else "")
                          + f"{actual['pkgver']}-{actual['pkgrel']}",
        "upstream_tag": requested["tag"], "packaging_commit": commit, "source_authority": cfg["repository"],
        "architecture": arch, "package_version": f"{int(actual['epoch']) + 1}:{actual['pkgver']}-{actual['pkgrel']}",
        "gate": cfg["gate"]})


def artifact_passed_gate(artifact_sha256, gate, expected_id):
    return (bool(HASH_RE.fullmatch(artifact_sha256)) and isinstance(gate, dict)
            and gate.get("id") == expected_id and gate.get("passed") is True
            and gate.get("artifact_sha256") == artifact_sha256
            and bool(HASH_RE.fullmatch(gate.get("test_hash", ""))))


def validate_candidate(lock_path, name, baseline_dir, state_dir, *, provider=None):
    """Validate fixed provenance and current local input; return lock metadata.
    A stale/modified candidate fails, never silently resolves a newer one. A
    provider "git" candidate keeps its pinned commit and trees; a stable one
    also its authority, package selection, official tag, gate and revision.
    """
    cfg = _config(name, baseline_dir, provider)
    git = cfg["provider"] == "git"
    candidates = locachy_config.ensure_private_dir(_state(name, state_dir) / "candidates", forbidden_mode=0o022, err_cls=UpstreamError)
    path = Path(lock_path)
    if path.name != "lock.json" or path.parent.parent.resolve() != candidates.resolve():
        raise UpstreamError(_("invalid candidate lock path or outside the package state"))
    lock = _intact_candidate(path)
    if lock.get("name") != name or (lock.get("provider") == "git") != git:
        raise UpstreamError("invalid git candidate identity" if git else "invalid candidate identity")
    if git and not COMMIT_RE.fullmatch(lock.get("packaging_commit", "")):
        raise UpstreamError("candidate lacks an immutable commit")
    if not git:
        if lock.get("source_authority") != cfg["repository"] or \
                not COMMIT_RE.fullmatch(lock.get("packaging_commit", "")):
            raise UpstreamError("candidate authority mismatch")
        if lock.get("upstream_package") != cfg["package"] or \
                lock.get("upstream_pkgbase", cfg["package"]) != cfg["pkgbase"]:
            raise UpstreamError("candidate package selection mismatch")
        if lock.get("source_repository") not in ("core", "extra"):
            raise UpstreamError("candidate is not from the official stable source")
        if lock.get("upstream_tag") != stable_source_version(lock.get("source_version", ""))["tag"]:
            raise UpstreamError("candidate stable source tag mismatch")
    if lock.get("local_input_hash") != _local_inputs(cfg, baseline_dir)[2]:
        raise UpstreamError("local recipe or patch changed since Check")
    if lock.get("gate") != cfg.get("gate") or lock.get("patch_revision") != cfg["patch_revision"]:
        raise UpstreamError("candidate gate or patch revision changed")
    if lock.get("recipe") != "recipe" or tree_digest(path.parent / "recipe") != lock.get("effective_recipe_hash"):
        raise UpstreamError("effective candidate recipe changed")
    return lock


validate_git_candidate = partial(validate_candidate, provider="git")


def promote_candidate(lock_path, name, baseline_dir, state_dir, *, artifact_sha256, gate):
    """Call only after the exact artifact's required gate and installation.
    Store the lock, artifact identity and gate proof atomically; no auto-build.
    """
    lock = validate_candidate(lock_path, name, baseline_dir, state_dir)
    if not HASH_RE.fullmatch(artifact_sha256):
        raise UpstreamError("promotion lacks an exact artifact hash")
    if not lock.get("gate") or not artifact_passed_gate(artifact_sha256, gate, lock["gate"]):
        raise UpstreamError("promotion requires the matching artifact's passed contract gate")
    payload = {"schema": SCHEMA, "candidate_id": lock["candidate_id"],
               "artifact_sha256": artifact_sha256, "gate": gate}
    if lock.get("provider") == "git":
        payload.update(provider="git", packaging_commit=lock["packaging_commit"])
    locachy_config.write_json_record(_state(name, state_dir) / "active.json", payload,
                                    locked=False, indent=None, compact=True)
    return Path(lock_path).parent / "recipe"


def effective_recipe(name, baseline_dir, state_dir):
    """The last promoted, still-valid recipe, or overlay inputs if none.
    Overlay inputs contain no executable recipe until a candidate is prepared.
    A broken/stale promotion fails closed instead of rebuilding an old version.
    """
    cfg = _config(name, baseline_dir)
    root = _state(name, state_dir)
    try:
        policy = locachy_config.RecordPolicy(MAX_FILE_BYTES, frozenset({os.geteuid()}), 0o022)
        active = locachy_config.read_json_record(root / "active.json", policy=policy)
    except FileNotFoundError:
        return Path(baseline_dir)
    except (OSError, ValueError) as e:
        raise UpstreamError(_("active recipe record is unreadable: {error}").format(error=e)) from e
    identity = active.get("candidate_id", "") if isinstance(active, dict) else ""
    if not HASH_RE.fullmatch(identity):
        raise UpstreamError("invalid active recipe identity")
    lock_path = root / "candidates" / identity / "lock.json"
    lock = validate_candidate(lock_path, name, baseline_dir, state_dir)
    if (cfg["provider"] != "git" or ("gate" in active and lock.get("gate"))) and \
            not artifact_passed_gate(active.get("artifact_sha256", ""), active.get("gate", {}), lock["gate"]):
        raise UpstreamError("active recipe lacks a passed artifact gate")
    return lock_path.parent / "recipe"
