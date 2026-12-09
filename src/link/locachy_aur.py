"""AUR metadata lookup only; package recipes are never evaluated here."""
import heapq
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

AUR = "https://aur.archlinux.org"
DEP_FIELDS = ("depends", "makedepends", "checkdepends")
RPC_DEP_FIELDS = ("Depends", "MakeDepends", "CheckDepends")
PROVIDERS_NEEDED = 4
_DEP_RE = re.compile(r"^([^<>=]+?)(?:(>=|<=|=|>|<)(.+))?$")


def _candidate_display_key(pkg):
    return (
        1 if pkg.get("OutOfDate") else 0,
        -int(pkg.get("NumVotes") or 0),
        -float(pkg.get("Popularity") or 0.0),
        pkg["Name"],
    )


class AmbiguousProviderError(RuntimeError):
    """Raised when an AUR capability needs an explicit recorded provider choice."""

    def __init__(self, ambiguous):
        self.ambiguous = [
            (cap, spec, sorted(candidates, key=_candidate_display_key), previous)
            for cap, spec, candidates, previous in ambiguous
        ]
        parts = []
        for cap, spec, candidates, previous in self.ambiguous:
            names = ", ".join(p["Name"] for p in candidates)
            if previous:
                parts.append(f"{spec} (recorded '{previous}' no longer satisfies it; candidates: {names})")
            else:
                parts.append(f"{spec} (candidates: {names})")
        super().__init__("AUR provider choice needed for: " + "; ".join(parts))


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
    locachy_config.set_kv_file(path or locachy_config.AUR_PROVIDERS, {capability: package})


def format_provider_choices(ambiguous):
    lines = []
    for entry in ambiguous:
        cap, spec, candidates = entry[0], entry[1], entry[2]
        previous = entry[3] if len(entry) > 3 else ""
        header = f"AUR provider to choose: {cap} {spec}"
        if previous:
            header += f" {previous}"
        lines.append(header)
        for pkg in candidates:
            desc = " ".join(str(pkg.get("Description") or "").split())[:160].replace("\t", " ")
            votes = int(pkg.get("NumVotes") or 0)
            ood = 1 if pkg.get("OutOfDate") else 0
            lines.append(f"AUR provider option: {cap}\t{pkg['Name']}\t{pkg.get('Version', '')}\t{votes}\t{ood}\t{desc}")
    return ("\n".join(lines) + "\n") if lines else ""


def parse_dep(dep):
    text = dep.strip()
    match = _DEP_RE.fullmatch(text)
    if match:
        return match[1], match[2] or "", match[3] or ""
    return re.split(r"[<>=]", text, maxsplit=1)[0], "", ""


def dependency_name(dep):
    return parse_dep(dep)[0]


def dep_satisfied_by(dep, pkg_name, pkg_version="", provides=()):
    dep_name, op, req_ver = parse_dep(dep)
    versions = [pkg_version] if pkg_name == dep_name else []
    for entry in provides or ():
        p_name, _, p_ver = entry.partition("=")
        if p_name == dep_name:
            versions.append(p_ver)
    if not versions:
        return False
    if not op:
        return True
    import locachy_stack
    for cand in versions:
        if not cand:
            continue
        ver = cand.split("-", 1)[0] if ("-" not in req_ver and "-" in cand) else cand
        cmp = locachy_stack.vercmp(ver, req_ver)
        if {">=": cmp >= 0, "<=": cmp <= 0, "=": cmp == 0, ">": cmp > 0, "<": cmp < 0}[op]:
            return True
    return False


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


def rpc_provides(dep_name, *, net=None, get=None):
    if len(dep_name) < 2:
        return []
    url = f"{AUR}/rpc/v5/search/{quote(dep_name, safe='')}?by=provides"
    data = json.loads(get(url) if get else fetch(url, net))
    results = data.get("results") if isinstance(data, dict) else None
    if not isinstance(results, list) or data.get("type") == "error":
        reason = data.get("error", "missing results") if isinstance(data, dict) else "not an object"
        raise RuntimeError(f"invalid AUR RPC reply: {reason}")
    return sorted({pkg["Name"] for pkg in results
                   if isinstance(pkg, dict) and isinstance(pkg.get("Name"), str)
                   and upstream.NAME_RE.fullmatch(pkg["Name"])})


