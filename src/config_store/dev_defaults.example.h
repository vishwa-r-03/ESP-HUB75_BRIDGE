#pragma once

/*
 * Development-only defaults, written to NVS on first boot if the value is
 * not stored yet. Copy this file to dev_defaults.h (same folder) and edit.
 * dev_defaults.h is gitignored: never commit real keys.
 *
 * Delete or comment out any line you do not want seeded.
 */

#define DEV_DEVICE_ID    "dev_0001"
#define DEV_CLOUD_URL    "http://192.168.1.50:8080"   /* mock cloud on your PC */
#define DEV_CLOUD_TOKEN  "dev-token-change-me"
#define DEV_CTRL_ID      "C16L-D00-A000F"
#define DEV_CTRL_IP      "192.168.1.50"               /* mock controller on your PC */
#define DEV_SDK_KEY      "dev-sdk-key"
#define DEV_SDK_SECRET   "dev-sdk-secret"

