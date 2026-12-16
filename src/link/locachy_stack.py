"""locachy_stack: LOCachy's stacked repositories, resolved by one rule.

locachy-repos lists LOCachy's repositories as layers: CachyOS's optimised
builds, then ALHP's, then [cachyos], then Arch's. pacman alone takes a package
from the first repository that has it. So a layer that has not yet rebuilt a
new release keeps the old one, and its sonames, in front of the newer one below
it: ALHP's openssl 3 and the tor built on it, above Arch's openssl 4.

The stack means something else. Of the same release, the optimised build wins;
of different versions, the newer one; once a layer has caught up, it is on top
again. Rebuild layers extend the pkgrel of the release they rebuild (3.6.5-1.1
for Arch's 3.6.5-1). libalpm's own version comparison, with the layer order
breaking only an exact tie, is therefore that rule.

merge() reads the databases as pacman fetched them and writes a second set in
which each repository holds only the packages it wins; pacman's own rule then
picks exactly those. The fetched set stays as it is, so that pacman's next
refresh still compares it with the mirrors. A database that loses nothing is
copied with its signature and its time. One that is rewritten gets none:
SigLevel's DatabaseOptional reads it unsigned, and it was verified when it was
fetched. It is dated at the epoch, so that a refresh over it fetches it whole
(merge).

LOCachy reads the repositories only through such a set:
- the update plan (locachy-pkg), and with it the transaction snapshot and the
  databases published to the host;
- the fresh root (make-root.sh);
- the repository check (locachy-repos).

record() notes the databases LOCachy published to the host.
published_mismatch() tells locachy-pacman-guard when a pacman -Sy typed by hand
has replaced them with the raw ones, on which pacman resolves the stack
first-repository-first.

  python3 -I locachy_stack.py merge --config FILE --from SYNC_DIR --to SYNC_DIR
  python3 -I locachy_stack.py record --sync SYNC_DIR --file RECORD
"""
import argparse
from collections.abc import Mapping
import contextlib
import ctypes
import ctypes.util
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
# Its sibling helper modules (link/locachy_*.py, installed together) import
# normally wherever this module was loaded from.
_HERE = os.path.dirname(os.path.realpath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
import locachy_config  # noqa: E402
import locachy_sys as lsys  # noqa: E402
RECORD = "/var/lib/locachy/sync-published.json"
_BAD_DB_SIG_RE = re.compile(r"^error:\s+([A-Za-z0-9._+-]+):\s+signature from .* is invalid$", re.M)
_MAX_SIG_FALLBACKS = 3
_FPR40_RE = re.compile(r"^[0-9A-Fa-f]{40}$")
_vercmp = None


def vercmp(a, b):
    """libalpm's alpm_pkg_vercmp, the comparison pacman itself makes: -1, 0 or 1."""
    global _vercmp
    if _vercmp is None:
        try:
            library = ctypes.CDLL(ctypes.util.find_library("alpm") or "libalpm.so")
        except OSError as e:
            raise RuntimeError(f"libalpm cannot be loaded: {e}") from e
        function = library.alpm_pkg_vercmp
        function.restype = ctypes.c_int
        function.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
        _vercmp = function
    result = _vercmp(a.encode(), b.encode())
    return (result > 0) - (result < 0)


def pacman_conf_values(config, *args, check=True, split_words=False):
    """Read pacman-conf values, retaining spaces within each line by default.
    Use check=False only when the caller has a meaningful fallback.
    """
    try:
        result = subprocess.run(["pacman-conf", "--config", os.fspath(config), *args],
                                stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                env=dict(os.environ, LC_ALL="C"), check=check)
    except OSError:
        if check:
            raise
        return []
    if result.returncode:
        return []
    return (result.stdout.split() if split_words else
            [line.strip() for line in result.stdout.splitlines() if line.strip()])


def repositories(config):
    """The repositories of a pacman.conf, in its order (pacman-conf's list)."""
    return pacman_conf_values(config, "--repo-list")


def sync_versions(config, dbpath, *, filter_names=None, compare=None):
    """Read name → version from a merged sync view. First entry wins by the
    view's order. With filter_names, find the latest occurrences of those names
    even in a partial view containing multiple entries.
    """
    result = subprocess.run(["pacman", "-Sl", "--dbpath", os.fspath(dbpath), "--config", os.fspath(config)],
                            stdin=subprocess.DEVNULL, capture_output=True, text=True,
                            env=dict(os.environ, LC_ALL="C"))
    if result.returncode:
        detail = "\n".join(x for x in (result.stdout, result.stderr) if x).strip()
        raise RuntimeError("repository listing failed" + (":\n" + detail if detail else f" (pacman exit {result.returncode})"))
    names = None if filter_names is None else set(filter_names)
    compare = vercmp if compare is None else compare
    versions = {}
    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) >= 3:
            _, pkg, version = fields[:3]
            if (names is None or pkg in names) and (
                    pkg not in versions or (names is not None and compare(version, versions[pkg]) > 0)):
                versions[pkg] = version
    return versions


