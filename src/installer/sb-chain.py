#!/usr/bin/env python3
"""sb-chain.py STAGING: the live medium's Secure Boot chain, as a distribution
ships it signed: the newest released Fedora's Microsoft-signed shim, its
Fedora-signed GRUB and its Fedora-signed kernel with the modules it loads.
Firmware with Microsoft's keys starts this chain without any prompt; the live
system's initramfs and root are LOCachy's, unsigned. The medium holds no
secret: the disk needs its passphrase, and TPM keys are bound to LOCachy's
own signed images and Secure Boot state (PCR 7), which this chain does not
reproduce.

Everything comes from Fedora's repository metadata at build time (repomd.xml,
primary.xml), over HTTPS from Fedora's own server; every file is checked
against the SHA-256 the metadata names. At boot, shim, GRUB, the kernel and
lockdown check every signature again, so a changed file cannot start with
Secure Boot on.

Writes STAGING/root (the packages unpacked, modules indexed by depmod) and
STAGING/chain.json (release, package versions, kernel version, file paths).
"""
from contextlib import nullcontext
import gzip
import html.parser
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "link"))
import locachy_network  # noqa: E402 (stream_https: the one HTTPS download with a digest)
import locachy_stack  # noqa: E402 (vercmp: the comparison pacman itself makes)

BASE = "https://dl.fedoraproject.org/pub/fedora/linux"
PACKAGES = ("shim-x64", "grub2-efi-x64", "kernel-core", "kernel-modules-core", "kernel-modules")
KERNEL = ("kernel-core", "kernel-modules-core", "kernel-modules")
NS = {"repo": "http://linux.duke.edu/metadata/repo", "common": "http://linux.duke.edu/metadata/common"}


POLICY = locachy_network.HttpsPolicy(max_time=600, connect_timeout=30)


def fetch(url, dest=None, sha256=None):
    output = nullcontext(io.BytesIO()) if dest is None else open(dest, "wb")
    with output as out:
        locachy_network.stream_https(url, out, policy=POLICY,
                                     digest=("sha256", sha256) if sha256 is not None else None)
        if dest is None:
            return out.getvalue()


class Links(html.parser.HTMLParser):
    def __init__(self):
        super().__init__()
        self.names = []

    def handle_starttag(self, tag, attrs):
        if tag == "a":
            href = dict(attrs).get("href") or ""
            if re.fullmatch(r"\d+/", href):
                self.names.append(int(href[:-1]))


def newest_release():
    links = Links()
    links.feed(fetch(BASE + "/releases/").decode())
    for number in sorted(set(links.names), reverse=True):
        try:
            fetch(f"{BASE}/releases/{number}/Everything/x86_64/os/repodata/repomd.xml")
            return number
        except (OSError, locachy_network.TransferError):
            continue
    raise RuntimeError("no released Fedora with an x86_64 Everything repository")


