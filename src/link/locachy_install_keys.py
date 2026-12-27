#!/usr/bin/env python3
"""Source-key and board-kernel preflight with the target's repositories and no target writes.

Only metadata is fetched into a disposable database. locachy-build performs the
same AUR recipe/key lookup as a build, ignoring the live system's installed
packages. No recipe is executed and no source key is fetched or trusted. A
board's own kernel is made ready in the live session, and carried to the target.
"""
import hashlib
import os
from pathlib import Path
import pwd
import re
import shutil
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path[:0] = [d for d in (os.path.dirname(os.path.realpath(__file__)), "/usr/local/lib/locachy") if d not in sys.path]

import locachy_aur  # noqa: E402
import locachy_board as board  # noqa: E402
import locachy_config  # noqa: E402
import locachy_network  # noqa: E402
import locachy_sys as lsys  # noqa: E402

from locachy_transaction import (FINGERPRINT, KEYS_REFUSED, PROVIDERS_NEEDED, package_outputs, print_source_key_report,
                                 refuse_board_key, source_key_report)
PACKAGE = lsys.PACKAGE_NAME_RE
BUILDER = "locachy-builder"
HOME = Path("/var/lib/locachy/builder/home")
CACHYOS_FALLBACK_MIRROR = "https://cdn77.cachyos.org/repo/"
CACHYOS_SIGNING_KEY = "882DCFE48E2051D48E2562ABF3B607488DB35A47"
CACHYOS_KEYSERVERS = ("hkps://keyserver.ubuntu.com", "hkps://keys.openpgp.org")
ALHP_KEYRING_NAME = "alhp-keyring-20250509"
ALHP_KEYRING_URL = f"https://f.alhp.dev/alhp-keyring/{ALHP_KEYRING_NAME}.tar.gz"
ALHP_KEYRING_B2SUM = (
    "1d12ae599d9da533aff66304f3111a19a80c1d132c933488549dd7fc7964a660d"
    "58e4d143a88a85f16cb6ef8dc28bab980f8f1702bdf17609e60fa603084bf81"
)


def _chmod_tree(path):
    if path.is_dir():
        path.chmod(0o755)
        for p in path.rglob("*"):
            if not p.is_symlink():
                os.chmod(p, 0o755 if p.is_dir() else 0o644)
    elif path.is_file():
        path.chmod(0o644)


def ensure_alhp_keyring(keyrings_dir, *, work_dir=None, net=None) -> None:
    """Download, verify (BLAKE2b), and atomically install ALHP keyring files into keyrings_dir."""
    dest = Path(keyrings_dir)
    dest.mkdir(mode=0o755, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="locachy-alhp-keyring-", dir=work_dir) as tmp:
        tmp_path = Path(tmp)
        tarball = tmp_path / f"{ALHP_KEYRING_NAME}.tar.gz"
        policy = locachy_network.HttpsPolicy(
            max_redirs=5, max_bytes=10 * 1024 * 1024, max_time=100, connect_timeout=20,
            deadline=time.monotonic() + 120,
            netns_policy=net or lsys.in_net, drop=os.geteuid() == 0, cwd="/",
        )
        try:
            # Retry complete transfers before verification and extraction; never append a partial attempt.
            data = locachy_network.fetch_https(ALHP_KEYRING_URL, policy=policy, attempts=4, retry_delay=3)
        except locachy_network.TransferError as exc:
            raise RuntimeError(f"ALHP keyring could not be fetched: {exc}") from exc
        digest = hashlib.blake2b(data).hexdigest()
        if digest != ALHP_KEYRING_B2SUM:
            raise RuntimeError(f"ALHP keyring checksum mismatch: expected {ALHP_KEYRING_B2SUM}, got {digest}")
        tarball.write_bytes(data)
        extracted = tmp_path / "extracted"
        extracted.mkdir(mode=0o700)
        subprocess.run(["bsdtar", "--no-same-owner", "-xf", str(tarball), "-C", str(extracted),
                        "--strip-components", "1",
                        f"{ALHP_KEYRING_NAME}/alhp.gpg", f"{ALHP_KEYRING_NAME}/alhp-trusted"],
                       check=True, capture_output=True, text=True, timeout=60)
        for name in ("alhp.gpg", "alhp-trusted"):
            src = extracted / name
            if src.is_symlink() or not src.is_file():
                raise RuntimeError(f"ALHP keyring archive is missing regular file {name}")
            locachy_config.atomic_write_bytes(dest / name, src.read_bytes(), mode=0o644)


