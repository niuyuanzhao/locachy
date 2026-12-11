"""Prepared repository/local-package transactions for LOCachy.

Check copies sync databases and the complete pacman configuration into an
immutable plan directory. Apply builds and gates every tracked local output
before touching the host, then installs those outputs and repository updates
in one pacman -Su transaction using that exact snapshot (never -y). Once it
has, the snapshot's sync databases become the host's: what is installed now
matches them, and later installs and AUR builds (whose roots use the host's)
resolve against it, not against an older state the mirrors no longer serve.

The real pacman database lock is held while an alternate DBPath has the
actual local database bind-mounted as its local, in a private mount
namespace; afterwards every package of the transaction must have a complete
entry there. This blocks ordinary pacman callers;
the child additionally takes its own alternate-DBPath lock. A killed
coordinator may leave the real lock behind: fail closed, never remove a lock
belonging to another process. This is dependency-consistent packaging, not
filesystem rollback or an atomic guarantee about arbitrary package hooks.
"""
import argparse
import contextlib
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from threading import RLock
import errno
import fcntl
import gettext
import glob
import hashlib
import json
import os
from pathlib import Path
import pwd
import re
import signal
import shutil
import stat
import subprocess
import tempfile
import sys
import time
from urllib.parse import quote

sys.dont_write_bytecode = True
# A path-based load or python3 -I need not put this directory on sys.path.
helper_dir = str(Path(__file__).resolve().parent)
if helper_dir not in sys.path:
    sys.path.insert(0, helper_dir)

import locachy_config  # noqa: E402  (after its directory is importable)
import locachy_sys as lsys  # noqa: E402

_ = gettext.gettext


class TransactionError(RuntimeError):
    def __init__(self, message, *, returncode=None):
        super().__init__(message)
        self.returncode = returncode


# A shared worker cannot use the jobserver path (e.g. an AUR dependency).
# Only a pre-compilation deferral uses this status, never a makepkg failure.
SERIAL_DEPS = 76


# The host package domain: the jobs runner holds it for every job that changes
# the host, locachy-pkg and locachy-repos take or inherit it, the pacman guard
# holds it for a transaction LOCachy did not start. A fixed path: never one
# given at run time.
DOMAIN_LOCK = "/run/locachy/pkg.lock"
MAX_RECORD_BYTES = 32 * 1024 * 1024


class DomainBusy(RuntimeError):
    """Another package or repository operation holds the host domain."""


def inherited_domain_fds(path=DOMAIN_LOCK):
    """Return every non-CLOEXEC inherited descriptor referring to path, matched
    by (st_dev, st_ino) rather than a name."""
    try:
        want = os.lstat(path)
    except OSError:
        return ()
    found = []
    try:
        names = os.listdir("/proc/self/fd")
    except OSError:
        return ()
    for name in names:
        try:
            fd = int(name)
            if fd <= 2 or fcntl.fcntl(fd, fcntl.F_GETFD) & fcntl.FD_CLOEXEC:
                continue
            got = os.fstat(fd)
        except (OSError, ValueError):
            continue
        if stat.S_ISREG(got.st_mode) and (got.st_dev, got.st_ino) == (want.st_dev, want.st_ino):
            found.append(fd)
    return tuple(found)


def hold_domain(path=DOMAIN_LOCK, inside_job=False):
    """Hold the host package domain without waiting: the inherited open file
    description when the caller holds it, else a new one. Inside a system job
    only the inherited one: a job never takes the domain itself (its runner
    holds it for every job that changes the host), so none there means
    refusal, and no lock file is made. Returns the descriptor (inheritable: an
    execv of the same tool keeps it), or raises DomainBusy."""
    fd = next(iter(inherited_domain_fds(path)), -1)
    if fd < 0 and inside_job:
        raise DomainBusy("this system job does not hold the host package domain; nothing changed")
    try:
        if fd < 0:
            os.makedirs(os.path.dirname(path), mode=0o755, exist_ok=True)
            spec = lsys.LockSpec(owners=frozenset({os.geteuid()}))
            fd = lsys.flock_at(None, path, spec, deadline=time.monotonic()).detach()
        else:
            if os.fstat(fd).st_uid != os.geteuid():
                raise OSError(errno.EINVAL, _("the package domain lock is not an owned regular file"), path)
            lsys.flock_wait(fd, deadline=time.monotonic())
        os.set_inheritable(fd, True)
        return fd
    except OSError as e:
        if fd >= 0:
            os.close(fd)
        if e.errno == errno.EINVAL:
            raise DomainBusy(_("the package domain lock is not an owned regular file")) from e
        if isinstance(e, BlockingIOError):
            raise DomainBusy("another package or repository operation is running; "
                             "wait for it to finish (home: J)") from e
        raise


def route_domain(jobs, request, *, path=DOMAIN_LOCK, lock=True, force_inline=False, mode=None):
    """A fixed (kind, args) request, or a queue-only continuation, then the domain.

    Returns (job exit status, -1) for a submission or (None, fd) to run inline.
    The caller owns the fd. Requests without a registered job are refused online.
    """
    if mode is None:
        mode = jobs.execution_mode()
    if mode == "queue" and not force_inline:
        if request is None:
            raise RuntimeError("this change has no fixed system job form; nothing changed")
        return (request() if callable(request) else jobs.submit(*request, wait=True)), -1
    return None, hold_domain(path, inside_job=mode == "job") if lock else -1


def file_hash(path):
    return locachy_config.sha256_file(path)


def host_hash(short=False):
    """Canonical SHA-256 of `pacman -Q` output (full or 16-char short form):
    the one definition locachy-pkg, locachy-build, locachy-app and make.sh use."""
    out = subprocess.check_output(["pacman", "-Q"])
    digest = hashlib.sha256(out).hexdigest()
    return digest[:16] if short else digest


KEYS_REFUSED = 3
PROVIDERS_NEEDED = 4
FINGERPRINT = re.compile(r"[0-9A-Fa-f]{40}|[0-9A-Fa-f]{64}")


def fetch_branch(repo_dir, url, branch, *, net, timeout=300) -> str:
    """Fetch one shallow branch. Return an empty string if FETCH_HEAD names no commit."""
    os.makedirs(repo_dir, exist_ok=True)
    if not os.path.isfile(os.path.join(repo_dir, "HEAD")):
        subprocess.run(["git", "init", "--bare", "--quiet", repo_dir], check=True)
    try:
        result = lsys.capture_command(net(["git", "-C", repo_dir, "fetch", "--depth=1", "--quiet", "--", url, branch]),
                                      text=True, env=dict(os.environ, GIT_TERMINAL_PROMPT="0"),
                                      deadline=time.monotonic() + timeout, check=False, stderr_limit=sys.maxsize)
        why = ""
        if result.returncode:
            why = lsys.command_detail(result).splitlines()[-1] if result.stderr.strip() else "git fetch failed"
    except subprocess.TimeoutExpired:
        why = f"no answer in {timeout} s"
    if why:
        raise TransactionError(f"could not fetch {url} ({branch}): {why}".replace("\t", " "))
    head = lsys.capture_command(["git", "-C", repo_dir, "rev-parse", "FETCH_HEAD"], text=True).stdout.strip()
    return head if re.fullmatch(r"[0-9a-f]{40}", head) else ""


def source_key_report(result, package_pattern):
    """Decode the five-field builder report only for the explicit trust pause."""
    keys = []
    if result.returncode == KEYS_REFUSED:
        for line in (result.stdout or "").splitlines():
            fields = line.split("\t")
            if len(fields) != 5:
                continue
            needed, recipe, key, upstream, signed = fields
            packages = [n for n in needed.split(",") if package_pattern.fullmatch(n)]
            if packages and package_pattern.fullmatch(recipe) and FINGERPRINT.fullmatch(key):
                clean = lambda value: "".join(c for c in value if c.isprintable() and not c.isspace())
                keys.append((packages, recipe, key.upper(), clean(upstream) if upstream != "-" else "",
                             [clean(x) for x in signed.split() if x != "-"]))
    return keys


def format_trust_command(tool, keys, width=88):
    """Format 'Trust them: <tool> --trust-key ...', wrapping with shell continuations."""
    unique = sorted(set(keys))
    prefix = f"Trust them: {tool} --trust-key"
    single = f"{prefix} {' '.join(unique)}" if unique else prefix
    if len(single) <= width:
        return single
    lines, current = [], prefix
    for key in unique:
        candidate = f"{current} {key}"
        if current == prefix or len(candidate) + 2 <= width:
            current = candidate
        else:
            lines.append(current + " \\")
            current = "  " + key
    lines.append(current)
    return "\n".join(lines)


def print_source_key_report(keys, tool, *, pkgbuilds=None):
    pkgbuilds_dir = Path(pkgbuilds) if pkgbuilds else None
    for packages, recipe, key, upstream, signed in keys:
        quoted = quote(recipe)
        local_repo = ""
        is_local = False
        if pkgbuilds_dir and PACKAGE_NAME.fullmatch(recipe):
            recipe_dir = pkgbuilds_dir / recipe
            meta_file = recipe_dir / "upstream.json"
            if meta_file.is_file() and not meta_file.is_symlink():
                is_local = True
                try:
                    raw_repo = json.loads(meta_file.read_text(encoding="utf-8")).get("repository", "")
                    if isinstance(raw_repo, str) and raw_repo.startswith("https://"):
                        local_repo = raw_repo.removesuffix(".git")
                except (OSError, ValueError):
                    pass
            elif (recipe_dir / "PKGBUILD").is_file() and not (recipe_dir / "PKGBUILD").is_symlink():
                is_local = True
        print(f"Source key to trust: {recipe} {key}")
        print(f"  package:      {', '.join(packages)}\n  fingerprint:  {key}")
        if is_local:
            declared = (f"validpgpkeys of the upstream recipe {recipe}: {local_repo}"
                        if local_repo else f"validpgpkeys of the local recipe pkgbuilds/{recipe}")
            check_refs = [x for x in (f"{upstream} (its upstream project)" if upstream else "", local_repo) if x]
        else:
            declared = (f"validpgpkeys of the AUR recipe {recipe}: "
                        f"https://aur.archlinux.org/cgit/aur.git/tree/.SRCINFO?h={quoted}")
            check_refs = [x for x in (f"{upstream} (its upstream project)" if upstream else "",
                                      f"https://aur.archlinux.org/packages/{quoted}") if x]
        print(f"  declared by:  {declared}")
        if signed:
            print(f"  signatures:   {' '.join(signed)}")
        if check_refs:
            print(f"  check it at:  {', '.join(check_refs)}")
        print(f"  then, root:   {tool} --trust-key {key}")
    print(format_trust_command(tool, (k[2] for k in keys)), flush=True)


def write_untrusted_keys(path, keys, *, quiet=False):
    """Persist the two-field notice for clients, separate from the TSV report."""
    ordered = sorted(set(keys))
    locachy_config.atomic_write_bytes(path, ("\n".join(ordered) + "\n").encode("utf-8"), mode=0o644)
    if not quiet:
        for line in ordered:
            print("Source key to trust: " + line, flush=True)
        print(format_trust_command("locachy-build", (line.split()[1] for line in ordered)), flush=True)


def tree_hash(path):
    from locachy_upstream import regular_files
    h = hashlib.sha256()
    # Preserve the transaction format's top-down digest order.
    for name, full, _ in regular_files(path, error=TransactionError):
        h.update(name.encode() + b"\0")
        with full.open("rb") as stream:
            for data in iter(lambda: stream.read(1024 * 1024), b""):
                h.update(data)
        h.update(b"\0")
    return h.hexdigest()


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    locachy_config.write_json_record(path, value, locked=False, indent=None)


