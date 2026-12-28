"""AUR metadata lookup only; package recipes are never evaluated here."""
import argparse
import heapq
from itertools import chain
import json
from pathlib import Path
import os
import re
import subprocess
import sys
from urllib.parse import quote, urlencode

sys.dont_write_bytecode = True
_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

import locachy_config  # noqa: E402
import locachy_upstream as upstream  # noqa: E402
import locachy_sys as lsys  # noqa: E402
from locachy_stack import dep_name as dependency_name, repo_info, vercmp  # noqa: E402

AUR = "https://aur.archlinux.org"
DEP_FIELDS = ("depends", "makedepends", "checkdepends")
RPC_DEP_FIELDS = ("Depends", "MakeDepends", "CheckDepends")
PROVIDERS_NEEDED = 4
_DEP_RE = re.compile(r"^([^<>=]+?)(?:(>=|<=|=|>|<)(.+))?$")


class AmbiguousProviderError(RuntimeError):
    """Raised when an AUR capability needs an explicit recorded provider choice."""

    def __init__(self, ambiguous):
        self.ambiguous = [
            (cap, spec, sorted(candidates, key=lambda p: (bool(p.get("OutOfDate")),
                -int(p.get("NumVotes") or 0), -float(p.get("Popularity") or 0.0), p["Name"])), previous)
            for cap, spec, candidates, previous in ambiguous
        ]
        parts = []
        for cap, spec, candidates, previous in self.ambiguous:
            stale = f"recorded '{previous}' no longer satisfies it; " if previous else ""
            parts.append(f"{spec} ({stale}candidates: {', '.join(p['Name'] for p in candidates)})")
        super().__init__("AUR provider choice needed for: " + "; ".join(parts))


def fetch(url, net=None):
    import locachy_network as network
    policy = network.HttpsPolicy(max_time=30, max_bytes=upstream.MAX_FILE_BYTES, cwd="/",
                                 netns_policy=lsys.in_net if net is None and os.geteuid() == 0 else net)
    try:
        return network.fetch_https(url, policy=policy, text=True)
    except network.TransferError as exc:
        raise RuntimeError(f"the AUR did not answer: {exc}") from exc


def read_providers(path=None):
    try:
        raw = locachy_config.read_kv_file(path or locachy_config.AUR_PROVIDERS)
    except OSError:
        return {}
    return {k: v for k, v in raw.items()
            if upstream.NAME_RE.fullmatch(k) and upstream.NAME_RE.fullmatch(v)}


def set_provider(capability, package, path=None):
    if not isinstance(capability, str) or not upstream.NAME_RE.fullmatch(capability):
        raise ValueError(f"invalid AUR capability name: {capability!r}")
    if package is not None and (not isinstance(package, str) or not upstream.NAME_RE.fullmatch(package)):
        raise ValueError(f"invalid AUR package name: {package!r}")
    locachy_config.update(path or locachy_config.AUR_PROVIDERS, {capability: package}, plain=True)


def configured_packages():
    """The packages the app configurations name: a person or a preset has chosen them."""
    import locachy_apps
    return {name for path in Path(locachy_config.APP_CONFIGS).glob("*.conf")
            for name in locachy_apps.packages(locachy_config.read_conf_file(path)).split()}


def chosen_provider(capability, names, choices):
    """Which of names provides capability: the recorded choice, the only one, or the
    only one an app's configuration names. None where a person has to choose."""
    if picked := choices.get(capability):
        return picked if picked in names else None
    left = list(names) if len(names) == 1 else configured_packages().intersection(names)
    return next(iter(left)) if len(left) == 1 else None


def format_provider_choices(ambiguous):
    """AmbiguousProviderError.ambiguous as the choice and option lines clients read."""
    lines = []
    for cap, spec, candidates, previous in ambiguous:
        lines.append(f"AUR provider to choose: {cap} {spec}" + (f" {previous}" if previous else ""))
        for pkg in candidates:
            desc = " ".join(str(pkg.get("Description") or "").split())[:160].replace("\t", " ")
            votes = int(pkg.get("NumVotes") or 0)
            ood = 1 if pkg.get("OutOfDate") else 0
            lines.append(f"AUR provider option: {cap}\t{pkg['Name']}\t{pkg.get('Version', '')}\t{votes}\t{ood}\t{desc}")
    return ("\n".join(lines) + "\n") if lines else ""


