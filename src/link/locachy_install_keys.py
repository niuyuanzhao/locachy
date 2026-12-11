#!/usr/bin/env python3
"""Source-key preflight with the target's repositories and no target writes.

Only metadata is fetched into a disposable database. locachy-build performs the
same AUR recipe/key lookup as a build, ignoring the live system's installed
packages. No recipe is executed and no source key is fetched or trusted.
"""
import hashlib
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path[:0] = [d for d in (os.path.dirname(os.path.realpath(__file__)), "/usr/local/lib/locachy") if d not in sys.path]

import locachy_aur  # noqa: E402
import locachy_config  # noqa: E402
import locachy_network  # noqa: E402
import locachy_sys as lsys  # noqa: E402

from locachy_transaction import FINGERPRINT, KEYS_REFUSED, PROVIDERS_NEEDED, print_source_key_report, source_key_report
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


def verify_fingerprint(gnupg, fingerprint):
    r = subprocess.run(["gpg", "--homedir", str(gnupg), "--batch", "--with-colons", "--fingerprint", fingerprint],
                       capture_output=True, text=True, timeout=60)
    found = {parts[9].upper() for line in r.stdout.splitlines()
             if line.startswith("fpr:") and len(parts := line.split(":")) > 9}
    if r.returncode != 0 or fingerprint.upper() not in found:
        raise RuntimeError(f"the keyserver gave another key than {fingerprint}; not trusted")


def ensure_alhp_keyring(keyrings_dir, *, work_dir=None, net=None) -> bool:
    """Download, verify (BLAKE2b), and atomically install ALHP keyring files into keyrings_dir."""
    dest = Path(keyrings_dir)
    dest.mkdir(mode=0o755, parents=True, exist_ok=True)
    parent = Path(work_dir) if work_dir is not None else None
    if parent is not None:
        parent.mkdir(mode=0o755, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="locachy-alhp-keyring-", dir=parent) as tmp:
        tmp_path = Path(tmp)
        tarball = tmp_path / f"{ALHP_KEYRING_NAME}.tar.gz"
        cmd = locachy_network.https_argv(
            ALHP_KEYRING_URL, max_redirs=5, max_bytes=10 * 1024 * 1024, max_time=100,
            connect_timeout=20, netns_policy=net or lsys.in_net, drop=os.geteuid() == 0,
            transfer=("--retry", "3", "--retry-all-errors", "--retry-delay", "3"),
        )
        with tarball.open("wb") as out:
            r = subprocess.run(cmd, stdout=out, stderr=subprocess.PIPE, cwd="/", timeout=120)
        if r.returncode != 0:
            raise RuntimeError(f"ALHP keyring could not be fetched: {r.stderr.decode(errors='replace')[-500:]}")
        digest = hashlib.blake2b(tarball.read_bytes()).hexdigest()
        if digest != ALHP_KEYRING_B2SUM:
            raise RuntimeError(f"ALHP keyring checksum mismatch: expected {ALHP_KEYRING_B2SUM}, got {digest}")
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
    return True


def prepare_preflight_keyring(directory, level):
    """Build a disposable gpgdir verifying Arch, CachyOS and (when needed) ALHP repo DBs."""
    gnupg = directory / "gnupg"
    gnupg.mkdir(mode=0o700)
    run_pk = lambda args, timeout=120: subprocess.run(
        ["pacman-key", "--gpgdir", str(gnupg), *args], check=True, capture_output=True, text=True, timeout=timeout)
    try:
        run_pk(["--init"])
        run_pk(["--populate", "archlinux"], timeout=180)
        cachyos_gpg = Path("/usr/share/pacman/keyrings/cachyos.gpg")
        if cachyos_gpg.is_file() and cachyos_gpg.stat().st_size > 0:
            run_pk(["--populate", "cachyos"])
        else:
            last_err = ""
            for ks in CACHYOS_KEYSERVERS:
                r = subprocess.run(lsys.in_net(["pacman-key", "--gpgdir", str(gnupg), "--keyserver", ks, "--recv-keys", CACHYOS_SIGNING_KEY]),
                                   capture_output=True, text=True, timeout=120)
                if r.returncode == 0:
                    break
                last_err = (r.stderr or r.stdout)[-500:]
            else:
                raise RuntimeError(f"CachyOS signing key {CACHYOS_SIGNING_KEY} could not be fetched: {last_err}")
            verify_fingerprint(gnupg, CACHYOS_SIGNING_KEY)
            run_pk(["--lsign-key", CACHYOS_SIGNING_KEY])
        if level != "x86-64":
            keyrings = directory / "keyrings"
            ensure_alhp_keyring(keyrings, work_dir=directory)
            run_pk(["--populate-from", str(keyrings), "--populate", "alhp"])
        return gnupg
    except subprocess.CalledProcessError as err:
        raise RuntimeError(f"preflight keyring setup failed: {(err.stderr or err.stdout or str(err))[-1000:]}") from err


def cachyos_mirror_bases(repos):
    candidates = repos.cachyos_candidates()
    return [url for url, _ in sorted(candidates.items(), key=lambda item: (item[1], item[0]))] if candidates else [CACHYOS_FALLBACK_MIRROR]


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


