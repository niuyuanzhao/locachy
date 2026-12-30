"""Prepared repository/local-package transactions for LOCachy.

Check snapshots sync DBs and flattened pacman.conf; Apply builds and validates all
pinned local/AUR outputs in disposable roots before running one host pacman -Su
under the real database lock and publishing the verified sync databases.
"""
import argparse
import contextlib
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from functools import partial
from threading import RLock
import errno
import fcntl
import gettext
import glob
import hashlib
import os
from pathlib import Path
import pwd
import re
import signal
import shutil
import stat
import struct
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
import locachy_stack  # noqa: E402
import locachy_sys as lsys  # noqa: E402
import locachy_upstream  # noqa: E402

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
        want, names = os.lstat(path), os.listdir("/proc/self/fd")
    except OSError:
        return ()
    found = []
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


file_hash = locachy_config.sha256_file
host_hash = lsys.host_hash
sync_directory = lsys.sync_directory
record_published = locachy_stack.record


KEYS_REFUSED = 3
BOARD_KEY_ALLOWS = "the kernel of this board; its owner can replace the kernel, and so controls this computer"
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
    if result.returncode != KEYS_REFUSED:
        return []
    keys = []
    clean = lambda value: "".join(c for c in value if c.isprintable() and not c.isspace())
    for line in (result.stdout or "").splitlines():
        fields = line.split("\t")
        if len(fields) != 5:
            continue
        needed, recipe, key, upstream, signed = fields
        packages = [n for n in needed.split(",") if package_pattern.fullmatch(n)]
        if packages and package_pattern.fullmatch(recipe) and FINGERPRINT.fullmatch(key):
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
        local_repo, is_local = "", False
        # A tracked recipe can declare its upstream before PKGBUILD is staged.
        if pkgbuilds_dir and PACKAGE_NAME.fullmatch(recipe):
            recipe_dir = pkgbuilds_dir / recipe
            meta_file, pkgbuild = recipe_dir / "upstream.json", recipe_dir / "PKGBUILD"
            tracked = meta_file.is_file() and not meta_file.is_symlink()
            is_local = tracked or (pkgbuild.is_file() and not pkgbuild.is_symlink())
            if tracked:
                raw_repo = locachy_upstream.recipe_declaration(recipe_dir).get("repository", "")
                if isinstance(raw_repo, str) and raw_repo.startswith("https://"):
                    local_repo = raw_repo.removesuffix(".git")
        print(f"Source key to trust: {recipe} {key}")
        print(f"  package:      {', '.join(packages)}\n  fingerprint:  {key}")
        if is_local:
            declared = (f"validpgpkeys of the upstream recipe {recipe}: {local_repo}"
                        if local_repo
                        else f"validpgpkeys of the local recipe pkgbuilds/{recipe}")
        else:
            declared = (f"validpgpkeys of the AUR recipe {recipe}: "
                        f"https://aur.archlinux.org/cgit/aur.git/tree/.SRCINFO?h={quoted}")
        recipe_ref = local_repo if is_local else f"https://aur.archlinux.org/packages/{quoted}"
        check_refs = [x for x in (f"{upstream} (its upstream project)" if upstream else "", recipe_ref) if x]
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
    path = Path(path).absolute()
    path.parent.mkdir(parents=True, exist_ok=True)
    locachy_config.transaction(path, lambda _old: ("\n".join(ordered) + "\n").encode("utf-8"),
                               mode=0o644, preserve_mode=False)
    if not quiet:
        for line in ordered:
            print("Source key to trust: " + line, flush=True)
        print(format_trust_command("locachy-build", (line.split()[1] for line in ordered)), flush=True)


def clear_untrusted_keys(path, fingerprint=None):
    """Clear the previous notice, or remove one approved key under its lock."""
    path = Path(path).absolute()
    if fingerprint is None:
        locachy_config.remove(path)
        return
    if not FINGERPRINT.fullmatch(fingerprint):
        raise ValueError("expected a full source key fingerprint")
    suffix = b" " + fingerprint.upper().encode("ascii")

    def filter_notice(old):
        if old is None:
            return locachy_config.UNCHANGED
        new = b"".join(line for line in old.splitlines(keepends=True) if not line.rstrip(b"\n").endswith(suffix))
        return locachy_config.UNCHANGED if old == new else new

    locachy_config.transaction(path, filter_notice)


def refuse_board_key(key, tool, *, notice=None):
    """The stop for the key of the board's kernel (locachy_board.KeyNeeded, not an OpenPGP key), as
    print_source_key_report shows the others. notice: also the list clients read. Returns KEYS_REFUSED."""
    name, fingerprint = lsys.BOARD_KERNEL, key.fingerprint.upper()
    if notice:
        write_untrusted_keys(notice, [f"{name} {fingerprint}"], quiet=True)
    print(f"{name} comes from another distribution, and its signing key is not trusted yet; none is trusted by itself. "
          "Check the fingerprint with its owner first, then:")
    print(f"Source key to trust: {name} {fingerprint}\n  owner:        {key.owner}\n  fingerprint:  {fingerprint}\n"
          f"  it allows:    {BOARD_KEY_ALLOWS}\n  then, root:   {tool} --trust-key {fingerprint}")
    print(format_trust_command(tool, [fingerprint]), flush=True)
    return KEYS_REFUSED


def board_key(fingerprint, accept=False):
    """For locachy-build --trust-key: say whose key it is, or accept it. 2: it is not the board kernel's."""
    import locachy_board
    key = locachy_board.offered_key()
    if key.fingerprint.upper() != fingerprint.upper():
        return 2
    if accept:
        locachy_board.accept_key(fingerprint)
    else:
        print(f"{fingerprint}: the key of {key.owner} ({key.path})\n  it allows: {BOARD_KEY_ALLOWS}", flush=True)
    return 0


tree_hash = partial(locachy_upstream.tree_digest, format="transaction", error=TransactionError)


# Also used by the update-pacman runner and the pinned test source.
write_json = partial(locachy_config.write_json_record, locked=False, indent=None, parent_mode=0o700)
read_transaction_record = partial(locachy_config.read_json_record, expect_dict=True,
                                  policy=locachy_config.RecordPolicy(MAX_RECORD_BYTES))


def read_json(path, *, dirfd=None, owner=None):
    """Compatibility wrapper for earlier transaction-record readers."""
    policy = locachy_config.RecordPolicy(MAX_RECORD_BYTES, owner, 0o022 if owner is not None else 0)
    return read_transaction_record(path, dir_fd=dirfd, policy=policy)


def read_plan(path):
    """A transaction's plan.json; its AUR rebuilds, if any, are a mapping by name."""
    plan = read_transaction_record(path)
    if not isinstance(plan.get("aur", {}), dict):
        raise TransactionError("invalid AUR update metadata")
    return plan


def package_outputs(directories, *, newest=False, strict=True, names=()):
    """Map package names to archive and metadata; reject duplicate exact outputs."""
    wanted, found = set(names), {}
    for directory in directories:
        for path in sorted(Path(directory).glob("*.pkg.tar.zst")):
            if path.is_symlink() or not path.is_file():
                continue
            try:
                fields = locachy_upstream.read_srcinfo(subprocess.check_output(["bsdtar", "-xOf", path, ".PKGINFO"], text=True))
                if not fields.get("pkgname") or not fields["pkgname"][0] or not fields.get("pkgver") or not fields["pkgver"][0]:
                    raise TransactionError("package identity is missing")
                info = dict(fields, name=fields["pkgname"][0], version=fields["pkgver"][0])
            except (subprocess.CalledProcessError, OSError, RuntimeError) as e:
                if strict:
                    raise TransactionError(f"cannot read .PKGINFO from {path}: {e}") from e
                continue
            name = info["name"]
            if (wanted and name not in wanted) or (not wanted and name.endswith("-debug")):
                continue
            if name in found:
                if not newest:
                    raise TransactionError(f"build produced duplicate {name} outputs")
                if locachy_stack.vercmp(info["version"], found[name][1]["version"]) <= 0:
                    continue
            found[name] = path, info
    return found


_copy_regular_file = partial(locachy_stack.place_file, mode=0o600, preserve_times=False)
_TARGET_MANIFESTS = {"target-packages.txt": "target_packages_sha256",
                     "target-base-packages.txt": "target_base_sha256",
                     "pruned-unmanaged.txt": "pruned_unmanaged_sha256"}


