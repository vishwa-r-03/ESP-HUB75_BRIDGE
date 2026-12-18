#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* Forward declaration so this header does not depend on cJSON.h.
 * Modules that actually parse JSON include "cJSON.h" themselves. */
struct cJSON;

/* ------------------------------------------------------------------ */
/* Sizes of fixed text fields (the +1 for the terminator is added in   */
/* the structs below, so these are "usable characters")                */
/* ------------------------------------------------------------------ */
#define APP_DEVICE_ID_MAX_LEN       32
#define APP_CTRL_ID_MAX_LEN         32      /* e.g. "C16L-D00-A000F"       */
#define APP_TZ_MAX_LEN              48      /* IANA name, e.g. Asia/Kolkata */
#define APP_ID_MAX_LEN              48      /* asset / program / command id */
#define APP_NAME_MAX_LEN            64
#define APP_URL_MAX_LEN             768     /* signed CDN URLs are long     */
#define APP_MD5_HEX_LEN             32
#define APP_SHA256_HEX_LEN          64
#define APP_SHA256_BIN_LEN          32
#define APP_VERSION_MAX_LEN         24
#define APP_IP_STR_MAX_LEN          15      /* "255.255.255.255"            */
#define APP_OPERATOR_MAX_LEN        24
#define APP_STAGE_MAX_LEN           16
#define APP_ERR_DETAIL_MAX_LEN      96
#define APP_EVENT_PAYLOAD_MAX_LEN   256

/* All timestamps are UTC seconds since 1970-01-01. */
typedef int64_t app_epoch_t;

/* ================================================================== */
/* Enumerations                                                        */
/* ================================================================== */

/* How media reaches the controller (ARCHITECTURE 6.5). */
typedef enum {
    APP_DELIVERY_CONTROLLER_PULL = 0,   /* Mode A: controller downloads from CDN */
    APP_DELIVERY_AGENT_UPLOAD,          /* Mode B: agent uploads via /api/file/  */
} app_delivery_mode_t;

typedef enum {
    APP_ASSET_VIDEO = 0,
    APP_ASSET_IMAGE,
} app_asset_type_t;

/* Remote command types (ARCHITECTURE 5.7). */
typedef enum {
    APP_CMD_TYPE_UNKNOWN = 0,
    APP_CMD_TYPE_REBOOT_CONTROLLER,
    APP_CMD_TYPE_SCREEN_ON,
    APP_CMD_TYPE_SCREEN_OFF,
    APP_CMD_TYPE_SET_BRIGHTNESS,
    APP_CMD_TYPE_PLAY_PROGRAM,
    APP_CMD_TYPE_RESYNC,
    APP_CMD_TYPE_SCREENSHOT,
    APP_CMD_TYPE_REBOOT_AGENT,
} app_cmd_type_t;

typedef enum {
    APP_CMD_STATUS_OK = 0,
    APP_CMD_STATUS_FAILED,
    APP_CMD_STATUS_EXPIRED,
    APP_CMD_STATUS_DUPLICATE,
} app_cmd_status_t;

/* Outcome of applying one manifest revision (ARCHITECTURE 5.6). */
typedef enum {
    APP_ACK_APPLIED = 0,
    APP_ACK_PARTIAL,
    APP_ACK_FAILED,
    APP_ACK_SKIPPED,
} app_ack_status_t;

/* Sync and apply state machine (ARCHITECTURE 8.5). */
typedef enum {
    APP_SYNC_IDLE = 0,
    APP_SYNC_POLLING,
    APP_SYNC_VERIFYING,
    APP_SYNC_PLANNING,
    APP_SYNC_FETCHING_ASSETS,   /* Mode B only */
    APP_SYNC_APPLYING,
    APP_SYNC_VERIFYING_APPLY,
    APP_SYNC_ACKING,
    APP_SYNC_RETRY_WAIT,
    APP_SYNC_ROLLBACK,
    APP_SYNC_REJECTED,
} app_sync_state_t;

typedef enum {
    APP_UPLINK_NONE = 0,
    APP_UPLINK_ETH,
    APP_UPLINK_PPP,
} app_uplink_t;

typedef enum {
    APP_EVENT_BOOT = 0,
    APP_EVENT_APPLY_RESULT,
    APP_EVENT_WINDOW_STATE,
    APP_EVENT_COMMAND_RESULT,
    APP_EVENT_OTA_RESULT,
    APP_EVENT_FAULT,
} app_event_type_t;

/* ================================================================== */
/* Manifest (cloud -> device), ARCHITECTURE 5.4                        */
/* ================================================================== */

typedef struct {
    char                id[APP_ID_MAX_LEN + 1];
    app_asset_type_t    type;
    char                url[APP_URL_MAX_LEN + 1];
    app_epoch_t         url_expires_at;
    uint32_t            bytes;
    char                md5[APP_MD5_HEX_LEN + 1];       /* hex, for the controller */
    char                sha256[APP_SHA256_HEX_LEN + 1]; /* hex, our own check      */
} app_asset_t;

/* A controller program is kept as raw JSON: the Huidu schema is large and
 * may change, and the agent only needs the uuid/name plus the JSON to send. */
typedef struct {
    char                uuid[APP_ID_MAX_LEN + 1];
    char                name[APP_NAME_MAX_LEN + 1];
    struct cJSON       *json;       /* points into the manifest's parsed tree */
} app_program_t;