def target_has_builder(target):
    target = Path(target) if target else Path("/")
    if target == Path("/"):
        return False
    passwd = target / "etc/passwd"
    return passwd.is_file() and (target / HOME.relative_to("/")).is_dir() and any(
        line.startswith(BUILDER + ":") for line in passwd.read_text(encoding="utf-8").splitlines())


def key_root(target):
    target = Path(target) if target else Path("/")
    if target_has_builder(target):
        return target
    identity()
    return Path("/")


def query_view(source, directory, level, cpu, sections):
    """Fresh metadata in the same repository order as make-root, never -Sy on the live DB."""
    gnupg = prepare_preflight_keyring(directory, level)
    link_dir = Path(source) / "link"
    repos = lsys.load_helper("locachy-repos", extra_dirs=(link_dir,))
    mirrors = directory / "mirrors"
    mirrors.mkdir()
    cachyos_bases = None
    for name in ("mirrorlist", "cachyos-mirrorlist", "cachyos-v3-mirrorlist", "cachyos-v4-mirrorlist", "alhp-mirrorlist"):
        path = Path("/etc/pacman.d") / name
        if path.is_file() and any(s.startswith("Server") for s in path.read_text().splitlines()):
            text = path.read_text().replace("$arch_v3", "x86_64_v3").replace("$arch_v4", "x86_64_v4")
        elif name == "mirrorlist":
            raise ValueError("the live system has no Arch mirror list")
        elif name == "alhp-mirrorlist":
            if level == "x86-64":
                continue
            print("Installation key preflight: no usable local ALHP mirror list; fetching upstream.", file=sys.stderr)
            text = repos.alhp_upstream()
        elif name == "cachyos-mirrorlist":
            cachyos_bases = cachyos_bases or cachyos_mirror_bases(repos)
            text = "\n".join(f"Server = {url}$arch/$repo" for url in cachyos_bases) + "\n"
        else:
            suffix = "v3" if "v3" in name else "v4"
            derived = [line.replace("/$arch/", f"/x86_64_{suffix}/")
                       for line in (mirrors / "cachyos-mirrorlist").read_text().splitlines()
                       if line.startswith("Server") and "/$arch/" in line]
            if not derived:
                cachyos_bases = cachyos_bases or cachyos_mirror_bases(repos)
                derived = [f"Server = {url}x86_64_{suffix}/$repo" for url in cachyos_bases]
            text = "\n".join(derived) + "\n"
        (mirrors / name).write_text(text)
    config = directory / "pacman.conf"
    conf_text = repos.config(level, cpu, str(mirrors), {"repo_" + s: "1" if s in sections else "0" for s in repos.SECTIONS})
    if "\n[options]\n" not in conf_text:
        raise RuntimeError("locachy-repos produced a pacman.conf without an [options] section")
    config.write_text(conf_text.replace("\n[options]\n", f"\n[options]\nGPGDir = {gnupg}\n", 1))
    raw, merged = directory / "raw", directory / "merged"
    stack = lsys.load_helper("locachy_stack.py", extra_dirs=(link_dir,))
    try:
        stack.fetch_merged(config, merged, raw_dir=raw, gpgdir=gnupg, net=lsys.in_net, timeout=300)
    finally:
        subprocess.run(["gpgconf", "--homedir", str(gnupg), "--kill", "all"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    shutil.copyfile(raw / "local/ALPM_DB_VERSION", merged / "local/ALPM_DB_VERSION")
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


def check(source, runtime, packages, level, cpu, repos, target=None):
    packages = sorted(set(packages))
    if not packages or any(not PACKAGE.fullmatch(p) for p in packages):
        raise ValueError("invalid package roots for source-key preflight")
    root = key_root(target)
    with tempfile.TemporaryDirectory(prefix="locachy-install-keys-") as temporary:
        directory = Path(temporary)
        config, database = query_view(source, directory, level, cpu, repos)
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
        for line in lines:
            print(line, flush=True)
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
    root = Path(target) if target_has_builder(target) else Path("/")
    return root / Path(locachy_config.AUR_PROVIDERS).relative_to("/")


def set_provider(source, capability, package, target=None):
    aur = lsys.load_helper("locachy_aur.py", extra_dirs=(Path(source) / "link",))
    dest = providers_file(target)
    aur.set_provider(capability, package, path=str(dest))
    print(f"locachy-install: recorded AUR provider: {capability} -> {package}", flush=True)
    return 0


def trust(source, runtime, fingerprints, target=None):
    keys = [key.upper() for key in fingerprints]
    if not keys or any(not FINGERPRINT.fullmatch(key) for key in keys):
        raise ValueError("invalid source signing fingerprint")
    root = key_root(target)
    extra = ["--key-root", str(root)] if root != Path("/") else []
    if root == Path("/"):
        identity()
    return subprocess.run([str(Path(source) / "link/locachy-build"), "--trust-key", *extra, *keys]).returncode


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
            locachy_config.set_kv_file(dest, missing)


USAGE = ("usage: locachy_install_keys.py preserve TARGET\n"
         "       locachy_install_keys.py bootstrap-keyring DIRECTORY LEVEL")

if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "preserve":
        preserve(Path(sys.argv[2]))
    elif len(sys.argv) == 4 and sys.argv[1] == "bootstrap-keyring":
        try:
            print(prepare_preflight_keyring(Path(sys.argv[2]), sys.argv[3]))
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            raise SystemExit(f"locachy_install_keys.py: {error}")
    else:
        raise SystemExit(USAGE)