def parse_desc_file(path):
    """Parse all %KEY% sections of a pacman desc file into {KEY: [lines]}."""
    sections, key = {}, None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if len(line) > 2 and line[0] == "%" and line[-1] == "%":
                key = line[1:-1]
                sections.setdefault(key, [])
            elif not line:
                key = None
            elif key is not None:
                sections[key].append(line)
    return sections


def dep_name(spec: str) -> str:
    """Strip a dependency's version constraint or optional-dependency description."""
    return re.split(r"[<>=:]", spec, maxsplit=1)[0].strip()


def local_db_records(db_path="/var/lib/pacman/local", *, name=None, strict=False):
    """Read every installed package entry from a pacman local database directory.

    Returns {name: {version, size, reason, depends, raw_depends, provides, raw_provides, path}}
    where depends/provides have version constraints stripped and raw_* retain exact desc lines.
    """
    records = {}
    try:  # none when db_path is missing or not a directory
        entries_list = sorted(os.listdir(db_path))
    except OSError:
        return records
    for entry in entries_list:
        if name is not None and not entry.startswith(name + "-"):
            continue
        entry_dir = os.path.join(db_path, entry)
        desc = os.path.join(entry_dir, "desc")
        if not os.path.isfile(desc):
            continue
        try:
            sec = parse_desc_file(desc)
        except OSError:
            if strict:
                raise
            continue
        package = (sec.get("NAME") or [""])[0]
        if not package or (name is not None and package != name):
            continue
        raw_size = (sec.get("SIZE") or [""])[0]
        raw_deps = [d.strip() for d in sec.get("DEPENDS", []) if d.strip()]
        raw_provs = [p.strip() for p in sec.get("PROVIDES", []) if p.strip()]
        records[package] = {
            "version": (sec.get("VERSION") or [""])[0],
            "size": int(raw_size) if raw_size.strip().isdigit() else (None if name is not None else 0),
            "reason": (sec.get("REASON") or ["0"])[0],
            "raw_depends": raw_deps,
            "depends": [dep_name(d) for d in raw_deps],
            "raw_provides": raw_provs,
            "provides": [re.split(r"[<>=]", p, maxsplit=1)[0] for p in raw_provs],
            "path": entry_dir,
        }
        if name is not None:
            break
    return records


def load_local_db_graph(db_path="/var/lib/pacman/local"):
    """(name -> depends, provides -> [providers], explicitly installed names) of a local pacman DB."""
    packages, provides_map, explicit_set = {}, {}, set()
    for name, rec in local_db_records(db_path).items():
        packages[name] = rec["depends"]
        for p in [name, *rec["provides"]]:
            provides_map.setdefault(p, []).append(name)
        if rec["reason"] == "0":  # pacman omits %REASON% for an explicitly installed package
            explicit_set.add(name)
    return packages, provides_map, explicit_set


def transitive_closure(roots, packages, provides_map, extra_deps=None):
    """Compute transitive dependency closure of roots over (packages, provides_map).

    extra_deps: optional mapping {pkg: iterable of extra dependency names} (e.g. active kernel headers for dkms).
    Returns the set of installed package names reachable from roots.
    """
    root_set = set(roots)
    visited = set()
    stack = [pkg for pkg in root_set if pkg in packages]
    while stack:
        curr = stack.pop()
        if curr in visited or curr not in packages:
            continue
        visited.add(curr)
        deps = list(packages.get(curr, ()))
        if extra_deps and curr in extra_deps:
            deps.extend(extra_deps[curr])
        for dep in deps:
            if dep in packages:
                real_dep = dep
            else:
                provs = provides_map.get(dep, ())
                chosen = [p for p in provs if p in root_set or p in visited]
                real_dep = chosen[0] if chosen else (sorted(provs)[0] if provs else None)
            if real_dep and real_dep in packages and real_dep not in visited:
                stack.append(real_dep)
    return visited