def dep_satisfied_by(dep, pkg_name, pkg_version="", provides=()):
    text = dep.strip()
    match = _DEP_RE.fullmatch(text)
    name, op, required = match.groups() if match else (re.split(r"[<>=]", text, maxsplit=1)[0], None, None)
    aliases = ((offered, version) for offered, _, version in (p.partition("=") for p in provides or ()))
    for offered, version in chain(((pkg_name, pkg_version),), aliases):
        if offered != name:
            continue
        if not op:
            return True
        if version:
            candidate = version if "-" in required else version.split("-", 1)[0]
            cmp = vercmp(candidate, required)
            if {">=": cmp >= 0, "<=": cmp <= 0, "=": cmp == 0, ">": cmp > 0, "<": cmp < 0}[op]:
                return True
    return False


def _rpc_results(url, net, get):
    data = json.loads(get(url) if get else fetch(url, net))
    results = data.get("results") if isinstance(data, dict) else None
    if not isinstance(results, list) or data.get("type") == "error":
        reason = data.get("error", "missing results") if isinstance(data, dict) else "not an object"
        raise RuntimeError(f"invalid AUR RPC reply: {reason}")
    return results


def rpc_info(names, *, strict=False, net=None, get=None, by_provides=False):
    if by_provides:
        if len(names) < 2:
            return []
        results = _rpc_results(f"{AUR}/rpc/v5/search/{quote(names, safe='')}?by=provides", net, get)
        return sorted({pkg["Name"] for pkg in results
                       if isinstance(pkg, dict) and isinstance(pkg.get("Name"), str)
                       and upstream.NAME_RE.fullmatch(pkg["Name"])})
    names = sorted(set(names))
    answers = []
    for i in range(0, len(names), 100):
        batch = names[i:i + 100]
        query = urlencode([("arg[]", name) for name in batch])
        results = _rpc_results(f"{AUR}/rpc/v5/info?{query}", net, get)
        for pkg in results:
            if not isinstance(pkg, dict) or pkg.get("Name") not in batch:
                raise RuntimeError("invalid name or package base in the AUR RPC reply")
        missing = set(batch) - {pkg["Name"] for pkg in results}
        if strict and missing:
            raise RuntimeError("the AUR returned no recipe for: " + ", ".join(sorted(missing)))
        answers.extend(results)
    return answers