def resolve_aur_packages(specs, *, exact_roots=(), strict=False, providers=None, known_roots=(), net=None, get=None):
    spec_list = list(dict.fromkeys(specs))
    if not spec_list:
        return {}
    choices = read_providers() if providers is None else dict(providers)
    root_bares = {dependency_name(r) for r in exact_roots}
    provides_cache, to_fetch, info_by_name = {}, set(), {}
    for spec in spec_list:
        bare = dependency_name(spec)
        if not upstream.NAME_RE.fullmatch(bare):
            continue
        to_fetch.add(bare)
        if bare not in root_bares and bare not in provides_cache:
            provides_cache[bare] = rpc_provides(bare, net=net, get=get)
            to_fetch.update(provides_cache[bare])
    for pkg in rpc_info(to_fetch, strict=False, net=net, get=get):
        info_by_name[pkg["Name"]] = pkg
    fallback_fetch = set()
    for spec in spec_list:
        bare = dependency_name(spec)
        if bare not in root_bares or not upstream.NAME_RE.fullmatch(bare):
            continue
        pkg = info_by_name.get(bare)
        if pkg and dep_satisfied_by(spec, pkg["Name"], pkg.get("Version", ""), pkg.get("Provides", ())):
            continue
        if bare not in provides_cache:
            provides_cache[bare] = rpc_provides(bare, net=net, get=get)
            fallback_fetch.update(n for n in provides_cache[bare] if n not in info_by_name)
    for pkg in rpc_info(fallback_fetch, strict=False, net=net, get=get):
        info_by_name[pkg["Name"]] = pkg
    resolved, missing = {}, []
    explicit_by_name = {p["Name"]: p for p in known_roots}
    for spec in spec_list:
        bare = dependency_name(spec)
        if bare in root_bares:
            pkg = info_by_name.get(bare)
            if pkg and dep_satisfied_by(spec, pkg["Name"], pkg.get("Version", ""), pkg.get("Provides", ())):
                resolved[spec] = pkg
                explicit_by_name[pkg["Name"]] = pkg
    explicit_pool = list(explicit_by_name.values())
    ambiguous, seen_ambiguous = [], set()
    for spec in spec_list:
        if spec in resolved:
            continue
        bare = dependency_name(spec)
        explicit_matches = [
            p for p in explicit_pool
            if dep_satisfied_by(spec, p["Name"], p.get("Version", ""), p.get("Provides", ()))
        ]
        if len(explicit_matches) == 1:
            resolved[spec] = explicit_matches[0]
            continue
        candidates = [info_by_name[n] for n in ({bare} | set(provides_cache.get(bare, ()))) if n in info_by_name]
        matches = [p for p in candidates
                   if dep_satisfied_by(spec, p["Name"], p.get("Version", ""), p.get("Provides", ()))]
        if not matches:
            missing.append(spec)
            continue
        by_name = {p["Name"]: p for p in matches}
        picked = choices.get(bare, "")
        if picked:
            if picked in by_name:
                resolved[spec] = by_name[picked]
            elif bare not in seen_ambiguous:
                seen_ambiguous.add(bare)
                ambiguous.append((bare, spec, sorted(matches, key=_candidate_display_key), picked))
        elif len(matches) == 1:
            resolved[spec] = matches[0]
        elif bare not in seen_ambiguous:
            seen_ambiguous.add(bare)
            ambiguous.append((bare, spec, sorted(matches, key=_candidate_display_key), ""))
    if ambiguous:
        raise AmbiguousProviderError(ambiguous)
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


