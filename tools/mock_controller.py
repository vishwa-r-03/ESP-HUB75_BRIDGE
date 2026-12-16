#!/usr/bin/env python3
"""
Mock Huidu controller for bench-testing the ESP32 agent without hardware.

Implements the Huidu device HTTP SDK (port 30080) as described in the official
README: signed requests (HMAC-MD5 over body + sdkKey + date), the device,
program and device-list interfaces, and the reply formats.

NOT implemented: /api/file/ (upload) and /api/screenshot/ (return HTTP 501),
media downloading, and anything the README does not document.

The mock is deliberately STRICT about program and schedule data, so mistakes in
our payloads show up here before they reach a real screen. Where the real
controller's behaviour is still unknown, the mock follows our assumptions and
has a flag to flip them (see ARCHITECTURE.md, open questions):
  Q1  replace semantics        --replace-mode all|by-uuid
  Q7  midnight-crossing windows  rejected in playControl (our compiler never
                                 emits them); allowed in scheduled tasks
  Q9  demandProgram index base   --demand-base 0|1
  Q17 reply to a bad signature   --auth-fail-mode status|body

Fault injection for retry/timeout testing:
  --drop-first N      close the connection without answering the first N requests
  --delay S           delay every answer by S seconds
  --replace-delay S   delay the answer to program writes (applied first)

Mock-only helpers (no signature needed):
  GET  /_mock/state   dump everything the mock currently holds
  POST /_mock/reset   clear programs and schedules

Usage:
  python tools/mock_controller.py --selftest
  python tools/mock_controller.py
  python tools/mock_controller.py --drop-first 2
"""
from __future__ import annotations

import argparse
import copy
import hashlib
import hmac
import json
import re
import sys
import threading
import time
from datetime import datetime, timedelta, timezone
from email.utils import parsedate_to_datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

try:
    sys.stdout.reconfigure(errors="replace")   # keep Windows consoles from crashing
except Exception:
    pass

WEEKDAYS = {"Mon", "Tue", "Wed", "Thur", "Fri", "Sat", "Sun"}
MONTHS = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
          "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"}
SCHEDULE_KINDS = {"screen", "volume", "luminance", "relay"}
ITEM_TYPES = {"text", "image", "video", "digitalClock", "dialClock", "dynamic"}
WRITABLE_PROPS = {"name", "volume", "luminance", "volume.mode", "luminance.mode",
                  "screen.width", "screen.height", "screen.rotation"}

RE_TIME = re.compile(r"^\d{2}:\d{2}:\d{2}$")
RE_DATE = re.compile(r"^\d{4}-\d{2}-\d{2}$")
RE_MD5 = re.compile(r"^[0-9a-fA-F]{32}$")
RE_TIME_RANGE = re.compile(r"^\d{2}:\d{2}:\d{2}~\d{2}:\d{2}:\d{2}$")
RE_DATE_RANGE = re.compile(r"^\d{4}-\d{2}-\d{2}~\d{4}-\d{2}-\d{2}$")

RAW = object()   # a handler returns (RAW, dict) when it supplies the whole reply


def log(msg: str) -> None:
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


def is_int(v) -> bool:
    return isinstance(v, int) and not isinstance(v, bool)


def make_sign(secret: str, body: bytes, key: str, date: str) -> str:
    """sign = HMAC-MD5(key=secret, message=body + sdkKey + date), lowercase hex."""
    return hmac.new(secret.encode("utf-8"),
                    body + key.encode("utf-8") + date.encode("utf-8"),
                    hashlib.md5).hexdigest()


