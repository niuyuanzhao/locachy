"""AUR metadata lookup only; package recipes are never evaluated here."""
import json
from pathlib import Path
import os
import re
import subprocess
import sys
from urllib.parse import quote, urlencode

if __name__ == "__main__":
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(Path(__file__).resolve().parent))

import locachy_upstream as upstream

AUR = "https://aur.archlinux.org"
DEP_FIELDS = ("depends", "makedepends", "checkdepends")
RPC_DEP_FIELDS = ("Depends", "MakeDepends", "CheckDepends")


def fetch(url, net=None):
    import locachy_network
    cmd = locachy_network.https_argv(
        url, max_time=30, max_bytes=upstream.MAX_FILE_BYTES,
        netns_policy=net, drop=os.geteuid() == 0,
    )
    result = subprocess.run(cmd, capture_output=True, text=True, cwd="/", timeout=40)
    if result.returncode:
        raise RuntimeError(f"the AUR did not answer: {result.stderr.strip() or result.returncode}")
    return result.stdout


def rpc_info(names, *, strict=False, net=None, get=None):
    names = sorted(set(names))
    answers = []
    for i in range(0, len(names), 100):
        batch = names[i:i + 100]
        query = urlencode([("arg[]", name) for name in batch])
        url = f"{AUR}/rpc/v5/info?{query}"
        data = json.loads(get(url) if get else fetch(url, net))
        results = data.get("results") if isinstance(data, dict) else None
        if not isinstance(results, list) or data.get("type") == "error":
            reason = data.get("error", "missing results") if isinstance(data, dict) else "not an object"
            raise RuntimeError(f"invalid AUR RPC reply: {reason}")
        for pkg in results:
            if not isinstance(pkg, dict) or pkg.get("Name") not in batch:
                raise RuntimeError("invalid name or package base in the AUR RPC reply")
        missing = set(batch) - {pkg["Name"] for pkg in results}
        if strict and missing:
            raise RuntimeError("the AUR returned no recipe for: " + ", ".join(sorted(missing)))
        answers.extend(results)
    return answers


def dependency_closure(roots, policy, *, strict=False):
    """policy(dep) returns (AUR name, recurse) or None for satisfied deps.

    Traverse each name once, then propagate root provenance over the graph so
    shared and cyclic dependencies keep every requesting package.
    """
    packages, edges, looked_up = {}, {}, set()
    todo = set(roots)
    while todo:
        batch = todo - looked_up
        looked_up.update(batch)
        todo = set()
        for pkg in rpc_info(batch, strict=strict):
            name = pkg["Name"]
            if not upstream.NAME_RE.fullmatch(pkg.get("PackageBase", "")):
                raise RuntimeError(f"{name}: invalid AUR package base")
            packages[name] = pkg
            deps = edges[name] = set()
            for field in RPC_DEP_FIELDS:
                for dep in pkg.get(field, []):
                    pick = policy(dep)
                    if pick:
                        child, recurse = pick
                        deps.add(child)
                        if recurse:
                            todo.add(child)
    provenance = {name: set(names) for name, names in roots.items()}
    todo = set(roots)
    while todo:
        name = todo.pop()
        for dep in edges.get(name, ()):
            owners = provenance.setdefault(dep, set())
            if provenance[name] - owners:
                owners.update(provenance[name])
                todo.add(dep)
    return packages, provenance


