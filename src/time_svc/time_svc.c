#include "time_svc/time_svc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "common/app_config.h"
#include "common/app_errors.h"
#include "time_svc/rtc_ds3231.h"

static const char *TAG = "time_svc";

#define TIME_MIN_YEAR       1970
#define TIME_MAX_YEAR       2099

#define EVT_VALID           (1 << 0)    /* clock became valid                */
#define EVT_NTP_SYNCED      (1 << 1)    /* an NTP sync just happened         */

_Static_assert(NTP_SYNC_INTERVAL_S >= 15, "SNTP minimum interval is 15 s");

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */
static bool               s_inited;
static bool               s_rtc_present;
static EventGroupHandle_t s_events;
static portMUX_TYPE       s_mux = portMUX_INITIALIZER_UNLOCKED;

/* Fields below are protected by s_mux (tiny critical sections only). */
static struct {
    app_time_source_t   source;
    app_epoch_t         last_sync_at;
    uint32_t            ntp_sync_count;
    bool                rtc_ok;
    int32_t             rtc_drift_ms;
} s_st;

/* ------------------------------------------------------------------ */
/* Calendar maths (pure, independent of TZ and libc quirks)             */
/* ------------------------------------------------------------------ */

static bool is_leap(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static int days_in_month(int y, int m)
{
    static const int dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return (m == 2 && is_leap(y)) ? 29 : dim[m - 1];
}

static bool civil_valid(int y, int mo, int d, int h, int mi, int s)
{
    return y >= TIME_MIN_YEAR && y <= TIME_MAX_YEAR &&
           mo >= 1 && mo <= 12 &&
           d >= 1 && d <= days_in_month(y, mo) &&
           h >= 0 && h <= 23 && mi >= 0 && mi <= 59 && s >= 0 && s <= 59;
}

/* Days since 1970-01-01 (Howard Hinnant's algorithm). */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2);
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t mp  = (m > 2) ? (m - 3) : (m + 9);
    const int64_t doy = (153 * mp + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t epoch_from_civil(int y, int mo, int d, int h, int mi, int s)
{
    return days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
}

static const char *const k_wd[7]   = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const k_mon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/* ------------------------------------------------------------------ */
/* Parse / format                                                       */
/* ------------------------------------------------------------------ */

esp_err_t time_svc_parse_iso8601(const char *s, app_epoch_t *out)
{
    if (s == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    int y, mo, d, h, mi, sec, n = 0;
    int r = sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2dZ%n", &y, &mo, &d, &h, &mi, &sec, &n);
    if (r != 6 || n == 0 || s[n] != '\0' || !civil_valid(y, mo, d, h, mi, sec)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = epoch_from_civil(y, mo, d, h, mi, sec);
    return ESP_OK;
}

esp_err_t time_svc_format_iso8601(app_epoch_t t, char *buf, size_t len)
{
    if (buf == NULL || len < TIME_ISO8601_BUF_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }
    time_t tt = (time_t)t;
    struct tm tm;
    if (t < 0 || gmtime_r(&tt, &tm) == NULL ||
        tm.tm_year + 1900 > 9999) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(buf, len, "%04d-%02d-%02dT%02d:%02d:%02dZ",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    return ESP_OK;
}

esp_err_t time_svc_parse_http_date(const char *s, app_epoch_t *out)
{
    if (s == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    char wd[4] = {0}, mon[4] = {0};
    int d, y, h, mi, sec, n = 0;
    int r = sscanf(s, "%3s, %d %3s %d %d:%d:%d GMT%n",
                   wd, &d, mon, &y, &h, &mi, &sec, &n);
    if (r != 7 || n == 0 || s[n] != '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    int mo = 0;
    for (int i = 0; i < 12; i++) {
        if (strcmp(mon, k_mon[i]) == 0) {
            mo = i + 1;
            break;
        }
    }
    if (mo == 0 || !civil_valid(y, mo, d, h, mi, sec)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = epoch_from_civil(y, mo, d, h, mi, sec);
    return ESP_OK;
}

esp_err_t time_svc_format_http_date(app_epoch_t t, char *buf, size_t len)
{
    if (buf == NULL || len < TIME_HTTP_DATE_BUF_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }
    time_t tt = (time_t)t;
    struct tm tm;
    if (t < 0 || gmtime_r(&tt, &tm) == NULL || tm.tm_year + 1900 > 9999) {
        return ESP_ERR_INVALID_ARG;
    }
    snprintf(buf, len, "%s, %02d %s %04d %02d:%02d:%02d GMT",
             k_wd[tm.tm_wday], tm.tm_mday, k_mon[tm.tm_mon], tm.tm_year + 1900,
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    return ESP_OK;
}

esp_err_t time_svc_format_http_date_now(char *buf, size_t len)
{
    if (!time_svc_is_valid()) {
        return APP_ERR_TIME_INVALID;
    }
    return time_svc_format_http_date((app_epoch_t)time(NULL), buf, len);
}

/* ------------------------------------------------------------------ */
/* State helpers                                                        */
/* ------------------------------------------------------------------ */

static void mark_source(app_time_source_t src, app_epoch_t at, bool is_ntp)
{
    portENTER_CRITICAL(&s_mux);
    s_st.source = src;
    s_st.last_sync_at = at;
    if (is_ntp) {
        s_st.ntp_sync_count++;
    }
    portEXIT_CRITICAL(&s_mux);
}

static void set_rtc_state(bool ok, int32_t drift_ms)
{
    portENTER_CRITICAL(&s_mux);
    s_st.rtc_ok = ok;
    s_st.rtc_drift_ms = drift_ms;
    portEXIT_CRITICAL(&s_mux);
}

static esp_err_t set_system_time(app_epoch_t t)
{
    struct timeval tv = { .tv_sec = (time_t)t, .tv_usec = 0 };
    return settimeofday(&tv, NULL) == 0 ? ESP_OK : ESP_FAIL;
}

bool time_svc_is_valid(void)
{
    portENTER_CRITICAL(&s_mux);
    app_time_source_t src = s_st.source;
    portEXIT_CRITICAL(&s_mux);
    return src != APP_TIME_SRC_NONE && (app_epoch_t)time(NULL) >= TIME_MIN_VALID_EPOCH;
}

/* ------------------------------------------------------------------ */
/* RTC maintenance (only runs when APP_ENABLE_RTC and the chip answers)  */
/* ------------------------------------------------------------------ */

static esp_err_t rtc_write_system_time(void)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    rtc_datetime_t dt = {
        .year    = tm.tm_year + 1900,
        .month   = tm.tm_mon + 1,
        .day     = tm.tm_mday,
        .weekday = (tm.tm_wday == 0) ? 7 : tm.tm_wday,    /* Mon=1 .. Sun=7 */
        .hour    = tm.tm_hour,
        .minute  = tm.tm_min,
        .second  = tm.tm_sec,
    };
    return rtc_ds3231_write(&dt);
}

/* Compare RTC with the system clock; after an NTP sync, repair the RTC if
 * it lost power or drifted. */
static void rtc_refresh(bool after_ntp)
{
    if (!s_rtc_present || !time_svc_is_valid()) {
        return;
    }

    rtc_datetime_t dt;
    bool osf = false;
    esp_err_t e = rtc_ds3231_read(&dt, &osf);
    if (e != ESP_OK) {
        set_rtc_state(false, 0);
        ESP_LOGW(TAG, "RTC read failed: %s", esp_err_to_name(e));
        return;
    }

    struct timeval now;
    gettimeofday(&now, NULL);
    int64_t sys_ms   = (int64_t)now.tv_sec * 1000 + now.tv_usec / 1000;
    int64_t rtc_ms   = epoch_from_civil(dt.year, dt.month, dt.day,
                                        dt.hour, dt.minute, dt.second) * 1000;
    int64_t drift    = rtc_ms - sys_ms;
    int32_t drift32  = (int32_t)(drift > INT32_MAX ? INT32_MAX :
                                 (drift < INT32_MIN ? INT32_MIN : drift));
    bool bad = osf || llabs(drift) > RTC_DRIFT_WARN_MS;

    app_time_status_t st;
    time_svc_get_status(&st);

    if (bad) {
        ESP_LOGW(TAG, "RTC is off by %lld ms%s", (long long)drift,
                 osf ? " (oscillator had stopped)" : "");
    }

    if (after_ntp && (bad || !st.rtc_ok)) {
        e = rtc_write_system_time();
        if (e == ESP_OK) {
            ESP_LOGI(TAG, "RTC updated from NTP time");
            set_rtc_state(true, 0);
        } else {
            ESP_LOGW(TAG, "RTC write failed: %s", esp_err_to_name(e));
            set_rtc_state(false, drift32);
        }
        return;
    }
    set_rtc_state(!bad, drift32);
}

/* NOTE: this task blocks for up to TIME_CHECK_INTERVAL_S, so it is
 * deliberately NOT registered with the task watchdog (it would trip). */
static void time_task(void *arg)
{
    (void)arg;
    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(
            s_events, EVT_NTP_SYNCED, pdTRUE, pdFALSE,
            pdMS_TO_TICKS((uint32_t)TIME_CHECK_INTERVAL_S * 1000));
        rtc_refresh((bits & EVT_NTP_SYNCED) != 0);
    }
}

/* ------------------------------------------------------------------ */
/* SNTP                                                                 */
/* ------------------------------------------------------------------ */

/* Runs in the lwIP thread: keep it short, no I2C, no blocking. */
static void on_sntp_sync(struct timeval *tv)
{
    if (tv == NULL || (app_epoch_t)tv->tv_sec < TIME_MIN_VALID_EPOCH) {
        ESP_LOGW(TAG, "ignoring implausible NTP time");
        return;
    }
    mark_source(APP_TIME_SRC_NTP, (app_epoch_t)tv->tv_sec, true);

    char iso[TIME_ISO8601_BUF_LEN];
    if (time_svc_format_iso8601((app_epoch_t)tv->tv_sec, iso, sizeof(iso)) == ESP_OK) {
        ESP_LOGI(TAG, "NTP sync: %s", iso);
    }
    xEventGroupSetBits(s_events, EVT_VALID | EVT_NTP_SYNCED);
}

esp_err_t time_svc_start_sync(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (esp_sntp_enabled()) {
        return ESP_OK;
    }

    /* lwIP stores these pointers (it does not copy), so they must be static. */
    static const char *const servers[] = {NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3};

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    for (int i = 0; i < 3 && i < CONFIG_LWIP_SNTP_MAX_SERVERS; i++) {
        esp_sntp_setservername((uint8_t)i, servers[i]);
    }
    sntp_set_time_sync_notification_cb(on_sntp_sync);
    sntp_set_sync_interval((uint32_t)NTP_SYNC_INTERVAL_S * 1000);
    esp_sntp_init();

    ESP_LOGI(TAG, "SNTP started (%d server(s), every %d s)",
             CONFIG_LWIP_SNTP_MAX_SERVERS < 3 ? CONFIG_LWIP_SNTP_MAX_SERVERS : 3,
             NTP_SYNC_INTERVAL_S);
    return ESP_OK;
}

esp_err_t time_svc_stop_sync(void)
{
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
        ESP_LOGI(TAG, "SNTP stopped");
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                            */
/* ------------------------------------------------------------------ */

esp_err_t time_svc_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_events = xEventGroupCreate();
    if (s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    /* Keep libc's idea of local time equal to UTC. */
    setenv("TZ", "UTC0", 1);
    tzset();

    if (CONFIG_LWIP_SNTP_MAX_SERVERS < 3) {
        ESP_LOGW(TAG, "only %d NTP server slot(s): set CONFIG_LWIP_SNTP_MAX_SERVERS=3",
                 CONFIG_LWIP_SNTP_MAX_SERVERS);
    }

    /* Time may have survived a software reset. */
    if ((app_epoch_t)time(NULL) >= TIME_MIN_VALID_EPOCH) {
        mark_source(APP_TIME_SRC_RETAINED, 0, false);
        ESP_LOGI(TAG, "clock retained across reset");
    }

    /* Optional hardware RTC. */
    if (APP_ENABLE_RTC) {
        if (rtc_ds3231_init() == ESP_OK) {
            s_rtc_present = true;
            rtc_datetime_t dt;
            bool osf = false;
            if (rtc_ds3231_read(&dt, &osf) == ESP_OK) {
                app_epoch_t t = epoch_from_civil(dt.year, dt.month, dt.day,
                                                 dt.hour, dt.minute, dt.second);
                if (osf) {
                    ESP_LOGW(TAG, "RTC lost power: its time is untrusted until NTP sync");
                } else if (t < TIME_MIN_VALID_EPOCH) {
                    ESP_LOGW(TAG, "RTC time is implausibly old, ignoring");
                } else if (set_system_time(t) == ESP_OK) {
                    mark_source(APP_TIME_SRC_RTC, t, false);
                    set_rtc_state(true, 0);
                    ESP_LOGI(TAG, "clock set from RTC");
                }
            }
            xTaskCreatePinnedToCore(time_task, "time_task", TIME_TASK_STACK_BYTES,
                                    NULL, TIME_TASK_PRIORITY, NULL, TIME_TASK_CORE);
        } else {
            ESP_LOGW(TAG, "RTC enabled but not found; continuing without it");
        }
    }

    s_inited = true;
    if (time_svc_is_valid()) {
        xEventGroupSetBits(s_events, EVT_VALID);
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Reading the clock                                                    */
/* ------------------------------------------------------------------ */

esp_err_t time_svc_wait_valid(uint32_t timeout_ms)
{
    if (time_svc_is_valid()) {
        return ESP_OK;
    }
    if (!s_inited || timeout_ms == 0) {
        return ESP_ERR_TIMEOUT;
    }
    EventBits_t bits = xEventGroupWaitBits(s_events, EVT_VALID, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & EVT_VALID) ? ESP_OK : ESP_ERR_TIMEOUT;
}

app_epoch_t time_svc_now(void)
{
    return time_svc_is_valid() ? (app_epoch_t)time(NULL) : 0;
}

int64_t time_svc_now_ms(void)
{
    if (!time_svc_is_valid()) {
        return 0;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

uint32_t time_svc_uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000);
}

void time_svc_get_status(app_time_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));

    portENTER_CRITICAL(&s_mux);
    out->source         = s_st.source;
    out->last_sync_at   = s_st.last_sync_at;
    out->ntp_sync_count = s_st.ntp_sync_count;
    out->rtc_ok         = s_st.rtc_ok;
    out->rtc_drift_ms   = s_st.rtc_drift_ms;
    portEXIT_CRITICAL(&s_mux);

    out->valid       = time_svc_is_valid();
    out->rtc_enabled = APP_ENABLE_RTC != 0;
}

const char *time_svc_source_name(app_time_source_t src)
{
    switch (src) {
    case APP_TIME_SRC_RETAINED: return "retained";
    case APP_TIME_SRC_RTC:      return "rtc";
    case APP_TIME_SRC_HTTP:     return "http";
    case APP_TIME_SRC_NTP:      return "ntp";
    default:                    return "none";
    }
}

/* ------------------------------------------------------------------ */
/* HTTP Date fallback                                                   */
/* ------------------------------------------------------------------ */

esp_err_t time_svc_set_from_http_date(const char *date)
{
    app_epoch_t t;
    esp_err_t e = time_svc_parse_http_date(date, &t);
    if (e != ESP_OK) {
        return e;
    }
    if (t < TIME_MIN_VALID_EPOCH) {
        return APP_ERR_TIME_INVALID;
    }

    portENTER_CRITICAL(&s_mux);
    app_time_source_t cur = s_st.source;
    portEXIT_CRITICAL(&s_mux);

    /* Only replace "nothing" or "retained"; NTP/RTC/HTTP are already better. */
    if (cur != APP_TIME_SRC_NONE && cur != APP_TIME_SRC_RETAINED) {
        return APP_ERR_NO_CHANGE;
    }
    if (set_system_time(t) != ESP_OK) {
        return ESP_FAIL;
    }
    mark_source(APP_TIME_SRC_HTTP, t, false);
    if (s_events != NULL) {
        xEventGroupSetBits(s_events, EVT_VALID);
    }
    ESP_LOGI(TAG, "clock set from HTTP Date header (+-1 s)");
    return ESP_OK;
}