def installed_pkg_version(name, db_path="/var/lib/pacman/local"):
    return local_db_records(db_path, name=name).get(name, {}).get("version", "")


def package_files(name, roots):
    """Files and corresponding root from the first database with this package."""
    for root in roots:
        record = local_db_records(os.path.join(root, "var/lib/pacman/local"), name=name, strict=True).get(name)
        if record:
            return [(root, path) for path in parse_desc_file(os.path.join(record["path"], "files")).get("FILES", [])]
    return []


def place_file(source, target):
    """Copy source over target by rename, so a reader never sees half a file.
    The copy is 0644 and keeps source's time: pacman's next refresh compares it
    with the mirror's (merge)."""
    source_s, target_s = os.fspath(source), os.fspath(target)
    temporary = target_s + ".locachy-new"
    shutil.copyfile(source_s, temporary)
    os.chmod(temporary, 0o644)
    st = os.stat(source_s)
    os.utime(temporary, ns=(st.st_atime_ns, st.st_mtime_ns))
    os.replace(temporary, target_s)


def place_db_with_sig(source_db, target_db):
    """Replace target_db (and its .sig, if present alongside source_db) safely:
    old signature removed first, database replaced, then new signature copied."""
    source_s, target_s = os.fspath(source_db), os.fspath(target_db)
    sig_src, sig_dst = source_s + ".sig", target_s + ".sig"
    Path(sig_dst).unlink(missing_ok=True)
    place_file(source_s, target_s)
    if os.path.isfile(sig_src) and not os.path.islink(sig_src):
        place_file(sig_src, sig_dst)


def published_mismatch(sync, config, record_path=RECORD):
    """None when each repository database of config in sync is the one LOCachy
    published (or nothing is recorded yet), else what differs. Fails closed if
    the check errors."""
    try:
        data = locachy_config.read_json(record_path, locachy_config.RAISE_IF_MISSING)
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as e:
        return f"the record of published repository databases is unreadable ({e})"
    try:
        for name in (repo + ".db" for repo in repositories(config)):
            db = os.path.join(sync, name)
            if os.path.isfile(db) and data.get(name) != locachy_config.sha256_file(db):
                return f"{name} is not the database LOCachy published"
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as e:
        return f"the published repository databases cannot be checked ({e})"
    return None


def entries(db, tree):
    """A repository database unpacked into tree: {entry directory: (name, version)}.
    An entry without both fields is left in the tree and never removed.
    The entries' owners are not restored: they mean nothing to pacman, and root
    in a user namespace cannot set the uid a repository recorded (1000)."""
    os.makedirs(tree)
    subprocess.run(["bsdtar", "--no-same-owner", "-xf", db, "-C", tree], check=True)
    found = {}
    for entry in sorted(os.listdir(tree)):
        desc = os.path.join(tree, entry, "desc")
        if os.path.isfile(desc):
            sec = parse_desc_file(desc)
            if sec.get("NAME") and sec.get("VERSION"):
                found[entry] = (sec["NAME"][0], sec["VERSION"][0])
    return found


