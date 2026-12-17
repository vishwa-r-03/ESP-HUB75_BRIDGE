# LED Signage Cloud Bridge

A platform for remotely managing and scheduling content on Huidu LED screens from a custom web dashboard.

## What is this?

Huidu LED controllers (such as the HD-C16L and HD-D16) play content reliably, but their built-in cloud service has limited storage and no open API for building your own scheduling or advertising platform.

This project connects your own cloud platform to Huidu controllers using Huidu's official Device HTTP SDK, so you can manage screens and content on your own terms.

## Why?

- **Custom scheduling:** book and schedule ads or media on any screen from your own web dashboard.
- **No storage cap:** host media on your own storage instead of Huidu's 2 GB cloud limit.
- **Remote management:** update content, adjust brightness, turn screens on or off, and monitor device health without visiting the site.
- **Reliable playback:** screens keep playing their schedule even if the network goes down.

## What's in the project?

- **Edge agent (firmware):** an ESP32-S3 device that sits next to each controller. It syncs with the cloud and drives the controller through the Huidu SDK. This is where most of the work is right now.
- **Cloud platform:** web dashboard, scheduling, and device API (planned).
- **Media pipeline:** prepares uploaded videos and images for the LED wall (planned).
- **Tools:** a mock Huidu controller and a signed command-line client for testing without hardware.

## Status

Early development, built bench-first: Ethernet only, no 4G modem or RTC yet. Nothing is production-ready.

| Area | State |
|---|---|
| Shared types, error codes, config constants, board pin map | Done |
| `config_store` (settings, credentials, state in flash) | Done, verified on hardware |
| `time_svc` (clock, NTP, optional RTC) | Done, helpers verified on hardware; NTP sync awaits the ETH board |
| `net_mgr` (W5500 Ethernet, two network modes) | Done, failure path verified; Ethernet path awaits the ETH board |
| `ctrl_adapter` (Huidu SDK client) | Written; the mock controller is verified on a PC; firmware-to-mock test awaits the ETH board |
| `verify`, `cloud_client`, `reconciler`, `event_log`, `telemetry`, `cmd_exec`, `ota_mgr`, `provision`, `media_cache`, `watchdog` | Planned |
| Mock controller and probe tools (`tools/`) | Done, verified on a PC |
| Cloud platform and media pipeline | Not started |
| 4G modem and RTC | Deferred until hardware is available |

## Hardware

- **Agent board:** Waveshare ESP32-S3-ETH (ESP32-S3R8 with 8 MB PSRAM, 16 MB flash, on-board W5500 Ethernet and TF card slot).
- **Controller:** a Huidu **engineering-version** card (a `D` in the middle of its ID, e.g. `C16L-D00-A000F`) with the HTTP SDK enabled and an `sdkKey` / `sdkSecret` obtained from Huidu support.
- **Later add-ons:** DS3231 RTC and a 4G modem (see `ARCHITECTURE.md`).

## Getting started

**Prerequisites:** VS Code with the PlatformIO extension, Python 3.9 or newer (for the tools), and a Waveshare ESP32-S3-ETH board.

1. Open the project folder in VS Code and click **Build** in the PlatformIO toolbar. The first build downloads the toolchain and takes a while. Use the PlatformIO buttons, not the Espressif ESP-IDF extension.
2. Copy `src/config_store/dev_defaults.example.h` to `src/config_store/dev_defaults.h` and fill in your bench values. This file is gitignored and never committed.
3. Connect the board's USB-C port and click **Upload**, then **Monitor**. If the board is not detected, hold **BOOT**, tap **RESET**, then release **BOOT**.
4. To test against the mock controller, run it on a PC on the same network as the board:
   ```
   python tools/mock_controller.py
   python tools/ctrl_probe.py list
   ```
   Set `DEV_CTRL_IP` in `dev_defaults.h` to that PC's address.

Notes:
- After changing `sdkconfig.defaults`, delete the generated `sdkconfig.agent-dev` file and rebuild, otherwise the changes are ignored.
- Values already stored on the board are never overwritten by `dev_defaults.h`. Use PlatformIO's *Erase Flash* task to start fresh.
- The write tests in the startup bench (`-DAPP_BENCH_CTRL_WRITE=1` in `platformio.ini`) replace the controller's programs. Enable them only against the mock, never against a real screen.

## Repository layout

```
platformio.ini        build configuration
sdkconfig.defaults    ESP-IDF settings
partitions.csv        flash layout (16 MB, dual OTA)
src/                  firmware (one folder per module)
tools/                mock controller and probe client
docs/images/          architecture figures
hardware/             hardware notes (pin map)
```

## Documentation

See [`ARCHITECTURE.md`](ARCHITECTURE.md) for the full design: how the device talks to the cloud and the controller, message formats, scheduling, firmware structure, security, and open questions.

## Acknowledgements

Built on Huidu's [Device SDK](https://gitee.com/szhuidu/cn.huidu.device.sdk).