#pragma once

#include <stdbool.h>
#include "esp_err.h"

/*
 * Project-wide error codes.
 *
 * Functions in this project return esp_err_t. ESP_OK means success.
 * Generic failures use ESP-IDF's own codes (ESP_ERR_NO_MEM,
 * ESP_ERR_INVALID_ARG, ESP_ERR_TIMEOUT, ...). Failures specific to this
 * project use the APP_ERR_* codes below.
 *
 * Codes are grouped in blocks of 0x100 starting at APP_ERR_BASE, which sits
 * well above the ranges ESP-IDF uses for its own components.
 */
#define APP_ERR_BASE            0x20000

#define APP_ERR_BLK_CONFIG      (APP_ERR_BASE + 0x0100)  /* config / storage  */
#define APP_ERR_BLK_TIME        (APP_ERR_BASE + 0x0200)  /* clock / RTC       */
#define APP_ERR_BLK_NET         (APP_ERR_BASE + 0x0300)  /* networking        */
#define APP_ERR_BLK_CLOUD       (APP_ERR_BASE + 0x0400)  /* cloud API         */
#define APP_ERR_BLK_VERIFY      (APP_ERR_BASE + 0x0500)  /* manifest checks   */
#define APP_ERR_BLK_CTRL        (APP_ERR_BASE + 0x0600)  /* Huidu controller  */
#define APP_ERR_BLK_APPLY       (APP_ERR_BASE + 0x0700)  /* reconcile / apply */
#define APP_ERR_BLK_MEDIA       (APP_ERR_BASE + 0x0800)  /* media transfers   */
#define APP_ERR_BLK_CMD         (APP_ERR_BASE + 0x0900)  /* remote commands   */
#define APP_ERR_BLK_OTA         (APP_ERR_BASE + 0x0A00)  /* firmware updates  */

/*
 * The single list of all project error codes.
 * Each row: X(identifier, numeric value, human-readable description)
 *
 * To add a new error, add ONE row here. The enum, the name lookup and the
 * description lookup are all generated from this list, so they cannot get
 * out of sync.
 */