def merge(source, target, repos):
    """Write the sync directory target from source, as the rule resolves it.
    Each database is replaced by rename. A rewritten database loses its
    signature before it is put in place, and a copied one gets its signature
    after it, so a reader never pairs a database with another's signature.
    Databases of repositories no longer listed are removed.
    Returns {repository: (kept, removed)}."""
    source, target = os.path.abspath(source), os.path.abspath(target)
    os.makedirs(target, mode=0o755, exist_ok=True)
    work = tempfile.mkdtemp(prefix=".locachy-stack-", dir=os.path.dirname(target))
    try:
        layers = [(repo, entries(db, os.path.join(work, repo))) for repo in repos
                  if os.path.isfile(db := os.path.join(source, repo + ".db"))]
        # Newest version across layers wins; exact ties stay in the higher (earlier) layer.
        best = {}
        for repo, found in layers:
            for name, version in found.values():
                held = best.get(name)
                if held is None or vercmp(version, held[1]) > 0:
                    best[name] = (repo, version)
        summary, written = {}, set()
        for repo, found in layers:
            db, out = os.path.join(source, repo + ".db"), os.path.join(target, repo + ".db")
            losing = sorted(e for e, (name, _) in found.items() if best[name][0] != repo)
            summary[repo] = (len(found) - len(losing), len(losing))
            written.update((repo + ".db", repo + ".db.sig"))
            if losing:
                tree = os.path.join(work, repo)
                for entry in losing:
                    shutil.rmtree(os.path.join(tree, entry))
                db = os.path.join(work, repo + ".db")  # rewritten, with no signature beside it
                subprocess.run(["bsdtar", "-czf", db, "-C", tree, "-T", "-"],
                               input="".join(e + "\n" for e in sorted(os.listdir(tree))),
                               text=True, check=True)
                # Time 0. pacman's refresh downloads a database only when the
                # mirror's is newer than the file, and for one that is not newer
                # still fetches a signature the file lacks: the original's, which
                # this rewritten database never matches, and every later pacman
                # command fails on it. Older than any mirror, a plain pacman -Sy
                # downloads it again whole, with its signature (and the record
                # then tells locachy-pacman-guard it was replaced).
                os.utime(db, (0, 0))
            # Unchanged, the database and its signature go over as they are; in
            # place (source and target the same), there is nothing to copy.
            if os.path.abspath(db) != os.path.abspath(out):
                place_db_with_sig(db, out)
        for name in os.listdir(target):
            # A copy an interrupted merge left, and databases of repositories
            # no longer listed.
            if name.endswith(".locachy-new") or (
                    name.endswith((".db", ".db.sig")) and name not in written):
                Path(target, name).unlink(missing_ok=True)
        return summary
    finally:
        shutil.rmtree(work, ignore_errors=True)


def record(sync, path=RECORD):
    """Note the sha256 of each repository database in sync, as LOCachy published it."""
    data = {name: locachy_config.sha256_file(os.path.join(sync, name)) for name in sorted(os.listdir(sync))
            if name.endswith(".db") and os.path.isfile(os.path.join(sync, name))}
    locachy_config.write_json_atomic(path, data, indent=1, locked=False)


def pacman_conf_sections(text):
    """Return ordered (name, raw text) pairs, including the unnamed preamble."""
    parts = re.split(r"(?m)^([^\S\n]*\[([^\]#\n]+)\][^\S\n]*(?:#.*)?$)", text)
    return [(None, parts[0]), *((name.strip(), header + body)
                               for header, name, body in zip(parts[1::3], parts[2::3], parts[3::3]))]


def rewrite_pacman_conf_sections(text, *, drop=(), extra_sections=(), inject_options=()):
    """Rewrite top-level sections without expanding Include directives.

    drop takes section names (None for the preamble), or maps section names to
    case-insensitive directive names to remove (a None value drops the section).
    inject_options takes directive lines for [options] or maps existing section
    names to appended directives. extra_sections inserts complete section blocks
    after [options]. Unedited lines are kept verbatim.
    """
    drop = ({name: None if keys is None else {key.lower() for key in keys}
             for name, keys in drop.items()} if isinstance(drop, Mapping) else dict.fromkeys(drop))
    inject = dict(inject_options) if isinstance(inject_options, Mapping) else {"options": inject_options}
    extra_sections = tuple(extra_sections)
    out = []
    for name, block in pacman_conf_sections(text):
        keys = drop.get(name, ())
        if keys is None:
            continue
        if keys:
            block = "".join(line for line in block.splitlines(keepends=True)
                            if line.partition("#")[0].partition("=")[0].strip().lower() not in keys)
        out.append(block)
        additions = (*inject.pop(name, ()), *(extra_sections if name == "options" else ()))
        if name == "options":
            extra_sections = ()
        if additions:
            if block and not block.endswith("\n"):
                out.append("\n")
            out.extend(part if part.endswith("\n") else part + "\n" for part in additions)
    if extra_sections:
        raise ValueError("pacman configuration needs [options] before inserting repositories")
    return "".join(out)


def _write_fallback_config(src_config, dst_config, overrides):
    """Copy pacman.conf, replacing Server/Include lines only in overridden repo sections."""
    text = Path(src_config).read_text(encoding="utf-8", errors="replace")
    rewritten = rewrite_pacman_conf_sections(text, drop=dict.fromkeys(overrides, ("Server", "Include")),
                                             inject_options={repo: [f"Server = {url}" for url in urls]
                                                             for repo, urls in overrides.items()})
    Path(dst_config).write_text(rewritten, encoding="utf-8")
    os.chmod(dst_config, 0o644)