def prepare_preflight_keyring(directory, level):
    """Build a disposable gpgdir verifying the repositories of level's architecture: Arch,
    CachyOS and (when needed) ALHP, or its architecture's keyrings where CachyOS has none."""
    info = lsys.arch_info(level=level)
    gnupg = directory / "gnupg"
    gnupg.mkdir(mode=0o700)
    run_pk = lambda args, timeout=120: subprocess.run(
        ["pacman-key", "--gpgdir", str(gnupg), *args], check=True, capture_output=True, text=True, timeout=timeout)
    try:
        run_pk(["--init"])
        for name in info["keyrings"]:
            keyring = Path(f"/usr/share/pacman/keyrings/{name}.gpg")
            if keyring.is_file() and (name != "cachyos" or keyring.stat().st_size > 0):
                run_pk(["--populate", name], timeout=180)
                continue
            if name != "cachyos":
                raise RuntimeError(f"{keyring} is missing; install it with: sudo pacman -S {name}-keyring")
            last_err = ""  # no CachyOS keyring in this live system: its key alone, checked
            for ks in CACHYOS_KEYSERVERS:
                r = subprocess.run(lsys.in_net(["pacman-key", "--gpgdir", str(gnupg), "--keyserver", ks, "--recv-keys", CACHYOS_SIGNING_KEY]),
                                   capture_output=True, text=True, timeout=120)
                if r.returncode == 0:
                    break
                last_err = (r.stderr or r.stdout)[-500:]
            else:
                raise RuntimeError(f"CachyOS signing key {CACHYOS_SIGNING_KEY} could not be fetched: {last_err}")
            r = subprocess.run(["gpg", "--homedir", str(gnupg), "--batch", "--with-colons", "--fingerprint",
                                CACHYOS_SIGNING_KEY], capture_output=True, text=True, timeout=60)
            if r.returncode or not any(line.startswith("fpr:") and len(parts := line.split(":")) > 9
                                       and parts[9].upper() == CACHYOS_SIGNING_KEY.upper()
                                       for line in r.stdout.splitlines()):
                raise RuntimeError(f"the keyserver gave another key than {CACHYOS_SIGNING_KEY}; not trusted")
            run_pk(["--lsign-key", CACHYOS_SIGNING_KEY])
        if info["has_alhp"] and level != info["default_level"]:
            keyrings = directory / "keyrings"
            ensure_alhp_keyring(keyrings, work_dir=directory)
            run_pk(["--populate-from", str(keyrings), "--populate", "alhp"])
        return gnupg
    except subprocess.CalledProcessError as err:
        raise RuntimeError(f"preflight keyring setup failed: {(err.stderr or err.stdout or str(err))[-1000:]}") from err


def identity():
    """The live session's build identity, without installing any package."""
    try:
        account = pwd.getpwnam(BUILDER)
    except KeyError:
        subprocess.run(["useradd", "--system", "--user-group", "--home-dir", str(HOME), "--no-create-home",
                        "--shell", "/usr/bin/nologin", "--comment", "LOCachy builds", BUILDER], check=True)
        account = pwd.getpwnam(BUILDER)
    if account.pw_uid == 0 or account.pw_gid == 0:
        raise ValueError("the build identity must be unprivileged")
    HOME.parent.mkdir(parents=True, exist_ok=True)
    HOME.mkdir(mode=0o700, exist_ok=True)
    os.chown(HOME, account.pw_uid, account.pw_gid)
    return account


def key_root(target, *, ensure=True):
    """The root whose build identity holds the keys and provider choices: the
    target once its bootstrap made that identity, else the live session's
    (made here with ensure)."""
    target = Path(target) if target else Path("/")
    passwd = target / "etc/passwd"
    if target != Path("/") and passwd.is_file() and (target / HOME.relative_to("/")).is_dir() and any(
            line.startswith(BUILDER + ":") for line in passwd.read_text(encoding="utf-8").splitlines()):
        return target
    if ensure:
        identity()
    return Path("/")


