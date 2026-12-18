#!/usr/bin/env python3
"""
Mock cloud for bench-testing the ESP32 agent without a real backend.

Serves, for one device:
  GET  /v1/devices/{id}/manifest          signed manifest (ETag, 304 supported)
  POST /v1/devices/{id}/ack | telemetry | events
  POST /v1/devices/{id}/commands/{cid}/result
  GET  /m/{asset}.mp4                     deterministic fake media
Bearer-token auth like the real API will have (default dev-token-change-me).

Mock-only controls (no auth):
  GET  /_mock/state
  POST /_mock/bump                  new revision (content "changed")
  POST /_mock/revision/{n}          set the revision number
  POST /_mock/scenario/{name}       serve a broken or special manifest

Scenarios (what the firmware should do is in brackets):
  good            normal, correctly signed        [accept]
  bad_signature   signed with a different key     [APP_ERR_SIG_INVALID]
  tampered_body   body changed after signing      [APP_ERR_SIG_INVALID]
  unknown_kid     key id the device does not know [APP_ERR_SIG_INVALID]
  wrong_device    for a different device id       [APP_ERR_DEVICE_MISMATCH]
  stale           already expired                 [APP_ERR_MANIFEST_STALE]
  old_revision    revision lower than current     [APP_ERR_REPLAY once a newer one was applied]
  future_schema   schema 99                       [APP_ERR_SCHEMA_UNSUPPORTED]
  missing_asset   program references no asset     [APP_ERR_ASSET_MISSING]
  bad_json        signed, but not JSON            [APP_ERR_MANIFEST_PARSE]
  with_command    adds a set_brightness command   [accept; command parsed]

Requires: python -m pip install -r tools/requirements.txt
          python tools/gen_dev_keys.py     (creates the signing key once)
Usage:    python tools/mock_cloud.py [--scenario good] [--port 8080]
          python tools/mock_cloud.py --selftest
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import manifest_lib as ml

try:
    sys.stdout.reconfigure(errors="replace")
except Exception:
    pass

SCENARIOS = ("good", "bad_signature", "tampered_body", "unknown_kid", "wrong_device",
             "stale", "old_revision", "future_schema", "missing_asset", "bad_json",
             "with_command")


def log(msg: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


class State:
    def __init__(self, args, key):
        self.args = args
        self.key = key
        self.wrong_key = ml.new_private_key()
        self.lock = threading.RLock()
        self.revision = args.revision
        self.gen_at = int(time.time())
        self.scenario = args.scenario
        self.requests = 0

    def bump(self):
        with self.lock:
            self.revision += 1
            self.gen_at = int(time.time())

    def manifest_response(self, base_url: str):
        """Return (body, key_id, signature_b64) for the current scenario."""
        with self.lock:
            scen, rev, gen = self.scenario, self.revision, self.gen_at
        device, kid = self.args.device, self.args.kid
        schema, asset, commands = 1, "ast_a1", None

        if scen == "stale":
            gen -= 14 * 86400                    # valid_until ends up a week ago
        elif scen == "old_revision":
            rev = max(0, rev - 5)
        elif scen == "future_schema":
            schema = 99
        elif scen == "missing_asset":
            asset = "ast_missing"
        elif scen == "wrong_device":
            device = "other_dev"
        elif scen == "with_command":
            commands = [{"id": f"cmd_{rev}", "type": "set_brightness",
                         "args": {"level": 60, "duration_s": 3600},
                         "issued_at": ml.iso(gen), "expires_at": ml.iso(gen + 86400)}]

        manifest = ml.build_manifest(device, rev, gen, base_url, schema=schema,
                                     program_asset=asset, commands=commands)
        body = ml.to_body(manifest)
        if scen == "bad_json":
            body = b"this is not json {"

        sig = ml.sign(self.wrong_key if scen == "bad_signature" else self.key, body)
        if scen == "unknown_kid":
            kid = "nope"
        if scen == "tampered_body":              # change a byte AFTER signing
            body = body.replace(b'"revision":', b'"revision" :', 1)
        return body, kid, sig


class Handler(BaseHTTPRequestHandler):
    server_version = "MockCloud/1.0"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *a):
        pass

    def do_GET(self):
        self.route("GET")

    def do_POST(self):
        self.route("POST")

    # ---- helpers ----
    def send(self, status, body=b"", headers=None, ctype="application/json"):
        self.send_response(status)
        if status != 304:
            self.send_header("Content-Type", ctype)
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.send_header("Content-Length", str(0 if status == 304 else len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        if status != 304:
            self.wfile.write(body)
        self.close_connection = True

    def send_obj(self, obj, status=200):
        self.send(status, json.dumps(obj).encode())

    def base_url(self) -> str:
        if self.server.state.args.base_url:
            return self.server.state.args.base_url
        return "http://" + (self.headers.get("Host") or f"127.0.0.1:{self.server.state.args.port}")

    # ---- routing ----
    def route(self, verb):
        st: State = self.server.state
        args = st.args
        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        path = self.path.split("?")[0]

        if path.startswith("/_mock/"):
            return self.mock(verb, path)

        with st.lock:
            st.requests += 1
            n = st.requests

        m = re.fullmatch(r"/m/([A-Za-z0-9_\-]+)\.mp4", path)
        if verb == "GET" and m:
            data = ml.media_bytes(m.group(1))
            log(f"#{n} GET {path} -> media {len(data)} bytes")
            return self.send(200, data, ctype="video/mp4")

        if self.headers.get("Authorization") != f"Bearer {args.token}":
            log(f"#{n} {verb} {path} -> 401 (bad or missing token)")
            return self.send_obj({"error": "unauthorized"}, 401)

        m = re.fullmatch(r"/v1/devices/([A-Za-z0-9_\-]+)/(manifest|ack|telemetry|events|commands/([A-Za-z0-9_\-]+)/result)", path)
        if not m or m.group(1) != args.device:
            log(f"#{n} {verb} {path} -> 404")
            return self.send_obj({"error": "not found"}, 404)

        what = m.group(2)
        if what == "manifest" and verb == "GET":
            return self.manifest(n)
        if verb == "POST":
            try:
                payload = json.loads(body.decode() or "{}")
            except Exception:
                log(f"#{n} POST {path} -> 400 (not JSON)")
                return self.send_obj({"error": "invalid json"}, 400)
            text = json.dumps(payload, separators=(",", ":"))
            log(f"#{n} POST {path} -> 200  {text[:300]}{'...' if len(text) > 300 else ''}")
            return self.send_obj({"ok": True})
        log(f"#{n} {verb} {path} -> 405")
        return self.send_obj({"error": "method not allowed"}, 405)

    def manifest(self, n):
        st: State = self.server.state
        body, kid, sig = st.manifest_response(self.base_url())
        etag = '"' + hashlib.sha256(body).hexdigest()[:32] + '"'
        with st.lock:
            rev, scen = st.revision, st.scenario

        if self.headers.get("If-None-Match") == etag:
            log(f"#{n} GET manifest -> 304 (rev {rev}, scenario {scen})")
            return self.send(304, headers={"ETag": etag})

        log(f"#{n} GET manifest -> 200 (rev {rev}, scenario {scen}, {len(body)} bytes, etag {etag[1:9]}..)")
        self.send(200, body, headers={"ETag": etag, "X-Manifest-Signature": sig,
                                      "X-Manifest-Key-Id": kid})

    def mock(self, verb, path):
        st: State = self.server.state
        if verb == "GET" and path == "/_mock/state":
            with st.lock:
                return self.send_obj({"revision": st.revision, "scenario": st.scenario,
                                      "requests": st.requests, "device": st.args.device,
                                      "kid": st.args.kid, "scenarios": SCENARIOS})
        if verb == "POST" and path == "/_mock/bump":
            st.bump()
            log(f"revision bumped to {st.revision}")
            return self.send_obj({"revision": st.revision})
        m = re.fullmatch(r"/_mock/revision/(\d+)", path)
        if verb == "POST" and m:
            with st.lock:
                st.revision = int(m.group(1))
                st.gen_at = int(time.time())
            log(f"revision set to {st.revision}")
            return self.send_obj({"revision": st.revision})
        m = re.fullmatch(r"/_mock/scenario/([a-z_]+)", path)
        if verb == "POST" and m and m.group(1) in SCENARIOS:
            with st.lock:
                st.scenario = m.group(1)
            log(f"scenario set to {st.scenario}")
            return self.send_obj({"scenario": st.scenario})
        return self.send_obj({"error": "not found"}, 404)


def selftest() -> int:
    key = ml.new_private_key()
    body = ml.to_body(ml.build_manifest("dev_0001", 1, int(time.time()), "http://x"))
    sig = ml.sign(key, body)
    good = ml.verify(key.public_key(), body, sig)
    tampered = not ml.verify(key.public_key(), body + b" ", sig)
    other = not ml.verify(ml.new_private_key().public_key(), body, sig)
    print(f"sign + verify:        {'PASS' if good else 'FAIL'}")
    print(f"tamper detected:      {'PASS' if tampered else 'FAIL'}")
    print(f"wrong key rejected:   {'PASS' if other else 'FAIL'}")
    return 0 if (good and tampered and other) else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Mock cloud (manifest, ack, telemetry, events)")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--device", default="dev_0001")
    ap.add_argument("--token", default="dev-token-change-me")
    ap.add_argument("--kid", default=ml.DEFAULT_KID)
    ap.add_argument("--revision", type=int, default=1)
    ap.add_argument("--scenario", choices=SCENARIOS, default="good")
    ap.add_argument("--base-url", default="", help="URL used in asset links (default: the Host the client used)")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if not ml.PRIV_PATH.exists():
        print(f"No signing key at {ml.PRIV_PATH}. Run: python tools/gen_dev_keys.py")
        return 1

    state = State(args, ml.load_private_key())
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    srv.daemon_threads = True
    srv.state = state

    log("Mock cloud")
    log(f"  listening : {args.host}:{args.port}")
    log(f"  device    : {args.device}   token: {args.token}   key id: {args.kid}")
    log(f"  scenario  : {args.scenario}   revision: {args.revision}")
    log(f"  controls  : http://<this-pc>:{args.port}/_mock/state")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        log("stopped")
    return 0


if __name__ == "__main__":
    sys.exit(main())