def _fingerprints(directory):
    """{name: [sha256, mtime_ns]} of each regular file in directory, None for
    any other entry; {} when there is no such directory."""
    try:
        names = sorted(os.listdir(directory))
    except FileNotFoundError:
        return {}
    found = {}
    for name in names:
        path = os.path.join(directory, name)
        found[name] = ([locachy_config.sha256_file(path), os.stat(path).st_mtime_ns]
                       if os.path.isfile(path) and not os.path.islink(path) else None)
    return found


def fetch_merged(config, dbpath, *, raw_dir=None, net=None, timeout=None,
                 disable_sandbox_filesystem=False, repos=None,
                 local_db=None, gpgdir=None, show_output=False, merge_view=None):
    """Refresh private raw databases in a fresh staging directory, then merge;
    keep the raw view.

    Staged first: each NAME.db (with its NAME.db.sig) exactly as the last
    merge's record (stack-merge.json beside raw/sync) has it, bytes and mirror
    time; never a .part or unrecorded file. pacman -Sy (not -Syy) then fetches
    a database only when the mirror's is newer (If-Modified-Since) and verifies
    every one, a kept one against the signature the mirror serves now. A
    repository that fails verification with its kept copy is fetched again
    whole; one whose fetched database has an invalid PGP signature (libalpm
    does not fall back) is retried visibly on its next mirror(s), SigLevel
    unchanged. When the databases, repositories, this module and the merged
    view all match the record, the merge is skipped. merge_view must merge
    raw/sync into dbpath/sync over the repositories of repos or config, as
    merge_linked does.
    """
    raw = os.fspath(raw_dir) if raw_dir is not None else os.path.join(dbpath, "raw")
    raw_sync, raw_local = os.path.join(raw, "sync"), os.path.join(raw, "local")
    target, local = os.path.join(dbpath, "sync"), os.path.join(dbpath, "local")
    os.makedirs(raw_sync, mode=0o755, exist_ok=True)
    if local_db is None:
        for path in (raw_local, local):
            os.makedirs(path, mode=0o755, exist_ok=True)
            if os.path.islink(path):
                raise RuntimeError(f"{path} is not a private local database directory")
    elif not os.path.lexists(raw_local):
        os.symlink(local_db, raw_local)
    elif not os.path.islink(raw_local) or os.path.realpath(raw_local) != os.path.realpath(local_db):
        raise RuntimeError(f"{raw_local} is not the checked view's local database link")

    refreshed = repositories(config)
    order = list(repos) if repos is not None else refreshed
    record_path = os.path.join(raw, "stack-merge.json")
    try:
        known = locachy_config.read_json(record_path, {})
    except (OSError, ValueError) as e:
        print(f"locachy-stack: {record_path} is unreadable ({e}); every database is fetched whole",
              file=sys.stderr, flush=True)
        known = {}
    known = known if isinstance(known, dict) else {}
    vouched = known.get("inputs") if isinstance(known.get("inputs"), dict) else {}

    deadline = (time.monotonic() + timeout) if timeout is not None else None
    stage = tempfile.mkdtemp(prefix=".locachy-sync-", dir=raw)
    try:
        os.chmod(stage, 0o755)
        stage_sync, stage_local = os.path.join(stage, "sync"), os.path.join(stage, "local")
        os.makedirs(stage_sync, mode=0o755, exist_ok=True)
        if local_db is None:
            os.makedirs(stage_local, mode=0o755, exist_ok=True)
        else:
            os.symlink(local_db, stage_local)
        # Staged: the database of each repository pacman refreshes whose pair
        # is the recorded one, with its time.
        present, seeded = _fingerprints(raw_sync), set()
        for repo in refreshed:
            pair = (repo + ".db", repo + ".db.sig")
            if present.get(pair[0]) and all(present.get(name) == vouched.get(name) for name in pair):
                for name in pair:
                    if present.get(name):
                        shutil.copy2(os.path.join(raw_sync, name), os.path.join(stage_sync, name))
                seeded.add(repo)

        active_config = os.fspath(config)
        servers_cache, skipped, rem = {}, {}, timeout
        while True:
            cmd = ["pacman", "-Sy"] + (["--disable-sandbox-filesystem"] if disable_sandbox_filesystem else []) + [
                "--dbpath", stage, "--logfile", "/dev/null", "--config", active_config
            ] + (["--gpgdir", os.fspath(gpgdir)] if gpgdir is not None else [])
            try:
                p = subprocess.run(net(cmd) if net else cmd, stdin=subprocess.DEVNULL, capture_output=True,
                                   text=True, env=dict(os.environ, LC_ALL="C"), timeout=rem)
            except subprocess.TimeoutExpired as e:
                partial = "\n".join(x.decode(errors="replace") if isinstance(x, bytes) else x
                                    for x in (e.stdout, e.stderr) if x).strip()
                raise RuntimeError(f"repository refresh timed out after {timeout} s" +
                                   (":\n" + partial if partial else "")) from e
            output = "\n".join(x for x in (p.stdout, p.stderr) if x).strip()
            bad_repos = list(dict.fromkeys(_BAD_DB_SIG_RE.findall(output)))
            if p.returncode == 0 and not bad_repos:
                break
            # A kept copy that does not verify (the mirror's signature is for another
            # database, a key changed) is dropped and fetched from the same mirror.
            kept = [repo for repo in bad_repos if repo in seeded]
            advanced = []
            for repo in bad_repos:
                if repo in seeded:
                    continue
                if repo not in servers_cache:
                    servers_cache[repo] = pacman_conf_values(config, "--repo", repo, "Server", check=False)
                urls = servers_cache[repo]
                used = skipped.get(repo, 0)
                if used < _MAX_SIG_FALLBACKS and used + 1 < len(urls):
                    skipped[repo] = used + 1
                    advanced.append((repo, urls[used], urls[used + 1]))
            if not (kept or advanced) or (deadline is not None and time.monotonic() >= deadline):
                raise RuntimeError("repository refresh failed" +
                                   (":\n" + output if output else f" (pacman exit {p.returncode})"))
            for repo in kept:
                print(f"locachy-stack: {repo}: did not verify with the copy kept from the last refresh in place; "
                      "fetching it again whole", file=sys.stderr, flush=True)
            for repo, bad_url, next_url in advanced:
                print(f"locachy-stack: {repo}: PGP signature invalid on {bad_url}; retrying with {next_url}",
                      file=sys.stderr, flush=True)
            for repo in kept + [repo for repo, _, _ in advanced]:
                seeded.discard(repo)
                for suffix in (".db", ".db.sig"):
                    Path(stage_sync, repo + suffix).unlink(missing_ok=True)
            for name in os.listdir(stage_sync):
                if name.endswith(".part"):
                    Path(stage_sync, name).unlink(missing_ok=True)
            if advanced:
                active_config = os.path.join(stage, "pacman-retry.conf")
                _write_fallback_config(config, active_config,
                                       {r: servers_cache[r][n:] for r, n in skipped.items()})
            # A retry has what is left of the one timeout.
            rem = None if deadline is None else max(1.0, deadline - time.monotonic())

        if output and show_output:
            print(output, file=sys.stderr, flush=True)
        staged_dbs = [name for name in sorted(os.listdir(stage_sync))
                      if name.endswith(".db") and os.path.isfile(os.path.join(stage_sync, name))]
        if not staged_dbs:
            raise RuntimeError("repository refresh returned success but no repository databases were written")
        if local_db is None and (marker := Path(stage_local, "ALPM_DB_VERSION")).is_file():
            # Only the database format marker belongs in these empty lookup views.
            data = marker.read_bytes()
            for directory in (raw_local, local):
                locachy_config.atomic_write_bytes(Path(directory, marker.name), data)
        written = set()
        for name in staged_dbs:
            place_db_with_sig(os.path.join(stage_sync, name), os.path.join(raw_sync, name))
            written.update((name, name + ".sig"))
        for name in os.listdir(raw_sync):
            if name.endswith((".db", ".db.sig", ".part", ".locachy-new")) and name not in written:
                Path(raw_sync, name).unlink(missing_ok=True)
    finally:
        shutil.rmtree(stage, ignore_errors=True)

    # The record is of one complete merge (its inputs and output), replaced only
    # after another completes: a failed or interrupted one leaves no match.
    inputs, code = _fingerprints(raw_sync), locachy_config.sha256_file(os.path.realpath(__file__))
    linked = local_db is None or (os.path.islink(local) and os.readlink(local) == local_db)
    if (linked and known.get("code") == code and known.get("repos") == order and known.get("inputs") == inputs
            and known.get("outputs") == _fingerprints(target)):
        return
    if merge_view is not None:
        merge_view()
    elif local_db is not None:
        merge_linked(raw_sync, dbpath, local_db, config, order)
    else:
        merge(raw_sync, target, order)
    locachy_config.write_json_atomic(record_path, {"code": code, "repos": order, "inputs": inputs,
                                                   "outputs": _fingerprints(target)}, locked=False)