def summarize_program(p: dict) -> str:
    pc = p.get("playControl") or {}
    parts = []
    if "duration" in pc:
        parts.append(f"dur={pc['duration']}")
    if isinstance(pc.get("week"), dict):
        parts.append(f"week={pc['week'].get('enable')}")
    dates = ",".join(f"{r.get('start')}..{r.get('end')}" for r in pc.get("date", []))
    if dates:
        parts.append(f"date={dates}")
    times = ",".join(f"{r.get('start')}-{r.get('end')}" for r in pc.get("time", []))
    if times:
        parts.append(f"time={times}")
    items = [str(it.get("type", "?")) for a in p.get("area", []) for it in a.get("item", [])]
    return f"{p.get('uuid')} \"{p.get('name')}\" [{' '.join(parts)}] items={','.join(items)}"


# --------------------------------------------------------------------------
# Device state and request handlers
# --------------------------------------------------------------------------
class MockState:
    def __init__(self, args):
        self.args = args
        self.lock = threading.RLock()
        self.requests = 0
        self.drops_left = args.drop_first
        self.local_ip = "0.0.0.0"
        self.reset()

    def reset(self):
        with self.lock:
            w, h = self.args.screen
            self.programs = []
            self.schedules = {}
            self.screen_open = True
            self.props = {
                "name": "MockBox", "sync": "false",
                "screen.width": str(w), "screen.height": str(h), "screen.rotation": "0",
                "version.hardware": "HD-C16L-V1.X (mock)", "version.fpga": "16.12.0.0",
                "version.app": "7.10.78.1", "time.sync": "none",
                "volume": "100", "volume.mode": "default",
                "luminance": "100", "luminance.mode": "default",
                "eth.dhcp": "false", "gsm.apn": "3gnet",
                "wifi.enabled": "true", "wifi.mode": "ap",
                "wifi.ap.ssid": self.args.id, "wifi.ap.passwd": "hd12345678",
                "wifi.ap.channel": "5",
            }

    def properties(self) -> dict:
        with self.lock:
            now = datetime.now(timezone.utc) + self.args.utc_offset
            p = dict(self.props)
            p["time"] = now.strftime("%Y-%m-%d %H:%M:%S")
            p["time.timeZone"] = f"Mock/Zone;UTC{self.args.utc_offset_text};Mock"
            p["eth.ip"] = self.local_ip
            return p

    # ---- device interface: each returns (item_message, item_data) -------
    def dev_getDeviceProperty(self, data):
        return "ok", self.properties()

    def dev_getDeviceStatus(self, data):
        with self.lock:
            return "ok", {
                "screen.openStatus": "true" if self.screen_open else "false",
                "eth.valid": "true", "eth.dhcp": "false", "eth.ip": self.local_ip,
                "gsm.valid": "false", "gsm.apn": "3gnet", "gsm.signal": "4",
                "gsm.dbm": "-75", "gsm.insert": "false", "gsm.status": "init",
                "gsm.network": "init", "wifi.valid": "true", "wifi.enabled": "true",
                "wifi.mode": "ap",
            }

    def dev_setDeviceProperty(self, data):
        if not isinstance(data, dict) or not data:
            return "data must be an object of properties", None
        for k, v in data.items():
            if k not in WRITABLE_PROPS:
                return f"read-only or unknown property: {k}", None
            if not isinstance(v, str):
                return f"property {k} must be a string", None
            if k in ("luminance", "volume") and not (v.isdigit() and 0 <= int(v) <= 100):
                return f"{k} must be 0..100", None
        with self.lock:
            self.props.update(data)
        log(f"   properties set: {data}")
        return "ok", "kSuccess"

    def dev_openDeviceScreen(self, data):
        with self.lock:
            self.screen_open = True
        return "ok", "kSuccess"

    def dev_closeDeviceScreen(self, data):
        with self.lock:
            self.screen_open = False
        return "ok", "kSuccess"

    def dev_rebootDevice(self, data):
        delay = data.get("delay", 0) if isinstance(data, dict) else 0
        if not is_int(delay) or not 0 <= delay <= 3600:
            return "delay must be 0..3600", None
        log(f"   device would reboot in {delay} s (the mock keeps running)")
        return "ok", "kSuccess"

    def dev_demandProgram(self, data):
        idx = data.get("index") if isinstance(data, dict) else None
        if not is_int(idx):
            return "index must be an integer", None
        base = self.args.demand_base
        with self.lock:
            n = len(self.programs)
        if not base <= idx < base + n:
            return f"invalid index {idx} (have {n} programs, base {base})", None
        log(f"   now showing program index {idx}")
        return "ok", "kSuccess"

    def dev_setScheduledTask(self, data):
        errs = []
        self.validate_schedules(data, errs)
        if errs:
            for e in errs[:5]:
                log(f"   REJECTED: {e}")
            return f"invalid scheduled task data: {errs[0]}", None
        with self.lock:
            wiped = sorted(set(self.schedules) - set(data))
            self.schedules = copy.deepcopy(data)
        if wiped:
            log(f"   NOTE: setScheduledTask replaces ALL tasks; wiped: {', '.join(wiped)}")
        log(f"   scheduled tasks now: { {k: len(v) for k, v in data.items()} }")
        return "ok", "kSuccess"

    def dev_getScheduledTask(self, data):
        kinds = [k for k in data if k in SCHEDULE_KINDS] if isinstance(data, list) else []
        with self.lock:
            out = {k: copy.deepcopy(self.schedules.get(k, [])) for k in (kinds or SCHEDULE_KINDS)}
        return RAW, {"message": "ok", "data": out}

    # ---- program interface -------------------------------------------------
    def prog_getAll(self, data):
        with self.lock:
            return "ok", {"item": [{"uuid": p["uuid"], "name": p["name"]} for p in self.programs]}

    def _checked(self, data):
        errs, warns = [], []
        self.validate_programs(data, errs, warns)
        for w in warns:
            log(f"   warning: {w}")
        if errs:
            for e in errs[:5]:
                log(f"   REJECTED: {e}")
            return f"invalid program data: {errs[0]}"
        return None

    def prog_replace(self, data):
        err = self._checked(data)
        if err:
            return err, None
        with self.lock:
            if self.args.replace_mode == "all":
                self.programs = copy.deepcopy(data)
            else:
                merged = {p["uuid"]: p for p in self.programs}
                for p in data:
                    merged[p["uuid"]] = copy.deepcopy(p)
                self.programs = list(merged.values())
            count = len(self.programs)
        for p in data:
            log("   " + summarize_program(p))
        log(f"   controller now holds {count} program(s)")
        if self.args.replace_delay:
            time.sleep(self.args.replace_delay)      # applied, but the reply is slow
        return "ok", "kSuccess"

    def prog_append(self, data):
        err = self._checked(data)
        if err:
            return err, None
        with self.lock:
            have = {p["uuid"] for p in self.programs}
            for p in data:
                if p["uuid"] in have:
                    return f"uuid already exists: {p['uuid']}", None
            self.programs.extend(copy.deepcopy(data))
        return "ok", "kSuccess"

    def prog_update(self, data):
        err = self._checked(data)
        if err:
            return err, None
        with self.lock:
            index = {p["uuid"]: i for i, p in enumerate(self.programs)}
            for p in data:
                if p["uuid"] not in index:
                    return f"uuid not found: {p['uuid']}", None
            for p in data:
                self.programs[index[p["uuid"]]] = copy.deepcopy(p)
        return "ok", "kSuccess"

    def prog_remove(self, data):
        if not isinstance(data, list) or not all(isinstance(d, dict) and isinstance(d.get("uuid"), str) for d in data):
            return "data must be an array of {name, uuid}", None
        gone = {d["uuid"] for d in data}
        with self.lock:
            before = len(self.programs)
            self.programs = [p for p in self.programs if p["uuid"] not in gone]
            log(f"   removed {before - len(self.programs)} program(s)")
        return "ok", "kSuccess"

    # ---- validation (strict on purpose) ---------------------------------
    def validate_programs(self, data, errs, warns):
        if not isinstance(data, list):
            errs.append("data must be an array of programs")
            return
        with self.lock:
            sw, sh = int(self.props["screen.width"]), int(self.props["screen.height"])
        seen = set()
        for pi, p in enumerate(data):
            if not isinstance(p, dict):
                errs.append(f"program[{pi}] must be an object")
                continue
            u = p.get("uuid")
            label = f"program '{u}'" if isinstance(u, str) and u else f"program[{pi}]"
            if not isinstance(u, str) or not u:
                errs.append(f"{label}: uuid is required")
            elif u in seen:
                errs.append(f"{label}: duplicate uuid in request")
            else:
                seen.add(u)
                if len(u) > 36:
                    warns.append(f"{label}: uuid longer than 36 chars (real limit unknown)")
            if not isinstance(p.get("name"), str) or not p["name"]:
                errs.append(f"{label}: name is required")
            if p.get("type") != "normal":
                errs.append(f"{label}: type must be 'normal'")
            if "play_control" in p:
                errs.append(f"{label}: use 'playControl' (camelCase), not 'play_control'")
            unknown = set(p) - {"name", "type", "uuid", "area", "playControl"}
            unknown.discard("play_control")
            if unknown:
                warns.append(f"{label}: unknown keys {sorted(unknown)}")
            if p.get("playControl") is not None:
                self.validate_play_control(label, p["playControl"], errs, warns)

            areas = p.get("area")
            if not isinstance(areas, list) or not areas:
                errs.append(f"{label}: area must be a non-empty array")
                continue
            for ai, area in enumerate(areas):
                where = f"{label}.area[{ai}]"
                if not isinstance(area, dict):
                    errs.append(f"{where} must be an object")
                    continue
                geo = {k: area.get(k) for k in ("x", "y", "width", "height")}
                if not all(is_int(v) and v >= 0 for v in geo.values()) or geo["width"] == 0 or geo["height"] == 0:
                    errs.append(f"{where}: x, y, width, height must be integers (width/height > 0)")
                elif geo["x"] + geo["width"] > sw or geo["y"] + geo["height"] > sh:
                    warns.append(f"{where}: extends beyond the {sw}x{sh} screen")
                items = area.get("item")
                if not isinstance(items, list) or not items:
                    errs.append(f"{where}: item must be a non-empty array")
                    continue
                for ii, it in enumerate(items):
                    self.validate_item(f"{where}.item[{ii}]", it, errs)

    @staticmethod
    def validate_item(where, it, errs):
        if not isinstance(it, dict):
            errs.append(f"{where} must be an object")
            return
        if "asset_ref" in it:
            errs.append(f"{where}: unexpanded asset_ref (the agent must replace it with file/fileMd5/fileSize)")
        t = it.get("type")
        if t not in ITEM_TYPES:
            errs.append(f"{where}: unknown item type {t!r}")
            return
        if t in ("image", "video"):
            if not isinstance(it.get("file"), str) or not it["file"]:
                errs.append(f"{where}: file is required")
            if not isinstance(it.get("fileMd5"), str) or not RE_MD5.match(it["fileMd5"]):
                errs.append(f"{where}: fileMd5 must be 32 hex characters")
            if "fileSize" in it and not is_int(it["fileSize"]):
                errs.append(f"{where}: fileSize must be an integer")
        if t == "text" and not isinstance(it.get("string"), str):
            errs.append(f"{where}: text item needs a string")

    @staticmethod
    def validate_play_control(label, pc, errs, warns):
        if not isinstance(pc, dict):
            errs.append(f"{label}: playControl must be an object")
            return
        d = pc.get("duration")
        if d is not None and not (isinstance(d, str) and RE_TIME.match(d)):
            errs.append(f"{label}: playControl.duration must be HH:MM:SS")
        wk = pc.get("week")
        if wk is not None:
            en = wk.get("enable") if isinstance(wk, dict) else None
            if not isinstance(en, str) or not en:
                errs.append(f"{label}: playControl.week.enable must be a comma-separated string")
            else:
                bad = [x for x in en.split(",") if x not in WEEKDAYS]
                if bad:
                    errs.append(f"{label}: playControl.week.enable has bad day names {bad} "
                                f"(use Mon,Tue,Wed,Thur,Fri,Sat,Sun)")
        for key, rx in (("date", RE_DATE), ("time", RE_TIME)):
            lst = pc.get(key)
            if lst is None:
                continue
            if not isinstance(lst, list):
                errs.append(f"{label}: playControl.{key} must be an array")
                continue
            for i, r in enumerate(lst):
                ok = (isinstance(r, dict) and isinstance(r.get("start"), str)
                      and isinstance(r.get("end"), str)
                      and rx.match(r["start"]) and rx.match(r["end"]))
                if not ok:
                    errs.append(f"{label}: playControl.{key}[{i}] needs start/end in the right format")
                elif r["start"] > r["end"]:
                    errs.append(f"{label}: playControl.{key}[{i}] start is after end "
                                f"(midnight-crossing windows are not allowed: split them)")
        extra = set(pc) - {"duration", "week", "date", "time"}
        if extra:
            warns.append(f"{label}: unknown playControl keys {sorted(extra)}")

    @staticmethod
    def validate_schedules(tasks, errs):
        if not isinstance(tasks, dict):
            errs.append("data must be an object")
            return
        for kind, lst in tasks.items():
            if kind not in SCHEDULE_KINDS:
                errs.append(f"unknown task type '{kind}'")
                continue
            if not isinstance(lst, list):
                errs.append(f"{kind} must be an array")
                continue
            for i, t in enumerate(lst):
                w = f"{kind}[{i}]"
                if not isinstance(t, dict):
                    errs.append(f"{w} must be an object")
                    continue
                if not RE_TIME_RANGE.match(str(t.get("timeRange", ""))):
                    errs.append(f"{w}: timeRange must be HH:MM:SS~HH:MM:SS")
                if not RE_DATE_RANGE.match(str(t.get("dateRange", ""))):
                    errs.append(f"{w}: dateRange must be YYYY-MM-DD~YYYY-MM-DD")
                for fkey, names in (("WeekFilter", WEEKDAYS), ("MonthFilter", MONTHS)):
                    if fkey in t:
                        bad = [x for x in str(t[fkey]).split(",") if x not in names]
                        if bad:
                            errs.append(f"{w}: {fkey} has bad names {bad}")
                val = t.get("data")
                if not isinstance(val, str):
                    errs.append(f"{w}: data must be a string")
                elif kind in ("luminance", "volume") and not (val.isdigit() and 0 <= int(val) <= 100):
                    errs.append(f"{w}: data must be 0..100")
                elif kind in ("screen", "relay") and val not in ("true", "false"):
                    errs.append(f"{w}: data must be 'true' or 'false'")


