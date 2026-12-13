#pragma once

#include "sdkconfig.h"

/* ------------------------------------------------------------------ */
/* Conventions (keep these consistent across the project)             */
/*  - Times in seconds end in _S, milliseconds in _MS                 */
/*  - Sizes in bytes end in _BYTES                                    */
/*  - FreeRTOS: a HIGHER priority number = HIGHER priority            */
/* ------------------------------------------------------------------ */

/* ---- 1. Firmware identity ---------------------------------------- */
#define FW_VERSION_MAJOR    0
#define FW_VERSION_MINOR    1
#define FW_VERSION_PATCH    0

/* Single source of truth: the string is built from the numbers above. */
#define APP_STR_(x)         #x
#define APP_STR(x)          APP_STR_(x)
#define FW_VERSION_STR      APP_STR(FW_VERSION_MAJOR) "." \
                            APP_STR(FW_VERSION_MINOR) "." \
                            APP_STR(FW_VERSION_PATCH)

/* ---- 2. Build environment ---------------------------------------- */
/* Passed from platformio.ini (-DAPP_ENV_DEV=1 or -DAPP_ENV_PROD=1). */
#if defined(APP_ENV_DEV) && defined(APP_ENV_PROD)
#error "Define only one of APP_ENV_DEV or APP_ENV_PROD"
#elif defined(APP_ENV_DEV)
#define APP_ENV_NAME        "dev"
#elif defined(APP_ENV_PROD)
#define APP_ENV_NAME        "prod"
#else
#error "No build environment: define APP_ENV_DEV or APP_ENV_PROD in platformio.ini"
#endif

/* ---- 3. Controller link (see ARCHITECTURE 4.2, 6.1) -------------- */
/* Defaults for the PRIVATE-LINK topology (production). In shared-LAN mode
 * (bench) the controller address comes from stored configuration. */
#define CTRL_LOCAL_IP_STR       "10.10.10.1"      /* agent side */
#define CTRL_REMOTE_IP_STR      "10.10.10.2"      /* Huidu controller */
#define CTRL_NETMASK_STR        "255.255.255.252" /* /30 */
#define CTRL_HTTP_PORT          30080

/* ---- 4. Controller request timeouts (ARCHITECTURE 6.6) ----------- */
#define CTRL_TIMEOUT_SMALL_MS       5000      /* status, property, getAll */
#define CTRL_TIMEOUT_REPLACE_MS     30000     /* program replace */
#define CTRL_TIMEOUT_UPLOAD_MS      120000    /* file upload (Mode B) */
#define CTRL_RETRY_COUNT            3
/* Must contain exactly CTRL_RETRY_COUNT entries. Use as:
 *   static const uint32_t delays[] = CTRL_RETRY_DELAYS_MS;
 * and add a _Static_assert on the array length where it is used. */
#define CTRL_RETRY_DELAYS_MS        { 2000, 5000, 15000 }

/* ---- 5. Cloud sync (ARCHITECTURE 5.1, 8.3) ----------------------- */
#define CLOUD_BASE_URL_DEFAULT      "https://api.example.com"  /* TODO: real URL */
#define CLOUD_POLL_INTERVAL_S       120
#define CLOUD_POLL_MIN_S            60
#define CLOUD_POLL_MAX_S            300
#define CLOUD_HTTP_TIMEOUT_MS       15000
#define CLOUD_BACKOFF_MIN_S         1
#define CLOUD_BACKOFF_MAX_S         300
#define CLOUD_BACKOFF_JITTER_PCT    20

#if (CLOUD_POLL_INTERVAL_S < CLOUD_POLL_MIN_S) || (CLOUD_POLL_INTERVAL_S > CLOUD_POLL_MAX_S)
#error "CLOUD_POLL_INTERVAL_S must be within CLOUD_POLL_MIN_S..CLOUD_POLL_MAX_S"
#endif

/* ---- 6. Periodic jobs -------------------------------------------- */
#define TELEMETRY_INTERVAL_S        300
#define EVENT_FLUSH_INTERVAL_S      60
#define TIME_CHECK_INTERVAL_S       3600
#define DRIFT_CHECK_INTERVAL_S      (3 * 3600)    /* controller getAll check */
#define RTC_DRIFT_WARN_MS           2000

/* ---- 7. Apply behavior (ARCHITECTURE 6.4, 8.5) ------------------- */
#define APPLY_MIN_INTERVAL_S        60            /* min gap between controller writes */
#define APPLY_MAX_RETRIES           3             /* tries before rollback */
#define APPLY_ROLLBACK_ENABLE       1

/* ---- 8. Tasks (ARCHITECTURE 8.3) --------------------------------- */
/* Priority tiers (ESP-IDF has 25 levels; lwIP's tcpip task runs at 18,
 * so our tasks stay below it except the watchdog heartbeat, which only
 * wakes briefly). */