def merge_linked(raw_sync, dbpath, local_db, config, repos=None):
    """Merge raw_sync into dbpath/sync and keep dbpath/local linked to local_db."""
    os.makedirs(dbpath, mode=0o755, exist_ok=True)
    local = os.path.join(dbpath, "local")
    if not (os.path.islink(local) and os.readlink(local) == local_db):
        if os.path.islink(local) or os.path.isfile(local):
            os.unlink(local)
        elif os.path.isdir(local):
            os.rmdir(local)  # only ever empty: nothing is written through it
        os.symlink(local_db, local)
    return merge(raw_sync, os.path.join(dbpath, "sync"), repos if repos is not None else repositories(config))


def keyring_packages(db_path="/var/lib/pacman", keyrings_dir="/usr/share/pacman/keyrings", *,
                     available=None) -> list[str]:
    """Find installed owners of regular *.gpg files, sorted and optionally filtered by available names."""
    names = None if available is None else set(available)
    if names is not None and not names:
        return []
    kdir = Path(keyrings_dir)
    if not kdir.is_dir():
        return []
    gpg_files = sorted(str(p) for p in kdir.glob("*.gpg") if p.is_file() and not p.is_symlink())
    if not gpg_files:
        return []
    try:
        p = subprocess.run(["pacman", "--dbpath", os.fspath(db_path), "-Qoq", *gpg_files],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           env=dict(os.environ, LC_ALL="C"))
    except FileNotFoundError:
        return []
    # When any queried file is unowned, pacman -Qoq exits 1 while still printing
    # the package names of owned files on stdout.
    return sorted({name for line in (getattr(p, "stdout", None) or "").splitlines()
                   if lsys.PACKAGE_NAME_RE.fullmatch(name := line.strip())
                   and name not in (".", "..") and (names is None or name in names)})