def _promote_aur(run_dir, cache_dir, names):
    """Copy only built outputs in the closure of requested AUR names to cache_dir."""
    run, cache = Path(run_dir), Path(cache_dir)
    built = package_outputs([run / "out"], newest=True, strict=False)
    for package in sorted(_built_closure(built, names)):
        archive = built[package][0]
        if archive.is_symlink() or not archive.is_file():
            continue
        dst = cache / archive.name
        locachy_stack.place_file(archive, dst)
        if os.geteuid() == 0:
            os.chown(dst, 0, 0)


def validate_builds(plan, run, base_manifest):
    """Publish joint test evidence for the exact co-installed artifacts."""
    plan, run, base_manifest = map(Path, (plan, run, base_manifest))
    data = read_plan(plan / 'plan.json')
    source = Path(data['test_source']['snapshot'])
    tx = lsys.load_helper('locachy_transaction', extra_dirs=(source / 'link',))
    if tx.test_source_hash(source) != data['test_source']['sha256']:
        raise RuntimeError(_("trusted test sources changed"))
    builds = read_transaction_record(run / 'sealed/builds.json')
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
        gate = read_transaction_record(run / 'gate' / name / 'gate.json')
        expected = (tx.AUR_SMOKE_GATE if name in data.get('aur', {})
                    else data['recipes'][name].get('candidate', {}).get('gate'))
        if not expected or gate.get('name') != name or gate.get('id') != expected or gate.get('passed') is not True:
            raise RuntimeError(_("{name}: package contract did not pass: expected id={expected!r}, "
                                 "got name={actual_name!r}, id={actual_id!r}, passed={passed!r}; trusted source {sha256}")
                               .format(name=name, expected=expected, actual_name=gate.get("name"), actual_id=gate.get("id"),
                                       passed=gate.get("passed"), sha256=data["test_source"]["sha256"]))
        for filename in _TARGET_MANIFESTS:
            source = base_manifest if filename == 'target-base-packages.txt' else run / 'out' / filename
            if filename == 'pruned-unmanaged.txt':
                if source.is_symlink():
                    raise TransactionError(f"{name}: refusing symlinked pruned-unmanaged manifest")
                if not source.is_file():
                    (directory / filename).unlink(missing_ok=True)
                    continue
            _copy_regular_file(source, directory / filename)
        lsys.remove_path(directory / 'gate')
        shutil.copytree(run / 'gate' / name, directory / 'gate', symlinks=False)
        gate.update(artifact_sha256=item['sha256'], artifacts=artifacts,
                    test_hash=data['test_source']['sha256'], source_sha256=data['test_source']['sha256'])
        item.update(tests=gate, **{field: tx.file_hash(path) for filename, field in _TARGET_MANIFESTS.items()
                                 if (path := directory / filename).is_file() or filename != 'pruned-unmanaged.txt'})
        tx.write_json(directory / 'result.json', item)


def seal_build(run, plan_dir, name, kind):
    """Save build evidence only; the combined contract issues result.json."""
    run, plan_dir = Path(run), Path(plan_dir)
    plan = read_plan(plan_dir / "plan.json")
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
    if not (run / "sealed" / base).is_file():
        raise TransactionError(f"prepared build lacks {base}")
    shutil.copyfile(run / "sealed" / base, out / base)
    shutil.copyfile(run / "sealed/BUILDINFO", out / "BUILDINFO")
    item = dict(artifacts.pop(name), source_host_sha256=plan["host_sha256"], target_base_sha256=file_hash(out / base))
    if kind == "aur":
        aur = plan.get("aur", {}).get(name)
        if not isinstance(aur, dict):
            raise TransactionError(f"{name}: not a pinned AUR package in plan.json")
        item.update(kind="aur", aur=aur, patch_sha256=aur.get("patch_sha256"), extra_artifacts=list(artifacts.values()))
    else:
        recipe = plan["recipes"][name]
        shutil.copyfile(run / "local-record.json", out / "build-record.json")
        item.update(recipe=recipe, recipe_sha256=recipe["recipe_sha256"], record=read_transaction_record(out / "build-record.json"))
    write_json(out / "build.json", item)


def cache_build(run, cache, record, names):
    run, cache = Path(run), Path(cache)
    outputs = package_outputs([run / "out"], names=names)
    if missing := set(names) - outputs.keys():
        raise TransactionError("local recipe did not produce " + " ".join(sorted(missing)))
    paths = [cache / outputs[name][0].name for name in names]
    data = read_transaction_record(run / "local-record.json")
    for archive in sorted((run / "out").glob("*.pkg.tar.zst")):
        if archive.is_file() and not archive.is_symlink():
            locachy_stack.place_file(archive, cache / archive.name)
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
            if not sep or key.strip() != "Include":
                output.append(line.removesuffix("\n") + "\n")
                continue
            pattern = value.split("#", 1)[0].strip()
            if not os.path.isabs(pattern):
                pattern = str(path.parent / pattern)
            if not (matches := sorted(glob.glob(pattern))):
                raise TransactionError(f"pacman Include matches no files: {pattern}")
            output.extend(flatten_config(include, stack + (path,)) for include in matches)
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


def prepared_names(data):
    """All packages built before the host transaction: local recipes plus AUR rebuilds."""
    return sorted(data.get("recipes", {}).keys() | data.get("aur", {}).keys())


def build_inputs(plan_path, print_fields=None, *, name=None):
    """Project the pinned plan for the builder without evaluating any recipe."""
    plan = read_plan(plan_path)
    recipes, aur = plan.get("recipes", {}), plan.get("aur", {})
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
    out = {"names": names, "providers": providers, "assume": constraints, "missing": missing,
           "keep_roots": list(plan.get("keep_roots", ())),
           "recipes": sorted(recipes), "aur": sorted(aur), "test_source": plan.get("test_source", {}).get("snapshot")}
    if print_fields is not None:
        for field in print_fields:
            value = out[field]
            if value is None:
                raise ValueError(f"missing build input: {field}")
            for item in ([value] if isinstance(value, str) else value):
                print(item)
            print()
        return 0
    return out


def _stage_local_recipe(run, recipes, records, name, plan):
    """Freeze the effective recipe and record only the staged build inputs."""
    run, baseline = Path(run), Path(recipes) / name
    tree_hash(baseline)  # refuses links and special files; the staged copy's own hash does below
    kind, outputs = locachy_upstream.recipe_build_metadata(baseline, name)
    recipe = baseline
    if plan:
        recipe = Path(build_inputs(plan, name=name)["recipe_dir"])
        if recipe.is_symlink() or not recipe.is_dir():
            raise TransactionError("pinned recipe disappeared")
    elif (baseline / "upstream.json").is_file():
        recipe = Path(locachy_upstream.effective_recipe(name, baseline, records))
    if not (recipe / "PKGBUILD").is_file():
        raise TransactionError("effective recipe has no PKGBUILD; prepare the tracked upstream candidate first")
    staged = str(run / "recipe")
    subprocess.run(["cp", "-a", "--", recipe, staged], check=True)
    local = locachy_upstream.recipe_inventory(recipes).keys() | locachy_upstream.recipe_record_names(records)
    write_json(run / "local-record.json", dict(name=name, recipe=tree_hash(staged),
               host=locachy_upstream.build_fingerprint(staged, local), date=time.strftime("%Y-%m-%d %H:%M:%S")))
    print(kind, *outputs, sep="\n")