def cachyos_mirror_bases(repos):
    candidates = repos.cachyos_candidates()
    return sorted(candidates, key=lambda url: (candidates[url], url)) or [CACHYOS_FALLBACK_MIRROR]


def stage_mirrors(repos, mirrors, level, cpu, *, local=Path("/etc/pacman.d")):
    """Stage only Server directives and a valid existing ranking header."""
    info = lsys.arch_info(level=level)
    mirrors.mkdir(exist_ok=True)
    names = {name for _, name in repos.stack(level, cpu, info["repo_sections"])}
    base_urls, cachyos_bases = [], None
    for name in sorted(names, key=lambda name: (name != "mirrorlist", name != "cachyos-mirrorlist", name)):
        schemes = ("https", "http") if name == "mirrorlist" and not info["has_cachyos"] else ("https",)
        formerly = lsys.read_text_or(local / name)
        urls = lsys.filter_pacman_mirrorlist(formerly, schemes=schemes)
        first = formerly.partition("\n")[0]
        # The ranking writer's first-line format (locachy-repos install_list).
        marker = first + "\n" if urls and re.fullmatch(
            r"# (?:Arch(?: Linux ARM)?|CachyOS(?: v[34])?|ALHP), ranked by locachy-repos [0-9]{4}-[0-9]{2}-[0-9]{2} [0-9]{2}:[0-9]{2}", first) else ""
        if not urls and name == "mirrorlist":
            raise ValueError("the live system has no valid Arch mirrors")
        if not urls and name == "alhp-mirrorlist":
            print("Installation: no usable local ALHP mirror list; fetching upstream.", file=sys.stderr)
            urls = lsys.filter_pacman_mirrorlist(repos.alhp_upstream())
        elif not urls:
            arch = "$arch" if name == "cachyos-mirrorlist" else "x86_64_" + name.split("-")[1]
            urls = [url.replace("/$arch/", f"/{arch}/") for url in base_urls if "/$arch/" in url]
            if not urls:
                if cachyos_bases is None:
                    print(f"Installation: no usable local {name}; discovering CachyOS mirrors.", file=sys.stderr)
                    cachyos_bases = cachyos_mirror_bases(repos)
                urls = [lsys.valid_mirror_url(f"{url}{arch}/$repo") for url in cachyos_bases]
        if name == "cachyos-mirrorlist":
            base_urls = urls
        if not urls:
            raise ValueError(f"no valid mirrors for {name}")
        text = marker + "".join(f"Server = {url}\n" for url in urls)
        locachy_config.write_dropin(mirrors / name, text.replace("$arch_v3", "x86_64_v3").replace("$arch_v4", "x86_64_v4"))


def query_view(source, directory, level, cpu, sections):
    """Fresh metadata in the same repository order as make-root, never -Sy on the live DB."""
    info = lsys.arch_info(level=level)
    gnupg = prepare_preflight_keyring(directory, level)
    link_dir = Path(source) / "link"
    repos = lsys.load_helper("locachy-repos", extra_dirs=(link_dir,))
    mirrors = directory / "mirrors"
    stage_mirrors(repos, mirrors, level, cpu)
    config = directory / "pacman.conf"
    conf_text = repos.config(level, cpu, str(mirrors),
                             {"repo_" + s: "1" if s in sections else "0" for s in info["repo_sections"]})
    if "\n[options]\n" not in conf_text:
        raise RuntimeError("locachy-repos produced a pacman.conf without an [options] section")
    config.write_text(conf_text.replace("\n[options]\n", f"\n[options]\nGPGDir = {gnupg}\n", 1))
    raw, merged = directory / "raw", directory / "merged"
    stack = lsys.load_helper("locachy_stack.py", extra_dirs=(link_dir,))
    try:
        stack.fetch_merged(config, merged, raw_dir=raw, gpgdir=gnupg, net=lsys.in_net, timeout=300)
    finally:
        stack.kill_gpg_daemons(gnupg)
    for secret_dir in (gnupg / "private-keys-v1.d", gnupg / "openpgp-revocs.d"):
        shutil.rmtree(secret_dir, ignore_errors=True)
    for sock in list(gnupg.glob("S.*")):
        sock.unlink(missing_ok=True)
    directory.chmod(0o755)
    for sub in (mirrors, config, raw, merged, gnupg):
        _chmod_tree(sub)
    return config, merged