def damaged_keyring_packages(packages, db_path="/var/lib/pacman",
                             keyrings_dir="/usr/share/pacman/keyrings") -> list[str]:
    """Return sorted package names from packages whose files fail pacman -Qkk verification."""
    kdir = os.path.normpath(os.fspath(keyrings_dir))
    damaged = set()
    for pkg in sorted(set(packages)):
        p = subprocess.run(["pacman", "--dbpath", os.fspath(db_path), "-Qkk", pkg],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           env=dict(os.environ, LC_ALL="C"))
        combined = "\n".join(x for x in (p.stdout, p.stderr) if x)
        if p.returncode != 0 or any(
            kdir in line and any(tok in line.lower() for tok in ("missing", "modified", "mismatch", "no such file"))
            for line in combined.splitlines()
        ):
            damaged.add(pkg)
    return sorted(damaged)


def trusted_fingerprints(keyrings_dir="/usr/share/pacman/keyrings") -> list[str]:
    """Return deduplicated 40-hex uppercase fingerprints from regular *-trusted files in keyrings_dir."""
    kdir = Path(keyrings_dir)
    if not kdir.is_dir():
        return []
    ordered = {}
    for path in sorted(kdir.glob("*-trusted")):
        if not path.is_file() or path.is_symlink():
            continue
        for raw_line in path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            fpr = line.split(":", 1)[0].strip()
            if _FPR40_RE.fullmatch(fpr):
                ordered[fpr.upper()] = None
    return list(ordered)


def kill_gpg_daemons(homedir):
    """Best-effort shutdown of agents holding a disposable or replaced keyring."""
    with contextlib.suppress(OSError, subprocess.SubprocessError):
        subprocess.run(["gpgconf", "--homedir", os.fspath(homedir), "--kill", "all"],
                       stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       timeout=30)