def snapshot(state_dir, sync_dir, pacman_config, host_sha256, recipes, candidate_locks=None, test_source=None,
             missing=None, aur=None, keep_roots=None):
    """recipes maps local names to {baseline_dir, recipe_dir, candidate}.
    aur maps host AUR package names to {version, target_version, reason, provides, patch_path?}.
    No recipe is evaluated here; every input hash is rechecked before preparation.
    missing: declared repository packages the host lacks, and those that replace
    a withdrawn local build, installed in the same transaction (and so in its
    build and contract roots).
    keep_roots: declared closure roots used to prune unmanaged packages in disposable roots."""
    parent = Path(state_dir) / "transactions"
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    directory = Path(tempfile.mkdtemp(prefix="plan-", dir=parent))
    try:
        # tree_hash rejects symlinks and non-files before copy.
        tree_hash(sync_dir)
        shutil.copytree(sync_dir, directory / "sync")
        (directory / "pacman.conf").write_text(flatten_config(pacman_config), encoding="utf-8")
        missing, keep_roots = sorted(set(missing or ())), sorted(set(keep_roots or ()))
        for kind, names in (("declared", missing), ("keep root", keep_roots)):
            if any(not PACKAGE_NAME.fullmatch(name) for name in names):
                raise TransactionError(f"invalid {kind} package name")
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
                patch = Path(patch_path)
                if patch.is_symlink() or not patch.is_file():
                    raise TransactionError(f"{name}: invalid AUR patch file: {patch_path}")
                patch = patch.resolve()
                pinned["patch_path"] = str(patch)
                pinned["patch_sha256"] = file_hash(patch)
            aur_pins[name] = pinned
        data = {"version": 1, "created": time.strftime("%Y-%m-%d %H:%M:%S"),
                "host_sha256": host_sha256, "sync_sha256": tree_hash(directory / "sync"),
                "config_sha256": file_hash(directory / "pacman.conf"), "recipes": pins,
                "aur": aur_pins, "candidate_locks": candidate_locks or {}, "missing": missing}
        if keep_roots:
            data["keep_roots"] = keep_roots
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
    data = read_plan(directory / "plan.json")
    if data.get("version") != 1:
        raise TransactionError("unsupported update transaction version")
    for leaf, digest, key, label in (
        ("sync", tree_hash, "sync_sha256", "repository snapshot"),
        ("pacman.conf", file_hash, "config_sha256", "repository configuration"),
    ):
        if digest(directory / leaf) != data.get(key):
            raise TransactionError(f"{label} changed; check again")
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
    for name, entry in data.get("aur", {}).items():
        if not PACKAGE_NAME.fullmatch(name):
            raise TransactionError(f"invalid AUR package name: {name}")
        if name in data.get("recipes", {}):
            raise TransactionError(f"package cannot be both local and AUR: {name}")
        if patch_path := entry.get("patch_path"):
            _verify_aur_patch(name, entry, patch_path, changed="AUR patch input changed")
    return directory, data


def _invoke(run, command, **kwargs):
    """A small injectable subprocess boundary; every nonzero result fails."""
    p = run(command, **kwargs)
    if not (p if isinstance(p, bool) else p.returncode == 0):
        detail = getattr(p, "stderr", None) or getattr(p, "stdout", None) or ""
        raise TransactionError("command failed: " + " ".join(map(str, command)) +
                               ("\n" + detail[-4000:].strip() if detail else ""),
                               returncode=getattr(p, "returncode", None))
    return p


def package_versions(text):
    rows = [line.split() for line in text.splitlines()]
    if not rows:
        raise TransactionError("empty target dependency manifest")
    packages = {r[0]: r[1] for r in rows if len(r) == 2}
    if len(packages) != len(rows):
        raise TransactionError("invalid or duplicate package in dependency manifest")
    return packages


def read_build_evidence(directory, name, plan, *, filename="build.json", rebound=False, owner=None):
    """Read sealed build evidence for this host and recipe, checking every archive."""
    if not PACKAGE_NAME.fullmatch(name):
        raise TransactionError(f"invalid prepared package name: {name}")
    prepared = Path(directory) / "prepared" / name
    # Build evidence and archives are siblings in the sealed package directory.
    with lsys.owned_fd(os.open(prepared, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)) as dirfd:
        result = read_transaction_record(filename, dir_fd=dirfd, policy=locachy_config.RecordPolicy(
            MAX_RECORD_BYTES, owner, 0o022 if owner is not None else 0))
        if result.get("name") != name or result.get("source_host_sha256") != plan["host_sha256"]:
            raise TransactionError(f"{name}: prepared result is for a different host")
        aur = plan.get("aur", {})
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


def prepared_result(directory, name, data):
    result = read_build_evidence(directory, name, data, filename="result.json")
    tests = result.get("tests")
    if not isinstance(tests, dict) or tests.get("passed") is not True:
        raise TransactionError(f"{name}: candidate tests did not pass")
    prepared = Path(directory) / "prepared" / name
    for filename, field in _TARGET_MANIFESTS.items():
        path, expected = prepared / filename, result.get(field)
        optional = filename == "pruned-unmanaged.txt"
        label = "pruned-unmanaged" if optional else "target dependency"
        if optional and expected is None:
            if path.exists() or path.is_symlink():
                raise TransactionError(f"{name}: unexpected pruned-unmanaged manifest")
            continue
        if not path.is_file() or path.is_symlink() or file_hash(path) != expected:
            raise TransactionError(f"{name}: candidate {label} manifest changed")
        text = path.read_text()
        if not optional or text.strip():
            package_versions(text)
    # An AUR rebuild must pass the co-install smoke gate; a local package its
    # pinned candidate's gate, when it has a candidate.
    aur = name in (data.get("aur") or {})
    candidate = None if aur else data["recipes"][name].get("candidate")
    if aur and not result.get("version"):
        raise TransactionError(f"{name}: AUR build version is missing")
    if candidate and candidate.get("provider") != "git" and result.get("version") != candidate.get("package_version"):
        raise TransactionError(f"{name}: built version differs from the pinned candidate")
    source = data.get("test_source")
    if source and tests.get("source_sha256") != source["sha256"]:
        raise TransactionError(f"{name}: {'AUR' if aur else 'candidate'} tests used different trusted sources")
    gate = AUR_SMOKE_GATE if aur else (candidate or {}).get("gate")
    if (aur or candidate) and (not locachy_upstream.artifact_passed_gate(result["sha256"], tests, gate) or
                               (source and tests.get("test_hash") != source["sha256"])):
        raise TransactionError(f"{name}: test proof does not match its required {'AUR' if aur else 'artifact'} gate")
    if not aur and (not isinstance(result.get("record"), dict) or not result.get("version")):
        raise TransactionError(f"{name}: candidate build metadata is incomplete")
    return result


def reusable_results(directory, data, *, strict=False):
    """Validate all prepared results together; return None on mismatch unless strict=True."""
    try:
        results = {name: prepared_result(directory, name, data) for name in prepared_names(data)}
        if not results:
            raise TransactionError("prepared update has no packages")
        verify_combined_results(results)
        return results
    except (OSError, ValueError, KeyError, TypeError, TransactionError):
        if strict:
            raise
        return None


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
        # Only visible cgroup v2 ancestors can constrain this estimate; arch-chroot
        # (an installation, a repair) mounts no cgroup tree, so none is visible.
        visible = (mount / 'cgroup.controllers').is_file()
        if visible and ('..' in relative.parts or not current.is_dir()):
            return 1, 0, 0
        while visible:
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
                if not future.done():
                    continue
                finished, token = active.pop(future)
                try:
                    if code := future.result():
                        codes[finished] = code
                finally:
                    # Observe the outcome before another worker can reuse the slot.
                    os.write(fd, token)
            timeout = None
            if (name is not None and len(active) < workers and not cancelled() and
                    all(code == SERIAL_DEPS for code in codes.values()) and
                    (not active or has_headroom())):
                try:
                    token = os.read(fd, 1)
                except BlockingIOError:
                    if not active:
                        raise TransactionError('build jobserver has no tokens with no active workers') from None
                    # A child can return an extra token without exiting.
                    timeout = 0.1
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
                    continue
            if not active:
                break
            wait(active, timeout=timeout, return_when=FIRST_COMPLETED)
    # Every worker has ended, so every token should be back. A build tool that
    # exited holding one, or returned one it never took, changes the count; as
    # GNU make does for its own jobserver, that is reported, not a failed batch:
    # each package's own status decides, and the pool is seeded afresh.
    if not cancelled():
        remaining = b''
        with contextlib.suppress(BlockingIOError):
            remaining = os.read(fd, slots + os.sysconf('SC_PAGESIZE'))
        if remaining != b'+' * slots:
            print(f'locachy-build: warning: the build jobserver ended with {len(remaining)} of {slots} job '
                  f'slot(s){" (unexpected tokens)" if remaining.strip(b"+") else ""}: a build tool kept or '
                  'returned a slot; the packages are judged by their own results', file=sys.stderr, flush=True)
        os.write(fd, b'+' * slots)
    return codes


