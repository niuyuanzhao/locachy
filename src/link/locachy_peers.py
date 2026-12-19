#!/usr/bin/env python3
"""Shared once-forever peer pairing store for LOCachy.

All long-term peer credentials live in a root-only directory
(default ``/etc/locachy/peers``; ``0700`` dir, ``0600`` files):

  host.json         stable 128-bit ``host_id``, host TLS cert/key paths
  host-cert.pem     host self-signed ECDSA P-256 certificate (compute mTLS)
  host-key.pem      host private key (0600)
  peers/<id>.json   one file per paired remote device, with:
                    - ``peer_id``, ``name``, ``created_at``, ``scopes``
                    - ``extdisplay_psk_hex`` (16 random bytes = 32 hex)
                    - ``extdisplay_identity`` (``locachy-peer-<peer_id>``)
                    - ``client_cert_sha256``, ``client_cert_pem`` (required
                      for mTLS scopes; created on ``add`` unless imported)

Default state is OFF (no peers exist until explicitly added by the user).
Peers stay trusted until explicitly removed via ``revoke`` / ``remove``.
"""
from __future__ import annotations

import base64, binascii, hashlib, json, os, re, secrets, sys, tempfile
from functools import partial
from pathlib import Path
from typing import Any, Iterable
from urllib.parse import urlencode

import locachy_config
import locachy_sys as lsys

DEFAULT_PEERS_DIR = "/etc/locachy/peers"
DEFAULT_SCOPES = ("extdisplay", "compute")
_MTLS_SCOPES = ("compute", "hid", "camera")
VALID_SCOPES = ("extdisplay", *_MTLS_SCOPES)
PEER_ID_RE = re.compile(r"^[0-9a-f]{16,32}$")
HOST_ID_RE = re.compile(r"^[0-9a-f]{16,32}$")
HEX32_RE = re.compile(r"^[0-9a-f]{32}$")
HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
SAFE_NAME_RE = re.compile(r"^[\x20-\x7e]{1,64}$")
# What a client directory is made from (locachy-pair export-client).
_BUNDLE_KEYS = ("host_id", "host_cert_sha256", "peer_id", "name", "scopes", "extdisplay_identity",
                "extdisplay_psk_hex", "extdisplay_code")


class PeerStoreError(RuntimeError):
    """Raised when the peer store or requested operation is invalid."""


peers_dir_path = partial(lsys.env_path, "LOCACHY_PEERS_DIR", DEFAULT_PEERS_DIR,
                         must_be_abs=True, err_cls=PeerStoreError, strip=False)


def _store_path(base: str | os.PathLike[str] | None) -> Path:
    if base is None:
        return peers_dir_path()
    raw = str(base)
    if not os.path.isabs(raw):
        raise PeerStoreError(f"peers directory must be an absolute path: {raw!r}")
    return Path(raw)


def _run_openssl(args: list[str], stdin_bytes: bytes | None = None) -> bytes:
    proc = lsys.capture_tool(["openssl", *args], input_bytes=stdin_bytes, timeout=30, check=False, err_cls=PeerStoreError)
    if proc.returncode:
        raise PeerStoreError(f"openssl {' '.join(args[:2])} failed: {proc.stderr.decode('utf-8', errors='replace').strip()}")
    return proc.stdout


def cert_fingerprint_sha256(cert_pem: str | bytes) -> str:
    """Return lowercase 64-char SHA-256 hex digest of an X.509 certificate DER."""
    raw = cert_pem.encode("utf-8") if isinstance(cert_pem, str) else cert_pem
    return hashlib.sha256(_run_openssl(["x509", "-inform", "PEM", "-outform", "DER"], stdin_bytes=raw)).hexdigest()


def _generate_cert(common_name: str, days: int = 7300) -> tuple[str, str, str]:
    if not re.match(r"^[A-Za-z0-9._-]{1,64}$", common_name):
        raise PeerStoreError(f"invalid certificate CN: {common_name!r}")
    with tempfile.TemporaryDirectory(prefix="locachy-cert-") as tmp:
        os.chmod(tmp, 0o700)
        key_path, cert_path = Path(tmp) / "key.pem", Path(tmp) / "cert.pem"
        _run_openssl(["req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                      "-days", str(days), "-subj", f"/CN={common_name}",
                      "-keyout", str(key_path), "-out", str(cert_path)])
        cert_pem = cert_path.read_text(encoding="utf-8")
        return cert_pem, key_path.read_text(encoding="utf-8"), cert_fingerprint_sha256(cert_pem)