#define PRIO_WATCHDOG       20
#define PRIO_HIGH           10
#define PRIO_MEDIUM         5
#define PRIO_LOW            3

/* Core assignment: 0 = protocol/network side, 1 = application side. */
#define NET_TASK_STACK_BYTES            4096
#define NET_TASK_PRIORITY               PRIO_HIGH
#define NET_TASK_CORE                   0

#define SYNC_TASK_STACK_BYTES           10240   /* TLS + manifest parsing */
#define SYNC_TASK_PRIORITY              PRIO_MEDIUM
#define SYNC_TASK_CORE                  1

#define APPLY_TASK_STACK_BYTES          8192    /* JSON building */
#define APPLY_TASK_PRIORITY             PRIO_MEDIUM
#define APPLY_TASK_CORE                 1

#define TELEMETRY_TASK_STACK_BYTES      8192    /* TLS post */
#define TELEMETRY_TASK_PRIORITY         PRIO_LOW
#define TELEMETRY_TASK_CORE             1

#define EVENT_FLUSH_TASK_STACK_BYTES    8192    /* TLS post */
#define EVENT_FLUSH_TASK_PRIORITY       PRIO_LOW
#define EVENT_FLUSH_TASK_CORE           1

#define CMD_TASK_STACK_BYTES            8192
#define CMD_TASK_PRIORITY               PRIO_MEDIUM
#define CMD_TASK_CORE                   1

#define TIME_TASK_STACK_BYTES           4096
#define TIME_TASK_PRIORITY              PRIO_MEDIUM
#define TIME_TASK_CORE                  0

#define OTA_TASK_STACK_BYTES            10240   /* TLS download + verify */
#define OTA_TASK_PRIORITY               PRIO_MEDIUM
#define OTA_TASK_CORE                   1

#define WATCHDOG_TASK_STACK_BYTES       3072
#define WATCHDOG_TASK_PRIORITY          PRIO_WATCHDOG
#define WATCHDOG_TASK_CORE              0

/* ---- 9. Watchdog and health (ARCHITECTURE 8.8, 9) ---------------- */
#define WDT_TIMEOUT_S                   30      /* must match sdkconfig */
#define WDT_HEARTBEAT_S                 5
#define HEAP_INTERNAL_MIN_BYTES         (40 * 1024)
#define STALE_SCHEDULE_GRACE_S          600     /* past manifest valid_until */

#if defined(CONFIG_ESP_TASK_WDT_TIMEOUT_S) && (CONFIG_ESP_TASK_WDT_TIMEOUT_S != WDT_TIMEOUT_S)
#warning "WDT_TIMEOUT_S differs from CONFIG_ESP_TASK_WDT_TIMEOUT_S in sdkconfig"
#endif

/* ---- 10. Storage -------------------------------------------------- */
#define NVS_NAMESPACE                   "ledbridge"     /* max 15 chars */

#define SD_MOUNT_POINT                  "/sdcard"
#define SD_DIR_STATE                    SD_MOUNT_POINT "/state"
#define SD_DIR_CACHE                    SD_MOUNT_POINT "/cache"
#define SD_DIR_TMP                      SD_MOUNT_POINT "/tmp"
#define SD_DIR_EVENTS                   SD_MOUNT_POINT "/events"
#define SD_DIR_LOGS                     SD_MOUNT_POINT "/logs"
#define SD_EVENTS_MAX_BYTES             (8 * 1024 * 1024)
#define SD_LOGS_MAX_BYTES               (16 * 1024 * 1024)

#define MEDIA_CHUNK_BYTES               (16 * 1024)

/* ---- 11. Limits --------------------------------------------------- */
#define MANIFEST_MAX_BYTES              (256 * 1024)
#define PROGRAMS_MAX_COUNT              128     /* TODO: revisit after Phase 0 (Q11) */
#define EXECUTED_CMDS_RING_SIZE         32

/* ---- 12. Time (time_svc) ------------------------------------------ */
/* Optional hardware RTC (DS3231 on the RTC_* pins in board_pins.h).
 * Override from platformio.ini with -DAPP_ENABLE_RTC=1 once one is fitted. */
#ifndef APP_ENABLE_RTC
#define APP_ENABLE_RTC                  0
#endif

/* Any clock reading before this is treated as "not set". 2026-01-01 UTC.
 * Raise it when you cut a release. */
#define TIME_MIN_VALID_EPOCH            1767225600LL

#define NTP_SERVER_1                    "pool.ntp.org"
#define NTP_SERVER_2                    "time.google.com"
#define NTP_SERVER_3                    "time.cloudflare.com"
#define NTP_SYNC_INTERVAL_S             3600    /* SNTP minimum is 15 */

