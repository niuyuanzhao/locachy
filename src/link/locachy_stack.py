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

record() notes the databases LOCachy published to the host. check() tells
locachy-pacman-guard when a pacman -Sy typed by hand has replaced them with the
raw ones, on which pacman resolves the stack first-repository-first.

  python3 -I locachy_stack.py merge --config FILE --from SYNC_DIR --to SYNC_DIR
  python3 -I locachy_stack.py record --sync SYNC_DIR --file RECORD
"""
import argparse
import ctypes
import ctypes.util
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
# Its sibling helper modules (link/locachy_*.py, installed together) import
# normally wherever this module was loaded from.
_HERE = os.path.dirname(os.path.realpath(__file__))
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)
RECORD = "/var/lib/locachy/sync-published.json"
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


def repositories(config):
    """The repositories of a pacman.conf, in its order (pacman-conf's list)."""
    out = subprocess.run(["pacman-conf", "--config", config, "--repo-list"],
                         check=True, capture_output=True, text=True).stdout
    return [line.strip() for line in out.splitlines() if line.strip()]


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


def local_db_records(db_path="/var/lib/pacman/local", *, name=None, strict=False):
    """Read every installed package entry from a pacman local database directory.

    Returns {name: {version, size, reason, depends, raw_depends, provides, raw_provides, path}}
    where depends/provides have version constraints stripped and raw_* retain exact desc lines.
    """
    records = {}
    if not os.path.isdir(db_path):
        return records
    try:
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
            "depends": [re.split(r"[<>=:]", d, maxsplit=1)[0] for d in raw_deps],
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
    """None when sync matches the published record (or no record exists yet),
    else a description of what differs. Fails closed if the check errors."""
    try:
        return None if not os.path.exists(record_path) else check(sync, repositories(config), record_path)
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as e:
        return f"the published repository databases cannot be checked ({e})"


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
            if not losing:
                # Unchanged: the database and its signature go over as they are.
                # In place (source and target the same), there is nothing to copy.
                if os.path.abspath(db) != os.path.abspath(out):
                    place_file(db, out)
                    if os.path.isfile(db + ".sig"):
                        place_file(db + ".sig", out + ".sig")
                    else:
                        Path(out + ".sig").unlink(missing_ok=True)
                continue
            tree = os.path.join(work, repo)
            for entry in losing:
                shutil.rmtree(os.path.join(tree, entry))
            rewritten = os.path.join(work, repo + ".db")
            subprocess.run(["bsdtar", "-czf", rewritten, "-C", tree, "-T", "-"],
                           input="".join(e + "\n" for e in sorted(os.listdir(tree))),
                           text=True, check=True)
            # Time 0. pacman's refresh downloads a database only when the
            # mirror's is newer than the file, and for one that is not newer
            # still fetches a signature the file lacks: the original's, which
            # this rewritten database never matches, and every later pacman
            # command fails on it. Older than any mirror, a plain pacman -Sy
            # downloads it again whole, with its signature (and the record
            # then tells locachy-pacman-guard it was replaced).
            os.utime(rewritten, (0, 0))
            Path(out + ".sig").unlink(missing_ok=True)
            place_file(rewritten, out)
        for name in os.listdir(target):
            # A copy an interrupted merge left, and databases of repositories
            # no longer listed.
            if name.endswith(".locachy-new") or (
                    name.endswith((".db", ".db.sig")) and name not in written):
                Path(target, name).unlink(missing_ok=True)
        return summary
    finally:
        shutil.rmtree(work, ignore_errors=True)


def digest(path):
    import locachy_config
    return locachy_config.sha256_file(path)


def record(sync, path=RECORD):
    """Note the sha256 of each repository database in sync, as LOCachy published it."""
    import locachy_config
    data = {name: locachy_config.sha256_file(os.path.join(sync, name)) for name in sorted(os.listdir(sync))
            if name.endswith(".db") and os.path.isfile(os.path.join(sync, name))}
    locachy_config.atomic_write_bytes(path, (json.dumps(data, sort_keys=True, indent=1) + "\n").encode("utf-8"),
                                      mode=0o644)


def fetch_merged(config, dbpath, *, raw_dir=None, net=None, timeout=None,
                 disable_sandbox_filesystem=False, epoch_date=False, repos=None,
                 local_db=None, gpgdir=None, show_output=False, merge_view=None):
    """Refresh private raw databases, then merge; keep the raw view for lookups.

    With a local_db link the raw view must never contain an independent local
    database; merge_view may provide the caller's private merge policy.
    """
    raw = os.fspath(raw_dir) if raw_dir is not None else os.path.join(dbpath, "raw")
    raw_sync, raw_local = os.path.join(raw, "sync"), os.path.join(raw, "local")
    os.makedirs(raw_sync, mode=0o755, exist_ok=True)
    if local_db is None:
        for path in (raw_local, os.path.join(dbpath, "local")):
            os.makedirs(path, mode=0o755, exist_ok=True)
    elif not os.path.lexists(raw_local):
        os.symlink(local_db, raw_local)
    elif not os.path.islink(raw_local) or os.path.realpath(raw_local) != os.path.realpath(local_db):
        raise RuntimeError(f"{raw_local} is not the checked view's local database link")
    if epoch_date:
        # Do not verify an older mirror's signature against retained newer bytes.
        for name in os.listdir(raw_sync):
            if name.endswith((".db", ".db.sig")):
                os.utime(os.path.join(raw_sync, name), (0, 0))
    cmd = ["pacman", "-Sy"] + (["--disable-sandbox-filesystem"] if disable_sandbox_filesystem else []) + [
        "--dbpath", raw, "--logfile", "/dev/null", "--config", os.fspath(config)
    ] + (["--gpgdir", os.fspath(gpgdir)] if gpgdir is not None else [])
    try:
        p = subprocess.run(net(cmd) if net else cmd, stdin=subprocess.DEVNULL, capture_output=True,
                           text=True, env=dict(os.environ, LC_ALL="C"), timeout=timeout)
    except subprocess.TimeoutExpired as e:
        partial = "\n".join(x.decode(errors="replace") if isinstance(x, bytes) else x
                            for x in (e.stdout, e.stderr) if x).strip()
        raise RuntimeError(f"repository refresh timed out after {timeout} s" +
                           (":\n" + partial if partial else "")) from e
    output = "\n".join(x for x in (p.stdout, p.stderr) if x).strip()
    if p.returncode:
        raise RuntimeError("repository refresh failed" + (":\n" + output if output else f" (pacman exit {p.returncode})"))
    if output and show_output:
        print(output, file=sys.stderr, flush=True)
    if not any(name.endswith(".db") for name in os.listdir(raw_sync)):
        raise RuntimeError("repository refresh returned success but no repository databases were written")
    if merge_view is not None:
        return merge_view()
    if local_db is not None:
        raise ValueError("a linked local database requires an explicit merge policy")
    return merge(raw_sync, os.path.join(dbpath, "sync"), repos if repos is not None else repositories(config))


def check(sync, repos, path=RECORD):
    """None when each listed repository's database in sync is the one LOCachy
    published, else what differs."""
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
    except FileNotFoundError:
        return "LOCachy has not published its merged repository databases here yet"
    except (OSError, ValueError) as e:
        return f"the record of published repository databases is unreadable ({e})"
    for repo in repos:
        name = repo + ".db"
        db = os.path.join(sync, name)
        if os.path.isfile(db) and data.get(name) != digest(db):
            return f"{name} is not the database LOCachy published"
    return None


def main(argv):
    import locachy_sys as lsys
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