# --------------------------------------------------------------------------
# HTTP layer
# --------------------------------------------------------------------------
class Handler(BaseHTTPRequestHandler):
    server_version = "MockHuidu/1.0"
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):      # we log requests ourselves
        pass

    def do_GET(self):
        self.dispatch("GET")

    def do_POST(self):
        self.dispatch("POST")

    def send_json(self, obj, status=200):
        payload = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(payload)
        self.close_connection = True

    def check_auth(self, body: bytes):
        """Return None when the request is authentic, else a reason string."""
        args = self.server.state.args
        key = self.headers.get("sdkKey")
        date = self.headers.get("date")
        sign = self.headers.get("sign")
        if not key or not date or not sign:
            return "missing sdkKey/date/sign header"
        if key != args.key:
            return "unknown sdkKey"
        expected = make_sign(args.secret, body, key, date)
        if not hmac.compare_digest(expected, sign.strip().lower()):
            return f"bad signature (got {sign[:8]}..., expected {expected[:8]}...)"
        if args.max_skew > 0:
            try:
                when = parsedate_to_datetime(date)
                if when.tzinfo is None:
                    when = when.replace(tzinfo=timezone.utc)
            except Exception:
                return "unparseable date header"
            skew = abs((datetime.now(timezone.utc) - when).total_seconds())
            if skew > args.max_skew:
                return f"clock skew {skew:.0f} s exceeds {args.max_skew} s"
        return None

    def dispatch(self, verb):
        st: MockState = self.server.state
        args = st.args
        started = time.time()

        length = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(length) if length else b""
        path = urlparse(self.path).path

        if path.startswith("/_mock/"):
            self.mock_endpoint(verb, path)
            return

        with st.lock:
            st.requests += 1
            n = st.requests
            st.local_ip = self.connection.getsockname()[0]
            drop = st.drops_left > 0
            if drop:
                st.drops_left -= 1

        if path.startswith("/_mock/"):
            self.mock_endpoint(verb, path)
            return

        if drop:
            log(f"#{n} {verb} {path} -> DROPPED (fault injection, {st.drops_left} more to drop)")
            self.close_connection = True
            return
        if args.delay:
            time.sleep(args.delay)

        reason = self.check_auth(body)
        if reason:
            log(f"#{n} {verb} {path} -> AUTH FAILED: {reason}")
            msg = f"signature verification failed: {reason}"
            if args.auth_fail_mode == "status":
                self.send_json({"message": msg}, status=401)
            else:
                self.send_json({"message": msg}, status=200)
            return

        if verb == "GET" and path.rstrip("/") == "/api/device/list":
            log(f"#{n} GET {path} -> ok")
            self.send_json({"total": "1", "message": "ok", "data": [args.id]})
            return

        for prefix, kind in (("/api/device/", "device"), ("/api/program/", "program")):
            if verb == "POST" and path.startswith(prefix):
                self.handle_rpc(n, kind, path[len(prefix):].strip("/"), body, started)
                return

        if path.startswith("/api/file/") or path.startswith("/api/screenshot/"):
            log(f"#{n} {verb} {path} -> 501 (not implemented in the mock)")
            self.send_json({"message": "mock: interface not implemented"}, status=501)
            return

        log(f"#{n} {verb} {path} -> 404")
        self.send_json({"message": "not found"}, status=404)

    def handle_rpc(self, n, kind, dev_id, body, started):
        st: MockState = self.server.state
        try:
            req = json.loads(body.decode("utf-8")) if body else {}
        except Exception:
            log(f"#{n} POST /api/{kind}/ -> 400 (body is not JSON)")
            self.send_json({"message": "invalid json"}, status=400)
            return
        method = req.get("method") if isinstance(req, dict) else None
        data = req.get("data") if isinstance(req, dict) else None
        if not isinstance(method, str) or not re.fullmatch(r"[A-Za-z]+", method):
            self.send_json({"message": "missing or invalid method"}, status=400)
            return

        prefix = "dev_" if kind == "device" else "prog_"
        handler = getattr(st, prefix + method, None)
        if dev_id and dev_id != st.args.id:
            item_msg, item_data = f"device not found: {dev_id}", None
        elif handler is None:
            log(f"#{n} POST /api/{kind}/ {method} -> unsupported method")
            self.send_json({"method": method, "message": f"unsupported method: {method}"})
            return
        else:
            item_msg, item_data = handler(data)

        ms = int((time.time() - started) * 1000)
        if item_msg is RAW:
            log(f"#{n} POST /api/{kind}/ {method} -> ok ({ms} ms)")
            self.send_json(item_data)
            return

        log(f"#{n} POST /api/{kind}/ {method} -> {item_msg} ({ms} ms)")
        item = {"id": st.args.id, "message": item_msg}
        if item_data is not None:
            item["data"] = item_data
        self.send_json({"method": method, "message": "ok", "data": [item]})

    def mock_endpoint(self, verb, path):
        st: MockState = self.server.state
        if verb == "GET" and path == "/_mock/state":
            with st.lock:
                self.send_json({"requests": st.requests, "screen_open": st.screen_open,
                                "properties": st.properties(), "programs": st.programs,
                                "schedules": st.schedules})
        elif verb == "POST" and path == "/_mock/reset":
            st.reset()
            log("state reset")
            self.send_json({"message": "ok"})
        else:
            self.send_json({"message": "not found"}, status=404)