def order_aur_names(aur_names, local_db="/var/lib/pacman/local"):
    """Build dependencies first, then prioritize the build helper among ready packages.

    Ties and unresolved cycles fall back to alphabetical order.
    """
    names = sorted(set(aur_names))
    if len(names) <= 1:
        return names
    providers, helpers = {n: {n} for n in names}, set()
    records = locachy_stack.local_db_records(str(local_db))
    for name in names:
        if not (rec := records.get(name)):
            continue
        for prov in rec["provides"]:
            providers.setdefault(prov, set()).add(name)
        path = os.path.join(rec["path"], "files")
        if os.path.isfile(path) and not os.path.islink(path):
            with contextlib.suppress(OSError):
                if "usr/bin/pikaur" in locachy_stack.parse_desc_file(path).get("FILES", ()):
                    helpers.add(name)
    from locachy_aur import dependency_order
    return dependency_order({name: {p for dep in records.get(name, {}).get("depends", ())
                                    for p in providers.get(dep, ()) if p != name} for name in names},
                            first=helpers, alphabetical_cycles=True)


def build_batch(build_tool, directory, digest, workspace):
    """Entry point from the builder-lock holder; no operation installs on host."""
    reference = {'directory': directory, 'sha256': digest}
    directory, data = load_snapshot(reference, host_hash())
    workspace = Path(workspace).absolute()
    recipes_map = data.get('recipes', {})
    weights = {}
    for name, entry in recipes_map.items():
        raw = locachy_upstream.recipe_declaration(entry['baseline_dir']).get('build_weight', 0)
        weights[name] = float(raw) if isinstance(raw, (int, float)) and not isinstance(raw, bool) else 0
    local_names = sorted(recipes_map, key=lambda name: (-weights[name], name))
    aur_names = order_aur_names(data.get('aur', {}))
    names = local_names + aur_names
    if not names:
        raise TransactionError('prepared update has no packages')
    override = os.environ.get('LOCACHY_BUILD_WORKERS', str(len(names)))
    if not re.fullmatch('0*[1-9][0-9]*', override):
        raise TransactionError('LOCACHY_BUILD_WORKERS must be a positive integer')
    active_limit = min(len(names), int(override))
    gib = 1024 ** 3
    cpus, available, free = build_resources(workspace)
    # Each package build root also takes up to 2 GiB of disk.
    slots = max(1, min(cpus, available // gib, free // (2 * gib)))
    logs = directory / 'build-logs'
    logs.mkdir(mode=0o700, exist_ok=True)
    print(f'===> prepare: up to {min(slots, active_limit)} package build worker(s), '
          f'{slots} shared job slot(s), separate target roots', flush=True)

    processes, process_lock, cancelled = set(), RLock(), False
    base = workspace / 'base'

    def stop(_signum, _frame):
        nonlocal cancelled
        cancelled = True
        with process_lock:
            for child in processes:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(child.pid, signal.SIGTERM)

    def run_stage(stage, package=None, *, jobserver=None):
        name = f'pkg-{package}' if package is not None else stage
        run = workspace / name
        work = dict(os.environ, LOCACHY_BUILD_STAGE='batch-worker', LOCACHY_BUILD_RUN=str(run),
                    LOCACHY_BUILD_PRIVATE_HOME='1' if stage == 'local' else '',
                    LOCACHY_BUILD_REPO_ONLY='1' if jobserver is not None else '0')
        for key in ('LOCACHY_BUILD_JOBSERVER', 'LOCACHY_BUILD_JOBS', 'LOCACHY_BUILD_BASE'):
            work.pop(key, None)
        if run != base:
            work['LOCACHY_BUILD_BASE'] = str(base)
        if package is not None:
            work['LOCACHY_BUILD_JOBS'] = str(slots)
            params = ['--prepare', str(directory), f'--{stage}', package]
        else:
            params = [{'base': '--prepare-base', 'contracts': '--validate-prepared'}[stage], str(directory)]
        if jobserver is not None:
            work['LOCACHY_BUILD_JOBSERVER'] = str(jobserver)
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
        print(f'===> prepare: {name} {"done" if code == 0 else "stopped"} ({time.monotonic() - started:.1f} s, exit {code})', flush=True)
        if code:
            with log.open('rb') as stream:
                stream.seek(max(0, log.stat().st_size - 6000))
                print(stream.read().decode(errors='replace').rstrip(), flush=True)
        return code

    with contextlib.ExitStack() as cleanup:
        for sig in (signal.SIGINT, signal.SIGTERM):
            cleanup.callback(signal.signal, sig, signal.signal(sig, stop))
        try:
            # The base alone writes the host's package cache; pooled workers read it.
            if run_stage('base') or cancelled:
                return 130 if cancelled else 1
            failed = {}
            if local_names:
                with build_jobserver(workspace, slots) as (jobserver, jobserver_fd):
                    failed = run_build_workers(
                        local_names, slots, min(active_limit, len(local_names)), jobserver_fd,
                        lambda name: run_stage('local', name, jobserver=jobserver), lambda: cancelled,
                        lambda: (lambda r: r[1] >= 2 * gib and r[2] >= 4 * gib)(build_resources(workspace)))
            if cancelled:
                return 130
            if all(code == SERIAL_DEPS for code in failed.values()):
                deferred = [name for name in local_names if name in failed]
                failed = {}
                # Retry only pre-compilation deferrals, then build AUR serially.
                for kind, serial in (('local', deferred), ('aur', aur_names)):
                    if kind == 'aur':
                        for name in serial:
                            (directory / 'prepared' / name / 'build.json').unlink(missing_ok=True)
                    for name in serial:
                        message = (f'{name} uses the serial build path ({slots} job slot(s))' if kind == 'local' else
                                   f'AUR {name} (serial, {slots} job slot(s), persistent builder home)')
                        print(f'===> prepare: {message}', flush=True)
                        code = run_stage(kind, name)
                        if cancelled:
                            return 130
                        if code:
                            failed[name] = code
                            break
                    if failed:
                        break
            notice = workspace.parent / 'untrusted-keys'
            if not failed:
                clear_untrusted_keys(notice)
                load_snapshot(reference, host_hash())
                if run_stage('contracts') or cancelled:
                    return 130 if cancelled else 1
                directory, data = load_snapshot(reference, host_hash())
                reusable_results(directory, data, strict=True)
                return 0
            # Trust requests take priority over provider choices and generic failures.
            keys = set()
            for name, code in failed.items():
                if code != KEYS_REFUSED:
                    continue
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
            if keys:
                write_untrusted_keys(notice, keys)
                return KEYS_REFUSED
            return PROVIDERS_NEEDED if PROVIDERS_NEEDED in failed.values() else 1
        finally:
            if os.path.ismount(base / 'root'):
                subprocess.run(['umount', '--', str(base / 'root')], check=True)
            if base.exists():
                shutil.rmtree(base)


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
        (directory / "prepared" / name / "result.json").unlink(missing_ok=True)
    _invoke(run, [build_tool, "--prepare-batch", str(directory), reference["sha256"]])
    directory, data = load_snapshot(reference, host_hash())
    return directory, data, reusable_results(directory, data, strict=True)


def verify_combined_results(results):
    """All contracts must describe one target root and exact artifact set."""
    manifests = {(r["target_base_sha256"], r["target_packages_sha256"]) for r in results.values()}
    if len(manifests) > 1:
        raise TransactionError("local candidates were tested against different target package sets")
    artifacts = {name: result["sha256"] for name, result in results.items()}
    for name, result in results.items():
        proof = result["tests"].get("artifacts")
        if proof != artifacts and (len(results) > 1 or proof is not None):
            reason = "contract did not test the complete candidate artifact set" if len(results) > 1 else "co-installed artifact hashes changed"
            raise TransactionError(f"{name}: {reason}")


MODULES = "/usr/lib/modules"


def overwrite_kept_modules():
    """pacman's options to install a kernel again whose module tree locachy-modules-preserve kept (its mark is in
    it): no package owns those files, so pacman would stop on them. Only the marked trees are given."""
    return [arg for mark in sorted(Path(MODULES).glob("*/.locachy-preserved"))
            for arg in ("--overwrite", f"usr/lib/modules/{glob.escape(mark.parent.name)}/*")]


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
        with contextlib.suppress(FileNotFoundError):
            current = path.stat()
            if (current.st_dev, current.st_ino) == (identity.st_dev, identity.st_ino):
                path.unlink()


def preview_manifest(output):
    """Only explicitly tagged --print-format records are package metadata.
    Distribution notices on stdout are displayed, never parsed as packages."""
    rows, tag = [], "LOCACHY-PACKAGE "
    for line in output.splitlines():
        if line.startswith(tag):
            rows.append(line.removeprefix(tag))
        elif line.strip():
            print(line, flush=True)
    return package_versions("\n".join(rows))


def verify_install_versions(selected, directory, results):
    """Install only tested versions, except recorded pruned unmanaged packages.

    The exception applies only to non-candidates absent from the test root.
    """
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
            if tested.get(package) == version or (package not in results and package not in tested and
                                                   pruned.get(package) == version):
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


def verify_recorded(selected, real_local):
    """Every package of the transaction has a complete entry, and only one
    version of it, in the real local database."""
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
    for source in sorted(snapshot_sync.iterdir()):
        if not source.is_file() or source.is_symlink() or source.name.endswith(".sig"):
            continue
        locachy_stack.place_db_with_sig(source, host_sync / source.name)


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


def _stage_artifact(target_dir, copied, item, *, source_dir=None):
    """Copy exact evidence into a private validation root or install repository."""
    name, digest, source = item["name"], item["sha256"], Path(item["artifact"])
    if source_dir is not None and (source.is_symlink() or not source.is_file() or
                                   source.parent.resolve() != source_dir.resolve()):
        raise TransactionError(f"{name}: artifact outside prepared directory")
    if name in copied:
        if copied[name][0] != digest:
            raise TransactionError(f"{name}: conflicting sealed artifact hashes")
        return
    filename = source.name
    if source_dir is None:
        # Prevent pacman reusing a stale, same-version archive from its cache.
        stem, marker, suffix = filename.partition(".pkg.tar.")
        filename = f"{stem}.locachy-{digest[:12]}{marker}{suffix}"
    target = target_dir / filename
    if target.exists():
        raise TransactionError(f"duplicate prepared artifact filename: {filename}")
    shutil.copyfile(source, target)
    if source_dir is not None:
        target.chmod(0o600)
    copied[name] = digest, target


def install(reference, directory, data, results, host_hash, db_path="/var/lib/pacman",
            run=subprocess.run, net=lambda c: c, record=None):
    """Prepare has already finished. Hold the real lock until the pacman child
    exits; its alternate local DB is the real one bind-mounted, not a copy.
    The snapshot's databases are then the host's, and recorded as published
    (locachy_stack.record; record is the record file, the system's when None)."""
    if not results:
        raise TransactionError("prepared update has no validated local packages")
    if set(results) != set(prepared_names(data)):
        raise TransactionError("package transaction omits a prepared local output")
    state = Path(directory)
    results = reusable_results(directory, data, strict=True)
    workspace = Path(tempfile.mkdtemp(prefix="install-", dir=state))
    try:
        repo = workspace / "repo"
        repo.mkdir()
        copied = {}
        for item in results.values():
            _stage_artifact(repo, copied, item)
        for item in results.values():
            for extra in item.get("extra_artifacts", ()):
                _stage_artifact(repo, copied, extra)
        _invoke(run, ["repo-add", str(repo / "locachy-validated.db.tar.gz"),
                      *(str(path) for _, path in copied.values())])
        private_db = workspace / "db"
        real_local = Path(db_path).resolve() / "local"
        (private_db / "local").mkdir(parents=True)
        shutil.copytree(state / "sync", private_db / "sync")
        # repo-add creates a .db symlink; dereference this one known local output.
        shutil.copyfile(repo / "locachy-validated.db.tar.gz", private_db / "sync/locachy-validated.db")
        config = workspace / "pacman.conf"
        text = (state / "pacman.conf").read_text()
        sections = locachy_stack.pacman_conf_sections(text)
        named = [name for name, _ in sections if name is not None]
        if "locachy-validated" in named:
            raise TransactionError("reserved locachy-validated repository already exists")
        if not named or named[0] != "options":
            raise TransactionError("pacman configuration must begin with [options]")
        # A second cache holds the tested packages: pacman takes them from there, for its download user
        # (DownloadUser) could not read them in this private directory. They were built here and have no
        # signature; pacman would download again to look for one (SigLevel), and checks their SHA-256 anyway.
        caches = ["CacheDir = /var/cache/pacman/pkg/", f"CacheDir = {repo}"]
        for name, block in sections:
            if name == "options":
                for line in block.splitlines():
                    key, sep, value = line.partition("#")[0].partition("=")
                    if sep and key.strip().lower() == "rootdir" and value.strip() != "/":
                        raise TransactionError("prepared host update cannot change RootDir")
                    if sep and key.strip().lower() == "cachedir":
                        caches = caches[-1:]
        validated = f"\n[locachy-validated]\nSigLevel = Never\nServer = {repo.as_uri()}\n\n"
        config.write_text(locachy_stack.rewrite_pacman_conf_sections(
            text, drop={"options": ("DBPath",)}, inject_options=caches, extra_sections=(validated,)), encoding="utf-8")
        targets = ["locachy-validated/" + name + "=" + results[name]["version"] for name in sorted(results)]
        # Declared packages the host lacks and withdrawn local builds' replacements: tested in the candidates' roots.
        targets += [name for name in data.get("missing", [])
                    if PACKAGE_NAME.fullmatch(name)]
        with real_database_lock(db_path):
            load_snapshot(reference, host_hash())
            if reusable_results(directory, data, strict=True) != results:
                raise TransactionError("prepared results changed while staging the package transaction")
            # The system builds its own initramfs once reconciliation ends;
            # preview and install must resolve the same kernel dependency.
            # Use the standard database location inside the private namespace.
            # CachyOS's notice client concatenates a custom --dbpath after
            # realpath removed its slash; the normal compiled-in path is valid.
            pacman = ["pacman", "--config", str(config), *overwrite_kept_modules(), *lsys.assume_installed_args()]
            def invoke_pacman(*args, **kwargs):
                return _invoke(run, net(with_local([*pacman, *args], real_local, private_db / "local")), **kwargs)

            preview = invoke_pacman("-Sup", "--print-format", "LOCACHY-PACKAGE %n %v", *targets,
                                    capture_output=True, text=True)
            if not hasattr(preview, "stdout") or preview.stdout is None:
                raise TransactionError("package manager returned no pinned transaction preview")
            selected_names = preview_manifest(preview.stdout)
            verify_install_versions(selected_names, directory, results)
            keyrings = sorted(selected_names.keys() & set(locachy_stack.keyring_packages(db_path)))
            if keyrings and len(keyrings) < len(selected_names):
                print(f"===> install: keyring packages first ({' '.join(keyrings)})", flush=True)
                invoke_pacman("-S", "--needed", "--noconfirm", "--ask", "4", *keyrings)
            started = time.monotonic()
            label, status = "install: pacman transaction and hooks", "failed"
            print(f"===> {label}", flush=True)
            try:
                invoke_pacman("-Su", "--noconfirm", "--ask", "4", *targets)
                status = "done"
            finally:
                print(f"===> {label}: {status} ({time.monotonic() - started:.1f} s)", flush=True)
            verify_recorded(selected_names, real_local)
            host_sync = Path(db_path) / "sync"
            publish_sync(state / "sync", host_sync)
            locachy_stack.record(host_sync, record)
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
        prior = read_transaction_record(old)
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
        write_json(root / (name + ".json"),
                   dict(result["record"], version=result["version"], sha256=result["sha256"],
                        artifact=result["artifact"], transaction_host=actual_host_hash,
                        tests=result["tests"], target_packages_sha256=result["target_packages_sha256"]))
        if promote is not None:
            promote(name, result)


def _builds_on_base(plan_path, base_path, *, current=None, sealed=None):
    """List compatible dependencies for an AUR build, or stage all builds for validation."""
    root, plan = Path(plan_path).parent, read_plan(plan_path)
    base, aur = file_hash(base_path), plan.get("aur", {})
    builds, copied = {}, {}
    rebound = current is not None and root == Path("/run/locachy-update")
    for name in sorted(plan.get("recipes", {})) + sorted(aur):
        directory = root / "prepared" / name
        optional = current is not None and name in aur
        if name == current or (optional and not (directory / "build.json").exists()):
            continue
        item = read_build_evidence(root, name, plan, rebound=rebound)
        if item.get("target_base_sha256") != base:
            if optional:
                print(f"{name}: not using earlier AUR output from a different repository base", file=sys.stderr)
                continue
            reason = "build differs from the common target" if current is None else "candidate was not built on the pinned repository base"
            raise RuntimeError(f"{name}: {reason}")
        builds[name] = item
        if sealed is not None:
            _stage_artifact(sealed, copied, item, source_dir=directory)
    if sealed is None:
        paths = dict.fromkeys(artifact["artifact"] for item in builds.values()
                              for artifact in [*item.get("extra_artifacts", []), item])
        sys.stdout.writelines(f"{path}\n" for path in paths)
        return
    for name in sorted(aur):
        for extra in builds[name].get("extra_artifacts", []):
            if extra["name"] not in builds:
                _stage_artifact(sealed, copied, extra, source_dir=root / "prepared" / name)
    write_json(sealed / "builds.json", builds)
    (sealed / "artifacts.list").write_text("".join(f"/run/locachy-sealed/{path.name}\n" for _, path in copied.values()))

def _verify_aur_patch(name, entry, path, *, changed="pinned AUR patch disappeared or changed"):
    """Check a pinned patch, or reject one newly present at its build path."""
    patch = Path(path)
    if entry.get("patch_path"):
        if patch.is_symlink() or not patch.is_file() or file_hash(patch) != entry.get("patch_sha256"):
            raise TransactionError(f"{name}: {changed}; check again")
        return patch
    if patch.exists() or patch.is_symlink():
        raise TransactionError(f"{name}: unpinned AUR patch appeared after Check; check again")
    return ""


def _built_closure(built, roots):
    """Names in built ({name: (path, .PKGINFO fields)}, as package_outputs maps
    them) that roots need: each root built under its own name, else every built
    provider of it, then every built provider of their depends, transitively.
    Built outputs no root needs (split siblings nobody asked for) stay out."""
    providers_of = lambda entry: {entry[1]["name"], *(locachy_stack.dep_name(p) for p in entry[1].get("provides", []))}
    unbuilt = set(roots) - built.keys()
    selected = (set(roots) & built.keys()) | {cand for cand, entry in built.items() if unbuilt & providers_of(entry)}
    todo = list(selected)
    for cur in todo:
        deps = {locachy_stack.dep_name(dep) for dep in built[cur][1].get("depend", ())}
        pending = {cand for cand in built.keys() - selected if deps & providers_of(built[cand])}
        selected.update(pending)
        todo.extend(pending)
    return selected


def _seal_staging(run_dir, kind, name):
    """Copy the requested output from run/out into run/sealed (0600), with the
    other outputs of an AUR build it depends on, and print its path. A local
    build's only candidate is the requested output itself."""
    run = Path(run_dir)
    sealed = run / "sealed"
    built = package_outputs([run / "out"], names=[name] if kind == "local" else ())
    if name not in built:
        raise TransactionError(f"prepared {'AUR ' if kind == 'aur' else ''}build did not produce {name}")
    for package in sorted(_built_closure(built, [name])):
        path = built[package][0]
        shutil.copyfile(path, target := sealed / path.name)
        target.chmod(0o600)
    print(sealed / built[name][0].name)


def _verify_regression(plan_dir, expected_sha):
    """Verify ownership, mode, snapshot hash, and build evidence for --regress-prepared."""
    directory, owner = Path(plan_dir), {os.geteuid()}

    policy = {"owners": owner, "err_cls": TransactionError, "label": "regression input"}
    for parent in reversed(directory.parents):
        lsys.check_trusted_path(parent, want_dir=True, owners=owner | {0}, err_cls=TransactionError, label="regression input")
    lsys.check_trusted_path(directory, want_dir=True, **policy)
    for name in ("plan.json", "pacman.conf"):
        lsys.check_trusted_path(directory / name, **policy)
    for name in ("test-source", "sync"):
        tree = directory / name
        lsys.check_trusted_path(tree, want_dir=True, **policy)
        for path in tree.rglob("*"):
            lsys.check_trusted_path(path, want_dir=stat.S_ISDIR(path.lstat().st_mode), **policy)
    directory, data = load_snapshot({"directory": str(directory), "sha256": expected_sha}, host_hash())
    if data.get("test_source", {}).get("snapshot") != str(directory / "test-source"):
        raise TransactionError("update plan has no pinned test sources in its own directory")
    prepared = directory / "prepared"
    lsys.check_trusted_path(prepared, want_dir=True, **policy)
    for name in prepared_names(data):
        if not PACKAGE_NAME.fullmatch(name):
            raise TransactionError(f"invalid package name: {name}")
        package = prepared / name
        lsys.check_trusted_path(package, want_dir=True, **policy)
        lsys.check_trusted_path(package / "build.json", **policy)
        read_build_evidence(directory, name, data, owner=owner)


def _cached_files(cache_dir, root_dir, names, *, providers=None):
    """Print cached package archive paths for names and their unfulfilled AUR deps."""
    import locachy_aur
    choices = locachy_aur.read_providers() if providers is None else dict(providers)
    outputs = package_outputs([cache_dir], newest=True)
    queue = [(name, True) for name in names]
    seen_specs, resolved = set(), {}
    for spec, is_root in queue:
        key = (spec, is_root)
        if key in seen_specs:
            continue
        seen_specs.add(key)
        bare = locachy_stack.dep_name(spec)
        matches = {}
        # Check the explicitly requested package first; it needs no provider choice.
        candidates = dict.fromkeys([bare, *outputs]) if is_root and bare in outputs else outputs
        for candidate in candidates:
            path, info = outputs[candidate]
            if locachy_aur.dep_satisfied_by(spec, info["name"], info["version"], info.get("provides", ())):
                matches[info["name"]] = path, info
                if is_root and candidate == bare:
                    break
        if not matches:
            raise TransactionError(f"locachy-build: {spec} is not built in {cache_dir}")
        pkg_name = bare if is_root and bare in matches else locachy_aur.chosen_provider(bare, matches, choices)
        if not pkg_name:
            picked, cached = choices.get(bare), ", ".join(sorted(matches))
            raise TransactionError((f"locachy-build: recorded provider '{picked}' for {spec} is not built in {cache_dir} "
                                    f"(cached: {cached}); update it" if picked else
                                    f"locachy-build: multiple cached packages provide {spec}: {cached}; record a choice")
                                   + f" with locachy-build --set-provider {bare} PACKAGE")
        if pkg_name in resolved:
            continue
        resolved[pkg_name], info = matches[pkg_name]
        for dependency in info.get("depend", []):
            if not any(subprocess.run([*prefix, "--", dependency], stdout=subprocess.DEVNULL,
                                      stderr=subprocess.DEVNULL).returncode == 0
                       for prefix in (["chroot", root_dir, "pacman", "-T"], ["pacman", "-Sp"])):
                queue.append((dependency, False))
    for path in resolved.values():
        print(path)


def _missing_pkg_deps(built_dir, names, extra=()):
    """Print the runtime depends of the built_dir archives that the requested
    names need (the closure _seal_staging seals) that neither pacman nor a
    built or extra archive satisfies. Unrequested split outputs add none."""
    import locachy_aur
    built = package_outputs([built_dir], newest=True, strict=False)
    available = package_outputs([*extra, built_dir], newest=True, strict=False)
    needed = _built_closure(built, names) if names else set(built)
    missing = []
    for _, info in (entry for name, entry in built.items() if name in needed):
        for dep in info.get("depend", ()):
            if dep in missing:
                continue
            if any(locachy_aur.dep_satisfied_by(dep, o["name"], o["version"], o.get("provides", ()))
                   for _, o in available.values()):
                continue
            if any(locachy_aur.pacman_found(a, dep) for a in ("-T", "-Sp")):
                continue
            missing.append(dep)
    sys.stdout.writelines(f"{dep}\n" for dep in missing)
    return 0


def _unmanaged_in_root(root, plan_path, keep_extra=None):
    """Print installed packages in root outside the plan's keep_roots closure."""
    plan = read_plan(plan_path)
    keep_roots = plan.get("keep_roots")
    if not keep_roots:
        return 0
    # What the batch builds is installed on the host even where nothing declares it: its root keeps it too.
    roots = {*keep_roots, *plan.get("missing", ()), *plan.get("recipes", ()), *plan.get("aur", ())}
    if keep_extra and (extra_path := Path(keep_extra)).is_file() and not extra_path.is_symlink():
        roots.update(line.strip() for line in extra_path.read_text(encoding="utf-8").splitlines() if line.strip())
    packages, provides_map, _ = locachy_stack.load_local_db_graph(os.path.join(root, "var/lib/pacman/local"))
    keep = locachy_stack.transitive_closure(roots, packages, provides_map)
    for name in sorted(set(packages) - keep):
        print(name)
    return 0


def _local_deps(root, names):
    """Print direct dependencies (resolved via provides_map) of installed packages in root."""
    packages, provides_map, _ = locachy_stack.load_local_db_graph(os.path.join(root, "var/lib/pacman/local"))
    deps = {dep if dep in packages else min(provides_map[dep])
            for name in names for dep in packages.get(name, ())
            if dep in packages or provides_map.get(dep)}
    for dep in sorted(deps):
        print(dep)
    return 0


def _aur_elf_info(hp):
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
    host_arch = os.uname().machine if host_arch is None else host_arch
    prefix = [] if os.path.realpath(base_root) == "/" else ["chroot", base_root]
    native_machine = {"x86_64": 62, "aarch64": 183}.get(host_arch)
    if native_machine is None:
        return [*prefix, "ldd", gp]
    if (ei_class, e_machine) == (2, native_machine):
        loader = lsys.ARCH_TABLE[host_arch]["ld_so"]
    elif host_arch == "x86_64" and (ei_class, e_machine) == (1, 3):
        loader = "/usr/lib/ld-linux.so.2"
    else:
        return None
    if os.path.exists(os.path.join(base_root, loader.lstrip("/"))):
        return [*prefix, loader, "--list", gp]
    return [*prefix, "ldd", gp] if ei_class == 2 else None


def _check_pkg_elfs(root, pkg, builds_path=None):
    """Verify ELF shared library resolution for a co-installed prepared package (local or AUR)."""
    root_real, host_root = os.path.realpath(root), os.environ.get("LOCACHY_ELF_CHECK_HOST_ROOT", "/")
    host_root_real, host_arch = os.path.realpath(host_root), os.uname().machine
    builds = read_transaction_record(builds_path) if builds_path and os.path.isfile(builds_path) else {}
    pkg_names = list(dict.fromkeys([pkg, *(e["name"] for e in builds.get(pkg, {}).get("extra_artifacts", [])
                                          if e.get("name"))]))
    in_root = lambda base_real, path: os.path.commonpath([base_real, os.path.realpath(path)]) == base_real

    soname_re = re.compile(r"([^\s=<>/]+\.so(?:\.[^\s=<>/]+)?)(?:=([^\s=<>/]+))?")
    trace_re = re.compile(r"(?:(\S+)\s+=>\s+/[^:]*|(?:\S+\s+=>\s+)?(?:/[^:]*|\S+))\s+\(0x[0-9a-fA-F]+\)")
    missing_re = re.compile(r"(\S+)\s+=>\s+not found|.*error while loading shared libraries: "
                            r"([^:\s]+): cannot open shared object file: No such file or directory")

    def inspect_linkage(base_root, guest_path=None):
        """Read the dependency names and SONAME of an ELF, or the root's cached SONAMEs."""
        args = ("ldconfig", "-p") if guest_path is None else ("readelf", "-d", guest_path)
        prefix = [] if os.path.realpath(base_root) == "/" else ["chroot", base_root]
        res = lsys.run_english([*prefix, *args])
        if res.returncode or res.stderr:
            label = f"cannot read linker cache for {base_root}: " if guest_path is None else ""
            raise RuntimeError(label + (res.stderr.strip() or f"{args[0]} exited {res.returncode}"))
        if guest_path is None:
            return set(re.findall(r"^\s*(\S+)\s+\([^\n]*\)\s+=>\s+", res.stdout, re.M)), None
        soname = re.search(r"Library soname: \[([^\n]+)\]", res.stdout)
        return set(re.findall(r"Shared library: \[([^\n]+)\]", res.stdout)), soname[1] if soname else None

    def probe_elf(base_root, path, ei_class, e_machine):
        if (cmd := _aur_elf_resolve_cmd(base_root, ei_class, e_machine, path, host_arch)) is None:
            return None
        result = lsys.run_english(cmd)
        traces = [(line, trace_re.fullmatch(line)) for raw in (result.stdout + "\n" + result.stderr).splitlines()
                  if (line := raw.strip()) and not line.startswith("ldd: warning: you do not have execution permission for ")]
        details = [line for line, match in traces if not match]
        resolved = {match[1] for _, match in traces if match and match[1]}
        misses = [missing_re.fullmatch(line) for line in details]
        return result.returncode, (details, {m[1] or m[2] for m in misses if m}, bool(misses) and all(misses), resolved)

    avail_sonames = lambda br, p, ns, c: c | {n for n in ns if n == os.path.basename(n) and in_root(br, sib := os.path.join(os.path.dirname(p), n)) and os.path.isfile(sib)}
    provided_soname = lambda entry, ei_class=None: (
        None if not (m := soname_re.fullmatch(entry.strip().removeprefix("lib:"))) else
        None if (m[2] and m[2].endswith(("-32", "-64")) and ei_class is not None and (1 if m[2].endswith("-32") else 2) != ei_class) else
        (f"{m[1]}.{ver}" if (ver := m[2][:-3] if (m[2] and m[2].endswith(("-32", "-64"))) else m[2]) else m[1])
    )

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
                direct, soname = inspect_linkage(root, gp)
            except (OSError, RuntimeError) as exc:
                metadata_complete = False
                print(f"{target_pkg}: {gp}: cannot read ELF dependencies: {exc}", file=sys.stderr)
                direct, soname = set(), None
            else:
                if not direct:
                    continue
                pkg_needed.update(direct)
            elfs.append((target_pkg, gp, hp, info, direct, soname))

    installed_needed = host_sonames = target_sonames = None
    installed_bases, optdeps, opt_provides, checked = set(), {}, {}, 0
    for target_pkg, gp, hp, info, direct, soname in elfs:
        ei_class, e_machine, e_type, has_interp = info
        probe = probe_elf(root, gp, ei_class, e_machine)
        if probe is None:
            failures.append((target_pkg, gp, ["no dynamic loader in the target for this ELF class and machine"]))
            continue
        checked += 1
        status, (details, missing, only_missing, resolved) = probe
        if not details and not status:
            continue
        names = {os.path.basename(gp), soname} - {None}
        if metadata_complete and only_missing and not has_interp and e_type == 3 and names.isdisjoint(pkg_needed):
            if installed_needed is None:
                installed_needed = set()
                db = Path(root_real, "var/lib/pacman/local")
                records = locachy_stack.local_db_records(db, strict=True)
                # Missing, duplicate and linked records cannot establish that a library is optional.
                paths = {Path(rec["path"]) for rec in records.values()}
                if paths != {entry for entry in db.iterdir() if entry.is_dir() and not entry.is_symlink()} or any(
                        path.is_symlink() or (path / "desc").is_symlink() for path in paths):
                    raise TransactionError(f"cannot verify installed package records in {db}")
                for inst, rec in records.items():
                    if inst in pkg_names:
                        fields = locachy_stack.parse_desc_file(Path(rec["path"], "desc"))
                        if fields.get("NAME") != [inst]:
                            raise TransactionError(f"invalid %NAME% in {rec['path']}/desc")
                        optdeps[inst] = fields.get("OPTDEPENDS", ())
                    else:
                        for dep in rec["raw_depends"]:
                            base = locachy_stack.dep_name(dep.removeprefix("lib:"))
                            installed_bases.add(base)
                            installed_needed.add(provided_soname(dep) or base)
            prefixes = {n[:m.end()] for n in names for m in re.finditer(r"\.so(?=\.)", n)}
            if names & installed_bases or (names | prefixes) & installed_needed:
                failures.append((target_pkg, gp, [*details, "required by another installed package"]))
                continue
            if host_sonames is None:
                (host_sonames, _), (target_sonames, _) = map(inspect_linkage, (host_root, root))
            avail = avail_sonames(root_real, hp, direct | missing, target_sonames) | resolved
            missing_all = missing | (direct - avail)
            prev_missing, prev_resolved, host_error = set(), set(), False
            host_live = os.path.join(host_root, gp.lstrip("/"))
            try:
                if in_root(host_root_real, host_live) and _aur_elf_info(host_live) == (ei_class, e_machine, 3, False):
                    previous = probe_elf(host_root, gp, ei_class, e_machine)
                    if previous is None:
                        raise RuntimeError("no pre-update loader for this ELF class and machine")
                    host_status, (host_details, host_missing, host_only_missing, host_resolved) = previous
                    if host_only_missing:
                        host_direct, _ = inspect_linkage(host_root, gp)
                        host_avail = avail_sonames(host_root_real, host_live, host_direct, host_sonames) | host_resolved
                        prev_missing = host_missing | (host_direct - host_avail)
                    elif host_status or host_details:
                        raise RuntimeError("; ".join(host_details) or f"loader exited {host_status}")
                    prev_resolved = host_resolved
            except (OSError, RuntimeError, ValueError, struct.error) as exc:
                host_error = True
                details.append(f"cannot compare pre-update ELF: {exc}")
            regressed = (host_sonames | prev_resolved) & missing_all
            if regressed:
                details.append(f"pre-update host provided: {', '.join(sorted(regressed))}")
            elif not host_error and missing.isdisjoint(avail):
                proof = None
                if missing_all <= prev_missing:
                    proof = "already-absent backend"
                else:
                    declared, packages = [], set()
                    for optdep in optdeps.get(target_pkg, ()):
                        dep = re.split(r":\s", optdep.strip(), maxsplit=1)[0]
                        if provided_soname(dep):
                            declared.append(dep)
                        elif not dep.startswith("lib:") and (name := locachy_stack.dep_name(dep)):
                            packages.add(name)
                    names = tuple(sorted(packages))
                    if names and names not in opt_provides:
                        query = lsys.run_english(["chroot", root, "pacman", "-Si", "--", *names])
                        errors = [line for line in query.stderr.splitlines() if line.strip() and
                                  not re.fullmatch(r"error: package '[^']+' was not found", line.strip())]
                        if errors or (query.returncode and not query.stderr.strip()):
                            raise RuntimeError("; ".join(errors) or f"pacman -Si exited {query.returncode}")
                        opt_provides[names] = [p for fields in locachy_stack.parse_repo_info(query.stdout)
                                               for p in fields.get("Provides", "").split()]
                    declared.extend(opt_provides.get(names, ()))
                    if missing_all <= {sn for dep in declared if (sn := provided_soname(dep, ei_class))}:
                        proof = "uninstalled optdepend backend"
                if proof is not None:
                    checked -= 1
                    print(f"aur-coinstall-elf-check: {pkg}: skipped optional module {gp} ({proof}: {', '.join(sorted(missing))})")
                    continue
                details.append("not already absent on pre-update host and not provided by optdepends")
        failures.append((target_pkg, gp, details or [f"dynamic loader exited {status}"]))
    print(f"aur-coinstall-elf-check: {pkg}: checked {checked} dynamic ELF file(s) across {', '.join(pkg_names)}")
    if failures:
        for target_pkg, path, lines in failures:
            for line in lines:
                sys.stderr.write(f"{target_pkg}: {path}: {line}\n")
        return 1
    return 0


def _check_coinstall_deps(root):
    assumed = set(map(locachy_stack.dep_name, lsys.arch_info()["assume_installed"]))
    deps = {dep for desc in glob.glob(os.path.join(root, "var/lib/pacman/local/*/desc"))
            for line in locachy_stack.parse_desc_file(desc).get("DEPENDS", ())
            if (dep := line.strip()) and locachy_stack.dep_name(dep) not in assumed}
    if not deps:
        return 0
    result = subprocess.run(["chroot", root, "pacman", "-T", *sorted(deps)], capture_output=True, text=True)
    if result.returncode:
        sys.stderr.write((result.stdout or "") + (result.stderr or ""))
    return result.returncode


def _cli(argv=None):
    raw_argv = list(sys.argv[1:] if argv is None else argv)
    # Compatibility for earlier locachy-build invocations: `missing-pkg-deps BUILT_DIR [EXTRA_DIR...]`.
    if (raw_argv[:1] == ["missing-pkg-deps"] and "--extra" not in raw_argv and "--" not in raw_argv
            and len(raw_argv) >= 2 and (len(raw_argv) == 2 or all(os.path.isdir(a) for a in raw_argv[2:]))):
        return lsys.run_cli("locachy-build", _missing_pkg_deps, raw_argv[1], (), raw_argv[2:],
                            exc_types=(OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError, RuntimeError))
    parser = argparse.ArgumentParser(prog="locachy_transaction.py")
    sub = parser.add_subparsers(dest="cmd", required=True)
    kind = ("kind", {"choices": ("local", "aur")})
    commands = {
        "validate-builds": (validate_builds, "plan", "run", "base_manifest"),
        "seal-build": (seal_build, "run", "plan", "name", kind),
        "cache-build": (cache_build, "run", "cache", "record", ("names", {"nargs": "*"})),
        "promote-aur": (_promote_aur, "run", "cache", ("names", {"nargs": "+"})),
        "build-slots": (lambda workspace: (lambda c, a, _f: print(max(1, min(c, a // 1024 ** 3))))(*build_resources(workspace)), "workspace"),
        "build-batch": (build_batch, "build_tool", "plan", "digest", "workspace"),
        "build-inputs": (build_inputs, "plan", ("fields", {"nargs": "+"})),
        "recipe-dir": (lambda plan, name: print(build_inputs(plan, name=name)["recipe_dir"]), "plan", "name"),
        "stage-local-recipe": (_stage_local_recipe, "run", "recipes", "records", "name", ("plan", {"nargs": "?"})),
        "write-aur-gate": (lambda name, receipt: write_json(receipt, dict(name=name, id=AUR_SMOKE_GATE, passed=True)),
                           "name", "receipt"),
        "sealed-deps": (lambda plan, current, base: _builds_on_base(plan, base, current=current),
                        "plan", "current", "base_manifest"),
        "verify-aur-patch": (lambda plan, name, patch: print(path) if (path := _verify_aur_patch(
                             name, build_inputs(plan, name=name), patch)) else None, "plan", "name", "patch"),
        "seal-staging": (_seal_staging, "run", kind, "name"),
        "stage-validation": (lambda plan, run, manifest: _builds_on_base(Path(plan) / "plan.json", manifest,
                              sealed=Path(run) / "sealed"), "plan", "run", "manifest"),
        "verify-regression": (_verify_regression, "plan", "sha256"),
        "cached-files": (_cached_files, "cache", "root", ("names", {"nargs": "+"})),
        "missing-pkg-deps": (_missing_pkg_deps, "built_dir", ("names", {"nargs": "+"}),
                             ("--extra", {"action": "append", "default": []})),
        "newest-built": (lambda name, dirs: sys.stdout.writelines(f"{path}\n" for path, _ in package_outputs(
                         dirs, newest=True, strict=False, names=[name]).values()), "name", ("dirs", {"nargs": "+"})),
        "write-untrusted": (lambda dest, src, quiet: write_untrusted_keys(dest, Path(src).read_text().splitlines(),
                            quiet=bool(quiet)), "dest", "src", ("quiet", {"nargs": "?", "default": ""})),
        "clear-untrusted": (clear_untrusted_keys, "path", ("fingerprint", {"nargs": "?"})),
        "board-key": (board_key, "fingerprint", ("--accept", {"action": "store_true"})),
        "unmanaged-in-root": (_unmanaged_in_root, "root", "plan", "--keep-extra"),
        "keyring-packages": (lambda names: sys.stdout.writelines(
                             f"{name}\n" for name in locachy_stack.keyring_packages(available=names)),
                             ("names", {"nargs": "+"})),
        "kept-modules": (lambda: sys.stdout.writelines(f"{arg}\n" for arg in overwrite_kept_modules()),),
        "local-deps": (_local_deps, "root", ("names", {"nargs": "*"})),
        "check-coinstall-deps": (_check_coinstall_deps, "root"),
        "check-pkg-elfs": (_check_pkg_elfs, "root", "pkg", ("builds_json", {"nargs": "?"})),
        "check-aur-elfs": (_check_pkg_elfs, "root", "pkg", ("builds_json", {"nargs": "?"})),
    }
    specs = {name: dict(func=func, args=tuple((field,) if isinstance(field, str) else field for field in fields))
             for name, (func, *fields) in commands.items()}
    lsys.add_subcommands(sub, specs)
    args = parser.parse_args(raw_argv)
    values = (getattr(args, flags[0].lstrip("-").replace("-", "_")) for flags in specs[args.cmd]["args"])
    return lsys.run_cli("locachy-build", args.func, *values,
                        exc_types=(OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError, RuntimeError))


if __name__ == "__main__":
    raise SystemExit(_cli())