def resolve_deps(names, *, providers=None, view=(), include_roots=False, net=None, get=None):
    """Resolve transitive AUR dependencies of names in topological dependency-first order."""
    choices = read_providers() if providers is None else dict(providers)
    roots = {name: {name} for name in names}
    exact_roots = set() if include_roots else set(names)
    packages, _ = dependency_closure(
        roots,
        lambda dep: (dep, True) if not any(pacman_found(a, dep, view) for a in ("-T", "-Sp")) else None,
        strict=include_roots,
        providers=choices,
        exact_roots=exact_roots,
        net=net,
        get=get,
    )
    excluded = set() if include_roots else set(names)
    root_bases = set() if include_roots else {packages[n]["PackageBase"] for n in names if n in packages}
    nodes = {u for u in packages if u not in excluded and packages[u].get("PackageBase") not in root_bases}
    deps_of = {u: set() for u in nodes}
    rdeps = {u: [] for u in nodes}
    for u in nodes:
        pkg = packages[u]
        for field in RPC_DEP_FIELDS:
            for dep in pkg.get(field, []):
                bare = dependency_name(dep)
                matches = [v for v in nodes if v != u and dep_satisfied_by(
                    dep, v, packages[v].get("Version", ""), packages[v].get("Provides", ()))]
                if not matches:
                    continue
                picked = choices.get(bare)
                targets = [picked] if picked in matches else matches
                for target in targets:
                    if target not in deps_of[u]:
                        deps_of[u].add(target)
                        rdeps[target].append(u)
    in_deg = {u: len(deps_of[u]) for u in nodes}
    ready = [u for u in nodes if in_deg[u] == 0]
    heapq.heapify(ready)
    order, remaining = [], set(nodes)
    while remaining:
        if not ready:
            heapq.heappush(ready, min(remaining, key=lambda u: (in_deg[u], u)))
        u = heapq.heappop(ready)
        if u not in remaining:
            continue
        remaining.remove(u)
        order.append(u)
        for w in rdeps[u]:
            if w in remaining:
                in_deg[w] -= 1
                if in_deg[w] <= 0:
                    heapq.heappush(ready, w)
    return order


def show_keys(base, owners, fields, metadata):
    def shown(value):
        return "".join(c for c in value if c.isprintable() and not c.isspace())[:300] or "-"

    signed = [shown(value) for key, values in fields.items() if re.fullmatch(r"source(_[A-Za-z0-9_]+)?", key)
              for value in values if re.search(r"\.(sig|asc|sign)$|[?&]signed$", value)]
    for key in fields.get("validpgpkeys", []):
        if key:
            print(base, key, ",".join(sorted(owners)), shown(metadata.get("url", ["-"])[0]), " ".join(signed) or "-")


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
        for name in names:
            recipe_name = aliases.get(name, name)
            path = Path(recipes[recipe_name]) if recipe_name in recipes else None
            if path and (path / "upstream.json").is_file() and not upstream.is_git_tracked(path):
                if recipe_name in local:
                    continue
                package = json.loads((path / "upstream.json").read_text())["package"]
                # Raw extra preserves the stable authority even if optimized wins.
                details = subprocess.run(["pacman", "--config", config, "--dbpath", str(Path(db).parent / "raw"),
                                   "-Si", "extra/" + package], check=True, capture_output=True, text=True,
                                  env=dict(os.environ, LC_ALL="C")).stdout
                version = re.search(r"^Version\s*:\s*(\S+)", details, re.M)
                if not version:
                    raise RuntimeError("no stable metadata for tracked package: " + recipe_name)
                with TemporaryDirectory(prefix="locachy-key-recipe-") as state:
                    lock = upstream.prepare_candidate(recipe_name, path, "extra", version[1], state, stable_version=version[1])
                    local[recipe_name] = upstream.read_srcinfo((lock.parent / "upstream/.SRCINFO").read_bytes())
            elif path:
                # Local recipe tracked from git (provider "git") or plain PKGBUILD:
                # built locally from pkgbuilds/, not an AUR package.
                continue
            elif not pacman_found("-Sp", name, view):
                roots.setdefault(name, set()).add(name)
                exact.add(name)
        for name, fields in sorted(local.items()):
            show_keys(name, [name], fields, fields)
            for kind in DEP_FIELDS:
                for dep in fields.get(kind, []) + fields.get(kind + "_x86_64", []):
                    dep_bare = dependency_name(dep)
                    if dep_bare not in recipes and dep_bare not in aliases and not pacman_found("-Sp", dep, view):
                        roots.setdefault(dep, set()).add(name)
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