def packages_of(repo, work):
    repomd = ET.fromstring(fetch(repo + "/repodata/repomd.xml"))
    for data in repomd.findall("repo:data", NS):
        if data.get("type") == "primary":
            href = data.find("repo:location", NS).get("href")
            checksum = data.find("repo:checksum", NS)
            break
    else:
        raise RuntimeError(f"{repo}: repomd.xml names no primary metadata")
    if checksum.get("type") != "sha256":
        raise RuntimeError(f"{repo}: primary metadata checksum is {checksum.get('type')}, not sha256")
    path = work / Path(href).name
    fetch(f"{repo}/{href}", path, checksum.text.strip())
    if href.endswith(".zst"):
        stream = subprocess.Popen(["zstd", "-dc", str(path)], stdout=subprocess.PIPE).stdout
    elif href.endswith(".gz"):
        stream = gzip.open(path)
    else:
        raise RuntimeError(f"{repo}: unsupported primary metadata compression: {href}")
    found = {}
    for _, element in ET.iterparse(stream, events=("end",)):
        if element.tag != "{%s}package" % NS["common"]:
            continue
        name = element.findtext("common:name", namespaces=NS)
        arch = element.findtext("common:arch", namespaces=NS)
        if name in PACKAGES and arch in ("x86_64", "noarch"):
            v = element.find("common:version", NS)
            evr = (v.get("epoch") or "0", v.get("ver"), v.get("rel"))
            sha = element.find("common:checksum", NS)
            if sha.get("type") != "sha256":
                raise RuntimeError(f"{repo}: {name} checksum is {sha.get('type')}, not sha256")
            item = {"name": name, "evr": evr, "sha256": sha.text.strip(), "repo": repo,
                    "href": element.find("common:location", NS).get("href")}
            if name not in found or locachy_stack.vercmp("{}:{}-{}".format(*evr),
                                                         "{}:{}-{}".format(*found[name]["evr"])) > 0:
                found[name] = item
        element.clear()
    path.unlink()
    return found


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: sb-chain.py STAGING")
    staging = Path(sys.argv[1])
    staging.mkdir()
    work = staging / "download"
    work.mkdir()
    release = newest_release()
    updates = packages_of(f"{BASE}/updates/{release}/Everything/x86_64", work)
    base = None
    chosen = {}
    for name in PACKAGES:
        if name not in updates:
            base = base or packages_of(f"{BASE}/releases/{release}/Everything/x86_64/os", work)
            if name not in base:
                raise RuntimeError(f"Fedora {release} has no {name}")
            chosen[name] = base[name]
        else:
            chosen[name] = updates[name]
    if len({chosen[n]["evr"] for n in KERNEL}) != 1:
        raise RuntimeError("Fedora's kernel packages differ in version: "
                           + ", ".join(f"{n} {'-'.join(chosen[n]['evr'][1:])}" for n in KERNEL))
    root = staging / "root"
    root.mkdir()
    for name in PACKAGES:
        item = chosen[name]
        rpm = work / Path(item["href"]).name
        fetch(f"{item['repo']}/{item['href']}", rpm, item["sha256"])
        subprocess.run(["bsdtar", "-xf", str(rpm), "-C", str(root)], check=True)
        rpm.unlink()
        print(f"sb-chain: Fedora {release} {name} {'-'.join(item['evr'][1:])} (SHA-256 checked)", flush=True)
    shutil.rmtree(work)
    # Fedora's /lib is /usr/lib; keep one tree where depmod and mkinitcpio look.
    lib_modules = root / "lib/modules"
    usr_modules = root / "usr/lib/modules"
    if lib_modules.is_dir() and not lib_modules.is_symlink():
        usr_modules.mkdir(parents=True, exist_ok=True)
        for entry in lib_modules.iterdir():
            shutil.move(str(entry), usr_modules / entry.name)
        shutil.rmtree(root / "lib")
    versions = [p.name for p in usr_modules.iterdir() if (p / "vmlinuz").is_file()]
    if len(versions) != 1:
        raise RuntimeError(f"expected one Fedora kernel, found: {versions}")
    kver = versions[0]
    # depmod -b looks in BASE/lib/modules: Fedora's own /lib -> usr/lib.
    lib = root / "lib"
    if not lib.exists():
        lib.symlink_to("usr/lib")
    subprocess.run(["depmod", "-b", str(root), kver], check=True)
    files = {}
    # Where the packages put it: /usr/lib/efi/PKG/VERSION/EFI/fedora
    # (newer) or /boot/efi/EFI/fedora (older).
    for label, name in (("shim", "shimx64.efi"), ("mokmanager", "mmx64.efi"), ("grub", "grubx64.efi")):
        found = sorted(root.glob(f"usr/lib/efi/*/*/EFI/fedora/{name}")) or sorted(root.glob(f"boot/efi/EFI/fedora/{name}"))
        if len(found) != 1:
            raise RuntimeError(f"expected one {name} in Fedora's packages, found: {[str(p) for p in found]}")
        files[label] = found[0]
    files.update(kernel=usr_modules / kver / "vmlinuz", modules=usr_modules / kver)
    (staging / "chain.json").write_text(json.dumps({
        "release": release, "kernel_version": kver,
        "packages": {n: "-".join(chosen[n]["evr"][1:]) for n in PACKAGES},
        "files": {label: str(path.relative_to(staging)) for label, path in files.items()},
    }, indent=2) + "\n")
    print(f"sb-chain: Fedora {release} chain ready, kernel {kver}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError, ET.ParseError) as error:  # TransferError is a RuntimeError
        sys.exit(f"sb-chain: {error}")