def recipe_view(source, directory):
    source, view = Path(source), directory / "source"
    (view / "link").mkdir(parents=True)
    for name in ("locachy_aur.py", "locachy_config.py", "locachy_network.py",
                 "locachy_stack.py", "locachy_sys.py", "locachy_upstream.py"):
        shutil.copyfile(source / "link" / name, view / "link" / name)
    shutil.copytree(source / "pkgbuilds", view / "pkgbuilds", symlinks=True)
    _chmod_tree(view)
    return view


def board_kernel(source, encrypt):
    """This board's own kernel made ready in the live session: fetched, verified, and with what every boot image
    must have (of an encrypted root with encrypt). KEYS_REFUSED, its key shown, until a person trusts that."""
    tool = lambda *command: subprocess.run([*map(str, command)], check=True, capture_output=True, text=True, timeout=300).stdout
    try:
        if note := board.refresh():
            print(f"{board.PACKAGE}: {note}", flush=True)
        package, _ = package_outputs([board.LAYER_DIR], newest=True, names=[board.PACKAGE])[board.PACKAGE]
        files = tool("bsdtar", "-tf", package).split()
        built_in = tool("bsdtar", "-xOf", package, "usr/lib/modules/*/modules.builtin").split()
        there = {Path(name).name.partition(".ko")[0].replace("-", "_") for name in (*files, *built_in) if ".ko" in name}
        required = tool("bash", Path(source) / "link/locachy-boot", "--required-modules", *(["--luks"] if encrypt else [])).split()
        if missing := [name for name in required if name.replace("-", "_") not in there]:
            raise RuntimeError(f"{board.PACKAGE} has no {', '.join(missing)}, which the boot image needs")
        if not required:
            raise RuntimeError("locachy-boot does not say which modules the boot image needs")
    except board.KeyNeeded as key:
        return refuse_board_key(key, "locachy-install")
    except (OSError, ValueError, RuntimeError, KeyError, subprocess.SubprocessError) as error:
        why = (getattr(error, "stderr", "") or str(error)).strip()
        raise RuntimeError(f"this board's kernel is not ready: {why}. Try again, or choose another one with --kernel") from error
    release = next(name.split("/")[3] for name in files if name.endswith("/modules.builtin"))
    print(f"{board.PACKAGE}: kernel {release} is complete; " + ("this session runs on it" if release == os.uname().release
          else f"this session runs on {os.uname().release}, so it was not tried on this computer"), flush=True)
    return 0


def check(source, packages, level, cpu, repos, target=None, kernel=""):
    """kernel: a chosen one, which an enabled repository must have (the AUR's are not built here)."""
    packages = sorted(set(packages))
    if not packages or any(not PACKAGE.fullmatch(p) for p in packages):
        raise ValueError("invalid package roots for source-key preflight")
    root = key_root(target)
    with tempfile.TemporaryDirectory(prefix="locachy-install-keys-") as temporary:
        directory = Path(temporary)
        config, database = query_view(source, directory, level, cpu, repos)
        if kernel and subprocess.run(["pacman", "--config", str(config), "--dbpath", str(database), "-Si", "--", kernel],
                                     capture_output=True).returncode:
            raise ValueError(f"no enabled repository has the kernel {kernel}")
        recipes = recipe_view(source, directory)
        result = subprocess.run([str(Path(source) / "link/locachy-build"), "--check-keys", "--key-root", str(root),
                                 "--installation-db", str(config), str(database), str(recipes), *packages],
                                capture_output=True, text=True, timeout=600)
    if result.stderr:
        print(result.stderr, end="", file=sys.stderr)
    if result.returncode == 0:
        print("Installation source-key preflight passed.", flush=True)
        return 0
    if result.returncode == PROVIDERS_NEEDED:
        lines = [line for line in (result.stdout or "").splitlines()
                 if line.startswith(("AUR provider to choose: ", "AUR provider option: "))]
        if not lines:
            raise RuntimeError("AUR dependency providers could not be checked: " + (result.stderr or result.stdout)[-2000:])
        print("\n".join(lines), flush=True)
        print("Multiple AUR packages can satisfy a dependency; choose which package to use before target writes.", flush=True)
        print("Record each choice with: locachy-install --set-provider CAPABILITY PACKAGE", flush=True)
        return PROVIDERS_NEEDED
    keys = source_key_report(result, PACKAGE)
    if not keys:
        raise RuntimeError("source signing keys could not be checked: " + (result.stderr or result.stdout)[-2000:])
    print("Check each fingerprint with its upstream project. No key was added automatically.")
    print_source_key_report(keys, "locachy-install", pkgbuilds=Path(source) / "pkgbuilds")
    return KEYS_REFUSED