def patched(patch_dir, mode, names, *, providers=None):
    patches = {path.stem for path in Path(patch_dir).glob("*.sed")}
    if mode == "asked":
        need = patches.intersection(names)
    else:
        def policy(dep):
            name = dependency_name(dep)
            if not pacman_found("-T", dep):
                if name in patches:
                    return name, False
                if not pacman_found("-Sp", dep):
                    return dep, True
            return None

        _, dependencies = dependency_closure({name: {name} for name in names}, policy, providers=providers)
        need = patches.intersection(dependencies.keys() - set(names))
    for pkg in rpc_info(need, strict=True):
        base = pkg.get("PackageBase", "")
        if not upstream.NAME_RE.fullmatch(base):
            raise RuntimeError(f"{pkg['Name']}: invalid AUR package base")
        print(pkg["Name"], base)


def _pop_providers_opt(args):
    providers_path = None
    rest = []
    i = 0
    while i < len(args):
        if args[i] == "--providers":
            if i + 1 >= len(args):
                raise ValueError("--providers requires a path")
            providers_path = args[i + 1]
            i += 2
        elif args[i] == "--":
            rest.extend(args[i:])
            break
        else:
            rest.append(args[i])
            i += 1
    return providers_path, rest


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("locachy-aur: action required")
    action, *raw_args = sys.argv[1:]
    try:
        providers_path, args = _pop_providers_opt(raw_args)
        providers_map = read_providers(providers_path) if providers_path is not None else None
        if action == "keys" and args:
            if args[0] == "--installation-db":
                keys(args[4:], args[1:4], providers=providers_map)
            else:
                keys(args, providers=providers_map)
        elif action == "patched" and len(args) >= 3 and args[1] in ("asked", "deps"):
            patched(args[0], args[1], args[2:], providers=providers_map)
        elif action == "resolve-deps" and args:
            include_roots = False
            while args and args[0].startswith("--"):
                flag = args.pop(0)
                if flag == "--include-roots":
                    include_roots = True
                elif flag == "--":
                    break
                else:
                    raise ValueError(f"unknown option: {flag}")
            if not args:
                raise ValueError("resolve-deps requires package names")
            for name in resolve_deps(args, providers=providers_map, include_roots=include_roots):
                print(name)
        elif action == "set-provider" and len(args) == 2:
            set_provider(args[0], args[1], providers_path)
        elif action == "clear-provider" and len(args) == 1:
            set_provider(args[0], None, providers_path)
        elif action == "providers" and not args:
            for cap, pkg in sorted(read_providers(providers_path).items()):
                print(f"{cap}={pkg}")
        else:
            raise ValueError(f"unknown action: {action}")
    except AmbiguousProviderError as err:
        sys.stdout.write(format_provider_choices(err.ambiguous))
        sys.stdout.flush()
        for cap, spec, _candidates, previous in err.ambiguous:
            if previous:
                print(f"locachy-aur: recorded choice '{previous}' no longer satisfies {spec}; "
                      f"record a choice with: locachy-build --set-provider {cap} PACKAGE", file=sys.stderr)
            else:
                print(f"locachy-aur: multiple AUR packages satisfy {spec}; "
                      f"record a choice with: locachy-build --set-provider {cap} PACKAGE", file=sys.stderr)
        raise SystemExit(PROVIDERS_NEEDED)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"locachy-aur: {error}")