def pacman_found(action, dep, view=()):
    if view and action == "-T":
        return False  # installation: no live installed packages satisfy a target dependency
    opts = ("--config", view[0], "--dbpath", view[1]) if view else ()
    return subprocess.run(["pacman", *opts, action, "--", dep], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def dependency_name(dep):
    return re.split(r"[<>=]", dep, maxsplit=1)[0]


def show_keys(base, owners, fields, metadata):
    def shown(value):
        return "".join(c for c in value if c.isprintable() and not c.isspace())[:300] or "-"

    signed = [shown(value) for key, values in fields.items() if re.fullmatch(r"source(_[A-Za-z0-9_]+)?", key)
              for value in values if re.search(r"\.(sig|asc|sign)$|[?&]signed$", value)]
    for key in fields.get("validpgpkeys", []):
        print(base, key, ",".join(sorted(owners)), shown(metadata.get("url", ["-"])[0]), " ".join(signed) or "-")


def keys(names, view=()):
    local = {}
    if view:
        from tempfile import TemporaryDirectory
        config, db, source = view
        source = Path(source)
        roots = {}
        for name in names:
            path = source / "pkgbuilds" / name
            if (path / "upstream.json").is_file() and not upstream.is_git_tracked(path):
                package = json.loads((path / "upstream.json").read_text())["package"]
                # Raw extra preserves the stable authority even if optimized wins.
                details = subprocess.run(["pacman", "--config", config, "--dbpath", str(Path(db).parent / "raw"),
                                   "-Si", "extra/" + package], check=True, capture_output=True, text=True,
                                  env=dict(os.environ, LC_ALL="C")).stdout
                version = re.search(r"^Version\s*:\s*(\S+)", details, re.M)
                if not version:
                    raise RuntimeError("no stable metadata for tracked package: " + name)
                with TemporaryDirectory(prefix="locachy-key-recipe-") as state:
                    lock = upstream.prepare_candidate(name, path, "extra", version[1], state, stable_version=version[1])
                    local[name] = upstream.read_srcinfo((lock.parent / "upstream/.SRCINFO").read_bytes())
            elif not pacman_found("-Sp", name, view):
                roots.setdefault(name, set()).add(name)
        for name, fields in sorted(local.items()):
            show_keys(name, [name], fields, fields)
            for kind in DEP_FIELDS:
                for dep in fields.get(kind, []) + fields.get(kind + "_x86_64", []):
                    if not pacman_found("-Sp", dep, view):
                        roots.setdefault(dependency_name(dep), set()).add(name)
    else:
        roots = {name: {name} for name in names}
    packages, owners = dependency_closure(roots, lambda dep: (dependency_name(dep), True)
                                         if not any(pacman_found(a, dep, view) for a in ("-T", "-Sp")) else None,
                                         strict=bool(view))
    bases = {}
    for name, pkg in packages.items():
        bases.setdefault(pkg["PackageBase"], set()).update(owners[name])
    for base, needed in sorted(bases.items()):
        text = fetch(f"{AUR}/cgit/aur.git/plain/.SRCINFO?h={quote(base)}")
        show_keys(base, needed, upstream.read_srcinfo(text), upstream.read_srcinfo(text.partition("\npkgname = ")[0]))


def patched(patch_dir, mode, names):
    patches = {path.stem for path in Path(patch_dir).glob("*.sed")}
    if mode == "asked":
        need = patches.intersection(names)
    else:
        def policy(dep):
            name = dependency_name(dep)
            if not pacman_found("-T", dep) and (name in patches or not pacman_found("-Sp", dep)):
                return name, name not in patches
            return None

        _, dependencies = dependency_closure({name: {name} for name in names}, policy)
        need = patches.intersection(dependencies.keys() - set(names))
    for pkg in rpc_info(need, strict=True):
        base = pkg.get("PackageBase", "")
        if not upstream.NAME_RE.fullmatch(base):
            raise RuntimeError(f"{pkg['Name']}: invalid AUR package base")
        print(pkg["Name"], base)


if __name__ == "__main__":
    action, *args = sys.argv[1:]
    try:
        if action == "keys" and args:
            if args[0] == "--installation-db":
                keys(args[4:], args[1:4])
            else:
                keys(args)
        elif action == "patched" and len(args) >= 3 and args[1] in ("asked", "deps"):
            patched(args[0], args[1], args[2:])
        else:
            raise ValueError(f"unknown action: {action}")
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"locachy-aur: {error}")