def read_json(path, *, dirfd=None, owner=None):
    policy = locachy_config.RecordPolicy(MAX_RECORD_BYTES, owner, 0o022 if owner is not None else 0)
    value = locachy_config.read_json_record(path, dir_fd=dirfd, policy=policy)
    if not isinstance(value, dict):
        raise TransactionError(f"not a transaction object: {path}")
    return value


def package_outputs(directories, *, newest=False, strict=True, names=()):
    """Map package names to archive and metadata; reject duplicate exact outputs."""
    from locachy_stack import vercmp
    from locachy_upstream import read_srcinfo
    wanted, found = set(names), {}
    for directory in directories:
        for path in sorted(Path(directory).glob("*.pkg.tar.zst")):
            if path.is_symlink() or not path.is_file():
                continue
            try:
                fields = read_srcinfo(subprocess.check_output(["bsdtar", "-xOf", path, ".PKGINFO"], text=True))
                if not fields.get("pkgname") or not fields["pkgname"][0] or not fields.get("pkgver") or not fields["pkgver"][0]:
                    raise TransactionError(f"package identity is missing in {path}")
                info = dict(fields, name=fields["pkgname"][0], version=fields["pkgver"][0])
            except (subprocess.CalledProcessError, OSError, RuntimeError) as e:
                if strict:
                    if isinstance(e, TransactionError):
                        raise
                    raise TransactionError(f"cannot read .PKGINFO from {path}: {e}") from e
                continue
            name = info["name"]
            if (wanted and name not in wanted) or (not wanted and name.endswith("-debug")):
                continue
            if name in found:
                if not newest:
                    raise TransactionError(f"build produced duplicate {name} outputs")
                if vercmp(info["version"], found[name][1]["version"]) <= 0:
                    continue
            found[name] = path, info
    return found


def validate_builds(plan, run, base_manifest):
    """Publish joint test evidence for the exact co-installed artifacts."""
    plan, run, base_manifest = map(Path, (plan, run, base_manifest))
    data = read_json(plan / 'plan.json')
    source = Path(data['test_source']['snapshot'])
    tx = lsys.load_helper('locachy_transaction', extra_dirs=(source / 'link',))
    if tx.test_source_hash(source) != data['test_source']['sha256']:
        raise RuntimeError(_("trusted test sources changed"))
    builds = read_json(run / 'sealed/builds.json')
    # Every proof binds the entire co-installed set. Changing any candidate
    # invalidates every contract, even if its own archive is still unchanged.
    artifacts = {name: item['sha256'] for name, item in builds.items()}
    for name, item in builds.items():
        directory = plan / 'prepared' / name
        if read_build_evidence(plan, name, data) != item:
            raise RuntimeError(_("{name}: build evidence changed while testing").format(name=name))
        artifact = Path(item['artifact'])
        if tx.file_hash(run / 'sealed' / artifact.name) != item['sha256']:
            raise RuntimeError(_("{name}: artifact changed while testing").format(name=name))
        gate = read_json(run / 'gate' / name / 'gate.json')
        if name in data.get('aur', {}):
            expected = tx.AUR_SMOKE_GATE
        else:
            expected = data['recipes'][name].get('candidate', {}).get('gate')
        if not expected or gate.get('name') != name or gate.get('id') != expected or gate.get('passed') is not True:
            raise RuntimeError(_("{name}: package contract did not pass: expected id={expected!r}, "
                                 "got name={actual_name!r}, id={actual_id!r}, passed={passed!r}; trusted source {sha256}")
                               .format(name=name, expected=expected, actual_name=gate.get("name"), actual_id=gate.get("id"),
                                       passed=gate.get("passed"), sha256=data["test_source"]["sha256"]))
        shutil.copyfile(run / 'out' / 'target-packages.txt', directory / 'target-packages.txt')
        shutil.copyfile(base_manifest, directory / 'target-base-packages.txt')
        pruned_src = run / 'out' / 'pruned-unmanaged.txt'
        pruned_dst = directory / 'pruned-unmanaged.txt'
        if pruned_src.is_file() and not pruned_src.is_symlink():
            shutil.copyfile(pruned_src, pruned_dst)
        else:
            pruned_dst.unlink(missing_ok=True)
        old = directory / 'gate'
        if old.exists():
            shutil.rmtree(old)
        shutil.copytree(run / 'gate' / name, old)
        gate.update(artifact_sha256=item['sha256'], artifacts=artifacts,
                    test_hash=data['test_source']['sha256'], source_sha256=data['test_source']['sha256'])
        item.update(tests=gate, target_packages_sha256=tx.file_hash(directory / 'target-packages.txt'),
                    target_base_sha256=tx.file_hash(directory / 'target-base-packages.txt'))
        if pruned_dst.is_file():
            item['pruned_unmanaged_sha256'] = tx.file_hash(pruned_dst)
        tx.write_json(directory / 'result.json', item)


def seal_build(run, plan_dir, name, kind):
    """Save build evidence only; the combined contract issues result.json."""
    run, plan_dir = Path(run), Path(plan_dir)
    plan = read_json(plan_dir / "plan.json")
    out = plan_dir / "prepared" / name
    out.mkdir(mode=0o700, parents=True, exist_ok=True)
    for path in [out / "result.json", out / "build.json", *out.glob("*.pkg.tar.zst")]:
        path.unlink(missing_ok=True)
    artifacts = {}
    for package, (archive, info) in package_outputs([run / "sealed"], names=([name] if kind == "local" else ())).items():
        path = out / archive.name
        shutil.copy2(archive, path)
        artifacts[package] = dict(name=package, version=info["version"], artifact=str(path), sha256=file_hash(path))
    if name not in artifacts:
        raise TransactionError(f"prepared build did not produce {name}")
    base = "target-base-packages.txt"
    base_source = next((path for path in (run / "sealed" / base, run / "out" / base) if path.is_file()), None)
    if base_source is None:
        raise TransactionError(f"prepared build lacks {base}")
    shutil.copyfile(base_source, out / base)
    shutil.copyfile(run / "sealed/BUILDINFO", out / "BUILDINFO")
    item = dict(artifacts.pop(name), source_host_sha256=plan["host_sha256"], target_base_sha256=file_hash(out / base))
    if kind == "aur":
        aur = aur_entries(plan).get(name)
        if not isinstance(aur, dict):
            raise TransactionError(f"{name}: not a pinned AUR package in plan.json")
        item.update(kind="aur", aur=aur, patch_sha256=aur.get("patch_sha256"), extra_artifacts=list(artifacts.values()))
    else:
        recipe = plan["recipes"][name]
        shutil.copyfile(run / "local-record.json", out / "build-record.json")
        item.update(recipe=recipe, recipe_sha256=recipe["recipe_sha256"], record=read_json(out / "build-record.json"))
    write_json(out / "build.json", item)


def cache_build(run, cache, record, names):
    run, cache = Path(run), Path(cache)
    outputs = package_outputs([run / "out"], names=names)
    if missing := set(names) - outputs.keys():
        raise TransactionError("local recipe did not produce " + " ".join(sorted(missing)))
    paths = [cache / outputs[name][0].name for name in names]
    data = read_json(run / "local-record.json")
    for archive in sorted((run / "out").glob("*.pkg.tar.zst")):
        if archive.is_file() and not archive.is_symlink():
            _stack().place_file(archive, cache / archive.name)
    data.update(artifact=paths[0].name, sha256=file_hash(paths[0]), version=outputs[names[0]][1]["version"])
    locachy_config.write_json_record(record, data, mode=0o644, locked=False, indent=None)
    print("\n".join(str(path) for path in paths))


def flatten_config(path, stack=()):
    """Preserve repository order and options, pinning every Include's bytes.
    The resulting file has no mutable Include references left in it."""
    path = Path(path).resolve()
    if path in stack:
        raise TransactionError(f"recursive pacman Include: {path}")
    if len(stack) >= 32:
        raise TransactionError("pacman Include nesting exceeds parsing budget")
    output = []
    with path.open(encoding="utf-8") as f:
        for line in f:
            key, sep, value = line.partition("=")
            if sep and key.strip() == "Include":
                pattern = value.split("#", 1)[0].strip()
                if not os.path.isabs(pattern):
                    pattern = str(path.parent / pattern)
                matches = sorted(glob.glob(pattern))
                if not matches:
                    raise TransactionError(f"pacman Include matches no files: {pattern}")
                for include in matches:
                    output.append(flatten_config(include, stack + (path,)))
            else:
                output.append(line if line.endswith("\n") else line + "\n")
    return "".join(output)


TEST_PATHS = ("base", "init", "progs", "link", "tools", "rc.conf", "packages")


def test_source_hash(source):
    """Only the trusted build/gate inputs, never output/cache directories."""
    source = Path(source)
    h = hashlib.sha256()
    for name in TEST_PATHS:
        path = source / name
        if path.is_symlink() or not path.exists():
            raise TransactionError(f"missing or linked test input: {path}")
        digest = tree_hash(path) if path.is_dir() else file_hash(path)
        h.update(name.encode() + b"\0" + digest.encode() + b"\0")
    return h.hexdigest()


PACKAGE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9@._+\-]*")
AUR_SMOKE_GATE = "aur-coinstall-smoke-v1"


def aur_entries(data):
    aur = data.get("aur", {})
    if not isinstance(aur, dict):
        raise TransactionError("invalid AUR update metadata")
    return aur


def prepared_names(data):
    """All packages built before the host transaction: local recipes plus AUR rebuilds."""
    return sorted(set(data.get("recipes", {})) | set(aur_entries(data)))


def build_inputs(plan_path, *, name=None):
    """Project the pinned plan for the builder without evaluating any recipe."""
    plan_path = Path(plan_path)
    plan = read_json(plan_path)
    recipes = plan.get("recipes", {})
    aur = aur_entries(plan)
    if name is not None:
        return recipes[name] if name in recipes else aur[name]
    names = prepared_names(plan)
    missing = plan.get("missing", [])
    if not isinstance(missing, list) or not names or any(not PACKAGE_NAME.fullmatch(n) for n in [*names, *missing]):
        raise TransactionError("invalid prepared or declared package names")
    providers, assume = [], []
    for package, entry in sorted(recipes.items()):
        candidate = entry.get("candidate", {})
        assume.append((package, candidate.get("package_version")))
        provider = candidate.get("upstream_package")
        if provider and provider != package:
            providers.append(provider)
            assume.append((provider, candidate.get("source_version")))
    for package, entry in sorted(aur.items()):
        assume.append((package, entry.get("target_version") or entry.get("installed_version")))
        assume.extend((p, None) for p in entry.get("provides", ()) if p)
    constraints = [f"{package}={version}" if version else package for package, version in assume]
    return {"names": names, "providers": providers, "assume": constraints, "missing": missing,
            "keep_roots": list(plan.get("keep_roots", ())),
            "recipes": sorted(recipes), "aur": sorted(aur), "test_source": plan.get("test_source", {}).get("snapshot")}