def resolve_aur_packages(specs, *, exact_roots=(), strict=False, providers=None, known_roots=(), net=None, get=None):
    spec_list = list(dict.fromkeys(specs))
    if not spec_list:
        return {}
    choices = read_providers() if providers is None else dict(providers)
    root_bares = {dependency_name(r) for r in exact_roots}
    provides_cache, to_fetch = {}, set()
    for spec in spec_list:
        bare = dependency_name(spec)
        if not upstream.NAME_RE.fullmatch(bare):
            continue
        to_fetch.add(bare)
        if bare not in root_bares and bare not in provides_cache:
            provides_cache[bare] = rpc_info(bare, net=net, get=get, by_provides=True)
            to_fetch.update(provides_cache[bare])
    info_by_name = {pkg["Name"]: pkg for pkg in rpc_info(to_fetch, net=net, get=get)}
    # An exact root its own package satisfies resolves to it; the providers of
    # any other are looked up as a dependency's are (the second fetch adds only
    # packages not known yet, so it never changes this choice).
    resolved, missing, fallback_fetch = {}, [], set()
    explicit_by_name = {p["Name"]: p for p in known_roots}
    for spec in spec_list:
        bare = dependency_name(spec)
        if bare not in root_bares or not upstream.NAME_RE.fullmatch(bare):
            continue
        pkg = info_by_name.get(bare)
        if pkg and dep_satisfied_by(spec, pkg["Name"], pkg.get("Version", ""), pkg.get("Provides", ())):
            resolved[spec] = pkg
            explicit_by_name[pkg["Name"]] = pkg
        elif bare not in provides_cache:
            provides_cache[bare] = rpc_info(bare, net=net, get=get, by_provides=True)
            fallback_fetch.update(n for n in provides_cache[bare] if n not in info_by_name)
    info_by_name.update((pkg["Name"], pkg) for pkg in rpc_info(fallback_fetch, net=net, get=get))
    explicit_pool = explicit_by_name.values()
    ambiguous = {}
    for spec in spec_list:
        if spec in resolved:
            continue
        bare = dependency_name(spec)
        satisfies = lambda p, s=spec: dep_satisfied_by(s, p["Name"], p.get("Version", ""), p.get("Provides", ()))
        explicit_matches = list(filter(satisfies, explicit_pool))
        if len(explicit_matches) == 1:
            resolved[spec] = explicit_matches[0]
            continue
        candidates = {bare, *provides_cache.get(bare, ())} & info_by_name.keys()
        matches = list(filter(satisfies, (info_by_name[n] for n in candidates)))
        if not matches:
            missing.append(spec)
            continue
        by_name = {p["Name"]: p for p in matches}
        if chosen := chosen_provider(bare, by_name, choices):
            resolved[spec] = by_name[chosen]
        else:
            ambiguous.setdefault(bare, (bare, spec, matches, choices.get(bare, "")))
    if ambiguous:
        raise AmbiguousProviderError(ambiguous.values())
    if strict and missing:
        raise RuntimeError("the AUR returned no recipe for: " + ", ".join(sorted(missing)))
    return resolved


def dependency_closure(roots, policy, *, strict=False, providers=None, exact_roots=None, net=None, get=None):
    """policy(dep) returns (dep spec or AUR name, recurse) or None for satisfied deps.

    Resolve each batch via the AUR (using recorded provider choices where
    needed), traverse each resolved package once, then propagate root
    provenance over the graph so shared and cyclic dependencies keep every
    requesting package.
    """
    choices = read_providers() if providers is None else dict(providers)
    root_exact = set(roots) if exact_roots is None else set(exact_roots)
    packages, raw_edges, spec_to_name, looked_up = {}, {}, {}, set()
    known_roots = {}
    todo = set(roots)
    while todo:
        batch = todo - looked_up
        looked_up.update(batch)
        todo = set()
        if not batch:
            break
        batch_exact = root_exact & batch
        resolved = resolve_aur_packages(
            batch, exact_roots=batch_exact, strict=strict,
            providers=choices, known_roots=known_roots.values(), net=net, get=get,
        )
        for spec, pkg in resolved.items():
            name = pkg["Name"]
            if not upstream.NAME_RE.fullmatch(pkg.get("PackageBase", "")):
                raise RuntimeError(f"{name}: invalid AUR package base")
            if spec in batch_exact:
                known_roots[name] = pkg
            spec_to_name[spec] = name
            if name in packages:
                continue
            packages[name] = pkg
            deps = raw_edges[name] = set()
            for field in RPC_DEP_FIELDS:
                for dep in pkg.get(field, []):
                    pick = policy(dep)
                    if pick:
                        child, recurse = pick
                        deps.add(child)
                        if recurse and child not in looked_up:
                            todo.add(child)
    edges = {name: {spec_to_name.get(child, child) for child in children}
             for name, children in raw_edges.items()}
    provenance = {}
    for root_spec, owners in roots.items():
        key = spec_to_name.get(root_spec, root_spec)
        provenance.setdefault(key, set()).update(owners)
    queue = set(provenance)
    while queue:
        name = queue.pop()
        for dep in edges.get(name, ()):
            owners = provenance.setdefault(dep, set())
            if provenance[name] - owners:
                owners.update(provenance[name])
                queue.add(dep)
    return packages, provenance