typedef struct {
    char                id[APP_ID_MAX_LEN + 1];
    app_cmd_type_t      type;
    uint8_t             level;          /* set_brightness: 0..100            */
    uint32_t            duration_s;     /* set_brightness: 0 = permanent     */
    int32_t             program_index;  /* play_program (positional, Q9)     */
    app_epoch_t         issued_at;
    app_epoch_t         expires_at;
} app_command_t;

typedef struct {
    char                target_version[APP_VERSION_MAX_LEN + 1];
    char                min_version[APP_VERSION_MAX_LEN + 1];
    char                url[APP_URL_MAX_LEN + 1];
    char                sha256[APP_SHA256_HEX_LEN + 1];
} app_firmware_target_t;

/* The small, fixed-size header fields of a manifest. */
typedef struct {
    uint32_t            schema;
    char                device_id[APP_DEVICE_ID_MAX_LEN + 1];
    uint32_t            revision;
    app_epoch_t         generated_at;
    app_epoch_t         valid_until;
    char                controller_id[APP_CTRL_ID_MAX_LEN + 1];
    uint16_t            screen_width;
    uint16_t            screen_height;
    char                timezone[APP_TZ_MAX_LEN + 1];
    app_delivery_mode_t delivery_mode;
} app_manifest_meta_t;

/*
 * A fully parsed manifest.
 *
 * OWNERSHIP: the arrays and the raw copy are heap memory (PSRAM) owned by this
 * struct. The cJSON pointers (programs[i].json, device_schedule) point INTO
 * `root`, so they are only valid while the manifest exists. One function,
 * manifest_free() (verify module), releases all of it.
 */
typedef struct {
    app_manifest_meta_t     meta;

    app_asset_t            *assets;
    size_t                  asset_count;

    app_program_t          *programs;
    size_t                  program_count;

    /* The complete "device_schedule" object, or NULL when the manifest has
     * none (meaning: do not touch the controller's scheduled tasks).
     * setScheduledTask replaces ALL tasks, so it is always sent whole. */
    struct cJSON           *device_schedule;

    app_command_t          *commands;
    size_t                  command_count;

    bool                    has_firmware;
    app_firmware_target_t   firmware;

    /* SHA-256 over the programs + device_schedule payload (URLs excluded);
     * used to decide "nothing changed, do not write to the controller"
     * (ARCHITECTURE 6.4). */
    uint8_t                 payload_hash[APP_SHA256_BIN_LEN];

    char                   *raw;        /* exact bytes received (signed data) */
    size_t                  raw_len;
    struct cJSON           *root;       /* parsed JSON tree                   */
} app_manifest_t;

/* ================================================================== */
/* Persisted state (survives reboot, stored in NVS / SD)               */
/* ================================================================== */

typedef struct {
    bool                valid;                          /* false = nothing applied yet */
    uint32_t            revision;
    uint8_t             payload_hash[APP_SHA256_BIN_LEN];
    app_epoch_t         applied_at;
} app_applied_state_t;

/* ================================================================== */
/* Results and reports (device -> cloud)                               */
/* ================================================================== */

/* Acknowledgement of a manifest revision (ARCHITECTURE 5.6). */
typedef struct {
    uint32_t            revision;
    app_ack_status_t    status;
    app_epoch_t         applied_at;
    uint32_t            programs_applied;
    uint32_t            controller_program_count;
    uint32_t            duration_ms;
    esp_err_t           error;                          /* ESP_OK if none        */
    char                stage[APP_STAGE_MAX_LEN + 1];   /* e.g. "apply"          */
    char                detail[APP_ERR_DETAIL_MAX_LEN + 1];
} app_ack_t;

typedef struct {
    char                id[APP_ID_MAX_LEN + 1];
    app_cmd_status_t    status;
    esp_err_t           error;
    app_epoch_t         finished_at;
} app_command_result_t;

/* What the controller reports about itself (getDeviceProperty / Status). */
typedef struct {
    bool                reachable;
    bool                screen_open;
    uint8_t             luminance;                      /* 0..100 */
    char                fw_app[APP_VERSION_MAX_LEN + 1];
    uint8_t             gsm_signal;
    uint32_t            program_count;
    app_epoch_t         device_time;                    /* controller clock, UTC */
} app_ctrl_status_t;

/* Periodic health snapshot (ARCHITECTURE 5.8). */
typedef struct {
    app_epoch_t         ts;
    char                fw[APP_VERSION_MAX_LEN + 1];
    uint32_t            uptime_s;
    uint32_t            applied_revision;

    struct {
        app_uplink_t    uplink;
        int8_t          rssi_csq;                       /* AT+CSQ, 99 = unknown */
        char            operator_name[APP_OPERATOR_MAX_LEN + 1];
        char            ip[APP_IP_STR_MAX_LEN + 1];
    } net;

    struct {
        uint32_t        heap_free;
        uint32_t        heap_min_free;
        uint32_t        psram_free;
        float           temp_c;
        int             reset_reason;                   /* esp_reset_reason_t */
    } sys;

    struct {
        bool            ok;
        uint32_t        free_mb;
    } sd;

    struct {
        bool            ok;
        int32_t         drift_ms;
    } rtc;

    app_ctrl_status_t   controller;
} app_telemetry_t;

/* One event record. The payload is pre-formatted JSON text so events can be
 * appended to the SD log and uploaded without re-parsing. */
typedef struct {
    app_epoch_t         ts;
    app_event_type_t    type;
    char                payload[APP_EVENT_PAYLOAD_MAX_LEN + 1];
} app_event_t;