def providers_file(target=None):
    return key_root(target, ensure=False) / Path(locachy_config.AUR_PROVIDERS).relative_to("/")


def set_provider(source, capability, package, target=None):
    aur = lsys.load_helper("locachy_aur.py", extra_dirs=(Path(source) / "link",))
    dest = providers_file(target)
    aur.set_provider(capability, package, path=str(dest))
    print(f"locachy-install: recorded AUR provider: {capability} -> {package}", flush=True)
    return 0


def trust(source, fingerprints, target=None):
    keys = [key.upper() for key in fingerprints]
    if not keys or any(not FINGERPRINT.fullmatch(key) for key in keys):
        raise ValueError("invalid source signing fingerprint")
    root = key_root(target)  # the live identity made when it is the live session's
    extra = ["--key-root", str(root)] if root != Path("/") else []
    return subprocess.run([str(Path(source) / "link/locachy-build"), "--trust-key", *extra, *keys]).returncode


def carry_board_layer(target, kernel):
    """The board's kernel, when it is the one chosen, and its accepted key into the target: not fetched or asked
    about again there."""
    for source in (board.KEYS_DIR, board.LAYER_DIR) if kernel == board.PACKAGE else ():
        copy = Path(target) / source.relative_to("/")
        shutil.rmtree(copy, ignore_errors=True)  # an earlier attempt's
        shutil.copytree(source, copy, symlinks=True)


def preserve(target):
    """Transfer approved public keys and AUR provider choices after target bootstrap, before builds."""
    target = Path(target)
    original = HOME / ".gnupg"
    if original.is_dir():
        account = identity()
        live = ["setpriv", f"--reuid={account.pw_uid}", f"--regid={account.pw_gid}", "--clear-groups",
                "--reset-env", "env", f"HOME={HOME}", f"GNUPGHOME={original}"]
        installed = ["chroot", str(target), "setpriv", f"--reuid={BUILDER}", f"--regid={BUILDER}",
                     "--init-groups", "--reset-env", "env", f"HOME={HOME}", f"GNUPGHOME={HOME / '.gnupg'}"]
        try:
            public = subprocess.run(live + ["gpg", "--batch", "--export"], check=True, capture_output=True).stdout
            if public:
                subprocess.run(installed + ["install", "-d", "-m", "0700", str(HOME / ".gnupg")], check=True)
                subprocess.run(installed + ["gpg", "--batch", "--import"], input=public, check=True)
        finally:
            for command in (live, installed):
                subprocess.run(command + ["gpgconf", "--kill", "all"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    live_providers = locachy_aur.read_providers()
    if live_providers:
        dest = target / Path(locachy_config.AUR_PROVIDERS).relative_to("/")
        existing = locachy_aur.read_providers(dest)
        missing = {cap: pkg for cap, pkg in live_providers.items() if cap not in existing}
        if missing:
            locachy_config.update(dest, missing, plain=True)


COMMANDS = {
    "preserve": ("TARGET", preserve),
    "board-layer": ("TARGET KERNEL", carry_board_layer),
    "bootstrap-keyring": ("DIRECTORY LEVEL", lambda directory, level: print(prepare_preflight_keyring(Path(directory), level))),
    "stage-mirrors": ("DIRECTORY LEVEL CPU", lambda directory, level, cpu: stage_mirrors(
        lsys.load_helper("locachy-repos", __file__), Path(directory), level, cpu)),
}

if __name__ == "__main__":
    command, given = (sys.argv + [""])[1], sys.argv[2:]
    if command not in COMMANDS or len(given) != len(COMMANDS[command][0].split()):
        raise SystemExit("\n".join(f"usage: locachy_install_keys.py {name} {operands}" for name, (operands, _) in COMMANDS.items()))
    try:
        COMMANDS[command][1](*given)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        raise SystemExit(f"locachy_install_keys.py: {error}")