def init_host(base: str | os.PathLike[str] | None = None, *, _locked: bool = False) -> dict[str, Any]:
    """Ensure host identity & TLS keypair exist under the peer store (under its .lock)."""
    root = _store_path(base)
    locachy_config.ensure_private_dir(root, err_cls=PeerStoreError)
    if not _locked:
        with locachy_config.file_lock(root / ".lock"):
            return init_host(root, _locked=True)
    locachy_config.ensure_private_dir(root / "peers", err_cls=PeerStoreError)
    host_json, cert_path, key_path = root / "host.json", root / "host-cert.pem", root / "host-key.pem"
    if host_json.is_file() and cert_path.is_file() and key_path.is_file():
        data = json.loads(host_json.read_text(encoding="utf-8"))
        if isinstance(data, dict) and HOST_ID_RE.match(str(data.get("host_id", ""))):
            return data
    host_id = secrets.token_hex(16)
    cert_pem, key_pem, fp = _generate_cert(f"locachy-{host_id[:16]}")
    for path, text in ((cert_path, cert_pem), (key_path, key_pem)):
        locachy_config.atomic_write_bytes(path, text.encode("utf-8"), mode=0o600)
    data = {"version": 1, "host_id": host_id, "created_at": lsys.utc_now(), "host_cert": str(cert_path),
            "host_key": str(key_path), "host_cert_sha256": fp}
    locachy_config.write_json_atomic(host_json, data, mode=0o600, locked=False)
    return data


