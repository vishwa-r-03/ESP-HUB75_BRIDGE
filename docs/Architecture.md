# Architecture

**Project:** LED Signage Cloud Bridge
**Document status:** Draft v0.2, 2026-12-16 (v0.1: 2026-12-09)
**Audience:** Firmware, cloud and hardware developers working on this project

### Changes since v0.1

- The edge board is now the **Waveshare ESP32-S3-ETH** (16 MB flash, on-board W5500 and TF slot). The SD card runs in **SPI mode**, not 4-bit SDMMC.
- **Bench-first scope:** Ethernet only. The 4G modem and the RTC are optional and deferred, behind feature flags.
- Two **network modes** (shared LAN for the bench, private link for production).
- Controller details checked against the official SDK README: reply formats, the HTTP SDK enable step, and the fact that `setScheduledTask` replaces **all** scheduled tasks.
- New sections: implementation status (17) and development environment and bench testing (18). New open questions Q17 to Q20.

---

## How to read this document

- **Figures.** Every place that needs a diagram has a numbered image placeholder pointing to `docs/images/`. Drop the file in with the same name and the figure will render.
- **`[VERIFY]` tags.** Anything we have not yet confirmed against real hardware or Huidu documentation is marked `[VERIFY Qn]`. Each tag maps to a row in [Section 16, Open Questions](#16-open-questions-and-assumptions). Treat these as assumptions until the Phase 0 tests close them.
- **Time.** All timestamps in cloud-to-device messages are UTC (ISO 8601). Local time appears only inside Huidu controller payloads, where the controller requires it.
- **Status.** [Section 17](#17-implementation-status) says which parts are implemented and which are still design.

---

## 1. Purpose and scope

### 1.1 Problem

Huidu LED controllers (HD-C16L, HD-D16 and related models) play content reliably, but their vendor cloud limits storage and offers no open API for building a custom scheduling or advertising platform. We want to run our own cloud platform and still use Huidu hardware for playback.

### 1.2 Solution in one paragraph

An **ESP32-S3 edge agent** sits next to each LED controller. It connects outbound to our cloud, fetches a signed *manifest* describing what the screen should play, and translates that into calls to the controller's local **Huidu Device HTTP SDK** (port `30080`). Scheduling is compiled in the cloud into the controller's own native `playControl` windows, so the screen keeps playing correctly even if the agent or the network goes down.

### 1.3 Goals

- Remote content upload, scheduling and removal from a web dashboard.
- Screens continue playing on schedule with no cloud or agent connectivity.
- Remote brightness, screen on/off and reboot.
- Fleet health monitoring and a basis for proof-of-play reporting.
- Secure by default: signed instructions, per-device identity, isolated controller link.

### 1.4 Non-goals (v1)

- Real-time interactive content or live video streaming.
- Replacing Huidu's firmware or reverse-engineering its binary protocols.
- Supporting controllers that do not expose the HTTP SDK (non-engineering cards).
- Per-play impression counting, unless the controller turns out to expose it `[VERIFY Q12]`.

### 1.5 Scope of the current build

Development is bench-first so the risky logic (controller protocol, manifest verification, scheduling, apply and rollback) can be proven before any cellular or field hardware exists:

- **Uplink:** Ethernet only. The 4G modem is deferred (Section 3.4).
- **RTC:** optional and off by default (`APP_ENABLE_RTC`). NTP provides time.
- **Controller:** tested against a mock controller on a PC (Section 18) until a real engineering-card controller is available.

---

## 2. System overview

### 2.1 Components

| Component | Responsibility |
|---|---|
| **Web dashboard** | Upload media, create bookings, manage screens, view health and reports |
| **Cloud API** | Authenticated REST API for dashboard and devices; owns all state |
| **Schedule compiler** | Turns bookings into controller-ready programs and device schedules |
| **Media pipeline** | Validates and transcodes uploads to exact wall resolution, stores in object storage |
| **Object storage + CDN** | Serves immutable, content-addressed media files |
| **Edge agent (ESP32-S3)** | Syncs with cloud, verifies instructions, drives the controller, reports status |
| **Huidu controller** | Plays programs per its own schedule; the only thing physically connected to the LED panels |
| **LED wall** | Display hardware driven by the controller |

![Figure 1: System overview](docs/images/fig-01-system-overview.png)

### 2.2 Design principles

1. **The controller owns playback.** The agent never decides what is on screen second by second. It delivers a schedule; the controller executes it.
2. **Desired state, not commands.** The cloud publishes the full desired state as a manifest. The agent reconciles the controller toward it. This makes every operation idempotent and safe to retry.
3. **Outbound-only from the site.** No inbound ports are opened to the internet.
4. **Cloud compiles, device translates.** Scheduling logic lives in the cloud where it is easy to change. The firmware stays thin.
5. **Verify before trust.** Every manifest is signature-checked; every asset is hash-checked; every controller call is result-checked.
6. **Degrade gracefully.** Each failure mode has a defined fallback (Section 9).

---

## 3. Hardware architecture

### 3.1 Edge board

The agent runs on a single **Waveshare ESP32-S3-ETH** board, which already combines the MCU, Ethernet and an SD slot.

| Block | Part | Notes |
|---|---|---|
| Board | Waveshare ESP32-S3-ETH | Pico-style headers, optional PoE header |
| MCU | ESP32-S3R8 | Dual-core 240 MHz, 8 MB octal PSRAM in the package, hardware crypto |
| Flash | W25Q128, 16 MB | Dual OTA slots plus a flash storage partition (Section 8.7) |
| Ethernet | W5500 on SPI, RJ45 with magnetics | On-board; the link to the controller (and the uplink in shared-LAN mode) |
| Storage | TF (microSD) slot, **SPI mode** | Log buffer and Mode B media cache only (Section 3.3) |
| Status LED | WS2812 RGB on GPIO 21 | Link, sync and fault indication |
| Button | BOOT on GPIO 0 | Doubles as a factory-reset input |
| Console and debug | Native USB-C (USB serial and JTAG) | No UART bridge chip on this board |
| RTC (add-on, deferred) | DS3231 over I2C, CR2032 backup | Optional (Section 3.4) |
| 4G modem (add-on, deferred) | SIM7600G-H recommended | Optional (Section 3.4) |

Not used: the camera interface and the PoE module header. The earlier USB mass-storage (pendrive) approach is dropped.

![Figure 2: Edge board hardware block diagram](docs/images/fig-02-hardware-block-diagram.png)

### 3.2 Power and cabinet integration

- Take 5 V from the LED cabinet supply through a protected buck stage (fuse, TVS, bulk capacitance). The modem, when fitted, needs its own supply; see Section 3.4.
- **Do not power the board from PoE and USB at the same time.** When programming a board that is also wired to the cabinet 5 V, disconnect the cabinet supply first, unless the schematic confirms protection against back-feeding.
- Keep the modem antenna away from the controller and LED data cables.
- Plan for outdoor temperature range, condensation and vibration (conformal coating, enclosure rating).
- Provide a hardware reset path (watchdog plus an external reset pad).

![Figure 3: Cabinet wiring and power distribution](docs/images/fig-03-power-and-wiring.png)

### 3.3 Pin assignments

The single source of truth is `src/board/board_pins.h`. Summary:

| Function | Bus | Pins | Notes |
|---|---|---|---|
| W5500 Ethernet (on-board) | SPI2 | SCLK 13, MOSI 11, MISO 12, CS 14, INT 10, RST 9 | 20 MHz SPI clock for now |
| TF card (on-board) | SPI3, SPI mode | SCLK 7, MOSI 6, MISO 5, CS 4 | The slot is not wired for 4-bit SDMMC |
| DS3231 RTC (header) | I2C0 | SDA 16, SCL 17, address 0x68 | Optional |
| 4G modem (header, **provisional**) | UART1 | TX 15, RX 18, PWRKEY 2, STATUS 1 | RTS/CTS and a power-enable pin still unassigned |
| Status LED | RMT | GPIO 21 | WS2812 |
| BOOT button | GPIO | GPIO 0 | |

Pins to avoid: GPIO 33 to 37 (octal PSRAM), GPIO 19 and 20 (native USB), and the pins already used above.

**Consequence of SPI-mode SD:** raw throughput is far below the original 4-bit plan. That is acceptable because the SD card is never on the critical path: in Mode A the agent does not touch media at all, and in Mode B the Ethernet and 4G links are the bottleneck anyway.

### 3.4 Deferred hardware decisions

**RTC.** A DS3231 is the recommended part: a temperature-compensated oscillator (about a minute of drift per year), an I2C interface, and an oscillator-stop flag that tells us when its time cannot be trusted. A DS1302 was considered and rejected: it needs an extra GPIO, drifts by seconds per day depending on temperature, and has no power-loss flag. Cheap DS3231 modules often include a charging circuit meant for rechargeable LIR2032 cells; with a plain CR2032 that circuit must be disabled. The RTC is only needed to carry time across outages; NTP sets it whenever the uplink is up.

**4G modem.** Not fitted for the bench. When added:

| Module | Bands (per manufacturer listings) | Notes |
|---|---|---|
| **SIM7600G-H** (Cat-4), recommended | Global set including FDD B1/B3/B5/B8/B28 and TDD B34/B38/B39/B40/B41 | Best-supported module in ESP-IDF's `esp_modem` |
| A7670C (Cat-1), cost-down option | FDD B1/B3/B5/B8, TDD B34/B38/B39/B40/B41 | Works as a generic modem; cheaper |
| A7670E, A7670SA | No TDD bands | **Avoid for India**: no B40 or B41 |

Requirements for any modem: a breakout with **3.3 V UART logic**, a dedicated 5 V / 3 A supply with a large capacitor next to the module (peak current above 2 A), and UART PPP at 921600 baud with RTS/CTS flow control (two more pins, proposed GPIO 38 and 39, plus a modem power-enable pin on GPIO 40). Confirm the SIM's APN with the carrier, and ask about IoT/M2M plans for production. The modem code will be written behind a compile-time flag (`APP_ENABLE_MODEM`, default off) so it does not rot while unfittable.

---

## 4. Networking

### 4.1 Interfaces

| Interface | Link | Role |
|---|---|---|
| `ETH` (W5500) | RJ45 | Link to the controller; also the internet uplink in shared-LAN mode |
| `PPP` (4G modem) | UART | Internet uplink in production (deferred) |
| `Wi-Fi` (on-chip) | | Possible future uplink for sites with Wi-Fi; not in v1 |

### 4.2 Network modes

The mode is a stored setting (`cfg_net_mode`), read at boot.

| | **Shared LAN** (default, bench) | **Private link** (production) |
|---|---|---|
| Addressing | DHCP | Static `10.10.10.1/30`, no gateway |
| Ethernet is | The uplink **and** the path to the controller | **Only** the cable to the controller |
| Controller address | Stored config (`ctrl_ip`) | Stored config; provisioned as `10.10.10.2` |
| Uplink | Ethernet, once it has an address | None until the modem exists |
| Controller needs internet for Mode A | Yes, through the same LAN | Via its own Ethernet or 4G module `[VERIFY Q14]` |
| Security | Anything on that LAN can reach the controller | Isolated point-to-point cable |

The private-link interface has **no default gateway**, so internet traffic never leaks onto the controller cable and controller traffic never goes out over 4G.

![Figure 4: Network topology, address plan and uplink variants](docs/images/fig-04-network-topology.png)

### 4.3 Network manager behaviour

- Brings up the W5500 over SPI2 and derives a unique MAC from the chip's base MAC. The hostname is `ledbridge`.
- Reports four events through one callback: `ETH_UP/DOWN` (a usable address on the port) and `UPLINK_UP/DOWN` (internet path available). The application starts SNTP on `UPLINK_UP` and stops it on `UPLINK_DOWN`. Callbacks run on the system event task and must be short.
- "Uplink up" means *has an IP address*, not *internet works*. SNTP success is the real proof.
- If the Ethernet chip does not answer (wrong board, wiring fault), start fails cleanly with `APP_ERR_NET_ETH_INIT` and the rest of the firmware continues.
- There is no stop or re-init function. If the chip wedges, the recovery path is a watchdog reboot.
- Future: reconnect backoff for the modem, modem power-cycling after repeated PPP failures, optional LAN to 4G failover with hysteresis.

### 4.4 Data budget (4G)

| Traffic | Estimate |
|---|---|
| Manifest poll, unchanged (HTTP 304) | under 1 KB per poll; at 5 min intervals about 8 MB per month |
| Telemetry | about 1 KB per 5 min; about 9 MB per month |
| Events (batched) | a few KB per day |
| Media downloads (Mode A) | 0 for the agent; the controller downloads on its own uplink |
| Media downloads (Mode B) | 2-5 MB per asset through the agent |

Plan roughly 1-5 GB per month per screen depending on mode and content churn. Large downloads are throttled and prefer off-peak windows.

### 4.5 Security note for shared-LAN mode

The controller API is plain HTTP, signed with HMAC-MD5. On a shared LAN any host can send requests to it (they still need valid signatures, but nothing is encrypted). Use a separate router or guest network for bench work, and change the controller's default Wi-Fi AP password. Production uses the private link.

---

## 5. Device to cloud communication

### 5.1 Transport and style

- **HTTPS (TLS 1.2+) REST with JSON**, using `esp_http_client` over mbedTLS.
- **Pull model.** The agent polls; the cloud never connects to the site.
- Default poll interval **120 s** (configurable per device, 60-300 s), using `ETag` / `If-None-Match` so unchanged polls return `304`.
- TLS needs a valid clock to check certificates. Time comes from NTP (UDP, so it works before TLS); the `Date` header of a cloud response is a fallback source (Section 8.2, `time_svc`).
- Dev builds accept a plain `http://` cloud URL so the mock cloud can run without certificates. Production builds refuse it.
- Optional later enhancement: an MQTT-over-TLS wake-up channel so urgent commands do not wait for the next poll (roadmap, Section 14).

### 5.2 Authentication

- Each device has a **unique client certificate** (mutual TLS), issued during provisioning (Section 13).
- Fallback if mTLS is impractical on a given deployment: per-device bearer token in the `Authorization` header, rotated by the cloud. Both are supported by `config_store`.
- The cloud rejects any request whose certificate subject does not match the `device_id` in the path.

### 5.3 Endpoints (v1)

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/v1/devices/{id}/manifest` | Fetch desired state (supports `ETag`, returns `200` or `304`) |
| `POST` | `/v1/devices/{id}/ack` | Report result of applying a manifest revision |
| `POST` | `/v1/devices/{id}/telemetry` | Periodic health snapshot |
| `POST` | `/v1/devices/{id}/events` | Batched events (apply results, faults, play records) |
| `POST` | `/v1/devices/{id}/commands/{cid}/result` | Result of a remote command |
| `PUT` | `/v1/devices/{id}/screenshot` | Upload a screenshot taken on request |
| `POST` | `/v1/provision/claim` | First-boot enrolment (Section 13) |

All requests carry `X-Device-Fw: <version>` and `X-Request-Id: <uuid>` for tracing.

### 5.4 Manifest (cloud to device)

The manifest is the single source of truth for a screen. It contains assets, ready-made controller programs, device-level schedules, pending commands and the target firmware.

```json
{
  "schema": 1,
  "device_id": "dev_0001",
  "revision": 482,
  "generated_at": "2026-12-09T10:00:00Z",
  "valid_until": "2026-12-16T10:00:00Z",

  "controller": {
    "controller_id": "C16L-D00-A000F",
    "screen": { "width": 384, "height": 384 },
    "timezone": "Asia/Kolkata",
    "delivery_mode": "controller_pull"
  },

  "assets": [
    {
      "id": "ast_a1",
      "type": "video",
      "url": "https://cdn.example.com/m/ast_a1.mp4?exp=1765360000&sig=...",
      "url_expires_at": "2026-12-10T10:00:00Z",
      "bytes": 3200000,
      "md5": "46318c4df4968f716061e5fc2ad22401",
      "sha256": "9f2c...e1"
    }
  ],

  "programs": [
    {
      "uuid": "slot-s9",
      "name": "acme_dec_afternoon",
      "play_control": {
        "duration": "00:00:15",
        "week": { "enable": "Mon,Tue,Wed,Thur,Fri,Sat,Sun" },
        "date": [ { "start": "2026-12-09", "end": "2026-12-12" } ],
        "time": [ { "start": "12:00:00", "end": "18:00:00" } ]
      },
      "area": [
        {
          "x": 0, "y": 0, "width": 384, "height": 384,
          "item": [
            { "type": "video", "asset_ref": "ast_a1", "aspectRatio": false }
          ]
        }
      ]
    }
  ],

  "device_schedule": {
    "luminance": [
      {
        "timeRange": "06:00:00~21:00:00",
        "dateRange": "2026-12-01~2027-12-31",
        "WeekFilter": "Mon,Tue,Wed,Thur,Fri,Sat,Sun",
        "MonthFilter": "Jan,Feb,Mar,Apr,May,Jun,Jul,Aug,Sep,Oct,Nov,Dec",
        "data": "100"
      },
      {
        "timeRange": "21:00:00~06:00:00",
        "dateRange": "2026-12-01~2027-12-31",
        "WeekFilter": "Mon,Tue,Wed,Thur,Fri,Sat,Sun",
        "MonthFilter": "Jan,Feb,Mar,Apr,May,Jun,Jul,Aug,Sep,Oct,Nov,Dec",
        "data": "35"
      }
    ],
    "screen": []
  },

  "commands": [],

  "firmware": {
    "target_version": "1.2.0",
    "url": "https://cdn.example.com/fw/1.2.0.bin",
    "sha256": "ab12...9c",
    "min_version": "1.0.0"
  }
}
```

Notes:

- `programs[]` uses the **Huidu program schema** with two additions: `play_control` (snake_case in our schema, mapped to `playControl` on the wire) and `asset_ref`. The agent expands each `asset_ref` into the controller's `file`, `fileMd5` and `fileSize` fields using the `assets` table. This keeps URLs fresh and keeps the manifest compact. The mock controller rejects a program that still contains `asset_ref` or `play_control`, which catches expansion bugs early.
- `url_expires_at` allows the cloud to re-issue URLs on every manifest without changing `revision` semantics: `revision` increments only when the *content or schedule* changes, not when URLs rotate.
- `md5` is required by the controller; `sha256` is our own integrity check. Both are provided.
- `device_schedule` must always carry the **complete** set of device schedules the screen should have, because `setScheduledTask` replaces all existing tasks (Section 6.3).
- `valid_until` is the **staleness horizon**. If the cloud stays unreachable past this time, the agent flags the device as running on an expired schedule (Section 9), but the controller keeps playing what it has.

### 5.5 Manifest authenticity

The cloud signs the **raw response body bytes** with an **ECDSA P-256 / SHA-256** key. The signature and key id travel in HTTP headers:

```
X-Manifest-Signature: <base64 DER signature>
X-Manifest-Key-Id: k1
```

- Signing the raw bytes avoids JSON canonicalisation problems on a microcontroller.
- Verification uses mbedTLS (hardware-accelerated on the S3). The public key set (current plus next) is baked into the firmware and updatable through signed OTA.
- ECDSA is used instead of Ed25519 because it is natively supported by mbedTLS.
- The agent rejects any manifest with a bad signature, a `revision` lower than the last applied one (replay protection), or a `device_id` mismatch.

### 5.6 Acknowledgement (device to cloud)

```json
{
  "revision": 482,
  "status": "applied",
  "applied_at": "2026-12-09T10:02:41Z",
  "programs_applied": ["slot-s9"],
  "controller_program_count": 6,
  "duration_ms": 8420,
  "error": null
}
```

`status` is one of `applied`, `partial`, `failed`, `skipped`. On failure, `error` holds `{ "stage": "...", "code": "...", "detail": "..." }`. The `code` is the firmware's error name (for example `APP_ERR_CTRL_REJECTED`) and `detail` is the short human-readable reason from the failing module (for the controller, the text kept by `ctrl_adapter_last_detail()`).

### 5.7 Commands

Commands are delivered inside the manifest (`commands[]`) so they ride the same authenticated, signed channel.

```json
{
  "id": "cmd_7731",
  "type": "set_brightness",
  "args": { "level": 60, "duration_s": 3600 },
  "issued_at": "2026-12-09T09:58:00Z",
  "expires_at": "2026-12-09T10:58:00Z"
}
```

| Type | Controller call | Notes |
|---|---|---|
| `reboot_controller` | `rebootDevice` | optional `delay`, 0 to 3600 s |
| `screen_on` / `screen_off` | `openDeviceScreen` / `closeDeviceScreen` | |
| `set_brightness` | `setDeviceProperty` (`luminance`) | override reverts after `duration_s`; may interact with scheduled brightness tasks `[VERIFY Q16]` |
| `play_program` | `demandProgram` (`index`) | index base and stability are unknown `[VERIFY Q9]` |
| `resync` | none | forces a fresh manifest reconcile |
| `screenshot` | `GET /api/screenshot/{id}` | uploaded via `PUT /screenshot` |
| `reboot_agent` | none | agent restarts itself |

Rules: commands are idempotent by `id`; the agent stores executed ids (ring of 32) in NVS to avoid double execution; expired commands are dropped and reported as `expired`.

![Figure 5: Manifest poll, verify and apply sequence](docs/images/fig-05-manifest-sync-sequence.png)

![Figure 6: Remote command lifecycle](docs/images/fig-06-command-flow.png)

### 5.8 Telemetry

Sent every 5 minutes (configurable, 60 to 3600 s) and on state changes.

```json
{
  "ts": "2026-12-09T10:05:00Z",
  "fw": "1.1.3",
  "uptime_s": 86412,
  "applied_revision": 482,
  "net": { "uplink": "ppp", "rssi_csq": 21, "operator": "Jio", "ip": "10.x.x.x" },
  "sys": { "heap_free": 182340, "psram_free": 6291456, "temp_c": 41.5, "reset_reason": "power_on" },
  "sd": { "ok": true, "free_mb": 28412 },
  "rtc": { "ok": true, "drift_ms": 120 },
  "controller": {
    "reachable": true,
    "screen_open": true,
    "luminance": 100,
    "fw_app": "7.10.78.1",
    "gsm_signal": 4,
    "program_count": 6
  }
}
```

The `controller` block comes straight from `ctrl_adapter_get_status()`. The controller's own clock is converted to UTC there, so clock drift on the controller can be reported and alerted on.

### 5.9 Error and versioning rules

- `4xx` from the cloud: do not retry blindly. `401/403` triggers re-authentication and an alert; `409` on ack means the cloud already has a newer state.
- `5xx` or network failure: retry with exponential backoff and jitter.
- Every payload has a `schema` integer. The agent ignores unknown fields and refuses a manifest with a `schema` higher than it understands (and reports it, so the cloud can schedule an OTA).

---

## 6. Device to controller communication

### 6.1 Huidu Device HTTP SDK summary

Verified against the official SDK README (Huidu `cn.huidu.device.sdk`, Device HTTP API description).

| Item | Value |
|---|---|
| Protocol | HTTP/1.1, JSON bodies, plain HTTP (no TLS) |
| Port | `30080` |
| Paths | `/api/device/{id}`, `/api/program/{id}`, `/api/file/{id}`, `/api/screenshot/{id}`, `GET /api/device/list/` |
| Style | `POST` with `{ "method": "...", "data": ... }` (the controller id is in the URL) |
| Success | top-level `"message": "ok"`, plus a per-device entry `{ "id", "message": "ok", "data": "kSuccess" }` inside a `data` array |
| Prerequisite 1 | **Engineering card**: a `D` in the middle of the ID (e.g. `C16L-D00-A000F`). Other cards do not support the SDK |
| Prerequisite 2 | An `sdkKey` and `sdkSecret` from Huidu support (the developer platform is not open) |
| Prerequisite 3 | **HTTP SDK enabled** on the controller. The Android series only needs the latest firmware; the regular ARM/Linux series (C16L, C08L, D16, D36, ...) needs `SetHttpApiEnable` sent once with Huidu's SDK test tool |
| Credential init | The key and secret are written to the device **once**, either on `http://<controller-ip>:30080/login/` or through `/api/sdkkey/`. **They cannot be initialised again**, so keep a sealed backup `[VERIFY Q2]` |
| Side effect | Enabling the HTTP SDK takes over some standard functions. Settings in other software (HDPlayer), such as scheduled power on/off, may stop working `[VERIFY Q16]` |
| Version rule | The SDK version used must be at most the device's API version |

### 6.2 Request signing

Every request carries these headers:

| Header | Value |
|---|---|
| `sdkKey` | Developer key provisioned on the device |
| `date` | Current UTC time in RFC 1123 format, e.g. `Wed, 09 Dec 2026 10:02:41 GMT` (what JavaScript's `toUTCString()` produces) |
| `sign` | Lowercase hex of `HMAC-MD5(key = sdkSecret, message = body + sdkKey + date)` |
| `requestId` | UUID, for log tracing |
| `Content-Type` | `application/json` (POST) |

For `GET` requests with no body (the device list), the message is just `sdkKey + date`. The **file upload** interface uses the same shape with the body left out: `HMAC-MD5(key = sdkSecret, message = sdkKey + date)`, because multipart bodies are not signed.

Implementation notes:

- `ctrl_adapter_sign()` streams the three parts into one HMAC computation (mbedTLS, `MBEDTLS_MD_MD5`), so large bodies are never copied.
- It is checked at boot against the RFC 2202 HMAC-MD5 test vector (key `Jefe`, message `what do ya want for nothing?`, digest `750c783e6ab0b503eaa86e310a5db738`). The Python mock controller verifies the same vector.
- The agent refuses to sign while the clock is not valid. How strict the controller is about clock skew and replays is unknown `[VERIFY Q4]`.
- The `sdkSecret` is never logged and never leaves the device (Section 10).

![Figure 7: Controller request signing flow](docs/images/fig-07-request-signing.png)

### 6.3 Operations the agent uses

| Agent action | Huidu call | Status |
|---|---|---|
| Check online and identity | `GET /api/device/list/` | implemented (`ping`) |
| Read identity and settings | `getDeviceProperty` | implemented |
| Read health | `getDeviceStatus` | implemented |
| Read programs | `/api/program/` `getAll` (returns `uuid` and `name` only) | implemented |
| Write programs | `/api/program/` `replace` (`append`, `update`, `remove` also exist) | `replace` implemented |
| Device schedules | `setScheduledTask` (**replaces all tasks**), `getScheduledTask` | `set` implemented |
| Brightness override | `setDeviceProperty` (`luminance`) | implemented |
| Screen control | `openDeviceScreen` / `closeDeviceScreen` | implemented |
| Force a program | `demandProgram` (`index`) | implemented |
| Reboot | `rebootDevice` (`delay`) | implemented |
| Upload media (Mode B) | `POST /api/file/{id}`, multipart; the reply contains a signed URL for the stored file | planned (`media_cache`) |
| Screenshot | `GET /api/screenshot/{id}`; the reply carries the image as base64 `[VERIFY Q15]` | planned |

Not used in v1: `getPeriodicTask` / `setPeriodicTask` (the controller polling a URL) and `pushStatus`. They exist for dynamic text areas, not for content delivery.

**`setScheduledTask` replaces everything.** Sending only a brightness schedule would delete any screen, volume and relay schedules already on the controller. The agent therefore always sends the complete `device_schedule` from the manifest, and the cloud always emits the complete set. Scheduled tasks use `timeRange`, `dateRange`, `WeekFilter` and `MonthFilter` fields; the spec's own example uses time ranges that cross midnight here (`18:00:00~08:00:00`), unlike `playControl` windows (Section 7.3).

### 6.4 Reconciliation

`getAll` returns only each program's `uuid` and `name`, not its content. The agent therefore cannot diff content by reading the controller. The strategy:

1. **The agent is the source of truth for what it last applied.** It stores `{revision, sha256(programs payload)}` in NVS (`applied` blob) and a copy of the last-good payload in flash or on the SD card.
2. **Change detection** compares the new manifest's program payload hash with the stored hash. Identical means no controller write at all. This also minimises flash wear on the controller.
3. **Apply** sends the full desired program list with `replace` `[VERIFY Q1: confirm that replace overwrites the entire program list]`. A single call is preferred over many `append`/`remove` calls because it is closer to atomic.
4. **Verify** by calling `getAll` and checking that the returned set of `uuid`s equals the desired set.
5. **Drift check** runs every few hours (`DRIFT_CHECK_INTERVAL_S`): `getAll` is compared with the expected `uuid` set. A mismatch (for example someone used HDPlayer) triggers a re-apply and an event.

The controller adapter hides the specific method choice behind a small interface so the strategy can change after Phase 0 testing without touching the rest of the firmware.

![Figure 8: Reconcile and apply flowchart](docs/images/fig-08-apply-flowchart.png)

### 6.5 Media delivery modes

Each device is configured with one mode in the manifest (`delivery_mode`) and a stored default (`cfg_delivery`).

| | **Mode A: `controller_pull` (default)** | **Mode B: `agent_upload` (fallback)** |
|---|---|---|
| How | The program item's `file` is the CDN URL; the controller downloads it directly | The agent downloads to SD, verifies, then uploads to the controller through `/api/file/` |
| Needs | Controller has its own internet path (its Ethernet or built-in 4G) | Only the agent has internet |
| Agent bandwidth | None for media | Full media size |
| Agent storage | Not needed | SD cache with LRU eviction |
| Complexity | Low | Higher (multipart streaming, cache, retries) |
| Failure modes | URL expiry, controller download failure | Upload interruption, W5500 throughput, SD wear |

If a file already exists on the controller (matched by `fileMd5` and `fileSize`), it is not downloaded again `[VERIFY Q3]`.

Mode B detail:

1. Download in 16 KB chunks to `/sdcard/tmp/{id}.part`, computing SHA-256 and MD5 on the fly.
2. On hash match, rename atomically to `/sdcard/cache/{id}`.
3. Upload to `/api/file/{controller_id}` as `multipart/form-data` using the file-interface signing rule, streaming from SD without loading the file into RAM.
4. Use the returned name or URL in the program item's `file` field `[VERIFY Q5]`.

![Figure 9: Media delivery modes A and B](docs/images/fig-09-media-delivery-modes.png)

### 6.6 Controller error handling

The behaviour below is implemented in `ctrl_adapter`.

| Situation | Behaviour |
|---|---|
| Ethernet has no address | Fail at once with `APP_ERR_NET_CTRL_LINK_DOWN`; no retries |
| No answer (connect refused, timeout) | Retry up to 3 times (2 s, 5 s, 15 s), re-signing each attempt; then `APP_ERR_CTRL_UNREACHABLE`. The link state is rechecked between attempts |
| HTTP 401 or 403 | `APP_ERR_CTRL_AUTH` immediately; no retry; alert on repeats (bad key, secret or clock) |
| Other non-200 HTTP status | `APP_ERR_CTRL_HTTP`; no retry |
| `message` not `ok`, or entry `data` not `kSuccess` | `APP_ERR_CTRL_REJECTED`; the controller's text is kept as the failure detail |
| Reply is not valid JSON, empty, or over 64 KB | `APP_ERR_CTRL_BAD_RESPONSE` |
| Clock not valid | `APP_ERR_TIME_INVALID`; the request is not sent |
| Another request already running | Wait up to 3 s, then `APP_ERR_CTRL_BUSY` |
| Apply succeeded but `getAll` mismatch | Re-apply once; then report `partial` (reconciler) |
| Controller unreachable at apply time | Keep the manifest pending; retry with backoff; keep the cloud informed in telemetry (reconciler) |

Per-call timeouts: 5 s for small calls, 30 s for `replace`, 120 s for file upload. Only **one** controller request is in flight at a time (a mutex in the adapter) to avoid overloading the controller. Every operation is idempotent, so retrying after a lost reply is safe. Whether `replace` blocks until media has downloaded is unknown, and may make 30 s too short `[VERIFY Q18]`. How the real controller reports a bad signature (HTTP status or a message in a 200 reply) is also unknown `[VERIFY Q17]`; both are handled.

---

## 7. Scheduling

### 7.1 Principle

Scheduling is **compiled in the cloud and executed by the controller.** The agent does not run a schedule engine and does not need a timezone database.

### 7.2 Layers

| Layer | Where | Mechanism |
|---|---|---|
| Bookings | Cloud | Human-friendly: "Acme, 12:00-18:00, Dec 9-12, all weekdays, 15 s spots" |
| Compiled programs | Cloud, delivered in manifest | Huidu programs with `playControl` (`date`, `time`, `week`, `duration`) |
| Playback | Controller | Native rotation and window enforcement |
| Brightness / screen / volume / relay windows | Controller | `setScheduledTask` with time/date/week/month filters (the full set, every time) |
| Overrides | Agent, on cloud command | Immediate `setDeviceProperty` or `demandProgram` |

![Figure 10: Schedule compilation pipeline](docs/images/fig-10-schedule-compilation.png)

### 7.3 Compilation rules

1. **Resolve in site-local time.** Each device has an IANA timezone. The compiler evaluates bookings in that zone, including daylight-saving transitions, and emits wall-clock values for the controller.
2. **Split multi-day bookings.** `playControl` has independent `date` ranges and daily `time` periods, so a booking with partial first and last days becomes up to three programs: first-day partial, full middle days, last-day partial.
3. **Never emit a `playControl` window that crosses midnight.** Split at `00:00:00` to avoid ambiguity `[VERIFY Q7]`. (Scheduled tasks are different: the spec's own examples cross midnight.)
4. **Resolve conflicts before compiling.** The controller has no priority concept; it rotates every eligible program. The cloud decides who wins when bookings overlap, and the manifest only contains what should actually play.
5. **Fallback content by complement.** A default "house" program with no restrictions would rotate *with* ads all day. The compiler therefore gives the fallback program time windows that are the **complement** of ad coverage `[VERIFY Q8: what the controller shows when no program is eligible]`.
6. **Share of voice.** Rotation is sequential per eligible program, with `duration` per program. Ad frequency is controlled by how many programs (and what durations) are eligible in a window.
7. **Rolling horizon.** The compiler emits the next **7 days** (configurable) and recompiles at least daily, so a device that goes offline still has several days of correct playback. `valid_until` marks the end of that horizon.
8. **Deterministic IDs.** Program `uuid`s derive from the booking-slot id, so recompilation yields identical IDs for unchanged slots and the diff stays minimal. The maximum `uuid` length is unknown, so keep them short `[VERIFY Q19]`.

### 7.4 Example

Booking: Dec 9 at 15:00 to Dec 11 at 11:00, 15-second spots.

| Program | `date` | `time` |
|---|---|---|
| `slot-s9-a` | 2026-12-09 | 15:00:00-23:59:59 |
| `slot-s9-b` | 2026-12-10 | 00:00:00-23:59:59 |
| `slot-s9-c` | 2026-12-11 | 00:00:00-11:00:00 |

![Figure 11: Timeline example showing programs, fallback and brightness windows over one day](docs/images/fig-11-schedule-timeline.png)

### 7.5 Time and timezone handling

- The agent's system clock is always **UTC**. A clock counts as *valid* only when a trusted source set it **and** it reads at or after 2026-01-01 (`TIME_MIN_VALID_EPOCH`, raised at each release). Until then, signing and timestamp checks are refused.
- Sources, best first: **NTP** (SNTP, three servers, hourly); the **HTTP `Date` header** of a cloud response (about 1 s accuracy, used only when nothing better exists); the **RTC** (if enabled and its oscillator-stop flag is clear); **retained** time that survived a software reset (trusted least).
- Intervals and timeouts use the monotonic uptime counter, never the wall clock.
- The controller's own clock and timezone determine when `playControl` windows trigger. Provisioning sets the controller timezone and syncs its clock. `ctrl_adapter_get_status()` converts the controller's `time` property (local time) to UTC using the offset in `time.timeZone`, so the agent can compare it with its own clock and report drift `[VERIFY Q6: which properties are writable for time and timezone]`.
- Clock drift on the controller is an alert condition because every schedule depends on it.

---

## 8. Firmware architecture (ESP32-S3)

### 8.1 Stack

- **ESP-IDF 5.4.0**, C, FreeRTOS, built with **PlatformIO** (`espressif32` platform pinned to 6.10.0). Newer platform releases ship ESP-IDF 6.x, which changes the mbedTLS stack that our HMAC-MD5 and ECDSA code depend on; migration is a post-MVP task.
- Libraries: `esp_http_client`, `esp_https_ota`, `esp_modem` (later), `esp_eth` (W5500), `esp_sntp`, mbedTLS, `cJSON`, FatFs, NVS.
- Build and CI: PlatformIO builds, host-side unit tests where practical, signed images for release.

### 8.2 Modules

Source layout: one folder per module under `src/`, each holding its `.h` and `.c`, wired together in `src/main.c`. Headers are included by module path (`#include "net_mgr/net_mgr.h"`). The component's source list in `src/CMakeLists.txt` is explicit.

| Module | Responsibility | Status |
|---|---|---|
| `common` | `app_config.h` (all constants), `app_errors.h/.c` (error table), `app_types.h` (shared structs) | done |
| `board` | `board_pins.h` (pin map) | done |
| `config_store` | NVS-backed identity, credentials, settings, applied state, command history | done |
| `time_svc` | Clock validity and sources, SNTP, optional DS3231, time parse and format helpers | done |
| `net_mgr` | W5500 Ethernet, two network modes, uplink and link events | done |
| `ctrl_adapter` | Huidu SDK client: signing, requests, retries, reply checking | written |
| `verify` | ECDSA manifest verification, SHA-256 / MD5 hashing, replay and validity checks | planned |
| `cloud_client` | mTLS session, manifest, ack, telemetry, events, commands endpoints, backoff | planned |
| `reconciler` | Compares manifest to applied state, drives the apply state machine | planned |
| `media_cache` | Mode B only: download, hash, cache, LRU eviction, upload streaming | planned |
| `cmd_exec` | Executes commands idempotently, tracks executed ids | planned |
| `telemetry` | Collects health data from all modules and the controller | planned |
| `event_log` | Persistent event queue with batch upload and size caps | planned |
| `ota_mgr` | Signed firmware download, partition switch, rollback confirmation | planned |
| `provision` | First-boot claim, certificate storage, factory reset | planned |
| `watchdog` | Task watchdog registration, liveness reporting, fault escalation | planned |
| `diag_console` | Diagnostic shell (disabled or locked in production) | planned |

Module behaviour already fixed:

- **`config_store`.** One NVS namespace (`ledbridge`). Keys: `cfg_ver`, `device_id`, `cloud_url`, `cloud_token`, `cloud_cert`, `cloud_key`, `ctrl_id`, `ctrl_ip`, `sdk_key`, `sdk_secret`, `applied`, `cmd_ring`, `cfg_poll_s`, `cfg_telem_s`, `cfg_delivery`, `cfg_net_mode`, `cfg_tz`. Every setter validates: ids allow only letters, digits, `-` and `_` (they end up in URLs); the cloud URL must be `https://` with no trailing slash (`http://` only in dev builds); the controller IP must be valid IPv4; PEM values must start with `-----BEGIN `. Poll interval is clamped to 60-300 s and telemetry to 60-3600 s. The applied-state blob and the 32-entry command ring are versioned and packed, so a struct change elsewhere cannot silently misread flash. A mutex makes the module thread-safe. Secrets are never logged. In dev builds, missing values are seeded from a gitignored `dev_defaults.h`; stored values are never overwritten.
- **`time_svc`.** See Section 7.5. Parse and format helpers use their own calendar maths (no dependence on libc timezone behaviour) and accept only the strict UTC forms `YYYY-MM-DDTHH:MM:SSZ` and RFC 1123.
- **`net_mgr`.** See Section 4.3.
- **`ctrl_adapter`.** See Sections 6.2, 6.3 and 6.6. Public calls block for up to about 25 s in the worst case, so they are used only from the apply and command tasks, never from event callbacks.

![Figure 12: Firmware software architecture and module dependencies](docs/images/fig-12-firmware-architecture.png)

### 8.3 Tasks

Priorities and sizes are constants in `app_config.h`. FreeRTOS: a higher number is a higher priority. lwIP's TCP/IP task runs at 18, so all of our tasks stay below it except the watchdog heartbeat, which only wakes briefly.

| Task | Core | Priority | Stack | Period / trigger |
|---|---|---|---|---|
| `net_task` | 0 | high (10) | 4 KB | event driven |
| `sync_task` | 1 | medium (5) | 10 KB | every 120 s, or on wake event |
| `apply_task` | 1 | medium (5) | 8 KB | on new revision |
| `telemetry_task` | 1 | low (3) | 8 KB | every 300 s |
| `event_flush_task` | 1 | low (3) | 8 KB | every 60 s, or when queue is large |
| `cmd_task` | 1 | medium (5) | 8 KB | on command |
| `time_task` | 0 | medium (5) | 4 KB | RTC check hourly and after NTP syncs; **only exists when the RTC is enabled** |
| `ota_task` | 1 | medium (5) | 10 KB | on firmware change |
| `watchdog_task` | 0 | highest (20) | 3 KB | 5 s heartbeat |

Rules: no task blocks without a timeout; long-running tasks register with the task watchdog (`esp_task_wdt`, 30 s); only one TLS session to the cloud is open at a time to bound memory (so sync, telemetry and event upload share a cloud-session mutex); `time_task` deliberately blocks for up to an hour and is therefore not registered with the watchdog. Stack sizes are conservative first guesses to be tuned with `uxTaskGetStackHighWaterMark`.

### 8.4 Boot sequence

As implemented in `app_main`, with planned steps marked:

1. ROM bootloader, then second-stage bootloader (secure-boot verified in production).
2. `config_store_init()`; in dev builds, seed missing values from `dev_defaults.h`. Load settings.
3. `time_svc_init()`: set UTC, adopt retained time and the RTC (if enabled).
4. `ctrl_adapter_init()`: load controller credentials (stays "not ready" if missing).
5. `net_mgr_init()`, register the event callback, `net_mgr_start()`. On `UPLINK_UP`, start SNTP.
6. Wait for a valid clock (planned: before any signed call).
7. *(planned)* Check controller reachability; first manifest fetch; reconcile.
8. *(planned)* Mark the running firmware **valid** only after a successful cloud contact and controller check (OTA rollback guard).

![Figure 13: Boot and startup sequence](docs/images/fig-13-boot-sequence.png)

### 8.5 Sync and apply state machine

```
IDLE -> POLLING -> VERIFYING -> PLANNING -> [FETCHING_ASSETS] -> APPLYING -> VERIFYING_APPLY -> ACKING -> IDLE
                       |            |              |                 |              |
                       v            v              v                 v              v
                    REJECTED      NO_CHANGE      RETRY_WAIT       ROLLBACK        RETRY_WAIT
```

- `POLLING`: conditional GET with `If-None-Match`.
- `VERIFYING`: signature, schema, revision, device id, validity window.
- `PLANNING`: payload hash vs. stored hash; expands `asset_ref`; builds Huidu JSON.
- `FETCHING_ASSETS`: Mode B only.
- `APPLYING`: controller `replace`, then `setScheduledTask` with the full set.
- `VERIFYING_APPLY`: `getAll` uuid comparison.
- `ROLLBACK`: after repeated failure, re-apply the last-good payload and report.
- A minimum interval between controller writes (default 60 s) prevents write storms.

### 8.6 Persistent storage

**NVS** (24 KB partition, encrypted when flash encryption is on): the keys listed in Section 8.2. Usage is logged at boot (currently about 150 of 756 entries). Dev builds store secrets unencrypted; production requires flash and NVS encryption.

**Flash `storage` partition** (2 MB FAT, wear-levelled): last-good payload and a small event buffer, so the SD card is not a dependency.

**SD card layout** (optional, SPI mode):

```
/sdcard/
  state/last_good_payload.json
  state/last_manifest.json
  cache/        (Mode B media, LRU)
  tmp/          (partial downloads)
  events/       (rotating event log, capped)
  logs/         (rotating diagnostics, capped)
```

The SD card is a **convenience, not a dependency**. If it fails, the agent keeps running in Mode A with state in flash and reports the fault. Long filenames are enabled (`CONFIG_FATFS_LFN_HEAP`).

### 8.7 Flash partition layout (16 MB)

| Partition | Offset | Size | Notes |
|---|---|---|---|
| bootloader, partition table | 0x0, 0x8000 | default | |
| `nvs` | 0x9000 | 24 KB | configuration and secrets |
| `nvs_keys` | 0xF000 | 4 KB | NVS encryption keys (flagged encrypted) |
| `otadata` | 0x10000 | 8 KB | active slot tracking |
| `phy_init` | 0x12000 | 4 KB | |
| `coredump` | 0x13000 | 64 KB | crash dumps for field diagnosis |
| `ota_0` | 0x30000 | 3 MB | application |
| `ota_1` | 0x330000 | 3 MB | application |
| `storage` | 0x630000 | 2 MB | FAT, wear-levelled |
| *(free)* | 0x830000 | about 7.8 MB | reserve |

Secure boot v2 needs a larger bootloader area, so this table will shift before production eFuses are burned.

![Figure 14: Flash partition layout and OTA slots](docs/images/fig-14-flash-partitions.png)

### 8.8 Memory budget

- Internal RAM: TLS record buffers, task stacks, lwIP, the Ethernet driver. Measured at startup before networking: about 370 KB free.
- PSRAM (8 MB octal): JSON documents (manifest, program payloads), upload and download buffers, log queues. Large allocations go to PSRAM automatically (anything above 4 KB), and mbedTLS is configured to place its big buffers there. Measured free at startup: about 8.3 MB.
- Keep a minimum free-heap watermark (default 40 KB internal) and report it in telemetry. Falling below it triggers a controlled restart before a crash.

### 8.9 Logging, console and diagnostics

- The console runs over the **native USB-C port** (USB serial/JTAG), because the board has no UART bridge. If the board is not detected for flashing, hold BOOT, tap RESET, release BOOT.
- Structured logs with levels, rate-limited. Secrets, headers and request bodies are never logged.
- Crash dumps stored in the `coredump` partition and uploaded as an event after reboot. (A harmless "incorrect size of core dump image" message appears on boards that held other data before; it clears after a real crash or a flash erase.)
- `reset_reason` is included in the first telemetry after boot.
- A diagnostic shell for service engineers (status, force sync, show config with secrets masked); locked or removed in production.

### 8.10 Build environments and feature flags

| Flag | Where | Effect |
|---|---|---|
| `APP_ENV_DEV` / `APP_ENV_PROD` | `platformio.ini` | Exactly one must be defined or the build fails. Dev enables `http://` cloud URLs, dev-default seeding, and the startup bench loop |
| `APP_ENABLE_RTC` | `app_config.h` or `platformio.ini` | Default 0. Enables the DS3231 driver and RTC repair task |
| `APP_ENABLE_MODEM` | planned | Default 0. Will enable the 4G PPP backend |
| `APP_BENCH_CTRL_WRITE` | `platformio.ini` (commented) | Lets the startup bench **write** to the controller (replace programs, change brightness). Only for the mock |

Compile-time guards also catch a mismatch between the watchdog constant and `sdkconfig`, and an out-of-range poll interval.

### 8.11 Error handling convention

Functions return `esp_err_t`. Generic failures use ESP-IDF's codes; project failures use `APP_ERR_*` codes from one table-driven list (`app_errors.h`), grouped by subsystem (config, time, net, cloud, verify, controller, apply, media, command, OTA). Helpers give a greppable name for logs, a human-readable description for cloud acks, a *retryable* flag for backoff decisions, and a *benign* flag for "nothing to do" outcomes such as `APP_ERR_NOT_MODIFIED` and `APP_ERR_NO_CHANGE`.

---

## 9. Reliability and failure handling

| Failure | Detection | Behaviour | User-visible effect |
|---|---|---|---|
| Cloud unreachable | Poll failures | Back off; continue; alert after threshold | None; screen keeps playing compiled schedule |
| Schedule horizon passes while offline | `valid_until` elapsed | Flag `stale_schedule`; keep last programs | Screen continues; stale content risk |
| Uplink drops | `UPLINK_DOWN` event | Stop SNTP; keep running; reconnect when it returns | None while offline |
| Controller unreachable | Retries exhausted | Mark unreachable; alert | Screen continues as last programmed |
| Controller rejects apply | Non-`kSuccess` | Retry; then roll back to last-good; report | Screen continues previous content |
| Controller auth failure | HTTP 401/403 | No retry; alert (key, secret or clock problem) | Screen continues; no updates |
| Asset download fails (Mode B) | Hash/IO error | Retry; skip asset; report | Slot may be skipped |
| Controller cannot download (Mode A) | `getAll` ok but file missing `[VERIFY Q10]` | Re-apply; fall back to Mode B if configured | Slot may show blank or skip |
| SD card failure | Mount/IO errors | Disable cache and log to SD; use flash storage | None; Mode B unavailable |
| Clock not valid | Validity flag | Refuse to sign; use NTP when possible | Controller commands paused until time is valid |
| Ethernet chip not responding | `APP_ERR_NET_ETH_INIT` at start | Log, continue without networking; watchdog reboot policy decides | Screen continues |
| Agent crash or hang | Watchdog | Auto restart; boot reason reported | None (controller independent) |
| Bad OTA image | Boot validation failure | Automatic rollback to previous slot | None |
| Power loss mid-apply | Reboot with pending state | On boot, compare stored hash with controller `getAll`; re-apply if needed | None |
| Clock drift on controller | Telemetry comparison | Resync via property set; alert | Schedule windows may be off until fixed |

**The most important property:** the screen keeps playing from the controller regardless of any agent, cloud or network failure.

![Figure 15: Offline and failure decision flow](docs/images/fig-15-failure-decision-flow.png)

---

## 10. Security

### 10.1 Trust boundaries

| Boundary | Trust | Controls |
|---|---|---|
| Internet to cloud | Untrusted | TLS, authN/Z, rate limits, WAF |
| Cloud to agent | Semi-trusted channel | mTLS, signed manifest, replay protection |
| Agent to controller | Local, unencrypted | Production: dedicated point-to-point cable, static IPs, no gateway, HMAC-signed requests. Bench: shared LAN (Section 4.5) |
| Controller to CDN | Public internet (Mode A) | HTTPS URLs, MD5/size check by the controller; our SHA-256 is verified in Mode B only |
| Physical access to cabinet | Hostile possible | Secure boot, flash encryption, debug ports disabled, tamper-resistant enclosure where feasible |

![Figure 16: Trust boundaries and security controls](docs/images/fig-16-trust-boundaries.png)

### 10.2 Identity and secrets

- **Device identity:** per-device ECDSA key pair and certificate issued at provisioning; the private key never leaves the device (ideally generated on-device).
- **Huidu SDK secret:** stored only in NVS; delivered during provisioning over the authenticated channel; never present in manifests, logs or the dashboard. Because it can only be initialised once on the controller, the cloud keeps a sealed backup in a secrets manager `[VERIFY Q2]`. In memory it is held only inside `ctrl_adapter`, and temporary copies are wiped.
- **Cloud signing key:** held in an HSM or cloud KMS; firmware embeds the public key set (current plus next) for rotation.
- **Dev secrets:** bench values live in `src/config_store/dev_defaults.h`, which is gitignored. Never commit real keys; the committed template contains placeholders only.

### 10.3 Firmware protections (production builds)

- Secure Boot v2 and flash encryption (eFuse settings are irreversible; development units stay unlocked).
- JTAG and ROM download mode disabled through eFuses.
- Signed OTA only, with anti-rollback version check.
- NVS encryption bound to flash encryption.

### 10.4 Controller hardening

- Change the controller Wi-Fi AP password from the default. The SDK returns it in plain text from `getDeviceProperty` (`wifi.ap.passwd`, default `hd12345678`) to anyone holding the SDK key, or disable the AP entirely.
- Never expose port `30080` beyond the point-to-point link.
- Restrict controller management to the agent; document the factory-reset procedure.

### 10.5 Known weak points and mitigations

| Weakness | Mitigation |
|---|---|
| Controller API is plain HTTP | Physically isolated link in production; no routing to other networks |
| HMAC-MD5 is a dated primitive | Acceptable on an isolated link; do not rely on it across any shared network |
| Replay window of the `date` header unknown `[VERIFY Q4]` | Keep the link isolated; ensure accurate time |
| Bench shared LAN exposes the controller API | Separate router or guest network for bench work |
| Dev builds accept `http://` cloud URLs and store secrets unencrypted | Dev only; production validation refuses `http://`, and production enables flash and NVS encryption |
| Media URLs are bearer links | Content-addressed public ad media is low sensitivity; TTL 6-24 h; rotate on every manifest |
| Compromised cloud account | Role separation, approval workflow, audit logs, manifest signing key stored apart from the API |

---

## 11. Cloud platform

### 11.1 Services

| Service | Role |
|---|---|
| API (REST) | Dashboard and device endpoints |
| Auth | Users, roles, device certificates |
| Media service | Upload handling, validation, transcode jobs |
| Schedule compiler | Bookings to programs; runs on change and on a daily timer |
| Manifest builder | Assembles per-device manifest, signs it, serves with `ETag` |
| Telemetry ingest | Time-series storage and alert rules |
| Notification | Email/webhook alerts on faults |
| Audit | Immutable log of user and device actions |

### 11.2 Media pipeline

1. User uploads a source file (size and type limits enforced).
2. Virus/format validation and metadata probe.
3. FFmpeg transcode to the target wall: exact pixel size, H.264, `yuv420p`, 30 fps, no B-frames, bitrate and duration within controller limits `[VERIFY Q11]`. Images are resized to the wall.
4. Compute SHA-256 and MD5; store under a content-addressed key (`ast_<hash>`); keep the original for re-encoding.
5. Mark as ready after a review/approval step (a public screen needs a moderation gate).
6. Publish through the CDN; assets are immutable.

Because walls differ in resolution, an asset is transcoded **per target resolution profile**, and bookings reference the profile-specific rendition.

![Figure 17: Media upload, transcode and publish pipeline](docs/images/fig-17-media-pipeline.png)

### 11.3 Data model (core entities)

| Entity | Key fields |
|---|---|
| `tenant` | id, name, limits |
| `user` | id, tenant, role |
| `site` | id, tenant, address, timezone |
| `device` | id, site, controller_id, model, resolution, delivery_mode, status, fw, cert_fingerprint |
| `asset` | id, tenant, source, renditions[], md5, sha256, bytes, status, approved_by |
| `campaign` | id, tenant, name, assets, status |
| `booking` | id, campaign, device(s), start/end (local), recurrence, duration, priority |
| `compiled_program` | id, device, uuid, play_control, asset_ref, source_booking, revision |
| `manifest_revision` | device, revision, hash, generated_at, signature_key_id |
| `command` | id, device, type, args, status, issued_by, expires_at |
| `telemetry_sample` | device, ts, metrics |
| `event` | device, ts, type, payload |

![Figure 18: Cloud data model](docs/images/fig-18-data-model.png)

### 11.4 Access control

| Role | Capabilities |
|---|---|
| Platform admin | Everything, including device provisioning and firmware rollout |
| Tenant admin | Manage users, sites, devices, bookings within their tenant |
| Advertiser / uploader | Upload media and propose bookings; no device control |
| Operator | Device commands, brightness, health; no billing |
| Viewer | Read-only dashboards and reports |

All state-changing actions are audit-logged. Remote commands and firmware rollouts require elevated roles.

---

## 12. Observability and proof-of-play

### 12.1 Health monitoring

- Alerts: device offline beyond threshold, controller unreachable, controller auth failures, stale schedule, low SD space, high temperature, repeated apply failures, clock drift (agent or controller), weak 4G signal, firmware out of date.
- Dashboards: fleet map and status, per-device history, apply and command logs.

### 12.2 Proof-of-play

The controller API documented so far does **not** report individual play events `[VERIFY Q12]`. We therefore build evidence in layers:

1. **Scheduled-play record:** the compiler knows exactly which programs were eligible in each window.
2. **Health-qualified record:** the agent's telemetry shows whether the device was online, the controller reachable and the screen open during each window.
3. **Spot verification:** periodic or on-demand screenshots stored with timestamps, for audit sampling.
4. **Gap reporting:** outages, apply failures and screen-off periods are subtracted from billable windows.

Events sent to the cloud:

```json
{
  "events": [
    {
      "ts": "2026-12-09T10:02:41Z",
      "type": "apply_result",
      "revision": 482,
      "status": "applied"
    },
    {
      "ts": "2026-12-09T12:00:00Z",
      "type": "window_state",
      "program_uuid": "slot-s9",
      "screen_open": true,
      "controller_reachable": true
    }
  ]
}
```

The cloud combines events and schedule to produce per-campaign delivery reports with an explicit confidence level (`scheduled`, `health_verified`, `screenshot_verified`).

![Figure 19: Telemetry, events and proof-of-play data flow](docs/images/fig-19-telemetry-and-proof-of-play.png)

---

## 13. Provisioning and lifecycle

### 13.1 Factory and site provisioning

1. **Factory:** flash firmware, burn eFuses (production), generate device key pair, register the device in the cloud.
2. **Controller preparation:**
   1. Confirm it is an **engineering card** (a `D` in the ID).
   2. **Enable the HTTP SDK.** Android series: update to the latest firmware. Regular series: send `SetHttpApiEnable` once with Huidu's SDK test tool.
   3. Obtain `sdkKey` and `sdkSecret` from Huidu support and **initialise them once** (the `/login/` page or `/api/sdkkey/`). Seal a backup, because re-initialisation is refused.
   4. Set a static IP (or note its DHCP address), the timezone, and sync the clock.
   5. Change the Wi-Fi AP password.
3. **Install:** connect the Ethernet cable and power; in production the device reaches the cloud over 4G.
4. **Claim:** the installer scans the device QR code in the dashboard; the cloud binds the device to a site and issues its certificate and controller credentials, which the agent stores in NVS.
5. **First sync:** manifest with default content; the agent verifies, applies and acknowledges.
6. **Acceptance test:** ping, status read, screenshot, brightness change, reboot test.

On the bench, steps 4 to 6 are replaced by `dev_defaults.h` seeding and the mock controller (Section 18).

![Figure 20: Provisioning and claim flow](docs/images/fig-20-provisioning-flow.png)

### 13.2 Firmware updates (OTA)

- The cloud sets the target version in the manifest (`firmware` block), staged by cohort: canary devices first, then wider rollout.
- The agent downloads over HTTPS, verifies SHA-256 and signature, writes to the inactive slot, reboots into it.
- The new image is marked valid only after a successful cloud contact **and** controller check. Otherwise the bootloader rolls back.
- OTA is deferred when the controller is mid-apply and during configured quiet windows.

![Figure 21: OTA update and rollback flow](docs/images/fig-21-ota-flow.png)

### 13.3 Decommissioning and replacement

- Revoke the device certificate in the cloud.
- A replacement agent claims the same controller and receives credentials through a controlled re-provisioning flow.
- Wipe procedure clears NVS and the SD card.

---

## 14. Feature roadmap

| Feature | MVP (v1.0) | v1.1 | v2 |
|---|:-:|:-:|:-:|
| Provisioning, mTLS identity | yes | | |
| Signed manifest sync (poll) | yes | | |
| Program apply with verify and rollback | yes | | |
| Brightness and screen schedules | yes | | |
| Telemetry and event upload | yes | | |
| Watchdog, crash reporting | yes | | |
| Signed OTA with rollback | yes | | |
| Remote commands (reboot, brightness, screen) | | yes | |
| `demandProgram` / force play | | yes | |
| On-demand screenshots | | yes | |
| Mode B media cache and upload | | yes | |
| 4G modem (PPP) and private-link production topology | | yes | |
| DS3231 RTC | | yes | |
| MQTT wake-up channel | | | yes |
| Link failover (LAN and 4G) | | | yes |
| Enhanced proof-of-play | | | yes |
| Dynamic content areas (live text/data) | | | yes |

---

## 15. Testing strategy

| Level | What | Today |
|---|---|---|
| Compile and static checks | Warnings enabled; compile-time guards on constants | in use |
| Known-answer tests | HMAC-MD5 vector (firmware at boot, mock controller at startup); time parse/format round trips and bad-input rejection | in use |
| Host-side tools | Mock controller and signed probe client | in use (Section 18) |
| Host unit tests | Manifest verification, JSON expansion, compiler logic | planned |
| Cloud tests | Compiler property tests (no overlaps, correct splits, DST), API contract tests | planned |
| Hardware-in-loop bench | ESP32 and mock (later real) controller; scripted apply, verify and rollback | after the ETH board arrives |
| Fault injection | Dropped requests, delayed replies, wrong secret, clock skew (mock flags); later pulled network, power loss mid-apply, corrupted files, expired URLs | partly in use |
| Soak tests | Weeks unattended with periodic changes; memory and flash-wear tracking | planned |
| Field pilot | One real screen with remote monitoring before fleet rollout | planned |
| Security tests | Bad signatures, replayed manifests, stolen-token scenarios, port scans on the link | planned |

---

## 16. Open questions and assumptions

These must be closed in Phase 0 against a real engineering-card controller.

| ID | Question | Why it matters |
|---|---|---|
| Q1 | Does `replace` overwrite the entire program list, or only matching `uuid`s? | Determines apply strategy and rollback |
| Q2 | If `sdkKey`/`sdkSecret` are lost, what is the recovery path (factory reset, Huidu support)? They can only be initialised once | Disaster recovery and replacement flow |
| Q3 | Does the controller skip downloads when a file with the same `fileMd5`/`fileSize` exists, and does it garbage-collect files when programs are removed? | Storage planning, flash wear |
| Q4 | How strict is the controller about the `date` header skew, and is there replay protection? | Clock requirements and security posture |
| Q5 | Exact `file` value to use after `/api/file/` upload (name vs. returned URL)? | Mode B implementation |
| Q6 | Which properties can set controller time and timezone, and in what format? | Provisioning and drift correction |
| Q7 | Do `playControl` time windows crossing midnight work, and how do `date` and `time` combine? | Compiler correctness |
| Q8 | What does the controller show when no program is eligible? | Fallback design |
| Q9 | Is `demandProgram.index` positional (0- or 1-based), and stable across `replace`? | Force-play feature |
| Q10 | What happens to a program whose video URL fails to download or expires? | Failure handling |
| Q11 | Supported codecs, resolutions, bitrates, file sizes, max programs and total storage? | Transcoding profile, limits |
| Q12 | Does any API expose play counts or current-program information? | Proof-of-play design |
| Q13 | Does the controller keep its programs and schedule across power loss and firmware upgrade? | Offline guarantee |
| Q14 | Does the controller have its own internet path at target sites (Ethernet or built-in 4G)? | Mode A vs. Mode B |
| Q15 | Screenshot response format and size | Memory handling on the ESP32 |
| Q16 | Behaviour of HDPlayer-managed features after the HTTP SDK is enabled (e.g. scheduled power), and how a brightness override interacts with scheduled brightness tasks | Avoiding conflicting settings |
| Q17 | How does a real controller report a bad signature: an HTTP 401/403, or a 200 with an error message? (Both are handled; the mock supports both) | Alerting and error classification |
| Q18 | Does `replace` return only after media has finished downloading? If so, is 30 s enough? | Apply timeout and progress tracking |
| Q19 | Maximum length and allowed characters of a program `uuid` | Compiler naming scheme |
| Q20 | Does the HTTP SDK enable flag survive power cycles, firmware upgrades and factory reset? | Provisioning checklist and recovery |

---

## 17. Implementation status

| Area | Component | State |
|---|---|---|
| Build | PlatformIO project, `sdkconfig.defaults`, 16 MB partition table | done |
| Firmware | `common` (config, errors, types), `board` | done |
| Firmware | `config_store` | done; verified on hardware |
| Firmware | `time_svc` (with RTC driver) | done; parse and format verified on hardware; NTP and RTC paths untested |
| Firmware | `net_mgr` | done; clean failure path verified on a board without a W5500; Ethernet path untested |
| Firmware | `ctrl_adapter` | written; signing test vector built in; network paths untested on hardware |
| Firmware | `verify`, `cloud_client`, `reconciler`, `media_cache`, `cmd_exec`, `telemetry`, `event_log`, `ota_mgr`, `provision`, `watchdog`, `diag_console` | planned |
| Tools | `tools/mock_controller.py`, `tools/ctrl_probe.py` | done; verified on a PC |
| Tools | mock cloud and key-generation helper | planned |
| Cloud | API, compiler, media pipeline, dashboard | not started |
| Hardware | Waveshare ESP32-S3-ETH | ordered; arrives soon |
| Hardware | RTC, 4G modem | deferred |

---

## 18. Development environment and bench testing

### 18.1 Toolchain

- VS Code with the **PlatformIO** extension (not the Espressif ESP-IDF extension; building through the wrong one compiles for the wrong chip and ignores `src/`).
- `platformio.ini`: platform `espressif32 @ 6.10.0`, framework `espidf`, board `esp32-s3-devkitc-1` with 16 MB flash and the custom partition table. The ESP-IDF defaults file is passed explicitly with `board_build.cmake_extra_args`.
- Python 3.9 or newer for the tools (standard library only).

### 18.2 Gotchas

- `sdkconfig.defaults` is only read when no generated `sdkconfig.agent-dev` exists. After editing it, delete the generated file and rebuild. The file name must be exactly `sdkconfig.defaults`.
- New source files must be added to the explicit list in `src/CMakeLists.txt`, and new ESP-IDF components to `PRIV_REQUIRES`.
- Values stored in NVS are never overwritten by `dev_defaults.h`. Use PlatformIO's *Erase Flash* to re-seed.
- The firmware needs a valid clock to sign controller requests, so the bench needs a working uplink for NTP.

### 18.3 Mock controller

`tools/mock_controller.py` implements the HTTP SDK on port 30080 so the whole controller path can be exercised without hardware. It checks the HMAC-MD5 signature exactly like the real device, answers the device, program and device-list interfaces with the formats in Section 6.1, and **rejects malformed program or schedule data** (snake_case `play_control`, an unexpanded `asset_ref`, bad MD5, midnight-crossing `playControl` windows, wrong weekday names). It is intentionally stricter than the real controller so our own bugs show up early.

Options carry the unresolved assumptions and fault injection:

| Option | Purpose |
|---|---|
| `--replace-mode all\|by-uuid` | Q1: replace semantics |
| `--demand-base 0\|1` | Q9: `demandProgram` index base |
| `--auth-fail-mode status\|body` | Q17: how a bad signature is reported |
| `--max-skew S` | Q4: tolerated clock difference |
| `--drop-first N` | Close the connection without answering the first N requests (exercises retries) |
| `--delay S`, `--replace-delay S` | Slow replies (exercises timeouts and retry safety) |

`/_mock/state` dumps what the mock holds and `/_mock/reset` clears it. The mock cannot answer the questions about media downloading, the empty-schedule display, or the real device's error behaviour; those need real hardware.

`tools/ctrl_probe.py` is an independently written signed client (`list`, `props`, `status`, `programs`, plus write commands that need `--write`).

### 18.4 Bench procedure

1. Run the mock on a PC on the same LAN as the board; note the PC's IP and allow Python through the firewall on private networks.
2. Copy `dev_defaults.example.h` to `dev_defaults.h`; set the controller id, IP (the PC) and the mock's key and secret (`dev-sdk-key`, `dev-sdk-secret` by default).
3. Erase flash once if old values are stored; flash and monitor.
4. The startup bench (dev builds) waits for the uplink and a valid clock, then runs ping, status and `getAll`. Add `-DAPP_BENCH_CTRL_WRITE=1` to also run replace, brightness and screen tests.
5. Walk the fault-injection scenarios and compare the log with the expected retry and error behaviour (wrong secret gives `APP_ERR_CTRL_AUTH` with no retries; `--drop-first 2` gives two retries and then success).

![Figure 22: Bench test setup (board, router, PC running the mock)](docs/images/fig-22-bench-setup.png)

---

## Appendix A: Glossary

| Term | Meaning |
|---|---|
| Controller | Huidu LED control card (e.g. HD-C16L) driving the panels |
| Engineering card | Controller whose ID contains `D` and which supports the HTTP SDK |
| Edge agent | The ESP32-S3 device in this project |
| Manifest | Signed JSON describing the desired state of one screen |
| Program | Huidu playback unit: areas containing items (video, image, text...) |
| `playControl` | Huidu program node defining duration, weekdays, date ranges, daily time windows |
| Scheduled task | Huidu device-level schedule for screen, volume, brightness or relay |
| Mode A / Mode B | Media delivery by the controller itself vs. through the agent |
| Shared LAN / Private link | The two network modes (Section 4.2) |
| Revision | Monotonic integer that increases when a device's content or schedule changes |
| NTP / SNTP | Network Time Protocol: asks a time server for the current UTC time over UDP port 123 |

## Appendix B: References

- Huidu Device HTTP SDK and protocol description: https://gitee.com/szhuidu/cn.huidu.device.sdk
- ESP-IDF programming guide: https://docs.espressif.com/projects/esp-idf/
- Waveshare ESP32-S3-ETH documentation: https://docs.waveshare.com/ESP32-S3-ETH
- Waveshare ESP32-S3-ETH wiki: https://waveshare.com/wiki/ESP32-S3-ETH
- Community pinout reference for the board: https://www.espboards.dev/esp32/waveshare-esp32-s3-eth/
- ESP-IDF `esp_modem` component: https://docs.espressif.com/projects/esp-protocols/esp_modem/docs/latest/README.html