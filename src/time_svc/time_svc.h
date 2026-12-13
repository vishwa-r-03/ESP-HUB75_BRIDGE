#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "common/app_types.h"

/*
 * Time service.
 *
 * The system clock always runs in UTC. "Valid" means the clock was set from
 * a trusted source AND is at or after TIME_MIN_VALID_EPOCH. Anything that
 * signs requests or compares timestamps must check validity first.
 *
 * Sources, best first:
 *   NTP       - SNTP over the uplink (UDP 123)
 *   HTTP      - the Date header of a cloud response (+-1 s); only used when
 *               no better source exists
 *   RTC       - DS3231, only if APP_ENABLE_RTC and its oscillator-stop flag
 *               is clear
 *   RETAINED  - the clock survived a software reset; trusted least
 *
 * The parse/format helpers are pure functions: they need no init and do not
 * depend on the clock being valid.
 */

#define TIME_ISO8601_BUF_LEN    21      /* "2026-12-09T10:02:41Z" + NUL */
#define TIME_HTTP_DATE_BUF_LEN  30      /* "Wed, 09 Dec 2026 10:02:41 GMT" + NUL */

typedef enum {
    APP_TIME_SRC_NONE = 0,
    APP_TIME_SRC_RETAINED,
    APP_TIME_SRC_RTC,
    APP_TIME_SRC_HTTP,
    APP_TIME_SRC_NTP,
} app_time_source_t;

typedef struct {
    bool                valid;
    app_time_source_t   source;
    app_epoch_t         last_sync_at;       /* 0 = never synced this boot     */
    uint32_t            ntp_sync_count;
    bool                rtc_enabled;        /* APP_ENABLE_RTC                 */
    bool                rtc_ok;             /* present, powered, close to sys */
    int32_t             rtc_drift_ms;       /* RTC minus system; +-1000 is
                                               normal (RTC has 1 s resolution) */
} app_time_status_t;

/* ---- Lifecycle ---------------------------------------------------------- */

/** Set TZ to UTC, adopt retained time and/or the RTC, create internal
 *  resources. Safe to call twice. Never fails just because the RTC is
 *  missing. */
esp_err_t time_svc_init(void);

/** Start periodic SNTP. Call when an uplink is available (idempotent). */
esp_err_t time_svc_start_sync(void);

/** Stop SNTP (e.g. uplink lost). The clock keeps running. */
esp_err_t time_svc_stop_sync(void);

/* ---- Reading the clock -------------------------------------------------- */

bool        time_svc_is_valid(void);

/** Block until the clock is valid. ESP_OK, or ESP_ERR_TIMEOUT. */
esp_err_t   time_svc_wait_valid(uint32_t timeout_ms);

/** UTC seconds, or 0 if the clock is not valid. */
app_epoch_t time_svc_now(void);

/** UTC milliseconds, or 0 if the clock is not valid. */
int64_t     time_svc_now_ms(void);

/** Seconds since boot (monotonic; unaffected by clock changes). Use this,
 *  not time_svc_now(), for intervals and timeouts. */
uint32_t    time_svc_uptime_s(void);

void        time_svc_get_status(app_time_status_t *out);
const char *time_svc_source_name(app_time_source_t src);

/* ---- Fallback source ---------------------------------------------------- */

/** Set the clock from an HTTP Date header value ("Wed, 09 Dec 2026 10:02:41
 *  GMT"). Only applied when the clock is not valid yet or is merely
 *  RETAINED; otherwise returns APP_ERR_NO_CHANGE (benign). */
esp_err_t   time_svc_set_from_http_date(const char *date);

/* ---- Formatting and parsing (pure helpers) ------------------------------ */
/* Parse functions return ESP_ERR_INVALID_ARG for malformed text. Only the
 * strict UTC forms shown above are accepted. Years 1970..2099. */

esp_err_t time_svc_parse_iso8601(const char *s, app_epoch_t *out);
esp_err_t time_svc_format_iso8601(app_epoch_t t, char *buf, size_t len);

esp_err_t time_svc_parse_http_date(const char *s, app_epoch_t *out);
esp_err_t time_svc_format_http_date(app_epoch_t t, char *buf, size_t len);

/** HTTP date for "now" (used for the Huidu `date` header). Returns
 *  APP_ERR_TIME_INVALID when the clock is not valid. */
esp_err_t time_svc_format_http_date_now(char *buf, size_t len);