# --------------------------------------------------------------------------
def parse_screen(s):
    m = re.fullmatch(r"(\d+)x(\d+)", s)
    if not m:
        raise argparse.ArgumentTypeError("use WIDTHxHEIGHT, e.g. 384x384")
    return int(m.group(1)), int(m.group(2))


def parse_offset(s):
    m = re.fullmatch(r"([+-])(\d{2}):(\d{2})", s)
    if not m:
        raise argparse.ArgumentTypeError("use +HH:MM or -HH:MM, e.g. +05:30")
    delta = timedelta(hours=int(m.group(2)), minutes=int(m.group(3)))
    return -delta if m.group(1) == "-" else delta


def selftest() -> int:
    got = make_sign("Jefe", b"what do ya ", "want for ", "nothing?")
    want = "750c783e6ab0b503eaa86e310a5db738"       # RFC 2202, HMAC-MD5 test case 2
    print(f"HMAC-MD5 known-answer test: {'PASS' if got == want else 'FAIL'} ({got})")
    return 0 if got == want else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Mock Huidu controller (HTTP SDK, port 30080)")
    ap.add_argument("--host", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=30080)
    ap.add_argument("--id", default="C16L-D00-A000F", help="controller id")
    ap.add_argument("--key", default="dev-sdk-key", help="sdkKey")
    ap.add_argument("--secret", default="dev-sdk-secret", help="sdkSecret")
    ap.add_argument("--screen", type=parse_screen, default=(384, 384), help="WIDTHxHEIGHT")
    ap.add_argument("--utc-offset", dest="utc_offset_text", default="+05:30",
                    help="controller timezone offset, e.g. +05:30")
    ap.add_argument("--max-skew", type=int, default=600,
                    help="max clock difference in seconds (0 = do not check)")
    ap.add_argument("--auth-fail-mode", choices=("status", "body"), default="status",
                    help="bad signature -> HTTP 401 (status) or HTTP 200 with an error message (body)")
    ap.add_argument("--replace-mode", choices=("all", "by-uuid"), default="all")
    ap.add_argument("--demand-base", type=int, choices=(0, 1), default=0)
    ap.add_argument("--drop-first", type=int, default=0)
    ap.add_argument("--delay", type=float, default=0.0)
    ap.add_argument("--replace-delay", type=float, default=0.0)
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    args.utc_offset = parse_offset(args.utc_offset_text)

    state = MockState(args)
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    srv.daemon_threads = True
    srv.state = state

    log("Mock Huidu controller")
    log(f"  listening  : {args.host}:{args.port}")
    log(f"  device id  : {args.id}")
    log(f"  sdkKey     : {args.key}   (secret hidden)")
    log(f"  screen     : {args.screen[0]}x{args.screen[1]}   clock: UTC{args.utc_offset_text}")
    log(f"  assumptions: replace={args.replace_mode} demand-base={args.demand_base} "
        f"auth-fail={args.auth_fail_mode} max-skew={args.max_skew}s")
    log(f"  faults     : drop-first={args.drop_first} delay={args.delay}s "
        f"replace-delay={args.replace_delay}s")
    log(f"  debug URL  : http://<this-pc>:{args.port}/_mock/state")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        log("stopped")
    return 0


if __name__ == "__main__":
    sys.exit(main())