def rebuild_gpgdir(gpgdir, keyrings_dir="/usr/share/pacman/keyrings", *, net=None, refresh=True,
                   lock_db="/var/lib/pacman", refresh_timeout=90) -> list[str]:
    """Build a fresh pacman gpgdir in a sibling staging directory and atomically swap it in."""
    kdir = Path(keyrings_dir)
    gpgs = sorted(p for p in kdir.glob("*.gpg") if p.is_file() and not p.is_symlink()) if kdir.is_dir() else []
    if not gpgs:
        raise RuntimeError(f"no keyring (*.gpg) files found in {kdir}")
    keyring_names = [p.stem for p in gpgs]

    target = os.path.abspath(os.fspath(gpgdir))
    parent = os.path.dirname(target)
    os.makedirs(parent, mode=0o755, exist_ok=True)
    stage = tempfile.mkdtemp(prefix=".gnupg.locachy-new-", dir=parent)
    os.chmod(stage, 0o755)
    env = dict(os.environ, LC_ALL="C")

    def run_pk(args, *, timeout=180):
        p = subprocess.run(["pacman-key", "--gpgdir", stage, *args],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True,
                           env=env, timeout=timeout)
        if p.returncode != 0:
            detail = "\n".join(x for x in (p.stdout, p.stderr) if x).strip()
            raise RuntimeError(f"pacman-key {' '.join(args)} failed (exit {p.returncode})" +
                               (f":\n{detail[-1000:]}" if detail else ""))

    try:
        run_pk(["--init"], timeout=120)
        run_pk(["--populate-from", os.fspath(kdir), "--populate"], timeout=180)
        if refresh:
            fprs = trusted_fingerprints(kdir)
            if fprs:
                cmd = (net or (lambda c: c))(["pacman-key", "--gpgdir", stage, "--refresh-keys", *fprs])
                try:
                    p = subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                       env=env, timeout=refresh_timeout)
                    if p.returncode != 0:
                        detail = "\n".join(x for x in (p.stdout, p.stderr) if x).strip()
                        print(f"locachy-stack: key refresh failed (exit {p.returncode}); "
                              f"keeping locally populated keyring" +
                              (f": {detail[-500:]}" if detail else ""),
                              file=sys.stderr, flush=True)
                except (OSError, subprocess.TimeoutExpired) as e:
                    print(f"locachy-stack: key refresh did not finish ({e}); "
                          f"keeping locally populated keyring",
                          file=sys.stderr, flush=True)
        kill_gpg_daemons(stage)
        for sock in Path(stage).glob("S.*"):
            sock.unlink(missing_ok=True)
        os.chmod(stage, 0o755)
        for fname in ("pubring.gpg", "pubring.kbx", "trustdb.gpg", "gpg.conf", "gpg-agent.conf"):
            fpath = os.path.join(stage, fname)
            if os.path.isfile(fpath) and not os.path.islink(fpath):
                os.chmod(fpath, 0o644)

        if lock_db and os.path.isdir(lock_db):
            import locachy_transaction
            lock_ctx = locachy_transaction.real_database_lock(lock_db)
        else:
            lock_ctx = contextlib.nullcontext()
        with lock_ctx:
            if os.path.isdir(target):
                kill_gpg_daemons(target)
            backup = None
            if os.path.lexists(target):
                backup = os.path.join(parent, f".gnupg.locachy-old-{os.getpid()}")
                lsys.remove_path(backup)
                os.replace(target, backup)
            try:
                os.replace(stage, target)
            except BaseException:
                if backup is not None and os.path.lexists(backup) and not os.path.lexists(target):
                    os.replace(backup, target)
                raise
            if backup is not None:
                shutil.rmtree(backup, ignore_errors=True)
        return keyring_names
    finally:
        if os.path.lexists(stage):
            kill_gpg_daemons(stage)
            shutil.rmtree(stage, ignore_errors=True)


def main(argv):
    parser = argparse.ArgumentParser(prog="locachy_stack.py")
    lsys.add_subcommands(parser.add_subparsers(dest="command", required=True), {
        "merge": dict(help="write a sync directory resolved newest-first",
                      args=(("--config", dict(required=True)),
                            ("--from", dict(dest="source", required=True)),
                            ("--to", dict(dest="target", required=True)))),
        "record": dict(help="note the databases of a published sync directory",
                       args=(("--sync", dict(required=True)), ("--file", dict(default=RECORD)))),
    })
    args = parser.parse_args(argv[1:])
    try:
        if args.command == "merge":
            for repo, (kept, removed) in merge(args.source, args.target, repositories(args.config)).items():
                print(f"locachy-stack: {repo}: {kept} packages, {removed} left to another layer")
        else:
            record(args.sync, args.file)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as e:
        print(f"locachy-stack: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