def load_host(base: str | os.PathLike[str] | None = None) -> dict[str, Any] | None:
    """Read host.json if initialized; returns None if not yet initialized."""
    host_json = _store_path(base) / "host.json"
    if not host_json.is_file():
        return None
    data = json.loads(host_json.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or not HOST_ID_RE.match(str(data.get("host_id", ""))):
        raise PeerStoreError(f"corrupt host record: {host_json}")
    return data


def list_peers(base: str | os.PathLike[str] | None = None, scope: str | None = None) -> list[dict[str, Any]]:
    """Return all valid paired peer records, optionally filtered by scope."""
    pdir = _store_path(base) / "peers"
    if not pdir.is_dir():
        return []
    policy = locachy_config.RecordPolicy(1 << 20, forbidden_mode=0o077)
    out: list[dict[str, Any]] = []
    for entry in sorted(pdir.iterdir()):
        if not entry.name.endswith(".json") or entry.name.startswith("."):
            continue
        try:
            rec = locachy_config.read_json_record(entry, policy=policy)
        except (OSError, ValueError, RecursionError) as exc:
            print(f"locachy_peers: skipping unsafe or malformed peer file {entry}: {exc}", file=sys.stderr)
            continue
        if isinstance(rec, dict) and rec.get("version") == 1:
            peer_id, name, psk, ident, cert = (str(rec.get(k, "")) for k in
                ("peer_id", "name", "extdisplay_psk_hex", "extdisplay_identity", "client_cert_sha256"))
            scopes = rec.get("scopes")
            if (PEER_ID_RE.match(peer_id) and SAFE_NAME_RE.match(name)
                    and isinstance(scopes, list) and scopes and all(s in VALID_SCOPES for s in scopes)
                    and (not psk or HEX32_RE.match(psk)) and (not ident or ident == f"locachy-peer-{peer_id}")
                    and (not cert or HEX64_RE.match(cert))):
                if not scope or scope in scopes:
                    out.append(rec)
                continue
        print(f"locachy_peers: skipping invalid peer record {entry}", file=sys.stderr)
    return out


def get_peer(peer_id_or_name: str, base: str | os.PathLike[str] | None = None) -> dict[str, Any] | None:
    """Find a peer by exact peer_id or unique name."""
    peers = list_peers(base)
    for rec in peers:
        if rec["peer_id"] == peer_id_or_name:
            return rec
    matches = [rec for rec in peers if rec["name"] == peer_id_or_name]
    if len(matches) > 1:
        raise PeerStoreError(f"peer name {peer_id_or_name!r} is ambiguous; specify peer_id")
    return matches[0] if matches else None


def normalize_scopes(scopes: Iterable[str]) -> list[str]:
    """Validate and deduplicate the scope list used by the store and CLI."""
    clean = list(dict.fromkeys(part.strip().lower() for item in scopes
                               for part in str(item).split(",") if part.strip()))
    for scope in clean:
        if scope not in VALID_SCOPES:
            raise PeerStoreError(f"unknown scope {scope!r}; expected one of {', '.join(VALID_SCOPES)}")
    if not clean:
        raise PeerStoreError("at least one scope is required")
    return clean


def add_peer(name: str, scopes: Iterable[str] = DEFAULT_SCOPES, *, peer_id: str | None = None,
             extdisplay_psk_hex: str | None = None, client_cert_pem: str | None = None,
             generate_client_cert: bool = True, base: str | os.PathLike[str] | None = None) -> tuple[dict[str, Any], dict[str, Any]]:
    """Create and persist a paired peer record, returning (stored_record, export_bundle)."""
    clean_name = name.strip()
    if not clean_name or not SAFE_NAME_RE.match(clean_name):
        raise PeerStoreError("peer name must be 1..64 printable ASCII characters")
    clean_scopes = normalize_scopes(scopes)
    if peer_id is not None and not PEER_ID_RE.match(peer_id):
        raise PeerStoreError("peer_id must be 16..32 lowercase hex characters")
    pid = peer_id if peer_id is not None else secrets.token_hex(8)
    psk_hex = extdisplay_psk_hex.lower() if extdisplay_psk_hex is not None else secrets.token_hex(16)
    if not HEX32_RE.match(psk_hex):
        raise PeerStoreError("extdisplay_psk_hex must be 32 hex characters (16 bytes)")

    client_key_pem: str | None = None
    cert_pem_final, cert_fp = "", ""
    if client_cert_pem is not None:
        cert_fp = cert_fingerprint_sha256(client_cert_pem)
        cert_pem_final = client_cert_pem.strip() + "\n"
    elif any(scope in _MTLS_SCOPES for scope in clean_scopes):
        if not generate_client_cert:
            raise PeerStoreError(f"{', '.join(_MTLS_SCOPES)} scopes need a client certificate; "
                                 "provide --cert-file or omit --no-client-cert")
        cert_pem_final, client_key_pem, cert_fp = _generate_cert(f"locachy-peer-{pid}")

    root = _store_path(base)
    locachy_config.ensure_private_dir(root, err_cls=PeerStoreError)
    with locachy_config.file_lock(root / ".lock"):
        host = init_host(root, _locked=True)
        target = root / "peers" / f"{pid}.json"
        if target.exists():
            raise PeerStoreError(f"peer {pid} already exists")
        record: dict[str, Any] = {
            "version": 1, "peer_id": pid, "name": clean_name, "created_at": lsys.utc_now(),
            "scopes": clean_scopes, "extdisplay_psk_hex": psk_hex, "extdisplay_identity": f"locachy-peer-{pid}",
            "client_cert_sha256": cert_fp, "client_cert_pem": cert_pem_final,
        }
        locachy_config.write_json_atomic(target, record, mode=0o600, locked=False)
        host_cert_pem = Path(host["host_cert"]).read_text(encoding="utf-8")

    syms = base64.b32encode(bytes.fromhex(psk_hex)).decode("ascii").rstrip("=")
    bundle: dict[str, Any] = {
        "version": 1, "host_id": host["host_id"], "host_cert_sha256": host["host_cert_sha256"],
        "host_cert_pem": host_cert_pem, "extdisplay_code": "-".join(syms[i:i + 4] for i in range(0, 26, 4)),
        **{k: record[k] for k in ("peer_id", "name", "scopes", "extdisplay_identity", "extdisplay_psk_hex",
                                  "client_cert_sha256", "client_cert_pem")},
    }
    if client_key_pem is not None:
        bundle["client_key_pem"] = client_key_pem
    return record, bundle


def _mutate_peer(target: str, base: str | os.PathLike[str] | None, *,
                 scopes: Iterable[str] | None = None) -> dict[str, Any]:
    clean_scopes = normalize_scopes(scopes) if scopes is not None else None
    root = _store_path(base)
    locachy_config.ensure_private_dir(root, err_cls=PeerStoreError)
    with locachy_config.file_lock(root / ".lock"):
        rec = get_peer(target, root)
        if rec is None:
            raise PeerStoreError(f"paired peer not found: {target}")
        path = root / "peers" / f"{rec['peer_id']}.json"
        if clean_scopes is None:
            if path.exists():
                path.unlink()
                lsys.sync_directory(path.parent)
            return rec
        if any(scope in _MTLS_SCOPES for scope in clean_scopes):
            pem, fp = rec.get("client_cert_pem"), rec.get("client_cert_sha256")
            try:
                valid = bool(isinstance(pem, str) and pem and fp and cert_fingerprint_sha256(pem) == fp)
            except PeerStoreError as exc:
                raise PeerStoreError(f"cannot verify the pinned client certificate for peer {rec['peer_id']}: {exc}") from exc
            if not valid:
                raise PeerStoreError(f"peer {rec['peer_id']} has no valid pinned client certificate; "
                                     "pair the client again with the requested scopes")
        rec["scopes"] = clean_scopes
        locachy_config.write_json_atomic(path, rec, mode=0o600, locked=False)
        return rec


set_peer_scopes = lambda target, scopes, base=None: _mutate_peer(target, base, scopes=scopes)
revoke_peer = lambda peer_id_or_name, base=None: _mutate_peer(peer_id_or_name, base)


def encode_extdisplay_uri(bundle: dict[str, Any]) -> str:
    """Encode a compact ``locachy-pair://v1?...`` URI for an extended-display sender."""
    host_id, identity, code = (str(bundle.get(k, "")) for k in ("host_id", "extdisplay_identity", "extdisplay_code"))
    if not code and bundle.get("extdisplay_psk_hex"):
        raw = bytes.fromhex(str(bundle["extdisplay_psk_hex"]))
        if len(raw) != 16:
            raise ValueError("extdisplay PSK must be exactly 16 bytes")
        syms = base64.b32encode(raw).decode("ascii").rstrip("=")
        code = "-".join(syms[i:i + 4] for i in range(0, 26, 4))
    if not (host_id and identity and code):
        raise PeerStoreError("bundle is missing extdisplay pairing fields")
    params = [("host", host_id), ("id", identity), ("code", code)]
    if label := str(bundle.get("host_name") or bundle.get("name") or "").strip():
        params.append(("name", label))
    return "locachy-pair://v1?" + urlencode(params)


encode_bundle_token = lambda bundle: (
    "locachy-pair-v1:" + base64.urlsafe_b64encode(
        json.dumps(bundle, separators=(",", ":"), sort_keys=True).encode("utf-8")).decode("ascii")
)


def decode_bundle_token(token: str) -> dict[str, Any]:
    """Decode a ``locachy-pair-v1:...`` bundle token (the full client bundle)."""
    text = token.strip()
    if text.lower().startswith("locachy-pair://"):
        raise PeerStoreError("a locachy-pair:// URI is for the extended display sender; "
                             "export-client needs the locachy-pair-v1: token")
    if not text.startswith("locachy-pair-v1:"):
        raise PeerStoreError("invalid pairing token prefix")
    try:
        parsed = json.loads(base64.urlsafe_b64decode(text[16:].encode("ascii")).decode("utf-8"))
    except (ValueError, binascii.Error, UnicodeError) as exc:
        raise PeerStoreError(f"cannot decode pairing token: {exc}") from exc
    if not isinstance(parsed, dict) or parsed.get("version") != 1:
        raise PeerStoreError("unsupported pairing token version")
    if missing := [key for key in _BUNDLE_KEYS if key not in parsed]:
        raise PeerStoreError(f"pairing token lacks {', '.join(missing)}")
    if not PEER_ID_RE.match(str(parsed["peer_id"])):  # it names the client directory
        raise PeerStoreError("pairing token has an invalid peer ID")
    return parsed


def verify_compute_peer_cert(cert_der: bytes, base: str | os.PathLike[str] | None = None) -> dict[str, Any] | None:
    """Return the matching paired peer record if ``cert_der`` is authorized for compute."""
    fp = hashlib.sha256(cert_der).hexdigest() if cert_der else ""
    return next((p for p in list_peers(base, scope="compute") if p.get("client_cert_sha256") == fp), None) if fp else None