def snapshot(state_dir, sync_dir, pacman_config, host_sha256, recipes, candidate_locks=None, test_source=None,
             missing=None, aur=None, keep_roots=None):
    """recipes maps local names to {baseline_dir, recipe_dir, candidate}.
    aur maps host AUR package names to {version, target_version, reason, provides, patch_path?}.
    No recipe is evaluated here; every input hash is rechecked before preparation.
    missing: declared repository packages the host lacks, installed in the
    same transaction (and so in its build and contract roots).
    keep_roots: declared closure roots used to prune unmanaged packages in disposable roots."""
    parent = Path(state_dir) / "transactions"
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    directory = Path(tempfile.mkdtemp(prefix="plan-", dir=parent))
    try:
        # tree_hash rejects symlinks and non-files before copy.
        tree_hash(sync_dir)
        shutil.copytree(sync_dir, directory / "sync")
        text = flatten_config(pacman_config)
        (directory / "pacman.conf").write_text(text, encoding="utf-8")
        missing = sorted(set(missing or []))
        if any(not PACKAGE_NAME.fullmatch(name) for name in missing):
            raise TransactionError("invalid declared package name")
        pins = {}
        for name, entry in recipes.items():
            if not PACKAGE_NAME.fullmatch(name):
                raise TransactionError(f"invalid local package name: {name}")
            baseline = Path(entry["baseline_dir"]).resolve()
            recipe = Path(entry.get("recipe_dir", baseline)).resolve()
            pins[name] = dict(entry, baseline_dir=str(baseline), recipe_dir=str(recipe),
                              baseline_sha256=tree_hash(baseline), recipe_sha256=tree_hash(recipe))
        aur_pins = {}
        for name, entry in sorted((aur or {}).items()):
            if not PACKAGE_NAME.fullmatch(name):
                raise TransactionError(f"invalid AUR package name: {name}")
            if name in pins:
                raise TransactionError(f"package cannot be both local and AUR: {name}")
            if not isinstance(entry, dict):
                raise TransactionError(f"{name}: invalid AUR entry")
            provides = sorted({str(p) for p in entry.get("provides", ()) if p})
            if any(not re.fullmatch(r"[A-Za-z0-9@._+:=\-]+", p) for p in provides):
                raise TransactionError(f"{name}: invalid AUR provides entry")
            pinned = {
                "installed_version": str(entry.get("installed_version", "")),
                "target_version": str(entry.get("target_version", "")),
                "reason": str(entry.get("reason", "")),
                "provides": provides,
            }
            patch_path = entry.get("patch_path")
            if patch_path:
                raw_patch = Path(patch_path)
                if raw_patch.is_symlink():
                    raise TransactionError(f"{name}: invalid AUR patch file: {patch_path}")
                patch = raw_patch.resolve()
                if patch.is_symlink() or not patch.is_file():
                    raise TransactionError(f"{name}: invalid AUR patch file: {patch_path}")
                pinned["patch_path"] = str(patch)
                pinned["patch_sha256"] = file_hash(patch)
            aur_pins[name] = pinned
        data = {"version": 1, "created": time.strftime("%Y-%m-%d %H:%M:%S"),
                "host_sha256": host_sha256, "sync_sha256": tree_hash(directory / "sync"),
                "config_sha256": file_hash(directory / "pacman.conf"), "recipes": pins,
                "aur": aur_pins, "candidate_locks": candidate_locks or {}, "missing": missing}
        if keep_roots is not None:
            cleaned_roots = sorted(set(keep_roots))
            if any(not PACKAGE_NAME.fullmatch(name) for name in cleaned_roots):
                raise TransactionError("invalid keep root package name")
            if cleaned_roots:
                data["keep_roots"] = cleaned_roots
        if test_source is not None:
            source = Path(test_source).resolve()
            digest = test_source_hash(source)
            target = directory / "test-source"
            target.mkdir(mode=0o700)
            for name in TEST_PATHS:
                item = source / name
                if item.is_dir(): shutil.copytree(item, target / name)
                else: shutil.copyfile(item, target / name)
            if test_source_hash(target) != digest:
                raise TransactionError("test sources changed while checking; check again")
            data["test_source"] = {"original": str(source), "snapshot": str(target), "sha256": digest}
        write_json(directory / "plan.json", data)
        return {"directory": str(directory), "sha256": file_hash(directory / "plan.json")}
    except Exception:
        shutil.rmtree(directory)
        raise


def load_snapshot(reference, expected_host=None):
    directory = Path(reference["directory"])
    if not directory.is_absolute() or directory.is_symlink():
        raise TransactionError("transaction directory is not an absolute pinned directory")
    if file_hash(directory / "plan.json") != reference["sha256"]:
        raise TransactionError("update plan lock changed; check again")
    data = read_json(directory / "plan.json")
    if data.get("version") != 1:
        raise TransactionError("unsupported update transaction version")
    if tree_hash(directory / "sync") != data.get("sync_sha256"):
        raise TransactionError("repository snapshot changed; check again")
    if file_hash(directory / "pacman.conf") != data.get("config_sha256"):
        raise TransactionError("repository configuration changed; check again")
    if expected_host is not None and data.get("host_sha256") != expected_host:
        raise TransactionError("host packages changed since check; check again")
    test_source = data.get("test_source")
    if test_source and (test_source_hash(test_source["original"]) != test_source["sha256"] or
                        test_source_hash(test_source["snapshot"]) != test_source["sha256"]):
        raise TransactionError("trusted test sources changed; check again")
    for name, entry in data.get("recipes", {}).items():
        if tree_hash(entry["baseline_dir"]) != entry.get("baseline_sha256"):
            raise TransactionError(f"{name}: local patch inputs changed; check again")
        if tree_hash(entry["recipe_dir"]) != entry.get("recipe_sha256"):
            raise TransactionError(f"{name}: effective recipe changed; check again")
    for name, entry in aur_entries(data).items():
        if not PACKAGE_NAME.fullmatch(name):
            raise TransactionError(f"invalid AUR package name: {name}")
        if name in data.get("recipes", {}):
            raise TransactionError(f"package cannot be both local and AUR: {name}")
        patch_path = entry.get("patch_path")
        if patch_path:
            patch = Path(patch_path)
            if patch.is_symlink() or not patch.is_file() or file_hash(patch) != entry.get("patch_sha256"):
                raise TransactionError(f"{name}: AUR patch input changed; check again")
    return directory, data


def _invoke(run, command, **kwargs):
    """A small injectable subprocess boundary; every nonzero result fails."""
    p = run(command, **kwargs)
    if not (p if isinstance(p, bool) else p.returncode == 0):
        detail = getattr(p, "stderr", None) or getattr(p, "stdout", None) or ""
        if isinstance(detail, bytes):
            detail = detail.decode(errors="replace")
        rc = None if isinstance(p, bool) else getattr(p, "returncode", None)
        raise TransactionError("command failed: " + " ".join(map(str, command)) +
                               ("\n" + detail[-4000:].strip() if detail else ""),
                               returncode=rc)
    return p


def package_versions(text):
    packages = {}
    for line in text.splitlines():
        fields = line.split()
        if len(fields) != 2 or fields[0] in packages:
            raise TransactionError("invalid or duplicate package in dependency manifest")
        packages[fields[0]] = fields[1]
    if not packages:
        raise TransactionError("empty target dependency manifest")
    return packages