#define APP_ERR_TABLE(X)                                                                          \
    /* ---- config / storage ---- */                                                              \
    X(APP_ERR_CONFIG_MISSING,      APP_ERR_BLK_CONFIG + 1, "Required configuration value not found")      \
    X(APP_ERR_CONFIG_INVALID,      APP_ERR_BLK_CONFIG + 2, "Configuration value malformed or out of range") \
    X(APP_ERR_NOT_PROVISIONED,     APP_ERR_BLK_CONFIG + 3, "Device has no identity or credentials yet")    \
    X(APP_ERR_SD_UNAVAILABLE,      APP_ERR_BLK_CONFIG + 4, "SD card missing, failed to mount, or I/O error") \
    X(APP_ERR_STORAGE_FULL,        APP_ERR_BLK_CONFIG + 5, "No space left on storage")                     \
    /* ---- time ---- */                                                                          \
    X(APP_ERR_TIME_INVALID,        APP_ERR_BLK_TIME + 1,   "Clock not valid yet; cannot sign requests")    \
    X(APP_ERR_RTC_FAILURE,         APP_ERR_BLK_TIME + 2,   "RTC not responding")                           \
    /* ---- network ---- */                                                                       \
    X(APP_ERR_NET_NO_UPLINK,       APP_ERR_BLK_NET + 1,    "No internet uplink is up")                     \
    X(APP_ERR_NET_CTRL_LINK_DOWN,  APP_ERR_BLK_NET + 2,    "Link to the controller is down")               \
    X(APP_ERR_NET_ETH_INIT,        APP_ERR_BLK_NET + 3,    "Ethernet chip did not respond (wrong board or wiring)") \
    /* ---- cloud ---- */                                                                         \
    X(APP_ERR_CLOUD_UNREACHABLE,   APP_ERR_BLK_CLOUD + 1,  "Could not connect to the cloud")               \
    X(APP_ERR_CLOUD_AUTH,          APP_ERR_BLK_CLOUD + 2,  "Cloud rejected device credentials (401/403)")  \
    X(APP_ERR_CLOUD_CONFLICT,      APP_ERR_BLK_CLOUD + 3,  "Cloud already has newer state (409)")          \
    X(APP_ERR_CLOUD_CLIENT,        APP_ERR_BLK_CLOUD + 4,  "Cloud rejected the request (other 4xx)")      \
    X(APP_ERR_CLOUD_SERVER,        APP_ERR_BLK_CLOUD + 5,  "Cloud server error (5xx)")                     \
    X(APP_ERR_NOT_MODIFIED,        APP_ERR_BLK_CLOUD + 6,  "Manifest unchanged (304); not a failure")      \
    /* ---- manifest verification ---- */                                                         \
    X(APP_ERR_MANIFEST_TOO_LARGE,  APP_ERR_BLK_VERIFY + 1, "Manifest exceeds the size limit")              \
    X(APP_ERR_MANIFEST_PARSE,      APP_ERR_BLK_VERIFY + 2, "Manifest is not valid JSON or is missing fields") \
    X(APP_ERR_SCHEMA_UNSUPPORTED,  APP_ERR_BLK_VERIFY + 3, "Manifest schema version is newer than supported") \
    X(APP_ERR_SIG_INVALID,         APP_ERR_BLK_VERIFY + 4, "Manifest signature check failed")              \
    X(APP_ERR_REPLAY,              APP_ERR_BLK_VERIFY + 5, "Manifest revision is older than the applied one") \
    X(APP_ERR_DEVICE_MISMATCH,     APP_ERR_BLK_VERIFY + 6, "Manifest device id does not match this device") \
    X(APP_ERR_MANIFEST_STALE,      APP_ERR_BLK_VERIFY + 7, "Manifest validity window has passed")          \
    X(APP_ERR_HASH_MISMATCH,       APP_ERR_BLK_VERIFY + 8, "File hash does not match the expected value")  \
    /* ---- Huidu controller ---- */                                                              \
    X(APP_ERR_CTRL_UNREACHABLE,    APP_ERR_BLK_CTRL + 1,   "Controller did not respond")                  \
    X(APP_ERR_CTRL_AUTH,           APP_ERR_BLK_CTRL + 2,   "Controller rejected the signature (key, secret or clock)") \
    X(APP_ERR_CTRL_HTTP,           APP_ERR_BLK_CTRL + 3,   "Controller returned an unexpected HTTP status") \
    X(APP_ERR_CTRL_REJECTED,       APP_ERR_BLK_CTRL + 4,   "Controller reported a failure in its response") \
    X(APP_ERR_CTRL_BAD_RESPONSE,   APP_ERR_BLK_CTRL + 5,   "Controller response could not be parsed")     \
    X(APP_ERR_CTRL_BUSY,           APP_ERR_BLK_CTRL + 6,   "Another controller request is in progress")   \
    X(APP_ERR_CTRL_VERIFY_MISMATCH, APP_ERR_BLK_CTRL + 7,  "Controller programs differ from what was applied") \
    /* ---- reconcile / apply ---- */                                                             \
    X(APP_ERR_NO_CHANGE,           APP_ERR_BLK_APPLY + 1,  "Desired state already applied; not a failure") \
    X(APP_ERR_APPLY_TOO_SOON,      APP_ERR_BLK_APPLY + 2,  "Minimum interval between controller writes not elapsed") \
    X(APP_ERR_APPLY_FAILED,        APP_ERR_BLK_APPLY + 3,  "Applying the manifest to the controller failed") \
    X(APP_ERR_ROLLBACK_FAILED,     APP_ERR_BLK_APPLY + 4,  "Re-applying the last good state failed")       \
    X(APP_ERR_TOO_MANY_PROGRAMS,   APP_ERR_BLK_APPLY + 5,  "Manifest has more programs than allowed")      \
    X(APP_ERR_ASSET_MISSING,       APP_ERR_BLK_APPLY + 6,  "A program references an asset not in the manifest") \
    /* ---- media ---- */                                                                         \
    X(APP_ERR_DOWNLOAD_FAILED,     APP_ERR_BLK_MEDIA + 1,  "Media download failed")                        \
    X(APP_ERR_UPLOAD_FAILED,       APP_ERR_BLK_MEDIA + 2,  "Media upload to the controller failed")        \
    /* ---- commands ---- */                                                                      \
    X(APP_ERR_CMD_UNKNOWN,         APP_ERR_BLK_CMD + 1,    "Unknown command type")                         \
    X(APP_ERR_CMD_EXPIRED,         APP_ERR_BLK_CMD + 2,    "Command expired before it could run")          \
    X(APP_ERR_CMD_DUPLICATE,       APP_ERR_BLK_CMD + 3,    "Command id was already executed")              \
    /* ---- OTA ---- */                                                                           \
    X(APP_ERR_OTA_FAILED,          APP_ERR_BLK_OTA + 1,    "Firmware update failed")                       \
    X(APP_ERR_OTA_VERSION_REJECTED, APP_ERR_BLK_OTA + 2,   "Firmware version not allowed (rollback or minimum)")

/* Generate the enum from the table above. */
typedef enum {
#define X(name, value, text) name = (value),
    APP_ERR_TABLE(X)
#undef X
} app_err_t;

/**
 * @brief Name of an error code, e.g. "APP_ERR_SIG_INVALID".
 *        Falls back to esp_err_to_name() for ESP-IDF codes.
 *        Use this in log messages (it is easy to grep for).
 */
const char *app_err_to_name(esp_err_t err);

/**
 * @brief Short human-readable description of an error code.
 *        Falls back to esp_err_to_name() for ESP-IDF codes.
 *        Use this for the "detail" field sent to the cloud.
 */
const char *app_err_describe(esp_err_t err);

/**
 * @brief true if trying the same operation again later could succeed
 *        (network drops, busy controller, clock not set yet, ...).
 *        false for errors that retrying cannot fix (bad signature,
 *        rejected credentials, unknown command, ...).
 */
bool app_err_is_retryable(esp_err_t err);

/**
 * @brief true for ESP_OK and for "nothing to do" outcomes
 *        (APP_ERR_NOT_MODIFIED, APP_ERR_NO_CHANGE) that should be
 *        treated as success paths, not logged as failures.
 */
bool app_err_is_benign(esp_err_t err);

