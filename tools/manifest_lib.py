#!/usr/bin/env python3
"""
Shared helpers for the manifest tools: key handling, signing, and a
deterministic manifest builder that follows ARCHITECTURE.md section 5.4.

Signing rule (ARCHITECTURE 5.5): ECDSA P-256 over SHA-256 of the RAW body
bytes; the signature is DER encoded, then base64.
"""
from __future__ import annotations

import base64
import hashlib
import json
from datetime import datetime, timezone
from pathlib import Path

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

TOOLS_DIR = Path(__file__).resolve().parent
KEY_DIR = TOOLS_DIR / "keys"
PRIV_PATH = KEY_DIR / "manifest_signing_dev.key"
PUB_PATH = KEY_DIR / "manifest_signing_dev.pub"
DEFAULT_KID = "dev1"
CONTROLLER_ID = "C16L-D00-A000F"


def iso(ts: int) -> str:
    return datetime.fromtimestamp(ts, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


# ---- keys ------------------------------------------------------------------
def new_private_key():
    return ec.generate_private_key(ec.SECP256R1())


def private_pem(key) -> bytes:
    return key.private_bytes(serialization.Encoding.PEM,
                             serialization.PrivateFormat.PKCS8,
                             serialization.NoEncryption())


def public_pem(key) -> bytes:
    return key.public_key().public_bytes(serialization.Encoding.PEM,
                                         serialization.PublicFormat.SubjectPublicKeyInfo)


def save_keypair(key) -> None:
    KEY_DIR.mkdir(parents=True, exist_ok=True)
    PRIV_PATH.write_bytes(private_pem(key))
    PUB_PATH.write_bytes(public_pem(key))


def load_private_key():
    return serialization.load_pem_private_key(PRIV_PATH.read_bytes(), password=None)


# ---- signing ---------------------------------------------------------------
def sign(key, data: bytes) -> str:
    return base64.b64encode(key.sign(data, ec.ECDSA(hashes.SHA256()))).decode()


def verify(public_key, data: bytes, sig_b64: str) -> bool:
    try:
        public_key.verify(base64.b64decode(sig_b64), data, ec.ECDSA(hashes.SHA256()))
        return True
    except (InvalidSignature, ValueError):
        return False


# ---- fake media (so asset hashes are real and downloadable) ------------------
def media_bytes(asset_id: str, size: int = 65536) -> bytes:
    out = bytearray()
    seed = asset_id.encode()
    while len(out) < size:
        seed = hashlib.sha256(seed).digest()
        out += seed
    return bytes(out[:size])


def asset_entry(asset_id: str, base_url: str, expires_at: int) -> dict:
    data = media_bytes(asset_id)
    return {
        "id": asset_id,
        "type": "video",
        "url": f"{base_url}/m/{asset_id}.mp4?exp={expires_at}&sig=mock",
        "url_expires_at": iso(expires_at),
        "bytes": len(data),
        "md5": hashlib.md5(data).hexdigest(),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


# ---- manifest --------------------------------------------------------------
def build_manifest(device_id: str, revision: int, generated_at: int, base_url: str, *,
                   schema: int = 1, valid_for: int = 7 * 86400,
                   program_asset: str = "ast_a1", commands=None, firmware=None) -> dict:
    """Everything is derived from the arguments, so the same arguments always
    give the same bytes (which keeps ETag / 304 behaviour stable)."""
    valid_until = generated_at + valid_for
    url_expiry = generated_at + 86400
    week = "Mon,Tue,Wed,Thur,Fri,Sat,Sun"
    months = "Jan,Feb,Mar,Apr,May,Jun,Jul,Aug,Sep,Oct,Nov,Dec"

    manifest = {
        "schema": schema,
        "device_id": device_id,
        "revision": revision,
        "generated_at": iso(generated_at),
        "valid_until": iso(valid_until),
        "controller": {
            "controller_id": CONTROLLER_ID,
            "screen": {"width": 384, "height": 384},
            "timezone": "Asia/Kolkata",
            "delivery_mode": "controller_pull",
        },
        "assets": [asset_entry("ast_a1", base_url, url_expiry)],
        "programs": [{
            "uuid": "slot-s9",
            "name": "acme_dec_afternoon",
            "play_control": {
                "duration": "00:00:15",
                "week": {"enable": week},
                "date": [{"start": "2026-12-09", "end": "2026-12-12"}],
                "time": [{"start": "12:00:00", "end": "18:00:00"}],
            },
            "area": [{
                "x": 0, "y": 0, "width": 384, "height": 384,
                "item": [{"type": "video", "asset_ref": program_asset, "aspectRatio": False}],
            }],
        }],
        "device_schedule": {
            "luminance": [
                {"timeRange": "06:00:00~21:00:00", "dateRange": "2026-12-01~2027-12-31",
                 "WeekFilter": week, "MonthFilter": months, "data": "100"},
                {"timeRange": "21:00:00~06:00:00", "dateRange": "2026-12-01~2027-12-31",
                 "WeekFilter": week, "MonthFilter": months, "data": "35"},
            ],
            "screen": [],
        },
        "commands": commands or [],
    }
    if firmware:
        manifest["firmware"] = firmware
    return manifest


def to_body(manifest: dict) -> bytes:
    return json.dumps(manifest, separators=(",", ":")).encode("utf-8")