def read_build_evidence(directory, name, plan, *, filename="build.json", rebound=False, owner=None):
    """Read sealed build evidence for this host and recipe, checking every archive."""
    if not PACKAGE_NAME.fullmatch(name):
        raise TransactionError(f"invalid prepared package name: {name}")
    prepared = Path(directory) / "prepared" / name
    # Build evidence and archives are siblings in the sealed package directory.
    dirfd = os.open(prepared, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        result = read_json(filename, dirfd=dirfd, owner=owner)
        if result.get("name") != name or result.get("source_host_sha256") != plan["host_sha256"]:
            raise TransactionError(f"{name}: prepared result is for a different host")
        aur = aur_entries(plan)
        if name in aur:
            if result.get("kind") != "aur":
                raise TransactionError(f"{name}: AUR result metadata is invalid")
            if aur[name].get("patch_sha256") != result.get("patch_sha256"):
                raise TransactionError(f"{name}: AUR patch hash differs from the pinned plan")
            extras = result.get("extra_artifacts", [])
            if not isinstance(extras, list):
                raise TransactionError(f"{name}: invalid extra AUR artifacts metadata")
        elif name in plan.get("recipes", {}):
            if result.get("recipe_sha256") != plan["recipes"][name]["recipe_sha256"]:
                raise TransactionError(f"{name}: candidate was built from different recipe inputs")
            extras = []
        else:
            raise TransactionError(f"{name}: unknown prepared package")
        policy = locachy_config.RecordPolicy(sys.maxsize, owner, 0o022 if owner is not None else 0)
        for item in [result, *extras]:
            if not isinstance(item, dict) or not PACKAGE_NAME.fullmatch(item.get("name", "")):
                raise TransactionError(f"{name}: invalid extra AUR artifact entry")
            artifact = Path(item.get("artifact", ""))
            if rebound and artifact.is_absolute():
                # The pinned plan is bind-mounted at a different path inside a worker.
                # As on the host, take archives only from its own sealed directory.
                artifact = prepared / artifact.name
                item["artifact"] = str(artifact)
            if not artifact.is_absolute() or artifact.parent != prepared:
                raise TransactionError(f"{name}: candidate artifact is outside its prepared directory")
            if owner is not None and not artifact.name.endswith(".pkg.tar.zst"):
                raise TransactionError(f"unprotected regression input: {artifact}")
            actual = locachy_config.validate_staged(dirfd, artifact.name,
                                                   lambda fd: file_hash(f"/proc/self/fd/{fd}"), policy=policy)
            if actual != item.get("sha256"):
                raise TransactionError(f"{name}: candidate artifact hash changed")
            if item is not result and not item.get("version"):
                raise TransactionError(f"{name}: extra AUR artifact hash or version is invalid")
        return result
    finally:
        os.close(dirfd)


def prepared_result(directory, name, data):
    result = read_build_evidence(directory, name, data, filename="result.json")
    tests = result.get("tests")
    if not isinstance(tests, dict) or tests.get("passed") is not True:
        raise TransactionError(f"{name}: candidate tests did not pass")
    prepared = Path(directory) / "prepared" / name
    for filename, field in (("target-packages.txt", "target_packages_sha256"),
                            ("target-base-packages.txt", "target_base_sha256")):
        path = prepared / filename
        if not path.is_file() or path.is_symlink() or file_hash(path) != result.get(field):
            raise TransactionError(f"{name}: candidate target dependency manifest changed")
        package_versions(path.read_text())
    pruned_hash = result.get("pruned_unmanaged_sha256")
    pruned_path = prepared / "pruned-unmanaged.txt"
    if pruned_hash is not None:
        if not pruned_path.is_file() or pruned_path.is_symlink() or file_hash(pruned_path) != pruned_hash:
            raise TransactionError(f"{name}: candidate pruned-unmanaged manifest changed")
        if pruned_path.read_text().strip():
            package_versions(pruned_path.read_text())
    elif pruned_path.exists() or pruned_path.is_symlink():
        raise TransactionError(f"{name}: unexpected pruned-unmanaged manifest")
    aur = aur_entries(data)
    if name in aur:
        if not result.get("version"):
            raise TransactionError(f"{name}: AUR build version is missing")
        if data.get("test_source") and tests.get("source_sha256") != data["test_source"]["sha256"]:
            raise TransactionError(f"{name}: AUR tests used different trusted sources")
        if (tests.get("id") != AUR_SMOKE_GATE or
                tests.get("artifact_sha256") != result["sha256"] or
                not re.fullmatch(r"[0-9a-f]{64}", tests.get("test_hash", "")) or
                (data.get("test_source") and tests.get("test_hash") != data["test_source"]["sha256"])):
            raise TransactionError(f"{name}: test proof does not match its required AUR gate")
        return result
    candidate = data["recipes"][name].get("candidate")
    if candidate and candidate.get("provider") != "git" and result.get("version") != candidate.get("package_version"):
        raise TransactionError(f"{name}: built version differs from the pinned candidate")
    if data.get("test_source") and tests.get("source_sha256") != data["test_source"]["sha256"]:
        raise TransactionError(f"{name}: candidate tests used different trusted sources")
    if candidate and (tests.get("id") != candidate.get("gate") or
                      tests.get("artifact_sha256") != result["sha256"] or
                      not re.fullmatch(r"[0-9a-f]{64}", tests.get("test_hash", "")) or
                      (data.get("test_source") and tests.get("test_hash") != data["test_source"]["sha256"])):
        raise TransactionError(f"{name}: test proof does not match its required artifact gate")
    if not isinstance(result.get("record"), dict) or not result.get("version"):
        raise TransactionError(f"{name}: candidate build metadata is incomplete")
    return result


def reusable_results(directory, data):
    """The prepared results this plan directory already holds, when every one is
    valid for exactly this snapshot (prepared_result: host, recipe, target package
    set, trusted test sources, artifact hash, passed contract) and they were tested
    together (verify_combined_results); else None. A retried apply of the same
    plan, or results built for it on another machine at the same path, then need
    no second build."""
    names = prepared_names(data)
    if not names:
        return None
    try:
        results = {name: prepared_result(directory, name, data) for name in names}
        verify_combined_results(results)
    except (TransactionError, OSError, ValueError, KeyError, TypeError):
        return None
    return results


def build_resources(workspace):
    """Return the CPU ceiling and available RAM and disk in bytes."""
    limit = len(os.sched_getaffinity(0))
    try:
        available = next(int(line.split()[1]) * 1024
                         for line in Path('/proc/meminfo').read_text().splitlines()
                         if line.startswith('MemAvailable:'))
        group = next(line[3:] for line in Path('/proc/self/cgroup').read_text().splitlines()
                     if line.startswith('0::/'))
        mount = Path('/sys/fs/cgroup')
        relative = Path(group.lstrip('/'))
        current = mount / relative
        # Only visible cgroup v2 ancestors can constrain this estimate.
        if '..' in relative.parts or not current.is_dir():
            return 1, 0, 0
        while True:
            if (current / 'cpu.max').is_file():
                quota, period = (current / 'cpu.max').read_text().split()
                if quota != 'max':
                    limit = min(limit, int(quota) // int(period))
            if (current / 'memory.max').is_file():
                cap = (current / 'memory.max').read_text().strip()
                if cap != 'max':
                    used = int((current / 'memory.current').read_text())
                    available = min(available, int(cap) - used)
            if current == mount:
                break
            current = current.parent
        free = shutil.disk_usage(workspace).free
    except (StopIteration, OSError, ValueError):
        return 1, 0, 0
    return max(1, limit), available, free


@contextlib.contextmanager
def build_jobserver(workspace, slots):
    """Own and seed the batch's GNU jobserver FIFO, including implicit slots."""
    info = workspace.lstat()
    if (os.geteuid() != 0 or info.st_uid != 0 or not stat.S_ISDIR(info.st_mode) or
            info.st_mode & 0o077):
        raise TransactionError('build jobserver needs a private root-owned workspace')
    try:
        builder_gid = pwd.getpwnam('locachy-builder').pw_gid
    except KeyError:
        raise TransactionError('build jobserver needs the locachy-builder account') from None
    path = workspace / 'build-jobserver.fifo'
    with contextlib.ExitStack() as cleanup:
        os.mkfifo(path, 0o600)
        cleanup.callback(path.unlink, missing_ok=True)
        # Linux permits a read/write FIFO open without another participant.
        # Keep both ends alive; children open the path independently so their
        # blocking I/O cannot change the coordinator's nonblocking descriptor.
        fd = os.open(path, os.O_RDWR | os.O_NONBLOCK | os.O_CLOEXEC | os.O_NOFOLLOW)
        cleanup.callback(os.close, fd)
        # Root owns the inode; only the build group can open the bind-mounted
        # FIFO inside the worker. The host workspace itself remains private.
        os.fchown(fd, 0, builder_gid)
        os.fchmod(fd, 0o660)
        # A partial read does not free its pipe buffer until the entire page
        # is drained. Leave a page of headroom for nonblocking token returns.
        capacity = slots + os.sysconf('SC_PAGESIZE')
        if capacity > fcntl.fcntl(fd, fcntl.F_GETPIPE_SZ):
            fcntl.fcntl(fd, fcntl.F_SETPIPE_SZ, capacity)
        if os.write(fd, b'+' * slots) != slots:
            raise TransactionError('could not seed the build jobserver FIFO')
        yield path, fd


def run_build_workers(names, slots, active_limit, fd, launch, cancelled, has_headroom=lambda: True):
    """Reserve one global token per active package worker."""
    pending = iter(names)
    name = next(pending, None)
    codes = {}
    # The executor need not create more threads than the FIFO can admit.
    workers = min(slots, active_limit)
    with ThreadPoolExecutor(max_workers=workers) as pool:
        active = {}
        while True:
            for future in tuple(active):
                if future.done():
                    finished, token = active.pop(future)
                    try:
                        code = future.result()
                        if code:
                            codes[finished] = code
                    finally:
                        # The coordinator observes the outcome before this slot
                        # can be reused to dispatch a package.
                        os.write(fd, token)
            if (name is not None and len(active) < workers and not cancelled() and
                    all(code == SERIAL_DEPS for code in codes.values()) and
                    (not active or has_headroom())):
                try:
                    token = os.read(fd, 1)
                except BlockingIOError:
                    if not active:
                        raise TransactionError('build jobserver has no tokens with no active workers') from None
                    # A child can return an extra token without exiting. Do
                    # not wait indefinitely for either FIFO I/O or worker exit.
                    wait(active, timeout=0.1, return_when=FIRST_COMPLETED)
                else:
                    if not token:
                        raise TransactionError('build jobserver closed while admitting a worker')
                    try:
                        future = pool.submit(launch, name)
                    except BaseException:
                        os.write(fd, token)
                        raise
                    active[future] = (name, token)
                    name = next(pending, None)
            elif active:
                # Under resource pressure wait for a build to finish before
                # admitting a new root; running clients still share the FIFO.
                wait(active, return_when=FIRST_COMPLETED)
            else:
                # No client remains to borrow or return slots. A missing or
                # duplicate token means this batch cannot be trusted to have
                # respected its shared budget.
                if not cancelled():
                    try:
                        remaining = os.read(fd, slots + 1)
                    except BlockingIOError:
                        remaining = b''
                    if remaining != b'+' * slots:
                        raise TransactionError('build jobserver slot inventory changed')
                    os.write(fd, remaining)
                return codes


def order_aur_names(aur_names, local_db="/var/lib/pacman/local"):
    """Order planned AUR rebuilds dependencies-first using the host local DB,
    so a package like howdy-git reuses a freshly sealed python-dlib instead of
    building it twice. Any planned package owning usr/bin/pikaur is prioritized
    among dependency-ready roots so later AUR builds inherit a working helper
    after a Python minor-version upgrade. Ties and cycles fall back to
    alphabetical order."""
    names = sorted(set(aur_names))
    if len(names) <= 1:
        return names
    target = set(names)
    deps_of = {n: [] for n in names}
    providers = {n: {n} for n in names}
    helpers = set()
    stack = _stack()
    records = stack.local_db_records(str(local_db))
    for pkg_name in target:
        rec = records.get(pkg_name)
        if not rec:
            continue
        deps_of[pkg_name] = list(rec["depends"])
        for prov in rec["provides"]:
            providers.setdefault(prov, set()).add(pkg_name)
        files_path = os.path.join(rec["path"], "files")
        if os.path.isfile(files_path) and not os.path.islink(files_path):
            try:
                if "usr/bin/pikaur" in stack.parse_desc_file(files_path).get("FILES", ()):
                    helpers.add(pkg_name)
            except OSError:
                pass
    need = {n: set() for n in names}
    dependents = {n: set() for n in names}
    for n in names:
        for dep in deps_of[n]:
            for provider in providers.get(dep, ()):
                if provider in target and provider != n:
                    need[n].add(provider)
                    dependents[provider].add(n)
    ordered = []
    ready_key = lambda n: (0 if n in helpers else 1, n)
    ready = sorted((n for n in names if not need[n]), key=ready_key)
    while ready:
        current = ready.pop(0)
        ordered.append(current)
        for dep_by in sorted(dependents[current]):
            need[dep_by].discard(current)
            if not need[dep_by] and dep_by not in ordered and dep_by not in ready:
                ready.append(dep_by)
                ready.sort(key=ready_key)
    for n in names:
        if n not in ordered:
            ordered.append(n)
    return ordered


def build_batch(build_tool, directory, digest, workspace):
    """Entry point from the builder-lock holder; no operation installs on host."""
    reference = {'directory': directory, 'sha256': digest}
    directory, data = load_snapshot(reference, host_hash())
    workspace = Path(workspace).absolute()
    recipes_map = data.get('recipes', {})
    weights = {}
    for name, entry in recipes_map.items():
        baseline = entry.get('baseline_dir') if isinstance(entry, dict) else None
        try:
            raw = json.loads((Path(baseline) / 'upstream.json').read_text(encoding='utf-8')).get('build_weight', 0) if baseline else 0
            weights[name] = float(raw) if isinstance(raw, (int, float)) and not isinstance(raw, bool) else 0
        except (OSError, ValueError, TypeError):
            weights[name] = 0
    local_names = sorted(recipes_map, key=lambda name: (-weights[name], name))
    aur_names = order_aur_names(aur_entries(data))
    names = local_names + aur_names
    if not names:
        raise TransactionError('prepared update has no packages')
    override = os.environ.get('LOCACHY_BUILD_WORKERS')
    active_limit = len(names)
    if override is not None:
        try:
            active_limit = min(active_limit, int(override))
        except ValueError:
            raise TransactionError('LOCACHY_BUILD_WORKERS must be a positive integer') from None
        if active_limit < 1:
            raise TransactionError('LOCACHY_BUILD_WORKERS must be a positive integer')
    gib = 1024 ** 3
    cpus, available, free = build_resources(workspace)
    slots = max(1, min(cpus, available // gib, free // (2 * gib)))
    logs = directory / 'build-logs'
    logs.mkdir(mode=0o700, exist_ok=True)
    print(f'===> prepare: up to {min(slots, active_limit)} package build worker(s), '
          f'{slots} shared job slot(s), separate target roots', flush=True)

    processes, process_lock, cancelled = set(), RLock(), False

    def stop(_signum, _frame):
        nonlocal cancelled
        cancelled = True
        with process_lock:
            for child in processes:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGTERM)

    def run_stage(name, params, jobserver=None, jobs=None, private_home=None):
        run = workspace / name
        if private_home is None:
            private_home = name != 'contracts'
        work = dict(os.environ, LOCACHY_BUILD_STAGE='batch-worker', LOCACHY_BUILD_RUN=str(run),
                    LOCACHY_BUILD_PRIVATE_HOME='1' if private_home else '',
                    LOCACHY_BUILD_REPO_ONLY='1' if jobserver is not None else '0')
        for key in ('LOCACHY_BUILD_JOBSERVER', 'LOCACHY_BUILD_JOBS'):
            work.pop(key, None)
        if jobserver is not None:
            work['LOCACHY_BUILD_JOBSERVER'] = str(jobserver)
            work['LOCACHY_BUILD_JOBS'] = str(slots)
        elif jobs is not None:
            work['LOCACHY_BUILD_JOBS'] = str(jobs)
        log = logs / (name + '.log')
        started = time.monotonic()
        print(f'===> prepare: {name} start ({time.time():.3f}); log: {log}', flush=True)
        with log.open('a', encoding='utf-8') as output:
            with process_lock:
                if cancelled:
                    return 130
                child = subprocess.Popen([build_tool, *params], env=work, stdin=subprocess.DEVNULL,
                                         stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
                processes.add(child)
                if cancelled:
                    with contextlib.suppress(ProcessLookupError):
                        os.killpg(child.pid, signal.SIGTERM)
            try:
                code = child.wait()
            finally:
                with process_lock:
                    processes.discard(child)
        print(f'===> prepare: {name} {"done" if code == 0 else "stopped"} '
              f'({time.monotonic() - started:.1f} s, exit {code})', flush=True)
        if code:
            with log.open('rb') as stream:
                stream.seek(max(0, log.stat().st_size - 6000))
                print(stream.read().decode(errors='replace').rstrip(), flush=True)
        return code

    def report_keys(failed):
        keys = set()
        for name, code in failed.items():
            if code == 3:
                report = workspace / ('pkg-' + name) / 'out/untrusted-keys'
                if report.is_symlink() or not report.exists() or not stat.S_ISREG(report.lstat().st_mode):
                    raise TransactionError(f'{name}: missing regular signing-key report')
                with report.open(encoding='utf-8') as entries:
                    content = entries.read(64 * 1024 + 1)
                if len(content) > 64 * 1024:
                    raise TransactionError(f'{name}: signing-key report is too large')
                for line in content.splitlines():
                    if not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9@._+-]* (?:[0-9A-F]{40}|[0-9A-F]{64})', line):
                        raise TransactionError(f'{name}: invalid signing-key report')
                    keys.add(line)
        if not keys:
            return False
        # Only the coordinator writes this legacy notification file.
        write_untrusted_keys(workspace.parent / 'untrusted-keys', keys)
        return True

    with contextlib.ExitStack() as cleanup:
        for sig in (signal.SIGINT, signal.SIGTERM):
            cleanup.callback(signal.signal, sig, signal.signal(sig, stop))
        failed = {}
        if local_names:
            with build_jobserver(workspace, slots) as (jobserver, jobserver_fd):
                failed = run_build_workers(
                    local_names, slots, min(active_limit, len(local_names)), jobserver_fd,
                    lambda name: run_stage('pkg-' + name, ['--prepare', str(directory), '--local', name], jobserver=jobserver),
                    lambda: cancelled,
                    lambda: (lambda r: r[1] >= 2 * gib and r[2] >= 4 * gib)(build_resources(workspace)))
        if cancelled:
            return 130
        if report_keys(failed):
            return 3
        if PROVIDERS_NEEDED in failed.values():
            return PROVIDERS_NEEDED
        if any(code != SERIAL_DEPS for code in failed.values()):
            return 1
        # Only pre-compilation deferrals are retried, after shared workers
        # drain. Keep the recipe's normal job settings outside the jobserver.
        for name in local_names:
            if name in failed:
                print(f'===> prepare: {name} uses the serial build path', flush=True)
                code = run_stage('pkg-' + name, ['--prepare', str(directory), '--local', name])
                if code or cancelled:
                    return 130 if cancelled else (3 if report_keys({name: code}) else (PROVIDERS_NEEDED if code == PROVIDERS_NEEDED else 1))
        for name in aur_names:
            (directory / 'prepared' / name / 'build.json').unlink(missing_ok=True)
        for name in aur_names:
            # AUR builds run one at a time once the local pool has drained. They
            # keep the persistent builder home (pikaur, Go, Cargo and git caches
            # stay warm) and the whole job budget for make, cmake, meson and cargo.
            # The FIFO pool is not used: no AUR build could join it anyway.
            print(f'===> prepare: AUR {name} (serial, {slots} job slot(s), persistent builder home)', flush=True)
            code = run_stage('pkg-' + name, ['--prepare', str(directory), '--aur', name], jobs=slots, private_home=False)
            if cancelled:
                return 130
            if code:
                return 3 if report_keys({name: code}) else (PROVIDERS_NEEDED if code == PROVIDERS_NEEDED else 1)
        (workspace.parent / 'untrusted-keys').unlink(missing_ok=True)
        load_snapshot(reference, host_hash())
        code = run_stage('contracts', ['--validate-prepared', str(directory)])
        if cancelled:
            return 130
        if code:
            return 1
        load_snapshot(reference, host_hash())
        verify_combined_results({name: prepared_result(directory, name, data) for name in names})
    return 0


def prepare(reference, build_tool, host_hash, run=subprocess.run):
    directory, data = load_snapshot(reference, host_hash())
    reused = reusable_results(directory, data)
    if reused is not None:
        print("===> prepare: " + ", ".join(sorted(reused)) + ": built, sealed and tested together for this "
              "snapshot already; not built again", flush=True)
        return directory, data, reused
    names = prepared_names(data)
    for name in names:
        # Old results that do not hold for this snapshot cannot survive a failed replacement build.
        result = directory / "prepared" / name / "result.json"
        if result.exists():
            result.unlink()
    _invoke(run, [build_tool, "--prepare-batch", str(directory), reference["sha256"]])
    load_snapshot(reference, host_hash())
    results = {name: prepared_result(directory, name, data) for name in names}
    verify_combined_results(results)
    return directory, data, results


def verify_combined_results(results):
    """All contracts must describe one target root and exact artifact set."""
    targets = {r["target_base_sha256"] for r in results.values()}
    installed = {r["target_packages_sha256"] for r in results.values()}
    if len(targets) > 1 or len(installed) > 1:
        raise TransactionError("local candidates were tested against different target package sets")
    artifacts = {name: result["sha256"] for name, result in results.items()}
    for name, result in results.items():
        proof = result["tests"].get("artifacts")
        if len(results) > 1 and proof != artifacts:
            raise TransactionError(f"{name}: contract did not test the complete candidate artifact set")
        if proof is not None and proof != artifacts:
            raise TransactionError(f"{name}: co-installed artifact hashes changed")


@contextlib.contextmanager
def real_database_lock(db_path):
    path = Path(db_path) / "db.lck"
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o600)
    except FileExistsError as e:
        raise TransactionError(f"pacman database is locked: {path}") from e
    identity = os.fstat(fd)
    try:
        os.write(fd, (str(os.getpid()) + "\n").encode())
        yield
    finally:
        os.close(fd)
        # Do not remove a replacement lock if someone externally interfered.
        try:
            current = path.stat()
            if (current.st_dev, current.st_ino) == (identity.st_dev, identity.st_ino):
                path.unlink()
        except FileNotFoundError:
            pass


def transaction_config(config_text, repo_dir):
    if "[locachy-validated]" in config_text:
        raise TransactionError("reserved locachy-validated repository already exists")
    # These paths belong to the installation root, not an arbitrary Include.
    # The pinned database is mounted at the normal path in a private namespace;
    # RootDir must remain the real root.
    section = None
    kept = []
    for line in config_text.splitlines(keepends=True):
        match = re.match(r"\s*\[([^]]+)\]", line)
        if match:
            section = match.group(1)
        key, sep, value = line.partition("=")
        if section == "options" and sep:
            if key.strip() == "DBPath":
                continue
            if key.strip() == "RootDir" and value.split("#", 1)[0].strip() != "/":
                raise TransactionError("prepared host update cannot change RootDir")
        kept.append(line)
    config_text = "".join(kept)
    sections = list(re.finditer(r"(?m)^\s*\[([^]\n]+)\]\s*$", config_text))
    if not sections or sections[0].group(1) != "options":
        raise TransactionError("pacman configuration must begin with [options]")
    split = sections[1].start() if len(sections) > 1 else len(config_text)
    repo = ("\n[locachy-validated]\nSigLevel = Optional TrustAll\n"
            f"Server = {Path(repo_dir).as_uri()}\n\n")
    return config_text[:split] + repo + config_text[split:]


def preview_manifest(output):
    """Only explicitly tagged --print-format records are package metadata.
    Distribution notices on stdout are displayed, never parsed as packages."""
    if isinstance(output, bytes):
        output = output.decode()
    rows = []
    for line in output.splitlines():
        if line.startswith("LOCACHY-PACKAGE "):
            rows.append(line[len("LOCACHY-PACKAGE "):])
        elif line.strip():
            print(line, flush=True)
    manifest = "\n".join(rows) + "\n"
    package_versions(manifest)  # Empty, duplicate or malformed records fail.
    return manifest


def verify_install_versions(transaction_output, directory, results):
    """Every version pacman is about to install must have been in each local
    candidate's actual test root. Build-only packages may be absent on host;
    different versions may not masquerade as the tested dependency set.
    An unmanaged package pruned from the disposable root before testing is
    allowed only when not in results and recorded with the exact version in
    pruned-unmanaged.txt."""
    lines = transaction_output.decode() if isinstance(transaction_output, bytes) else transaction_output
    selected = package_versions(lines)
    for name, result in results.items():
        prepared = Path(directory) / "prepared" / name
        tested = package_versions((prepared / "target-packages.txt").read_text())
        pruned_path = prepared / "pruned-unmanaged.txt"
        pruned = {}
        if result.get("pruned_unmanaged_sha256") is not None and pruned_path.is_file() and not pruned_path.is_symlink():
            text = pruned_path.read_text()
            if text.strip():
                pruned = package_versions(text)
        for package, version in selected.items():
            if tested.get(package) != version:
                if package not in results and package not in tested and pruned.get(package) == version:
                    continue
                raise TransactionError(f"{name}: {package}={version} was not tested in the candidate root")
        if selected.get(name) != result["version"]:
            raise TransactionError(f"{name}: package transaction does not select its tested artifact version")


def with_local(command, real_local, private_local):
    """The pinned database at pacman's normal path, with the real local bound
    into it first. This preserves complete writes and the real outer lock,
    without relying on distribution-specific handling of --dbpath."""
    return ["unshare", "--mount", "--propagation", "private", "sh", "-c",
            'mount --bind "$1" "$2" && mount --rbind "${2%/local}" "${1%/local}" && shift 2 && exec "$@"', "sh",
            str(real_local), str(private_local)] + command


def verify_recorded(transaction_output, real_local):
    """Every package of the transaction has a complete entry, and only one
    version of it, in the real local database."""
    selected = package_versions(transaction_output)
    for name, version in selected.items():
        entry = Path(real_local) / (name + "-" + version)
        if not (entry / "desc").is_file() or not (entry / "files").is_file():
            raise TransactionError(f"pacman did not record {name} {version} in the local database")
        others = [p.name for p in Path(real_local).glob(glob.escape(name) + "-*")
                  if p != entry and p.name.rsplit("-", 2)[0] == name]
        if others:
            raise TransactionError(f"{name}: old local database entries remain: {', '.join(others)}")


def publish_sync(snapshot_sync, host_sync):
    """The snapshot's repository databases as the host's, each replaced whole
    (rename), others left as they are. The snapshot's databases are the stack's
    merged set (locachy_stack): a rewritten one has no signature. So the host's
    old signature goes first, the database follows, and a signature the snapshot
    has comes last; pacman never pairs a database with another's signature."""
    snapshot_sync, host_sync = Path(snapshot_sync), Path(host_sync)
    host_sync.mkdir(parents=True, exist_ok=True)
    stack = _stack()
    for source in sorted(snapshot_sync.iterdir()):
        if not source.is_file() or source.is_symlink() or source.name.endswith(".sig"):
            continue
        stack.place_db_with_sig(source, host_sync / source.name)


def _stack():
    import locachy_stack
    return locachy_stack


def verify_commit(repo_dir, commit, signers_path):
    """Verify commit's SSH signature against an allowed-signers file (git
    verify-commit). True when verified; False when the signers file is absent
    or empty, so nothing was checked and the caller says so; RuntimeError when
    the commit fails verification."""
    if not os.path.isfile(signers_path) or os.path.getsize(signers_path) == 0:
        return False
    p = subprocess.run(["git", "-C", str(repo_dir), "-c", "gpg.format=ssh",
                        "-c", f"gpg.ssh.allowedSignersFile={signers_path}",
                        "verify-commit", commit], capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError(f"commit {commit[:12]} failed signature verification against {signers_path}")
    return True


def record_published(host_sync, record=None):
    """Note what was published, so locachy-pacman-guard can tell a plain
    pacman -Sy that replaced it since (locachy_stack.record). record: the
    record file, the system's own (locachy_stack.RECORD) when None."""
    stack = _stack()
    stack.record(str(host_sync), record or stack.RECORD)


def install(reference, directory, data, results, host_hash, db_path="/var/lib/pacman",
            run=subprocess.run, net=lambda c: c, record=None):
    """Prepare has already finished. Hold the real lock until the pacman child
    exits; its alternate local DB is the real one bind-mounted, not a copy.
    The snapshot's databases are then the host's, and recorded as published
    (record_published; record is the record file, the system's when None)."""
    expected = set(prepared_names(data))
    if not results:
        raise TransactionError("prepared update has no validated local packages")
    if set(results) != expected:
        raise TransactionError("package transaction omits a prepared local output")
    state = Path(directory)
    results = {name: prepared_result(directory, name, data) for name in results}
    verify_combined_results(results)
    workspace = Path(tempfile.mkdtemp(prefix="install-", dir=state))
    try:
        repo = workspace / "repo"
        repo.mkdir()
        artifacts = []
        seen_names = {}

        def stage_artifact(pkg_name, source_path, digest):
            if pkg_name in seen_names:
                if seen_names[pkg_name] != digest:
                    raise TransactionError(f"{pkg_name}: conflicting sealed artifact hashes")
                return
            seen_names[pkg_name] = digest
            # Give a validated artifact a hash-qualified filename inside the temporary
            # repository so pacman never reuses a stale same-version archive from the host cache.
            base_name, tag, marker = Path(source_path).name, f".locachy-{digest[:12]}", ".pkg.tar."
            qualified = (f"{base_name.split(marker, 1)[0]}{tag}{marker}{base_name.split(marker, 1)[1]}"
                         if marker in base_name else f"{base_name}{tag}")
            target = repo / qualified
            # Copy, not writable hardlinks into a previously validated artifact.
            shutil.copyfile(source_path, target)
            artifacts.append(str(target))

        for name in sorted(results):
            result = prepared_result(directory, name, data)
            stage_artifact(name, result["artifact"], result["sha256"])
        for name in sorted(results):
            for extra in results[name].get("extra_artifacts", ()):
                stage_artifact(extra["name"], extra["artifact"], extra["sha256"])
        _invoke(run, ["repo-add", str(repo / "locachy-validated.db.tar.gz")] + artifacts)
        private_db = workspace / "db"
        private_db.mkdir()
        real_local = Path(db_path).resolve() / "local"
        (private_db / "local").mkdir()
        shutil.copytree(state / "sync", private_db / "sync")
        # repo-add creates a .db symlink; dereference this one known local output.
        shutil.copyfile(repo / "locachy-validated.db.tar.gz", private_db / "sync/locachy-validated.db")
        config = workspace / "pacman.conf"
        config.write_text(transaction_config((state / "pacman.conf").read_text(), repo), encoding="utf-8")
        targets = ["locachy-validated/" + name + "=" + results[name]["version"] for name in sorted(results)]
        # Declared packages the host lacks: tested in the candidates' roots.
        targets += [name for name in data.get("missing", [])
                    if PACKAGE_NAME.fullmatch(name)]
        with real_database_lock(db_path):
            load_snapshot(reference, host_hash())
            checked = {name: prepared_result(directory, name, data) for name in results}
            verify_combined_results(checked)
            # The system builds its own initramfs once reconciliation ends;
            # preview and install must resolve the same kernel dependency.
            # Use the standard database location inside the private namespace.
            # CachyOS's notice client concatenates a custom --dbpath after
            # realpath removed its slash; the normal compiled-in path is valid.
            pacman = ["pacman", "--config", str(config), "--assume-installed", "initramfs"]
            preview = _invoke(run, net(with_local(pacman + ["-Sup", "--print-format", "LOCACHY-PACKAGE %n %v"] + targets,
                                                  real_local, private_db / "local")),
                              capture_output=True, text=True)
            if not hasattr(preview, "stdout") or preview.stdout is None:
                raise TransactionError("package manager returned no pinned transaction preview")
            selected_manifest = preview_manifest(preview.stdout)
            verify_install_versions(selected_manifest, directory, results)
            selected_names = package_versions(selected_manifest)
            keyrings = [name for name in _stack().keyring_packages(db_path) if name in selected_names]
            if keyrings and len(keyrings) < len(selected_names):
                print(f"===> install: keyring packages first ({' '.join(keyrings)})", flush=True)
                _invoke(run, net(with_local(pacman + ["-S", "--needed", "--noconfirm", "--ask", "4"] + keyrings,
                                            real_local, private_db / "local")))
            started = time.monotonic()
            label, status = "install: pacman transaction and hooks", "failed"
            print(f"===> {label}", flush=True)
            try:
                _invoke(run, net(with_local(pacman + ["-Su", "--noconfirm", "--ask", "4"] + targets,
                                            real_local, private_db / "local")))
                status = "done"
            finally:
                print(f"===> {label}: {status} ({time.monotonic() - started:.1f} s)", flush=True)
            verify_recorded(selected_manifest, real_local)
            publish_sync(state / "sync", Path(db_path) / "sync")
            record_published(Path(db_path) / "sync", record)
        return True
    finally:
        shutil.rmtree(workspace)


def preserve_installed(results, record_dir):
    """Save the last installed archive before a same-name candidate can
    replace it. This runs before the package transaction, not after it."""
    root = Path(record_dir)
    for name in results:
        old = root / (name + ".json")
        if not old.is_file():
            continue
        prior = read_json(old)
        artifact = Path(prior.get("artifact", ""))
        if not artifact.is_absolute():
            artifact = Path("/var/cache/locachy-pkgs") / artifact
        previous = root / "last-good" / name
        previous.mkdir(parents=True, exist_ok=True, mode=0o700)
        if artifact.is_file():
            target = previous / artifact.name
            shutil.copyfile(artifact, target)
            if file_hash(target) != file_hash(artifact):
                raise TransactionError(f"{name}: could not preserve the previous artifact")
        shutil.copyfile(old, previous / "record.json")


def publish_records(results, record_dir, actual_host_hash, promote=None):
    """Called only after pacman succeeded; preserve_installed ran before it.
    The referenced prepared artifact remains immutable after installation."""
    root = Path(record_dir)
    root.mkdir(parents=True, exist_ok=True, mode=0o755)
    for name, result in results.items():
        old = root / (name + ".json")
        record = dict(result["record"], version=result["version"], sha256=result["sha256"],
                      artifact=result["artifact"], transaction_host=actual_host_hash,
                      tests=result["tests"], target_packages_sha256=result["target_packages_sha256"])
        write_json(old, record)
        if promote is not None:
            promote(name, result)


def _sealed_deps(plan_path, current, base_path):
    """Print sealed artifact paths built on the matching pinned repository base."""
    root = Path(plan_path).parent
    plan = read_json(plan_path)
    base = file_hash(base_path)
    candidates = {}
    for name in sorted(plan.get("recipes", {})) + sorted(plan.get("aur", {})):
        optional = name in plan.get("aur", {})
        if name == current or (optional and not (root / "prepared" / name / "build.json").exists()):
            continue
        info = read_build_evidence(root, name, plan, rebound=str(root) == "/run/locachy-update")
        if info.get("target_base_sha256") != base:
            if optional:
                print(f"{name}: not using earlier AUR output from a different repository base", file=sys.stderr)
                continue
            raise RuntimeError(f"{name}: candidate was not built on the pinned repository base")
        for item in [*info.get("extra_artifacts", []), info]:
            candidates[item["artifact"]] = None
    for path in candidates:
        print(path)


def _verify_aur_patch(plan_path, name, patch_path):
    """Verify pinned AUR patch presence/hash against plan.json; print path if pinned."""
    entry = build_inputs(plan_path, name=name)
    patch = Path(patch_path)
    if entry.get("patch_path"):
        if patch.is_symlink() or not patch.is_file() or file_hash(patch) != entry.get("patch_sha256"):
            raise TransactionError(f"{name}: pinned AUR patch disappeared or changed; check again")
        print(patch)
    elif patch.exists() or patch.is_symlink():
        raise TransactionError(f"{name}: unpinned AUR patch appeared after Check; check again")


def _seal_staging(run_dir, kind, name):
    """Copy exact requested output(s) from run/out into run/sealed (0600) and print the primary path."""
    run = Path(run_dir)
    sealed = run / "sealed"
    if kind == "local":
        output = package_outputs([run / "out"], names=[name]).get(name)
        if not output:
            raise TransactionError(f"prepared build did not produce {name}")
        target = sealed / output[0].name
        shutil.copyfile(output[0], target)
        target.chmod(0o600)
        print(target)
        return
    built = package_outputs([run / "out"])
    if name not in built:
        raise TransactionError(f"locachy-build: prepared AUR build did not produce {name}")

    providers_of = lambda entry: {entry[1]["name"], *(re.split(r"[<>=]", p, maxsplit=1)[0] for p in entry[1].get("provides", []))}
    selected, todo = {}, [name]
    while todo:
        cur = todo.pop()
        if cur in selected:
            continue
        selected[cur] = built[cur]
        for dep in selected[cur][1].get("depend", []):
            dep_name = re.split(r"[<>=:]", dep, maxsplit=1)[0]
            todo.extend(cand for cand, entry in built.items() if cand not in selected and dep_name in providers_of(entry))
    for _, (path, _) in sorted(selected.items()):
        target = sealed / path.name
        shutil.copyfile(path, target)
        target.chmod(0o600)
    (sealed / "requested.txt").write_text(selected[name][0].name + "\n", encoding="utf-8")
    print(sealed / selected[name][0].name)


def _stage_validation(plan_dir, run_dir, manifest_path):
    """Verify sealed artifacts against the common base and stage them in run/sealed."""
    plan, run, manifest = map(Path, (plan_dir, run_dir, manifest_path))
    data = read_json(plan / "plan.json")
    base = file_hash(manifest)
    builds, sealed_by_name, order = {}, {}, []

    def seal_file(pkg_name, artifact, digest, directory):
        if artifact.is_symlink() or not artifact.is_file() or artifact.parent.resolve() != directory.resolve():
            raise RuntimeError(pkg_name + ": artifact outside prepared directory")
        if pkg_name in sealed_by_name:
            if sealed_by_name[pkg_name][0] != digest:
                raise RuntimeError(pkg_name + ": conflicting sealed artifact hashes")
            return
        target = run / "sealed" / artifact.name
        if target.exists():
            raise RuntimeError("duplicate prepared artifact filename: " + artifact.name)
        shutil.copyfile(artifact, target)
        target.chmod(0o600)
        sealed_by_name[pkg_name] = (digest, artifact.name)
        order.append(artifact.name)

    for name in sorted(data.get("recipes", {})) + sorted(data.get("aur", {})):
        item = read_build_evidence(plan, name, data)
        if item.get("target_base_sha256") != base:
            raise RuntimeError(name + ": build differs from the common target")
        seal_file(name, Path(item["artifact"]), item["sha256"], plan / "prepared" / name)
        builds[name] = item
    for name in sorted(data.get("aur", {})):
        directory = plan / "prepared" / name
        for extra in builds[name].get("extra_artifacts", []):
            if extra["name"] not in builds:
                seal_file(extra["name"], Path(extra["artifact"]), extra["sha256"], directory)
    (run / "sealed/builds.json").write_text(json.dumps(builds, sort_keys=True))
    (run / "sealed/artifacts.list").write_text("".join("/run/locachy-sealed/" + f + "\n" for f in order))


def _verify_regression(plan_dir, expected_sha):
    """Verify ownership, mode, snapshot hash, and build evidence for --regress-prepared."""
    directory = Path(plan_dir)

    def protected(path, kind, owners):
        info = path.lstat()
        if info.st_uid not in owners or info.st_mode & 0o022 or not kind(info.st_mode):
            raise TransactionError(f"unprotected regression input: {path}")

    owner = {os.geteuid()}
    for parent in reversed(directory.parents):
        protected(parent, stat.S_ISDIR, owner | {0})
    protected(directory, stat.S_ISDIR, owner)
    for name in ("plan.json", "pacman.conf"):
        protected(directory / name, stat.S_ISREG, owner)
    for name in ("test-source", "sync"):
        tree = directory / name
        protected(tree, stat.S_ISDIR, owner)
        for path in tree.rglob("*"):
            protected(path, lambda m: stat.S_ISDIR(m) or stat.S_ISREG(m), owner)
    directory, data = load_snapshot({"directory": str(directory), "sha256": expected_sha}, host_hash())
    if data.get("test_source", {}).get("snapshot") != str(directory / "test-source"):
        raise TransactionError("update plan has no pinned test sources in its own directory")
    prepared = directory / "prepared"
    protected(prepared, stat.S_ISDIR, owner)
    for name in prepared_names(data):
        if not PACKAGE_NAME.fullmatch(name):
            raise TransactionError(f"invalid package name: {name}")
        package = prepared / name
        protected(package, stat.S_ISDIR, owner)
        protected(package / "build.json", stat.S_ISREG, owner)
        read_build_evidence(directory, name, data, owner=owner)


def _cached_files(cache_dir, root_dir, names, *, providers=None):
    """Print cached package archive paths for names and their unfulfilled AUR deps."""
    import locachy_aur
    choices = locachy_aur.read_providers() if providers is None else dict(providers)
    outputs = package_outputs([cache_dir], newest=True)
    queue = [(name, True) for name in names]
    seen_specs, seen_pkgs, resolved_paths = set(), set(), []
    for spec, is_root in queue:
        key = (spec, is_root)
        if key in seen_specs:
            continue
        seen_specs.add(key)
        bare = locachy_aur.dependency_name(spec)
        chosen = None
        if is_root and bare in outputs:
            cand_path, cand_info = outputs[bare]
            if locachy_aur.dep_satisfied_by(spec, cand_info["name"], cand_info["version"],
                                            cand_info.get("provides", ())):
                chosen = (cand_path, cand_info)
        if chosen is None:
            matches = [(p, info) for p, info in outputs.values()
                       if locachy_aur.dep_satisfied_by(spec, info["name"], info["version"],
                                                       info.get("provides", ()))]
            if not matches:
                raise TransactionError(f"locachy-build: {spec} is not built in {cache_dir}")
            picked = choices.get(bare, "")
            if picked:
                by_name = {info["name"]: (p, info) for p, info in matches}
                if picked in by_name:
                    chosen = by_name[picked]
                else:
                    raise TransactionError(
                        f"locachy-build: recorded provider '{picked}' for {spec} is not built in {cache_dir} "
                        f"(cached: {', '.join(sorted(by_name))}); update it with "
                        f"locachy-build --set-provider {bare} PACKAGE"
                    )
            elif len(matches) == 1:
                chosen = matches[0]
            else:
                raise TransactionError(
                    f"locachy-build: multiple cached packages provide {spec}: "
                    f"{', '.join(sorted(m[1]['name'] for m in matches))}; "
                    f"record a choice with locachy-build --set-provider {bare} PACKAGE"
                )
        path, info = chosen
        pkg_name = info["name"]
        if pkg_name in seen_pkgs:
            continue
        seen_pkgs.add(pkg_name)
        resolved_paths.append(path)
        for dependency in info.get("depend", []):
            if not any(subprocess.run([*prefix, "--", dependency], stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL).returncode == 0
                       for prefix in (["chroot", root_dir, "pacman", "-T"], ["pacman", "-Sp"])):
                queue.append((dependency, False))
    for path in resolved_paths:
        print(path)


def _unmanaged_in_root(root, plan_path, keep_extra=None):
    """Print installed packages in root outside the plan's keep_roots closure."""
    plan = read_json(plan_path)
    keep_roots = plan.get("keep_roots")
    if not keep_roots:
        return 0
    roots = set(keep_roots) | set(plan.get("missing", ()))
    if keep_extra:
        extra_path = Path(keep_extra)
        if extra_path.is_file() and not extra_path.is_symlink():
            for line in extra_path.read_text(encoding="utf-8").splitlines():
                name = line.strip()
                if name:
                    roots.add(name)
    stack = _stack()
    packages, provides_map, _ = stack.load_local_db_graph(os.path.join(root, "var/lib/pacman/local"))
    keep = stack.transitive_closure(roots, packages, provides_map)
    for name in sorted(set(packages) - keep):
        print(name)
    return 0


def _local_deps(root, names):
    """Print direct dependencies (resolved via provides_map) of installed packages in root."""
    stack = _stack()
    packages, provides_map, _ = stack.load_local_db_graph(os.path.join(root, "var/lib/pacman/local"))
    deps = set()
    for name in names:
        for dep in packages.get(name, ()):
            if dep in packages:
                deps.add(dep)
            else:
                provs = provides_map.get(dep, ())
                if provs:
                    deps.add(sorted(provs)[0])
    for dep in sorted(deps):
        print(dep)
    return 0


def _check_coinstall_deps(root):
    """Verify every recorded dependency in root's local pacman DB (other than initramfs)."""
    stack = _stack()
    deps = {dep for desc in glob.glob(os.path.join(root, "var/lib/pacman/local/*/desc"))
            for line in stack.parse_desc_file(desc).get("DEPENDS", ())
            if (dep := line.strip()) and re.split(r"[<>=]", dep, maxsplit=1)[0] != "initramfs"}
    if deps:
        p = subprocess.run(["chroot", root, "pacman", "-T", *sorted(deps)], capture_output=True, text=True)
        if p.returncode != 0:
            sys.stderr.write((p.stdout or "") + (p.stderr or ""))
            return p.returncode or 1
    return 0


def _aur_elf_info(hp):
    import struct
    b = os.path.basename(hp)
    if b.endswith(".ko") or ".ko." in b or os.path.islink(hp) or not os.path.isfile(hp):
        return None
    with open(hp, "rb") as f:
        hdr = f.read(64)
        if hdr[:4] != b"\x7fELF":
            return None
        ei_class, ei_data = hdr[4:6]
        end = {1: "<", 2: ">"}.get(ei_data)
        if end is None:
            raise ValueError(f"unknown ELF byte order {ei_data}")
        e_type, e_machine = struct.unpack_from(end + "HH", hdr, 16)
        if e_type not in (2, 3):
            return None
        spec = {1: ("II", 28, 42, 32, 28), 2: ("QQ", 32, 54, 56, 44)}.get(ei_class)
        if spec is None:
            raise ValueError(f"unknown ELF class {ei_class}")
        fmt, off_pos, sz_pos, entry_size, sh_info = spec
        phoff, shoff = struct.unpack_from(end + fmt, hdr, off_pos)
        phsize, phnum = struct.unpack_from(end + "HH", hdr, sz_pos)
        if phnum == 0xffff:
            f.seek(shoff + sh_info)
            phnum, = struct.unpack(end + "I", f.read(4))
        if phnum and (not phoff or phsize != entry_size or phoff + phsize * phnum > os.fstat(f.fileno()).st_size):
            raise ValueError("invalid ELF program header table")
        for i in range(phnum):
            f.seek(phoff + i * phsize)
            if struct.unpack(end + "I", f.read(4))[0] == 3:
                return ei_class, e_machine, e_type, True
    return ei_class, e_machine, e_type, False


def _aur_elf_resolve_cmd(base_root, ei_class, e_machine, gp, host_arch=None):
    root_cmd = lambda *args: list(args) if os.path.realpath(base_root) == "/" else ["chroot", base_root, *args]
    if host_arch is None:
        host_arch = os.uname().machine
    loaders = {"x86_64": {(2, 62): "ld-linux-x86-64.so.2", (1, 3): "ld-linux.so.2"},
               "aarch64": {(2, 183): "ld-linux-aarch64.so.1"}}
    if host_arch in loaders:
        loader = loaders[host_arch].get((ei_class, e_machine))
        if loader is None:
            return None
        loader = "/usr/lib/" + loader
        if os.path.exists(os.path.join(base_root, loader.lstrip("/"))):
            return root_cmd(loader, "--list", gp)
        if ei_class == 1:
            return None
    return root_cmd("ldd", gp)


def _check_pkg_elfs(root, pkg, builds_path=None):
    """Verify ELF shared library resolution for a co-installed prepared package (local or AUR)."""
    import struct
    parse_desc_file = _stack().parse_desc_file
    root_real, host_root = os.path.realpath(root), os.environ.get("LOCACHY_ELF_CHECK_HOST_ROOT", "/")
    host_root_real, english, host_arch = os.path.realpath(host_root), dict(os.environ, LC_ALL="C"), os.uname().machine
    pkg_names = [pkg]
    if builds_path and os.path.isfile(builds_path):
        with open(builds_path, encoding="utf-8") as f:
            pkg_names.extend(e["name"] for e in json.load(f).get(pkg, {}).get("extra_artifacts", [])
                             if e.get("name") and e["name"] not in pkg_names)
    in_root = lambda base_real, path: os.path.commonpath([base_real, os.path.realpath(path)]) == base_real
    root_cmd = lambda base_root, *args: list(args) if os.path.realpath(base_root) == "/" else ["chroot", base_root, *args]

    trace_re = re.compile(r"(?:\S+\s+=>\s+)?(?:/[^:]*|\S+)\s+\(0x[0-9a-fA-F]+\)")
    resolved_re = re.compile(r"(\S+)\s+=>\s+/[^:]*\s+\(0x[0-9a-fA-F]+\)")
    missing_re = re.compile(r"(\S+)\s+=>\s+not found")
    missing_err_re = re.compile(r".*error while loading shared libraries: ([^:\s]+): cannot open shared object file: No such file or directory")
    soname_re = re.compile(r"([^\s=<>/]+\.so(?:\.[^\s=<>/]+)?)(?:=([^\s=<>/]+))?")

    def parse_loader(res):
        details, missing, resolved, only_missing = [], set(), set(), True
        for line in (res.stdout + "\n" + res.stderr).splitlines():
            line = line.strip()
            if not line or line.startswith("ldd: warning: you do not have execution permission for "):
                continue
            if trace_re.fullmatch(line):
                if m := resolved_re.fullmatch(line):
                    resolved.add(m[1])
                continue
            details.append(line)
            if m := (missing_re.fullmatch(line) or missing_err_re.fullmatch(line)):
                missing.add(m[1])
            else:
                only_missing = False
        return details, missing, only_missing and bool(missing), resolved

    def run_tool(base_root, *args, label=None):
        res = subprocess.run(root_cmd(base_root, *args), capture_output=True, text=True, env=english)
        if res.returncode or res.stderr:
            raise RuntimeError((f"{label}: " if label else "") + (res.stderr.strip() or f"{args[0]} exited {res.returncode}"))
        return res.stdout

    cached_sonames = lambda br: set(re.findall(r"^\s*(\S+)\s+\([^\n]*\)\s+=>\s+", run_tool(br, "ldconfig", "-p", label=f"cannot read linker cache for {br}"), re.M))
    avail_sonames = lambda br, p, ns, c: c | {n for n in ns if n == os.path.basename(n) and in_root(br, sib := os.path.join(os.path.dirname(p), n)) and os.path.isfile(sib)}
    matches_soname = lambda n, sns: n in sns or any(n[:m.end()] in sns for m in re.finditer(r"\.so(?=\.)", n))
    read_dynamic = lambda br, gp: (lambda out: (set(re.findall(r"Shared library: \[([^\n]+)\]", out)), (m[1] if (m := re.search(r"Library soname: \[([^\n]+)\]", out)) else None)))(run_tool(br, "readelf", "-d", gp))

    def provided_soname(entry, *, ei_class=None):
        m = soname_re.fullmatch(entry.strip().removeprefix("lib:"))
        if not m:
            return None
        base, ver = m.groups()
        if ver and ver.endswith(("-32", "-64")):
            if ei_class is not None and (1 if ver.endswith("-32") else 2) != ei_class:
                return None
            ver = ver[:-3]
        return f"{base}.{ver}" if ver else base

    def host_elf_state(gp, ei_class, e_machine, host_sonames):
        host_live = os.path.join(host_root, gp.lstrip("/"))
        if not in_root(host_root_real, host_live) or _aur_elf_info(host_live) != (ei_class, e_machine, 3, False):
            return set(), set()
        cmd = _aur_elf_resolve_cmd(host_root, ei_class, e_machine, gp, host_arch)
        if cmd is None:
            raise RuntimeError("no pre-update loader for this ELF class and machine")
        res = subprocess.run(cmd, capture_output=True, text=True, env=english)
        details, missing, only_missing, resolved = parse_loader(res)
        if not only_missing:
            if res.returncode or details:
                raise RuntimeError("; ".join(details) or f"loader exited {res.returncode}")
            return set(), resolved
        direct, _ = read_dynamic(host_root, gp)
        return missing | (direct - (avail_sonames(host_root_real, host_live, direct, host_sonames) | resolved)), resolved

    opt_provides = {}

    def optdepend_sonames(optdep_list, ei_class):
        sonames, pkgs = set(), set()
        for optdep in optdep_list:
            dep = re.split(r":\s", optdep.strip(), maxsplit=1)[0]
            if provided_soname(dep):
                if sn := provided_soname(dep, ei_class=ei_class):
                    sonames.add(sn)
            elif not dep.startswith("lib:") and (n := re.split(r"[:<>=\s]", dep, maxsplit=1)[0]):
                pkgs.add(n)
        if not pkgs:
            return sonames
        names = tuple(sorted(pkgs))
        if names not in opt_provides:
            res = subprocess.run(["chroot", root, "pacman", "-Si", "--", *names], capture_output=True, text=True, env=english)
            errors = [l for l in res.stderr.splitlines() if l.strip() and not re.fullmatch(r"error: package '[^']+' was not found", l.strip())]
            if errors or (res.returncode and not res.stderr.strip()):
                raise RuntimeError("; ".join(errors) or f"pacman -Si exited {res.returncode}")
            opt_provides[names] = " ".join(re.findall(r"^Provides[^\S\n]*:[ \t]*(.*(?:\n[ \t]+\S[^\n]*)*)", res.stdout, re.M)).split()
        return sonames | {sn for tok in opt_provides[names] if (sn := provided_soname(tok, ei_class=ei_class))}

    elfs, failures, pkg_needed, metadata_complete = [], [], set(), True
    for target_pkg in pkg_names:
        listed = subprocess.run(["chroot", root, "pacman", "-Qlq", target_pkg], capture_output=True, text=True)
        if listed.returncode != 0:
            sys.stderr.write(listed.stdout + listed.stderr)
            return listed.returncode
        for raw in listed.stdout.splitlines():
            gp = raw.strip()
            if not gp.startswith("/") or gp.endswith("/"):
                continue
            gp = "/" + os.path.normpath(gp).lstrip("/")
            hp = os.path.join(root, gp.lstrip("/"))
            if not in_root(root_real, hp):
                continue
            try:
                info = _aur_elf_info(hp)
            except (OSError, ValueError, struct.error) as exc:
                metadata_complete = False
                failures.append((target_pkg, gp, [f"cannot inspect ELF header: {exc}"]))
                continue
            if info is None:
                continue
            try:
                direct, soname = read_dynamic(root, gp)
            except (OSError, RuntimeError) as exc:
                metadata_complete = False
                print(f"{target_pkg}: {gp}: cannot read ELF dependencies: {exc}", file=sys.stderr)
                direct, soname = set(), None
            else:
                pkg_needed.update(direct)
                if not direct:
                    continue
            elfs.append((target_pkg, gp, hp, info, direct, soname))

    installed_needed = host_sonames = target_sonames = None
    installed_bases, optdeps, attempted, skipped = set(), {}, 0, 0
    for target_pkg, gp, hp, info, direct, soname in elfs:
        ei_class, e_machine, e_type, has_interp = info
        cmd = _aur_elf_resolve_cmd(root, ei_class, e_machine, gp, host_arch)
        if cmd is None:
            failures.append((target_pkg, gp, ["no dynamic loader in the target for this ELF class and machine"]))
            continue
        attempted += 1
        res = subprocess.run(cmd, capture_output=True, text=True, env=english)
        details, missing, only_missing, resolved = parse_loader(res)
        if not details and not res.returncode:
            continue
        names = {os.path.basename(gp), soname} - {None}
        if metadata_complete and only_missing and not has_interp and e_type == 3 and names.isdisjoint(pkg_needed):
            if installed_needed is None:
                installed_needed = set()
                for entry in os.scandir(os.path.join(root_real, "var/lib/pacman/local")):
                    if not entry.is_dir(follow_symlinks=False):
                        continue
                    desc = os.path.join(entry.path, "desc")
                    fields = parse_desc_file(desc)
                    if len(fields.get("NAME", ())) != 1 or not fields["NAME"][0]:
                        raise RuntimeError(f"invalid %NAME% in pacman record {desc}")
                    inst = fields["NAME"][0]
                    if inst in pkg_names:
                        optdeps[inst] = fields.get("OPTDEPENDS", ())
                    else:
                        for dep in fields.get("DEPENDS", ()):
                            base = re.split(r"[<>=]", dep.strip().removeprefix("lib:"), maxsplit=1)[0]
                            installed_bases.add(base)
                            installed_needed.add(provided_soname(dep) or base)
            if not names.isdisjoint(installed_bases) or any(matches_soname(n, installed_needed) for n in names):
                details.append("required by another installed package")
            else:
                if host_sonames is None:
                    host_sonames, target_sonames = cached_sonames(host_root), cached_sonames(root)
                avail = avail_sonames(root_real, hp, direct | missing, target_sonames) | resolved
                missing_all = missing | (direct - avail)
                prev_missing, prev_resolved, host_err = set(), set(), None
                try:
                    prev_missing, prev_resolved = host_elf_state(gp, ei_class, e_machine, host_sonames)
                except (OSError, RuntimeError, ValueError, struct.error) as exc:
                    host_err = f"cannot compare pre-update ELF: {exc}"
                    details.append(host_err)
                regressed = (host_sonames | prev_resolved) & missing_all
                if regressed:
                    details.append(f"pre-update host provided: {', '.join(sorted(regressed))}")
                elif host_err is None and missing.isdisjoint(avail):
                    proof = ("already-absent backend" if missing_all <= prev_missing else
                             "uninstalled optdepend backend" if missing_all <= optdepend_sonames(optdeps.get(target_pkg, ()), ei_class)
                             else None)
                    if proof is not None:
                        skipped += 1
                        print(f"aur-coinstall-elf-check: {pkg}: skipped optional module {gp} ({proof}: {', '.join(sorted(missing))})")
                        continue
                    details.append("not already absent on pre-update host and not provided by optdepends")
        failures.append((target_pkg, gp, details or [f"dynamic loader exited {res.returncode}"]))
    print(f"aur-coinstall-elf-check: {pkg}: checked {attempted - skipped} dynamic ELF file(s) across {', '.join(pkg_names)}")
    if failures:
        for target_pkg, path, lines in failures:
            for line in lines:
                sys.stderr.write(f"{target_pkg}: {path}: {line}\n")
        return 1
    return 0


_check_aur_elfs = _check_pkg_elfs


def _cli(argv=None):
    parser = argparse.ArgumentParser(prog="locachy_transaction.py")
    sub = parser.add_subparsers(dest="cmd", required=True)
    lsys.add_subcommands(sub, {
        "validate-builds": dict(args=(("plan",), ("run",), ("base_manifest",)),
                                func=lambda a: validate_builds(a.plan, a.run, a.base_manifest)),
        "seal-build": dict(args=(("run",), ("plan",), ("name",), ("kind", {"choices": ("local", "aur")})),
                           func=lambda a: seal_build(a.run, a.plan, a.name, a.kind)),
        "cache-build": dict(args=(("run",), ("cache",), ("record",), ("names", {"nargs": "*"})),
                            func=lambda a: cache_build(a.run, a.cache, a.record, a.names)),
        "build-batch": dict(args=(("build_tool",), ("plan",), ("digest",), ("workspace",)),
                            func=lambda a: build_batch(a.build_tool, a.plan, a.digest, a.workspace)),
        "build-inputs": dict(args=(("plan",), ("fields", {"nargs": "+"})),
                             func=lambda a: [((_ for _ in ()).throw(ValueError(f"missing build input: {k}")) if (v := inputs[k]) is None else ([print(x) for x in ([v] if isinstance(v, str) else v)], print())) for inputs in (build_inputs(a.plan),) for k in a.fields] and 0),
        "recipe-dir": dict(args=(("plan",), ("name",)),
                           func=lambda a: print(build_inputs(a.plan, name=a.name)["recipe_dir"])),
        "sealed-deps": dict(args=(("plan",), ("current",), ("base_manifest",)),
                            func=lambda a: _sealed_deps(a.plan, a.current, a.base_manifest)),
        "verify-aur-patch": dict(args=(("plan",), ("name",), ("patch",)),
                                 func=lambda a: _verify_aur_patch(a.plan, a.name, a.patch)),
        "seal-staging": dict(args=(("run",), ("kind", {"choices": ("local", "aur")}), ("name",)),
                             func=lambda a: _seal_staging(a.run, a.kind, a.name)),
        "stage-validation": dict(args=(("plan",), ("run",), ("manifest",)),
                                 func=lambda a: _stage_validation(a.plan, a.run, a.manifest)),
        "verify-regression": dict(args=(("plan",), ("sha256",)),
                                  func=lambda a: _verify_regression(a.plan, a.sha256)),
        "cached-files": dict(args=(("cache",), ("root",), ("names", {"nargs": "+"})),
                             func=lambda a: _cached_files(a.cache, a.root, a.names)),
        "newest-built": dict(args=(("name",), ("dirs", {"nargs": "+"})),
                             func=lambda a: (tuple(print(p) for p, _ in package_outputs(a.dirs, newest=True, strict=False, names=[a.name]).values()), 0)[1]),
        "write-untrusted": dict(args=(("dest",), ("src",), ("quiet", {"nargs": "?", "default": ""})),
                                func=lambda a: write_untrusted_keys(a.dest, Path(a.src).read_text().splitlines(), quiet=bool(a.quiet))),
        "unmanaged-in-root": dict(args=(("root",), ("plan",), ("--keep-extra", {"default": None})),
                                  func=lambda a: _unmanaged_in_root(a.root, a.plan, a.keep_extra)),
        "local-deps": dict(args=(("root",), ("names", {"nargs": "*"})),
                           func=lambda a: _local_deps(a.root, a.names)),
        "check-coinstall-deps": dict(args=(("root",),), func=lambda a: _check_coinstall_deps(a.root)),
        "check-aur-elfs": dict(args=(("root",), ("pkg",), ("builds_json", {"nargs": "?", "default": None})),
                               func=lambda a: _check_pkg_elfs(a.root, a.pkg, a.builds_json)),
        "check-pkg-elfs": dict(args=(("root",), ("pkg",), ("builds_json", {"nargs": "?", "default": None})),
                               func=lambda a: _check_pkg_elfs(a.root, a.pkg, a.builds_json)),
    })
    args = parser.parse_args(argv)
    try:
        return args.func(args)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError, RuntimeError) as e:
        sys.exit(f"locachy-build: {e}")


if __name__ == "__main__":
    raise SystemExit(_cli())