def pacman_found(action, dep, view=()):
    if view and action == "-T":
        return False  # installation: no live installed packages satisfy a target dependency
    opts = ("--config", view[0], "--dbpath", view[1]) if view else ()
    return subprocess.run(["pacman", *opts, action, "--", dep], stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0


def in_repositories(names, view):
    """Those of names that pacman could install from view's repositories, asked for all at once."""
    left = sorted(names)
    while left:
        said = lsys.run_english(["pacman", "--config", view[0], "--dbpath", view[1], "-Sp", "--noconfirm", "--", *left])
        if said.returncode == 0:
            return set(left)
        unknown = set(re.findall(r"^error: target not found: (\S+)$", said.stderr, re.M)) & set(left)
        if not unknown:  # something else is wrong with some of them
            return {name for name in left if pacman_found("-Sp", name, view)}
        left = [name for name in left if name not in unknown]
    return set()


def resolve_deps(names, *, providers=None, view=(), include_roots=False, net=None, get=None):
    """Resolve transitive AUR dependencies of names in topological dependency-first order."""
    choices = read_providers() if providers is None else dict(providers)
    roots = {name: {name} for name in names}
    excluded = exact_roots = set() if include_roots else set(names)
    packages, _ = dependency_closure(
        roots,
        lambda dep: (dep, True) if not any(pacman_found(a, dep, view) for a in ("-T", "-Sp")) else None,
        strict=include_roots,
        providers=choices,
        exact_roots=exact_roots,
        net=net,
        get=get,
    )
    root_bases = set() if include_roots else {packages[n]["PackageBase"] for n in names if n in packages}
    nodes = {u for u in packages if u not in excluded and packages[u].get("PackageBase") not in root_bases}
    graph = {u: set() for u in nodes}
    for u in nodes:
        for field in RPC_DEP_FIELDS:
            for dep in packages[u].get(field, []):
                matches = {v for v in nodes if v != u and dep_satisfied_by(
                    dep, v, packages[v].get("Version", ""), packages[v].get("Provides", ()))}
                picked = choices.get(dependency_name(dep))
                graph[u].update({picked} if picked in matches else matches)
    return dependency_order(graph)


def dependency_order(graph, *, first=(), alphabetical_cycles=False):
    """Topological package order, prioritizing ready names in first.

    RPC resolution breaks cycles by fewest unbuilt dependencies. Installed
    rebuilds instead keep the original alphabetical fallback for cycle tails.
    """
    first, followers, ready = set(first), {name: [] for name in graph}, []
    counts = {name: len(dependencies) for name, dependencies in graph.items()}
    for name, dependencies in graph.items():
        for dep in dependencies:
            followers[dep].append(name)
        if not dependencies:
            heapq.heappush(ready, (name not in first, name))
    order = []
    while counts:
        if not ready:
            if alphabetical_cycles:
                return order + sorted(counts)
            name = min(counts, key=lambda n: (counts[n], n))
        else:
            _, name = heapq.heappop(ready)
        counts.pop(name)
        order.append(name)
        for other in followers[name]:
            if other in counts:
                counts[other] -= 1
                if not counts[other]:
                    heapq.heappush(ready, (other not in first, other))
    return order


def show_keys(base, owners, fields, metadata):
    urls = [metadata.get("url", ["-"])[0], *(value for key, values in fields.items()
            if re.fullmatch(r"source(_[A-Za-z0-9_]+)?", key) for value in values
            if re.search(r"\.(sig|asc|sign)$|[?&]signed$", value))]
    source, *signed = ("".join(c for c in value if c.isprintable() and not c.isspace())[:300] or "-"
                       for value in urls)
    for key in filter(None, fields.get("validpgpkeys", [])):
        print(base, key, ",".join(sorted(owners)), source, " ".join(signed) or "-")


def keys(names, view=(), *, providers=None, net=None, get=None):
    local = {}
    exact = set()
    if view:
        from tempfile import TemporaryDirectory
        config, db, source = view
        source = Path(source)
        roots = {}
        recipes = upstream.recipe_inventory(source / "pkgbuilds")
        aliases = upstream.recipe_aliases(recipes)
        found = in_repositories({name for name in names if aliases.get(name, name) not in recipes}, view)
        for name in names:
            recipe_name = aliases.get(name, name)
            path = Path(recipes[recipe_name]) if recipe_name in recipes else None
            if path and (path / "upstream.json").is_file() and not upstream.is_git_tracked(path):
                if recipe_name in local:
                    continue
                package = json.loads((path / "upstream.json").read_text())["package"]
                # Raw extra preserves the stable authority even if optimized wins.
                details = repo_info("extra/" + package, ["--config", config, "--dbpath", str(Path(db).parent / "raw")], check=True)
                if not (version := details.get("Version")):
                    raise RuntimeError("no stable metadata for tracked package: " + recipe_name)
                with TemporaryDirectory(prefix="locachy-key-recipe-") as state:
                    lock = upstream.prepare_candidate(recipe_name, path, "extra", version, state, stable_version=version)
                    local[recipe_name] = upstream.read_srcinfo((lock.parent / "upstream/.SRCINFO").read_bytes())
            elif path:
                # Local recipe tracked from git (provider "git") or plain PKGBUILD:
                # built locally from pkgbuilds/, not an AUR package.
                continue
            elif name not in found:
                roots.setdefault(name, set()).add(name)
                exact.add(name)
        wanted = {}
        for name, fields in sorted(local.items()):
            show_keys(name, [name], fields, fields)
            for kind in DEP_FIELDS:
                for dep in fields.get(kind, []) + fields.get(f"{kind}_{os.uname().machine}", []):
                    if dependency_name(dep) not in recipes and dependency_name(dep) not in aliases:
                        wanted.setdefault(dep, set()).add(name)
        found = in_repositories(wanted, view)
        roots.update((dep, needed | roots.get(dep, set())) for dep, needed in wanted.items() if dep not in found)
    else:
        roots = {name: {name} for name in names}
        exact = set(names)
    packages, owners = dependency_closure(
        roots,
        lambda dep: (dep, True) if not any(pacman_found(a, dep, view) for a in ("-T", "-Sp")) else None,
        strict=bool(view), providers=providers, exact_roots=exact, net=net, get=get,
    )
    bases = {}
    for name, pkg in packages.items():
        bases.setdefault(pkg["PackageBase"], set()).update(owners[name])
    for base, needed in sorted(bases.items()):
        url = f"{AUR}/cgit/aur.git/plain/.SRCINFO?h={quote(base)}"
        text = get(url) if get else fetch(url, net)
        show_keys(base, needed, upstream.read_srcinfo(text), upstream.read_srcinfo(text.partition("\npkgname = ")[0]))


def key_file(key, records, recipes, untrusted_path="", *, local_only=False, fetch_upstream=None, get=None, net=None):
    """Return armored PGP key bytes for full fingerprint key from Arch/AUR keys/pgp/<FPR>.asc, or None."""
    key = key.upper()
    if not re.fullmatch(r"[0-9A-F]{40}|[0-9A-F]{64}", key):
        raise ValueError(f"invalid fingerprint: {key}")
    rel = f"keys/pgp/{key}.asc"
    for path in (*sorted(Path(records).glob(f"upstream/*/candidates/*/upstream/{rel}")),
                 *sorted(Path(recipes).glob(f"*/{rel}"))):
        if not path.is_symlink() and path.is_file() and 0 < path.stat().st_size <= upstream.MAX_FILE_BYTES:
            return path.read_bytes()
    if local_only or not untrusted_path:
        return None
    untrusted = Path(untrusted_path)
    if untrusted.is_symlink() or not untrusted.is_file():
        return None
    seen = set()
    for line in untrusted.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split()
        if len(parts) < 2 or parts[1].upper() != key:
            continue
        rec = parts[0]
        if rec in seen or not upstream.NAME_RE.fullmatch(rec):
            continue
        seen.add(rec)
        recipe_dir = Path(recipes) / rec
        if (recipe_dir / "upstream.json").is_file():
            try:
                cfg = upstream._config(rec, recipe_dir, "arch-gitlab")
                url = f"{cfg['api']}/repository/files/{quote(rel, safe='')}/raw?ref=main"
                return (fetch_upstream or upstream.fetch_bytes)(url, max_bytes=upstream.MAX_FILE_BYTES)
            except (upstream.UpstreamError, OSError, RuntimeError):
                continue
        try:
            info = rpc_info([rec], strict=False, net=net, get=get)
            base = info[0].get("PackageBase", rec) if info else rec
            if not upstream.NAME_RE.fullmatch(base):
                continue
            url = f"{AUR}/cgit/aur.git/plain/{rel}?h={quote(base)}"
            data = get(url) if get else fetch(url, net)
            return data.encode("utf-8") if isinstance(data, str) else data
        except (OSError, RuntimeError, ValueError):
            continue
    return None


def patched(patch_dir, mode, names, *, providers=None):
    patches = {path.stem for path in Path(patch_dir).glob("*.sed")}
    if mode == "asked":
        need = patches.intersection(names)
    else:
        _, dependencies = dependency_closure(
            {name: {name} for name in names},
            lambda dep: None if pacman_found("-T", dep) else (
                (name, False) if (name := dependency_name(dep)) in patches else
                None if pacman_found("-Sp", dep) else (dep, True)), providers=providers)
        need = patches.intersection(dependencies.keys() - set(names))
    for pkg in rpc_info(need, strict=True):
        base = pkg.get("PackageBase", "")
        if not upstream.NAME_RE.fullmatch(base):
            raise RuntimeError(f"{pkg['Name']}: invalid AUR package base")
        print(pkg["Name"], base)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog="locachy-aur", allow_abbrev=False)
    sub = parser.add_subparsers(dest="action", required=True)
    names = ("names", {"nargs": "+"})
    lsys.add_subcommands(sub, {
        "keys": dict(args=(("--installation-db", {"nargs": 3}), names)),
        "key-file": dict(args=(("--local-only", {"action": "store_true"}), ("key",), ("records",), ("recipes",),
                               ("untrusted", {"nargs": "?", "default": ""}))),
        "patched": dict(args=(("patch_dir",), ("mode", {"choices": ("asked", "deps")}), names)),
        "resolve-deps": dict(args=(("--include-roots", {"action": "store_true"}), names)),
        "set-provider": dict(args=(("capability",), ("package",))),
        "clear-provider": dict(args=(("capability",),)),
        "providers": {},
    })
    flags = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    flags.add_argument("--providers")
    raw = sys.argv[1:]
    end = raw.index("--") if "--" in raw else len(raw)
    opts, remaining = flags.parse_known_args(raw[:end])
    args = parser.parse_args(remaining + raw[end:])
    try:
        if args.action in ("set-provider", "clear-provider"):
            set_provider(args.capability, getattr(args, "package", None), opts.providers)
        elif args.action == "providers":
            for cap, pkg in sorted(read_providers(opts.providers).items()):
                print(f"{cap}={pkg}")
        else:
            providers = read_providers(opts.providers) if opts.providers is not None else None
            if args.action == "keys":
                keys(args.names, args.installation_db or (), providers=providers)
            elif args.action == "key-file":
                data = key_file(args.key, args.records, args.recipes, args.untrusted, local_only=args.local_only)
                if not data:
                    raise SystemExit(1)
                sys.stdout.buffer.write(data)
            elif args.action == "patched":
                patched(args.patch_dir, args.mode, args.names, providers=providers)
            else:
                for name in resolve_deps(args.names, providers=providers, include_roots=args.include_roots):
                    print(name)
    except AmbiguousProviderError as err:
        sys.stdout.write(format_provider_choices(err.ambiguous))
        sys.stdout.flush()
        for cap, spec, _candidates, previous in err.ambiguous:
            why = (f"recorded choice '{previous}' no longer satisfies {spec}" if previous
                   else f"multiple AUR packages satisfy {spec}")
            print(f"locachy-aur: {why}; record a choice with: locachy-build --set-provider {cap} PACKAGE",
                  file=sys.stderr)
        raise SystemExit(PROVIDERS_NEEDED)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"locachy-aur: {error}")
