#!/usr/bin/env python3
"""
Signed command-line client for a Huidu controller (the mock or a real one).
Read-only unless you pass --write.

Examples:
  python tools/ctrl_probe.py list
  python tools/ctrl_probe.py status
  python tools/ctrl_probe.py programs
  python tools/ctrl_probe.py --write replace-sample
  python tools/ctrl_probe.py --write brightness 60
  python tools/ctrl_probe.py --write screen off
  python tools/ctrl_probe.py --write schedule-sample
  python tools/ctrl_probe.py state            (mock only, no signature)
"""
import argparse
import hashlib
import hmac
import json
import sys
import urllib.error
import urllib.request
import uuid
from email.utils import formatdate

SAMPLE_PROGRAMS = [{
    "name": "probe", "type": "normal", "uuid": "probe-1",
    "playControl": {
        "duration": "00:00:15",
        "week": {"enable": "Mon,Tue,Wed,Thur,Fri,Sat,Sun"},
        "date": [{"start": "2026-12-01", "end": "2027-12-31"}],
        "time": [{"start": "00:00:00", "end": "23:59:59"}],
    },
    "area": [{"x": 0, "y": 0, "width": 128, "height": 64, "item": [{
        "type": "video", "aspectRatio": False,
        "file": "https://example.com/a1.mp4",
        "fileMd5": "46318c4df4968f716061e5fc2ad22401", "fileSize": 33417203}]}],
}]

SAMPLE_SCHEDULE = {
    "luminance": [
        {"timeRange": "06:00:00~21:00:00", "dateRange": "2026-12-01~2027-12-31",
         "WeekFilter": "Mon,Tue,Wed,Thur,Fri,Sat,Sun",
         "MonthFilter": "Jan,Feb,Mar,Apr,May,Jun,Jul,Aug,Sep,Oct,Nov,Dec", "data": "100"},
        {"timeRange": "21:00:00~06:00:00", "dateRange": "2026-12-01~2027-12-31",
         "WeekFilter": "Mon,Tue,Wed,Thur,Fri,Sat,Sun",
         "MonthFilter": "Jan,Feb,Mar,Apr,May,Jun,Jul,Aug,Sep,Oct,Nov,Dec", "data": "35"},
    ],
}


def call(base, key, secret, verb, path, payload=None):
    body = json.dumps(payload, separators=(",", ":")).encode() if payload is not None else b""
    date = formatdate(usegmt=True)
    sign = hmac.new(secret.encode(), body + key.encode() + date.encode(), hashlib.md5).hexdigest()
    req = urllib.request.Request(base + path, data=body if verb == "POST" else None, method=verb)
    req.add_header("requestId", str(uuid.uuid4()))
    req.add_header("sdkKey", key)
    req.add_header("date", date)
    req.add_header("sign", sign)
    if verb == "POST":
        req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=30080)
    ap.add_argument("--id", default="C16L-D00-A000F")
    ap.add_argument("--key", default="dev-sdk-key")
    ap.add_argument("--secret", default="dev-sdk-secret")
    ap.add_argument("--write", action="store_true", help="allow commands that change the controller")
    ap.add_argument("command", choices=["list", "props", "status", "programs", "state",
                                        "replace-sample", "clear", "brightness", "screen",
                                        "schedule-sample"])
    ap.add_argument("arg", nargs="?")
    a = ap.parse_args()

    base = f"http://{a.host}:{a.port}"
    dev, prog = f"/api/device/{a.id}", f"/api/program/{a.id}"
    c = a.command

    writes = {"replace-sample", "clear", "brightness", "screen", "schedule-sample"}
    if c in writes and not a.write:
        print(f"'{c}' changes the controller. Re-run with --write if you mean it.")
        return 2

    if c == "list":
        r = call(base, a.key, a.secret, "GET", "/api/device/list/")
    elif c == "props":
        r = call(base, a.key, a.secret, "POST", dev, {"method": "getDeviceProperty", "data": []})
    elif c == "status":
        r = call(base, a.key, a.secret, "POST", dev, {"method": "getDeviceStatus", "data": []})
    elif c == "programs":
        r = call(base, a.key, a.secret, "POST", prog, {"method": "getAll", "data": []})
    elif c == "state":
        with urllib.request.urlopen(base + "/_mock/state", timeout=10) as resp:
            r = (resp.status, resp.read().decode())
    elif c == "replace-sample":
        r = call(base, a.key, a.secret, "POST", prog, {"method": "replace", "data": SAMPLE_PROGRAMS})
    elif c == "clear":
        r = call(base, a.key, a.secret, "POST", prog, {"method": "replace", "data": []})
    elif c == "brightness":
        r = call(base, a.key, a.secret, "POST", dev,
                 {"method": "setDeviceProperty", "data": {"luminance": str(int(a.arg))}})
    elif c == "screen":
        m = "openDeviceScreen" if a.arg == "on" else "closeDeviceScreen"
        r = call(base, a.key, a.secret, "POST", dev, {"method": m, "data": {}})
    else:
        r = call(base, a.key, a.secret, "POST", dev,
                 {"method": "setScheduledTask", "data": SAMPLE_SCHEDULE})

    print(f"HTTP {r[0]}")
    try:
        print(json.dumps(json.loads(r[1]), indent=2, ensure_ascii=False))
    except Exception:
        print(r[1])
    return 0 if r[0] == 200 else 1


if __name__ == "__main__":
    sys.exit(main())