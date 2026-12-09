# Architecture

**Project:** LED Signage Cloud Bridge
**Document status:** Draft v0.1, 2026-12-09
**Audience:** Firmware, cloud and hardware developers working on this project

---

## How to read this document

- **Figures.** Every place that needs a diagram has a numbered image placeholder pointing to `docs/images/`. Drop the file in with the same name and the figure will render.
- **`[VERIFY]` tags.** Anything we have not yet confirmed against real hardware or Huidu documentation is marked `[VERIFY Qn]`. Each tag maps to a row in [Section 16, Open Questions](#16-open-questions-and-assumptions). Treat these as assumptions until the Phase 0 tests close them.
- **Time.** All timestamps in cloud-to-device messages are UTC (ISO 8601). Local time appears only inside Huidu controller payloads, where the controller requires it.

---

## 1. Purpose and scope

### 1.1 Problem

Huidu LED controllers (HD-C16L, HD-D16 and related models) play content reliably, but their vendor cloud limits storage and offers no open API for building a custom scheduling or advertising platform. We want to run our own cloud platform and still use Huidu hardware for playback.

### 1.2 Solution in one paragraph

An **ESP32-S3 edge agent** sits next to each LED controller. It connects outbound to our cloud over 4G or Ethernet, fetches a signed *manifest* describing what the screen should play, and translates that into calls to the controller's local **Huidu Device HTTP SDK** (port `30080`). Scheduling is compiled in the cloud into the controller's own native `playControl` windows, so the screen keeps playing correctly even if the agent or the network goes down.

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

| Block | Part | Purpose |
|---|---|---|
| MCU | ESP32-S3 (8 MB flash, 8 MB PSRAM, e.g. N8R8) | Dual core, enough RAM for TLS and JSON, hardware crypto, SDMMC host |
| Wired Ethernet | WIZnet W5500 over SPI | Point-to-point link to the controller; optional LAN uplink |
| Cellular (optional) | SIMCom A7670C (Cat-1) or SIM7600G-H (Cat-4) over UART | Internet uplink for sites without LAN |
| Local storage | microSD, 16-64 GB, 4-bit SDMMC | Log buffer, last-known-good state, media cache (Mode B, Section 6.5) |
| RTC | DS3231 over I2C, CR2032 backup | Accurate UTC for request signing and offline operation |
| Power | 5 V / 3 A buck converter from cabinet 5 V rail | 4G modules draw bursts up to about 2 A |
| Status | 2-3 LEDs, optional buzzer | Link, sync and fault indication |
| Debug | UART header, tag-connect or pin header for JTAG | Bring-up and field service (disabled in production) |

The earlier USB mass-storage (pendrive) approach is **not used**. The ESP32-S3 is still the right chip because of PSRAM, hardware crypto acceleration and the 4-bit SDMMC host.

![Figure 2: Edge board hardware block diagram](docs/images/fig-02-hardware-block-diagram.png)

### 3.2 Power and cabinet integration

- Take 5 V from the LED cabinet supply through a protected buck stage (fuse, TVS, bulk capacitance near the modem).
- Keep the modem antenna away from the controller and LED data cables.
- Plan for outdoor temperature range, condensation and vibration (conformal coating, enclosure rating).
- Provide a hardware reset path (watchdog pulling EN, plus an external reset pad).

![Figure 3: Cabinet wiring and power distribution](docs/images/fig-03-power-and-wiring.png)

### 3.3 Pin assignments

Defined in a separate file, `hardware/pinmap.md`, so firmware and PCB stay in sync. SDMMC, SPI and I2C pins on the ESP32-S3 are remappable through the GPIO matrix, so no pin choices are baked into this document.

---

## 4. Networking

### 4.1 Interfaces

| Interface | Link | Role |
|---|---|---|
| `ETH` (W5500) | Direct cable to controller | Local control link to the Huidu SDK, plain HTTP |
| `PPP` (modem) | 4G LTE | Internet uplink (primary on sites without LAN) |
| `ETH` as uplink (alternative) | Site LAN | Internet uplink where LAN exists; then the controller needs a second path (switch or second port) |

Because the W5500 is one interface, a site with both a LAN uplink and a controller link needs a small switch, or the 4G path is used for the uplink.

### 4.2 Address plan (default)

| Node | Address |
|---|---|
| Edge agent, controller-facing side | `10.10.10.1/30` |
| Huidu controller | `10.10.10.2/30` (static; set `eth.dhcp` to false) |

The controller-facing interface has **no default gateway**. The uplink interface is the default route, so internet traffic never leaks onto the controller link and controller traffic never goes out over 4G. In ESP-IDF this is configured through `esp_netif` route priorities.

![Figure 4: Network topology, address plan and uplink variants](docs/images/fig-04-network-topology.png)

### 4.3 Connectivity management

- Reconnect with exponential backoff and jitter (1 s up to 5 min).
- Modem power-cycle through `PWRKEY` after repeated PPP failures.
- Optional uplink failover (LAN to 4G) with hysteresis so it does not flap.
- Report signal quality (`AT+CSQ`) in telemetry.

### 4.4 Data budget (4G)

| Traffic | Estimate |
|---|---|
| Manifest poll, unchanged (HTTP 304) | under 1 KB per poll; at 5 min intervals about 8 MB per month |
| Telemetry | about 1 KB per 5 min; about 9 MB per month |
| Events (batched) | a few KB per day |
| Media downloads (Mode A) | 0 for the agent; the controller downloads on its own uplink |
| Media downloads (Mode B) | 2-5 MB per asset through the agent |

Plan roughly 1-5 GB per month per screen depending on mode and content churn. Large downloads are throttled and prefer off-peak windows.

---

## 5. Device to cloud communication

### 5.1 Transport and style

- **HTTPS (TLS 1.2+) REST with JSON**, using `esp_http_client` over mbedTLS.
- **Pull model.** The agent polls; the cloud never connects to the site.
- Default poll interval **120 s** (configurable per device, 60-300 s), using `ETag` / `If-None-Match` so unchanged polls return `304`.
- Optional later enhancement: an MQTT-over-TLS wake-up channel so urgent commands do not wait for the next poll (roadmap, Section 14).

### 5.2 Authentication

- Each device has a **unique client certificate** (mutual TLS), issued during provisioning (Section 13).
- Fallback if mTLS is impractical on a given deployment: per-device bearer token in the `Authorization` header, rotated by the cloud.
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

- `programs[]` uses the **Huidu program schema** with two additions: `play_control` (snake_case in our schema, mapped to `playControl` on the wire) and `asset_ref`. The agent expands each `asset_ref` into the controller's `file`, `fileMd5` and `fileSize` fields using the `assets` table. This keeps URLs fresh and keeps the manifest compact.
- `url_expires_at` allows the cloud to re-issue URLs on every manifest without changing `revision` semantics: `revision` increments only when the *content or schedule* changes, not when URLs rotate.
- `md5` is required by the controller; `sha256` is our own integrity check. Both are provided.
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

`status` is one of `applied`, `partial`, `failed`, `skipped`. On failure, `error` holds `{ "stage": "...", "code": "...", "detail": "..." }`.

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
| `reboot_controller` | `rebootDevice` | optional `delay` |
| `screen_on` / `screen_off` | `openDeviceScreen` / `closeDeviceScreen` | |
| `set_brightness` | `setDeviceProperty` (`luminance`) | override reverts after `duration_s` |
| `play_program` | `demandProgram` (`index`) | index is positional `[VERIFY Q9]` |
| `resync` | none | forces a fresh manifest reconcile |
| `screenshot` | `GET /api/screenshot/{id}` | uploaded via `PUT /screenshot` |
| `reboot_agent` | none | agent restarts itself |

Rules: commands are idempotent by `id`; the agent stores executed ids in NVS to avoid double execution; expired commands are dropped and reported as `expired`.

![Figure 5: Manifest poll, verify and apply sequence](docs/images/fig-05-manifest-sync-sequence.png)

![Figure 6: Remote command lifecycle](docs/images/fig-06-command-flow.png)

### 5.8 Telemetry

Sent every 5 minutes (configurable) and on state changes.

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

### 5.9 Error and versioning rules

- `4xx` from the cloud: do not retry blindly. `401/403` triggers re-authentication and an alert; `409` on ack means the cloud already has a newer state.
- `5xx` or network failure: retry with exponential backoff and jitter.
- Every payload has a `schema` integer. The agent ignores unknown fields and refuses a manifest with a `schema` higher than it understands (and reports it, so the cloud can schedule an OTA).

---

## 6. Device to controller communication

### 6.1 Huidu Device HTTP SDK summary

| Item | Value |
|---|---|
| Protocol | HTTP/1.1, JSON bodies, plain HTTP (no TLS) |
| Port | `30080` |
| Base paths | `/api/device/{id}`, `/api/program/{id}`, `/api/file/{id}`, `/api/screenshot/{id}` |
| Style | `POST` with `{ "method": "...", "data": ... }` |
| Success | `"message": "ok"` and per-device `"data": "kSuccess"` |
| Prerequisite | Engineering card (a `D` in the middle of the ID); SDK key and secret issued by Huidu and initialised on the device once |
| Side effect | Enabling the HTTP SDK takes over some functions that HDPlayer otherwise controls (for example scheduled power on/off) |

### 6.2 Request signing

Every request carries these headers:

| Header | Value |
|---|---|
| `sdkKey` | Developer key provisioned on the device |
| `date` | Current UTC time in RFC 1123 format, e.g. `Wed, 09 Dec 2026 10:02:41 GMT` |
| `sign` | Lowercase hex of `HMAC-MD5(key = sdkSecret, message = body + sdkKey + date)` |
| `requestId` | UUID, for log tracing |
| `Content-Type` | `application/json` |

For `GET` requests with no body, the body is the empty string. The **file upload** interface uses a shorter rule: `HMAC-MD5(key = sdkSecret, message = sdkKey + date)`, since multipart bodies are not signed.

Implementation notes:

- mbedTLS provides HMAC-MD5 (`MBEDTLS_MD_MD5`); confirm `MBEDTLS_MD5_C` is enabled in `sdkconfig`.
- The `date` header must come from a valid clock. The agent refuses to sign when the RTC is unset and NTP has never succeeded. How strict the controller is about clock skew is unknown `[VERIFY Q4]`.
- The `sdkSecret` is never logged and never leaves the device (Section 10).

![Figure 7: Controller request signing flow](docs/images/fig-07-request-signing.png)

### 6.3 Operations the agent uses

| Agent action | Huidu method / endpoint | Used for |
|---|---|---|
| Discover and check | `GET /api/device/list/` | Confirm the controller is online and its ID |
| Read identity and settings | `getDeviceProperty` | Firmware versions, screen size, brightness, time, timezone |
| Read health | `getDeviceStatus` | Screen state, Ethernet/4G status, signal |
| Read programs | `/api/program/` `getAll` | Reconcile; returns `uuid` and `name` per program |
| Write programs | `/api/program/` `replace` / `append` / `update` / `remove` | Deliver the schedule |
| Upload media (Mode B) | `POST /api/file/{id}` (multipart) | Push a file to the controller |
| Device schedules | `setScheduledTask` / `getScheduledTask` | Brightness, volume, screen on/off, relay windows |
| Brightness override | `setDeviceProperty` | Immediate brightness change |
| Screen control | `openDeviceScreen` / `closeDeviceScreen` | Manual power |
| Force a program | `demandProgram` | Operator-triggered playback |
| Reboot | `rebootDevice` | Recovery |
| Screenshot | `GET /api/screenshot/{id}` | Verification and support |

The agent does **not** use the controller's polling-task or push-status features in v1. They are designed for dynamic text areas, not for content delivery.

### 6.4 Reconciliation

`getAll` returns only each program's `uuid` and `name`, not its content. The agent therefore cannot diff content by reading the controller. The strategy:

1. **The agent is the source of truth for what it last applied.** It stores `{revision, sha256(programs payload)}` in NVS and a copy of the last-good payload on the SD card.
2. **Change detection** compares the new manifest's program payload hash with the stored hash. Identical means no controller write at all. This also minimises flash wear on the controller.
3. **Apply** sends the full desired program list with `replace` `[VERIFY Q1: confirm that replace overwrites the entire program list]`. A single call is preferred over many `append`/`remove` calls because it is closer to atomic.
4. **Verify** by calling `getAll` and checking that the returned set of `uuid`s equals the desired set.
5. **Drift check** runs every few hours: `getAll` is compared with the expected `uuid` set. A mismatch (for example someone used HDPlayer) triggers a re-apply and an event.

The controller-adapter module hides the specific method choice behind a small interface (`apply_programs()`, `get_status()`, `set_schedule()`, ...) so the strategy can change after Phase 0 testing without touching the rest of the firmware.

![Figure 9: Reconcile and apply flowchart](docs/images/fig-09-apply-flowchart.png)

### 6.5 Media delivery modes

Each device is configured with one mode in the manifest (`delivery_mode`).

| | **Mode A: `controller_pull` (default)** | **Mode B: `agent_upload` (fallback)** |
|---|---|---|
| How | The program item's `file` is the CDN URL; the controller downloads it directly | The agent downloads to SD, verifies, then uploads to the controller through `/api/file/` |
| Needs | Controller has its own internet path (its Ethernet or built-in 4G) | Only the agent has internet |
| Agent bandwidth | None for media | Full media size |
| Agent storage | Not needed | SD cache with LRU eviction |
| Complexity | Low | Higher (multipart streaming, cache, retries) |
| Failure modes | URL expiry, controller download failure | Upload interruption, W5500 throughput, SD wear |

If a file already exists on the controller (matched by `fileMd5`/`fileSize`), it is not downloaded again `[VERIFY Q3]`.

Mode B detail:

1. Download in 16 KB chunks to `/sdcard/tmp/{id}.part`, computing SHA-256 and MD5 on the fly.
2. On hash match, rename atomically to `/sdcard/cache/{id}`.
3. Upload to `/api/file/{controller_id}` as `multipart/form-data` using the file-interface signing rule, streaming from SD without loading the file into RAM.
4. Use the returned name/URL in the program item's `file` field `[VERIFY Q5]`.

![Figure 8: Media delivery modes A and B](docs/images/fig-08-media-delivery-modes.png)

### 6.6 Controller error handling

| Situation | Behaviour |
|---|---|
| TCP connect or read timeout | Retry up to 3 times (2 s, 5 s, 15 s); then mark controller unreachable |
| HTTP non-200 | Log body; no blind retry on `4xx`; alert on repeated `401` (bad key or clock) |
| `message` not `ok` or `data` not `kSuccess` | Treat as failed; record controller's message in the ack |
| Apply succeeded but `getAll` mismatch | Re-apply once; then report `partial` |
| Controller unreachable at apply time | Keep manifest pending; retry with backoff; keep the cloud informed in telemetry |

Per-call timeouts: 5 s for small calls, 30 s for `replace`, 120 s for file upload. Only **one** controller request is in flight at a time (a mutex in the adapter) to avoid overloading the controller.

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
| Brightness / screen / relay windows | Controller | `setScheduledTask` with time/date/week/month filters |
| Overrides | Agent, on cloud command | Immediate `setDeviceProperty` or `demandProgram` |

![Figure 10: Schedule compilation pipeline](docs/images/fig-10-schedule-compilation.png)

### 7.3 Compilation rules

1. **Resolve in site-local time.** Each device has an IANA timezone. The compiler evaluates bookings in that zone, including daylight-saving transitions, and emits wall-clock values for the controller.
2. **Split multi-day bookings.** `playControl` has independent `date` ranges and daily `time` periods, so a booking with partial first and last days becomes up to three programs: first-day partial, full middle days, last-day partial.
3. **Never emit a window that crosses midnight.** Split at `00:00:00` to avoid ambiguity `[VERIFY Q7]`.
4. **Resolve conflicts before compiling.** The controller has no priority concept; it rotates every eligible program. The cloud decides who wins when bookings overlap, and the manifest only contains what should actually play.
5. **Fallback content by complement.** A default "house" program with no restrictions would rotate *with* ads all day. The compiler therefore gives the fallback program time windows that are the **complement** of ad coverage `[VERIFY Q8: what the controller shows when no program is eligible]`.
6. **Share of voice.** Rotation is sequential per eligible program, with `duration` per program. Ad frequency is controlled by how many programs (and what durations) are eligible in a window.
7. **Rolling horizon.** The compiler emits the next **7 days** (configurable) and recompiles at least daily, so a device that goes offline still has several days of correct playback. `valid_until` marks the end of that horizon.
8. **Deterministic IDs.** Program `uuid`s derive from the booking-slot id, so recompilation yields identical IDs for unchanged slots and the diff stays minimal.

### 7.4 Example

Booking: Dec 9 at 15:00 to Dec 11 at 11:00, 15-second spots.

| Program | `date` | `time` |
|---|---|---|
| `slot-s9-a` | 2026-12-09 | 15:00:00-23:59:59 |
| `slot-s9-b` | 2026-12-10 | 00:00:00-23:59:59 |
| `slot-s9-c` | 2026-12-11 | 00:00:00-11:00:00 |

![Figure 11: Timeline example showing programs, fallback and brightness windows over one day](docs/images/fig-11-schedule-timeline.png)

### 7.5 Time and timezone handling

- The agent holds time in **UTC** on the DS3231.
- NTP (`esp_sntp`) corrects the RTC whenever the uplink is up; the RTC bridges outages. Drift above a threshold (default 2 s) is logged.
- The controller's own clock and timezone determine when `playControl` windows trigger. Provisioning sets the controller timezone and syncs its clock, and the agent checks drift against `getDeviceProperty.time` during telemetry `[VERIFY Q6: which properties are writable for time and timezone]`.
- Clock drift on the controller is an alert condition because every schedule depends on it.

---

## 8. Firmware architecture (ESP32-S3)

### 8.1 Stack

- **ESP-IDF v5.x**, C (C++ allowed for modules that benefit), FreeRTOS.
- Libraries: `esp_http_client`, `esp_https_ota`, `esp_modem`, `esp_eth` (W5500), `esp_sntp`, mbedTLS, `cJSON`, FatFs (SDMMC), NVS.
- Build/CI: `idf.py` with a CI pipeline that builds, runs host-side unit tests and produces signed images.

### 8.2 Modules

| Module | Responsibility |
|---|---|
| `net_mgr` | Interface bring-up, PPP/Ethernet, route priorities, reconnect, failover |
| `time_svc` | DS3231 driver, NTP, RTC sync, time validity flag, RFC 1123 formatting |
| `cloud_client` | mTLS session, manifest/ack/telemetry/events/commands endpoints, backoff |
| `verify` | ECDSA manifest verification, SHA-256 / MD5 hashing, replay checks |
| `ctrl_adapter` | Huidu SDK client: signing, HTTP, per-method wrappers, mutex, result parsing |
| `reconciler` | Compares manifest to applied state, drives the apply state machine |
| `media_cache` | Mode B only: download, hash, cache, LRU eviction, upload streaming |
| `cmd_exec` | Executes commands idempotently, tracks executed ids |
| `telemetry` | Collects health data from all modules and the controller |
| `event_log` | Persistent event queue on SD with batch upload and size caps |
| `ota_mgr` | Signed firmware download, partition switch, rollback confirmation |
| `provision` | First-boot claim, certificate storage, factory reset |
| `config_store` | NVS-backed settings and secrets (encrypted) |
| `watchdog` | Task watchdog registration, liveness reporting, fault escalation |
| `diag_console` | UART diagnostic shell (disabled or locked in production) |

![Figure 12: Firmware software architecture and module dependencies](docs/images/fig-12-firmware-architecture.png)

### 8.3 Tasks

| Task | Core | Priority | Period / trigger |
|---|---|---|---|
| `net_task` | 0 | high | event driven |
| `sync_task` | 1 | medium | every 120 s, or on wake event |
| `apply_task` | 1 | medium | on new revision |
| `telemetry_task` | 1 | low | every 300 s |
| `event_flush_task` | 1 | low | every 60 s, or when queue is large |
| `cmd_task` | 1 | medium | on command |
| `time_task` | 0 | medium | NTP on connect, RTC check every hour |
| `ota_task` | 1 | medium | on firmware change |
| `watchdog_task` | 0 | highest | 5 s heartbeat |

Rules: no task blocks without a timeout; every long-running task registers with the task watchdog (`esp_task_wdt`, 30 s); only one TLS session to the cloud is open at a time to bound memory.

### 8.4 Boot sequence

1. ROM bootloader, then second-stage bootloader (secure-boot verified in production).
2. Mount NVS, load configuration and device identity; if missing, enter provisioning.
3. Init watchdog, RTC and logging; check `rtc.time_valid`.
4. Bring up Ethernet to the controller, then the uplink.
5. Check controller reachability (`getDeviceProperty`); record firmware versions.
6. NTP sync; fix the RTC.
7. First manifest fetch; reconcile.
8. Mark the running firmware **valid** only after a successful cloud contact and controller check (OTA rollback guard).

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
- `APPLYING`: controller `replace`.
- `VERIFYING_APPLY`: `getAll` uuid comparison.
- `ROLLBACK`: after repeated failure, re-apply the last-good payload from SD and report.
- A minimum interval between controller writes (default 60 s) prevents write storms.

### 8.6 Persistent storage

**NVS (encrypted when flash encryption is on):**

| Key | Content |
|---|---|
| `device_id` | Cloud device id |
| `cloud_cert`, `cloud_key` | Client certificate and private key (or key held in a protected partition) |
| `sdk_key`, `sdk_secret` | Huidu SDK credentials |
| `ctrl_id`, `ctrl_ip` | Controller identity and address |
| `applied_rev`, `applied_hash` | Last applied revision and payload hash |
| `executed_cmds` | Ring buffer of recent command ids |
| `cfg_*` | Poll interval, telemetry interval, delivery mode, timezone |

**SD card layout:**

```
/sdcard/
  state/last_good_payload.json
  state/last_manifest.json
  cache/        (Mode B media, LRU)
  tmp/          (partial downloads)
  events/       (rotating event log, capped)
  logs/         (rotating diagnostics, capped)
```

The SD card is a **convenience, not a dependency**. If it fails, the agent keeps running in Mode A with in-RAM state and reports the fault.

### 8.7 Flash partition layout (8 MB)

| Partition | Size | Notes |
|---|---|---|
| `bootloader` / `partition-table` | default | |
| `nvs` | 24 KB | configuration and secrets |
| `nvs_keys` | 4 KB | NVS encryption keys |
| `otadata` | 8 KB | active slot tracking |
| `phy_init` | 4 KB | |
| `ota_0` | about 2.5 MB | application |
| `ota_1` | about 2.5 MB | application |
| `coredump` | 64 KB | crash dumps for field diagnosis |
| `fs_data` (optional) | remainder | small config or CA bundle |

![Figure 14: Flash partition layout and OTA slots](docs/images/fig-14-flash-partitions.png)

### 8.8 Memory budget

- Internal RAM: TLS record buffers, task stacks, lwIP, Ethernet/PPP drivers.
- PSRAM: JSON documents (manifest, program payloads), upload/download buffers, log queues. Configure mbedTLS to allocate large buffers from PSRAM where possible.
- Rule of thumb: keep a minimum free-heap watermark (default 40 KB internal) and report it in telemetry. Falling below it triggers a controlled restart before a crash.

### 8.9 Logging and diagnostics

- Structured logs with levels, rate-limited, written to SD in rotating files (cap total size).
- Crash dumps stored in the `coredump` partition and uploaded as an event after reboot.
- `reset_reason` is included in the first telemetry after boot.
- A UART shell for service engineers (status, force sync, show config with secrets masked); locked or removed in production.

---

## 9. Reliability and failure handling

| Failure | Detection | Behaviour | User-visible effect |
|---|---|---|---|
| Cloud unreachable | Poll failures | Back off; continue; alert after threshold | None; screen keeps playing compiled schedule |
| Schedule horizon passes while offline | `valid_until` elapsed | Flag `stale_schedule`; keep last programs | Screen continues; stale content risk |
| 4G link drops | PPP down | Reconnect with backoff; modem power-cycle after N failures | None while offline |
| Controller unreachable | Connect/read timeouts | Retry; mark unreachable; alert | Screen continues as last programmed |
| Controller rejects apply | Non-`kSuccess` | Retry; then roll back to last-good; report | Screen continues previous content |
| Asset download fails (Mode B) | Hash/IO error | Retry; skip asset; report | Slot may be skipped |
| Controller cannot download (Mode A) | `getAll` ok but file missing `[VERIFY Q10]` | Re-apply; fall back to Mode B if configured | Slot may show blank or skip |
| SD card failure | Mount/IO errors | Disable cache and log to SD; run from RAM | None; Mode B unavailable |
| RTC lost or invalid | Validity flag, drift | Use NTP when possible; refuse to sign until valid | Controller commands paused until time is valid |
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
| Agent to controller | Local, unencrypted | Dedicated point-to-point cable, static IPs, no gateway, HMAC-signed requests |
| Controller to CDN | Public internet (Mode A) | HTTPS URLs, MD5/size check by the controller; our SHA-256 is verified in Mode B only |
| Physical access to cabinet | Hostile possible | Secure boot, flash encryption, debug ports disabled, tamper-resistant enclosure where feasible |

![Figure 16: Trust boundaries and security controls](docs/images/fig-16-trust-boundaries.png)

### 10.2 Identity and secrets

- **Device identity:** per-device ECDSA key pair and certificate issued at provisioning; the private key never leaves the device (ideally generated on-device).
- **Huidu SDK secret:** stored only in encrypted NVS; delivered during provisioning over the authenticated channel; never present in manifests, logs or dashboard. Because it can only be initialised once on the controller, the cloud keeps a sealed backup in a secrets manager `[VERIFY Q2: recovery path if lost]`.
- **Cloud signing key:** held in an HSM or cloud KMS; firmware embeds the public key set (current plus next) for rotation.

### 10.3 Firmware protections (production builds)

- Secure Boot v2 and flash encryption (eFuse settings are irreversible; development units stay unlocked).
- JTAG and ROM download mode disabled through eFuses.
- Signed OTA only, with anti-rollback version check.
- NVS encryption bound to flash encryption.

### 10.4 Controller hardening

- Change the controller Wi-Fi AP password from the default (the SDK exposes the AP password in `getDeviceProperty`) or disable the AP entirely.
- Never expose port `30080` beyond the point-to-point link.
- Restrict controller management to the agent; document the factory-reset procedure.

### 10.5 Known weak points and mitigations

| Weakness | Mitigation |
|---|---|
| Controller API is plain HTTP | Physically isolated link; no routing to other networks |
| HMAC-MD5 is a dated primitive | Acceptable on an isolated link; do not rely on it across any shared network |
| Replay window of the `date` header unknown `[VERIFY Q4]` | Keep the link isolated; ensure accurate time |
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

- Alerts: device offline beyond threshold, controller unreachable, stale schedule, low SD space, high temperature, repeated apply failures, clock drift, weak 4G signal, firmware out of date.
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
2. **Controller preparation:** confirm engineering card, enable HTTP SDK, initialise `sdkKey`/`sdkSecret`, set static IP, timezone and clock, change Wi-Fi AP password.
3. **Install:** connect the Ethernet cable and power; the device reaches the cloud over 4G/LAN.
4. **Claim:** the installer scans the device QR code in the dashboard; the cloud binds the device to a site and issues its certificate and controller credentials.
5. **First sync:** manifest with default content; the agent verifies, applies and acknowledges.
6. **Acceptance test:** screenshot, brightness change, reboot test.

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
| MQTT wake-up channel | | | yes |
| Link failover (LAN and 4G) | | | yes |
| Enhanced proof-of-play | | | yes |
| Dynamic content areas (live text/data) | | | yes |

---

## 15. Testing strategy

| Level | What |
|---|---|
| Host unit tests | Signing (HMAC-MD5 vectors), manifest verification, JSON expansion, compiler logic |
| Cloud tests | Compiler property tests (no overlaps, correct splits, DST), API contract tests |
| Hardware-in-loop bench | ESP32 and real controller on a bench; scripted apply, verify and rollback |
| Fault injection | Pull network, kill power mid-apply, corrupt files, expire URLs, skew clocks |
| Soak tests | Weeks unattended with periodic changes; memory and flash-wear tracking |
| Field pilot | One real screen with remote monitoring before fleet rollout |
| Security tests | Bad signatures, replayed manifests, stolen-token scenarios, port scans on the link |

---

## 16. Open questions and assumptions

These must be closed in Phase 0 against a real engineering-card controller.

| ID | Question | Why it matters |
|---|---|---|
| Q1 | Does `replace` overwrite the entire program list, or only matching `uuid`s? | Determines apply strategy and rollback |
| Q2 | If `sdkKey`/`sdkSecret` are lost, what is the recovery path (factory reset, Huidu support)? | Disaster recovery and replacement flow |
| Q3 | Does the controller skip downloads when a file with the same `fileMd5`/`fileSize` exists, and does it garbage-collect files when programs are removed? | Storage planning, flash wear |
| Q4 | How strict is the controller about the `date` header skew, and is there replay protection? | Clock requirements and security posture |
| Q5 | Exact `file` value to use after `/api/file/` upload (name vs. returned URL)? | Mode B implementation |
| Q6 | Which properties can set controller time and timezone, and in what format? | Provisioning and drift correction |
| Q7 | Do `playControl` time windows crossing midnight work, and how do `date` and `time` combine? | Compiler correctness |
| Q8 | What does the controller show when no program is eligible? | Fallback design |
| Q9 | Is `demandProgram.index` positional, and stable across `replace`? | Force-play feature |
| Q10 | What happens to a program whose video URL fails to download or expires? | Failure handling |
| Q11 | Supported codecs, resolutions, bitrates, file sizes, max programs and total storage? | Transcoding profile, limits |
| Q12 | Does any API expose play counts or current-program information? | Proof-of-play design |
| Q13 | Does the controller keep its programs and schedule across power loss and firmware upgrade? | Offline guarantee |
| Q14 | Does the controller have its own internet path at target sites (Ethernet or built-in 4G)? | Mode A vs. Mode B |
| Q15 | Screenshot response format and size | Memory handling on the ESP32 |
| Q16 | Behaviour of HDPlayer-managed features after the HTTP SDK is enabled (e.g. scheduled power) | Avoiding conflicting settings |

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
| Mode A / Mode B | Media delivery by the controller itself vs. through the agent |
| Revision | Monotonic integer that increases when a device's content or schedule changes |

## Appendix B: References

- Huidu Device HTTP SDK and protocol description: https://gitee.com/szhuidu/cn.huidu.device.sdk
- ESP-IDF programming guide: https://docs.espressif.com/projects/esp-idf/