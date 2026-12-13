#include "ctrl_adapter/ctrl_adapter.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"

#include "common/app_config.h"
#include "common/app_errors.h"
#include "config_store/config_store.h"
#include "net_mgr/net_mgr.h"
#include "time_svc/time_svc.h"

static const char *TAG = "ctrl_adapter";

/* Internal limits (implementation details, not deployment tunables). */
#define CTRL_RESP_MAX_BYTES     (64 * 1024)
#define CTRL_LOCK_WAIT_MS       3000
#define CTRL_DETAIL_LEN         (APP_ERR_DETAIL_MAX_LEN + 1)

typedef enum {
    PATH_DEVICE,        /* /api/device/<id>   */
    PATH_PROGRAM,       /* /api/program/<id>  */
    PATH_LIST,          /* /api/device/list/  */
} path_kind_t;

typedef struct {
    char id[APP_CTRL_ID_MAX_LEN + 1];
    char ip[APP_IP_STR_MAX_LEN + 1];
    char key[CFG_SDK_KEY_MAX_LEN + 1];
    char secret[CFG_SDK_SECRET_MAX_LEN + 1];
} ctrl_creds_t;

typedef struct {
    char   *buf;
    size_t  len;
    size_t  cap;
    bool    overflow;
    bool    oom;
} resp_t;

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */
static SemaphoreHandle_t s_lock;            /* one request at a time; guards s_c */
static ctrl_creds_t      s_c;
static volatile bool     s_ready;

static portMUX_TYPE      s_detail_mux = portMUX_INITIALIZER_UNLOCKED;
static char              s_detail[CTRL_DETAIL_LEN];

static void set_detail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_detail(const char *fmt, ...)
{
    char tmp[CTRL_DETAIL_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    portENTER_CRITICAL(&s_detail_mux);
    memcpy(s_detail, tmp, sizeof(s_detail));
    portEXIT_CRITICAL(&s_detail_mux);
}

void ctrl_adapter_last_detail(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    portENTER_CRITICAL(&s_detail_mux);
    strlcpy(buf, s_detail, len);
    portEXIT_CRITICAL(&s_detail_mux);
}

/* ------------------------------------------------------------------ */
/* Signing                                                             */
/* ------------------------------------------------------------------ */

esp_err_t ctrl_adapter_sign(const char *body, size_t body_len,
                            const char *sdk_key, const char *date,
                            const char *sdk_secret, char out_hex[CTRL_SIGN_HEX_LEN])
{
    if (sdk_key == NULL || date == NULL || sdk_secret == NULL || out_hex == NULL ||
        (body == NULL && body_len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
    if (info == NULL) {
        return ESP_ERR_NOT_SUPPORTED;       /* MD5 not compiled into mbedTLS */
    }

    uint8_t mac[16];
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);

    int rc = mbedtls_md_setup(&ctx, info, 1 /* HMAC */);
    if (rc == 0) {
        rc = mbedtls_md_hmac_starts(&ctx, (const unsigned char *)sdk_secret, strlen(sdk_secret));
    }
    if (rc == 0 && body_len > 0) {
        rc = mbedtls_md_hmac_update(&ctx, (const unsigned char *)body, body_len);
    }
    if (rc == 0) {
        rc = mbedtls_md_hmac_update(&ctx, (const unsigned char *)sdk_key, strlen(sdk_key));
    }
    if (rc == 0) {
        rc = mbedtls_md_hmac_update(&ctx, (const unsigned char *)date, strlen(date));
    }
    if (rc == 0) {
        rc = mbedtls_md_hmac_finish(&ctx, mac);
    }
    mbedtls_md_free(&ctx);
    if (rc != 0) {
        return ESP_FAIL;
    }

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out_hex[2 * i]     = hex[mac[i] >> 4];
        out_hex[2 * i + 1] = hex[mac[i] & 0x0F];
    }
    out_hex[32] = '\0';
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Credentials                                                          */
/* ------------------------------------------------------------------ */

esp_err_t ctrl_adapter_reload(void)
{
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    ctrl_creds_t c;
    memset(&c, 0, sizeof(c));

    esp_err_t e = config_store_get_ctrl_id(c.id, sizeof(c.id));
    if (e == ESP_OK) e = config_store_get_ctrl_ip(c.ip, sizeof(c.ip));
    if (e == ESP_OK) e = config_store_get_sdk_key(c.key, sizeof(c.key));
    if (e == ESP_OK) e = config_store_get_sdk_secret(c.secret, sizeof(c.secret));

    if (e != ESP_OK) {
        s_ready = false;
        mbedtls_platform_zeroize(&c, sizeof(c));
        ESP_LOGW(TAG, "controller credentials missing (%s)", app_err_to_name(e));
        return APP_ERR_NOT_PROVISIONED;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(&s_c, &c, sizeof(s_c));
    s_ready = true;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "ready: controller %s at %s:%d", c.id, c.ip, CTRL_HTTP_PORT);
    mbedtls_platform_zeroize(&c, sizeof(c));
    return ESP_OK;
}

esp_err_t ctrl_adapter_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    return ctrl_adapter_reload();
}

bool ctrl_adapter_is_ready(void)
{
    return s_ready;
}

/* ------------------------------------------------------------------ */
/* HTTP transport                                                       */
/* ------------------------------------------------------------------ */

static void make_request_id(char out[37])
{
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);     /* UUID version 4 */
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static esp_err_t on_http_event(esp_http_client_event_t *evt)
{
    resp_t *r = (resp_t *)evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_DATA || r == NULL || r->overflow || r->oom ||
        evt->data_len <= 0) {
        return ESP_OK;
    }

    size_t need = r->len + (size_t)evt->data_len + 1;
    if (need > CTRL_RESP_MAX_BYTES) {
        r->overflow = true;
        return ESP_OK;
    }
    if (need > r->cap) {
        size_t cap = r->cap ? r->cap : 2048;
        while (cap < need) {
            cap *= 2;
        }
        if (cap > CTRL_RESP_MAX_BYTES) {
            cap = CTRL_RESP_MAX_BYTES;
        }
        char *nb = realloc(r->buf, cap);
        if (nb == NULL) {
            r->oom = true;
            return ESP_OK;
        }
        r->buf = nb;
        r->cap = cap;
    }
    memcpy(r->buf + r->len, evt->data, (size_t)evt->data_len);
    r->len += (size_t)evt->data_len;
    r->buf[r->len] = '\0';
    return ESP_OK;
}

/* One signed HTTP exchange. Caller holds s_lock. */
static esp_err_t transact(esp_http_client_method_t method, const char *path,
                          const char *body, size_t body_len,
                          uint32_t timeout_ms, resp_t *resp)
{
    char date[TIME_HTTP_DATE_BUF_LEN];
    esp_err_t e = time_svc_format_http_date_now(date, sizeof(date));
    if (e != ESP_OK) {
        set_detail("clock not set, cannot sign request");
        return e;
    }

    char sign[CTRL_SIGN_HEX_LEN];
    e = ctrl_adapter_sign(body, body_len, s_c.key, date, s_c.secret, sign);
    if (e != ESP_OK) {
        set_detail("signing failed (%s)", esp_err_to_name(e));
        return e;
    }

    esp_http_client_config_t cfg = {
        .host                  = s_c.ip,
        .port                  = CTRL_HTTP_PORT,
        .path                  = path,
        .transport_type        = HTTP_TRANSPORT_OVER_TCP,
        .method                = method,
        .timeout_ms            = (int)timeout_ms,
        .event_handler         = on_http_event,
        .user_data             = resp,
        .disable_auto_redirect = true,
        .keep_alive_enable     = false,
        .buffer_size           = 1024,
        .buffer_size_tx        = 1024,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (cli == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char rid[37];
    make_request_id(rid);
    esp_http_client_set_header(cli, "requestId", rid);
    esp_http_client_set_header(cli, "sdkKey", s_c.key);
    esp_http_client_set_header(cli, "date", date);
    esp_http_client_set_header(cli, "sign", sign);
    if (method == HTTP_METHOD_POST) {
        esp_http_client_set_header(cli, "Content-Type", "application/json");
        esp_http_client_set_post_field(cli, body, (int)body_len);
    }

    esp_err_t pe = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);
    mbedtls_platform_zeroize(sign, sizeof(sign));

    if (pe != ESP_OK) {
        set_detail("no answer from controller (%s)", esp_err_to_name(pe));
        return APP_ERR_CTRL_UNREACHABLE;
    }
    if (resp->oom) {
        return ESP_ERR_NO_MEM;
    }
    if (resp->overflow) {
        set_detail("controller reply too large");
        return APP_ERR_CTRL_BAD_RESPONSE;
    }
    if (status == 401 || status == 403) {
        set_detail("controller rejected the signature (HTTP %d)", status);
        return APP_ERR_CTRL_AUTH;
    }
    if (status != 200) {
        set_detail("controller returned HTTP %d", status);
        return APP_ERR_CTRL_HTTP;
    }
    if (resp->len == 0) {
        set_detail("controller sent an empty reply");
        return APP_ERR_CTRL_BAD_RESPONSE;
    }
    return ESP_OK;
}

/* Lock, build the path, run transact() with retries, parse the reply.
 * On ESP_OK, *out_root is a parsed JSON tree the caller must cJSON_Delete(). */
static esp_err_t call(esp_http_client_method_t method, path_kind_t kind,
                      const char *body, size_t body_len,
                      uint32_t timeout_ms, cJSON **out_root)
{
    *out_root = NULL;
    if (s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ready) {
        set_detail("controller credentials not configured");
        return APP_ERR_NOT_PROVISIONED;
    }
    if (!net_mgr_ctrl_link_up()) {
        set_detail("link to controller is down");
        return APP_ERR_NET_CTRL_LINK_DOWN;
    }
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(CTRL_LOCK_WAIT_MS)) != pdTRUE) {
        set_detail("another controller request is in progress");
        return APP_ERR_CTRL_BUSY;
    }

    char path[96];
    switch (kind) {
    case PATH_PROGRAM: snprintf(path, sizeof(path), "/api/program/%s", s_c.id); break;
    case PATH_LIST:    snprintf(path, sizeof(path), "/api/device/list/");        break;
    case PATH_DEVICE:
    default:           snprintf(path, sizeof(path), "/api/device/%s", s_c.id);   break;
    }

    static const uint32_t delays[] = CTRL_RETRY_DELAYS_MS;
    _Static_assert(sizeof(delays) / sizeof(delays[0]) == CTRL_RETRY_COUNT,
                   "CTRL_RETRY_DELAYS_MS must have CTRL_RETRY_COUNT entries");

    resp_t resp;
    esp_err_t e;
    for (int attempt = 0;; attempt++) {
        memset(&resp, 0, sizeof(resp));
        e = transact(method, path, body, body_len, timeout_ms, &resp);

        /* Only "nobody answered" is worth retrying. */
        if (e == ESP_OK || e != APP_ERR_CTRL_UNREACHABLE || attempt >= CTRL_RETRY_COUNT) {
            break;
        }
        free(resp.buf);
        memset(&resp, 0, sizeof(resp));

        ESP_LOGW(TAG, "controller not answering, retry %d/%d in %u ms",
                 attempt + 1, CTRL_RETRY_COUNT, (unsigned)delays[attempt]);
        vTaskDelay(pdMS_TO_TICKS(delays[attempt]));

        if (!net_mgr_ctrl_link_up()) {
            set_detail("link to controller went down");
            e = APP_ERR_NET_CTRL_LINK_DOWN;
            break;
        }
    }

    cJSON *root = NULL;
    if (e == ESP_OK) {
        root = cJSON_ParseWithLength(resp.buf, resp.len);
        if (root == NULL) {
            set_detail("controller reply is not valid JSON");
            e = APP_ERR_CTRL_BAD_RESPONSE;
        }
    }
    free(resp.buf);
    xSemaphoreGive(s_lock);

    *out_root = root;
    return e;
}

/* ------------------------------------------------------------------ */
/* Request building and reply checking                                   */
/* ------------------------------------------------------------------ */

/*
 * {"method": <method>, "data": <data>}.
 *  borrowed == false: ownership of `data` passes to this function (it is
 *                     freed, even on error).
 *  borrowed == true : `data` is only referenced and never freed.
 */
static esp_err_t device_rpc(path_kind_t kind, const char *method, cJSON *data,
                            bool borrowed, uint32_t timeout_ms, cJSON **out_root)
{
    *out_root = NULL;

    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        if (!borrowed) cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }
    bool ok = cJSON_AddStringToObject(req, "method", method) != NULL;
    if (ok) {
        if (borrowed) {
            ok = cJSON_AddItemReferenceToObject(req, "data", data);
        } else {
            ok = cJSON_AddItemToObject(req, "data", data);
            data = NULL;                        /* now owned by req */
        }
    }
    if (!ok) {
        if (!borrowed) cJSON_Delete(data);
        cJSON_Delete(req);
        return ESP_ERR_NO_MEM;
    }

    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t e = call(HTTP_METHOD_POST, kind, body, strlen(body), timeout_ms, out_root);
    cJSON_free(body);
    return e;
}

/* The result entry that belongs to our controller. */
static const cJSON *item_for_us(const cJSON *root)
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsArray(data)) {
        const cJSON *el, *first = NULL;
        cJSON_ArrayForEach(el, data) {
            if (first == NULL) {
                first = el;
            }
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(el, "id");
            if (cJSON_IsString(id) && strcmp(id->valuestring, s_c.id) == 0) {
                return el;
            }
        }
        return first;
    }
    return cJSON_IsObject(data) ? data : NULL;
}

/* Standard success check: message "ok", entry message "ok", entry data
 * "kSuccess" when it is a string. */
static esp_err_t check_result(const cJSON *root)
{
    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
    if (!cJSON_IsString(msg) || strcmp(msg->valuestring, "ok") != 0) {
        set_detail("controller: %s", cJSON_IsString(msg) ? msg->valuestring : "no message");
        return APP_ERR_CTRL_REJECTED;
    }
    const cJSON *item = item_for_us(root);
    if (item == NULL) {
        set_detail("controller reply has no result for this device");
        return APP_ERR_CTRL_BAD_RESPONSE;
    }
    const cJSON *imsg = cJSON_GetObjectItemCaseSensitive(item, "message");
    if (cJSON_IsString(imsg) && strcmp(imsg->valuestring, "ok") != 0) {
        set_detail("controller: %s", imsg->valuestring);
        return APP_ERR_CTRL_REJECTED;
    }
    const cJSON *idata = cJSON_GetObjectItemCaseSensitive(item, "data");
    if (cJSON_IsString(idata) && strcmp(idata->valuestring, "kSuccess") != 0) {
        set_detail("controller result: %s", idata->valuestring);
        return APP_ERR_CTRL_REJECTED;
    }
    return ESP_OK;
}

/* rpc + check, for calls whose only output is success or failure. */
static esp_err_t simple_set(path_kind_t kind, const char *method, cJSON *data,
                            bool borrowed, uint32_t timeout_ms)
{
    cJSON *root = NULL;
    esp_err_t e = device_rpc(kind, method, data, borrowed, timeout_ms, &root);
    if (e == ESP_OK) {
        e = check_result(root);
    }
    cJSON_Delete(root);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "%s failed: %s", method, app_err_to_name(e));
    }
    return e;
}

static const char *str_field(const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

/* ------------------------------------------------------------------ */
/* Health                                                               */
/* ------------------------------------------------------------------ */

esp_err_t ctrl_adapter_ping(void)
{
    cJSON *root = NULL;
    esp_err_t e = call(HTTP_METHOD_GET, PATH_LIST, NULL, 0, CTRL_TIMEOUT_SMALL_MS, &root);
    if (e != ESP_OK) {
        return e;
    }

    const cJSON *msg = cJSON_GetObjectItemCaseSensitive(root, "message");
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (!cJSON_IsString(msg) || strcmp(msg->valuestring, "ok") != 0 || !cJSON_IsArray(list)) {
        set_detail("unexpected device list reply");
        cJSON_Delete(root);
        return APP_ERR_CTRL_BAD_RESPONSE;
    }

    bool found = false;
    const cJSON *el;
    cJSON_ArrayForEach(el, list) {
        if (cJSON_IsString(el) && strcmp(el->valuestring, s_c.id) == 0) {
            found = true;
            break;
        }
    }
    cJSON_Delete(root);

    if (!found) {
        set_detail("configured controller id not in the online list");
        return APP_ERR_CTRL_REJECTED;
    }
    return ESP_OK;
}

/* "Asia/Shanghai;UTC+08:00;Beijing,..." -> +28800 */
static bool parse_utc_offset(const char *tz, int32_t *off_s)
{
    const char *p = strstr(tz, "UTC");
    if (p == NULL) {
        return false;
    }
    p += 3;
    int sign;
    if (*p == '+')      sign = 1;
    else if (*p == '-') sign = -1;
    else                return false;
    p++;

    int h, m;
    if (sscanf(p, "%2d:%2d", &h, &m) != 2) {
        return false;
    }
    *off_s = sign * (h * 3600 + m * 60);
    return true;
}

/* "2025-07-08 17:05:06" (controller local) + zone string -> UTC epoch, 0 if unknown. */
static app_epoch_t controller_time_to_utc(const char *time_str, const char *tz)
{
    int y, mo, d, h, mi, s;
    int32_t off;
    if (time_str == NULL || tz == NULL ||
        sscanf(time_str, "%4d-%2d-%2d %2d:%2d:%2d", &y, &mo, &d, &h, &mi, &s) != 6 ||
        !parse_utc_offset(tz, &off)) {
        return 0;
    }
    char iso[64];
    snprintf(iso, sizeof(iso), "%04d-%02d-%02dT%02d:%02d:%02dZ", y, mo, d, h, mi, s);
    app_epoch_t local;
    if (time_svc_parse_iso8601(iso, &local) != ESP_OK) {
        return 0;
    }
    return local - off;
}

static uint8_t parse_u8(const char *s)
{
    long v = strtol(s, NULL, 10);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

esp_err_t ctrl_adapter_get_status(app_ctrl_status_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    cJSON *root = NULL;

    /* 1. properties: brightness, firmware version, clock */
    esp_err_t e = device_rpc(PATH_DEVICE, "getDeviceProperty", cJSON_CreateArray(), false,
                             CTRL_TIMEOUT_SMALL_MS, &root);
    if (e == ESP_OK) {
        e = check_result(root);
    }
    if (e != ESP_OK) {
        cJSON_Delete(root);
        return e;
    }
    const cJSON *item  = item_for_us(root);
    const cJSON *props = item ? cJSON_GetObjectItemCaseSensitive(item, "data") : NULL;
    if (!cJSON_IsObject(props)) {
        set_detail("device properties missing in reply");
        cJSON_Delete(root);
        return APP_ERR_CTRL_BAD_RESPONSE;
    }
    out->reachable = true;
    const char *s;
    if ((s = str_field(props, "luminance")) != NULL) {
        out->luminance = parse_u8(s);
    }
    if ((s = str_field(props, "version.app")) != NULL) {
        strlcpy(out->fw_app, s, sizeof(out->fw_app));
    }
    out->device_time = controller_time_to_utc(str_field(props, "time"),
                                              str_field(props, "time.timeZone"));
    cJSON_Delete(root);

    /* 2. status: screen state, 4G signal */
    root = NULL;
    e = device_rpc(PATH_DEVICE, "getDeviceStatus", cJSON_CreateArray(), false,
                   CTRL_TIMEOUT_SMALL_MS, &root);
    if (e == ESP_OK) {
        e = check_result(root);
    }
    if (e != ESP_OK) {
        cJSON_Delete(root);
        out->reachable = false;
        return e;
    }
    item  = item_for_us(root);
    props = item ? cJSON_GetObjectItemCaseSensitive(item, "data") : NULL;
    if (cJSON_IsObject(props)) {
        if ((s = str_field(props, "screen.openStatus")) != NULL) {
            out->screen_open = (strcmp(s, "true") == 0);
        }
        if ((s = str_field(props, "gsm.signal")) != NULL) {
            out->gsm_signal = parse_u8(s);
        }
    }
    cJSON_Delete(root);

    /* 3. program count */
    size_t total = 0;
    e = ctrl_adapter_programs_get_all(NULL, 0, &total);
    if (e != ESP_OK) {
        out->reachable = false;
        return e;
    }
    out->program_count = (uint32_t)total;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Programs                                                             */
/* ------------------------------------------------------------------ */

esp_err_t ctrl_adapter_programs_get_all(ctrl_program_ref_t *out, size_t max, size_t *total)
{
    if (total == NULL || (out == NULL && max > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    *total = 0;

    cJSON *root = NULL;
    esp_err_t e = device_rpc(PATH_PROGRAM, "getAll", cJSON_CreateArray(), false,
                             CTRL_TIMEOUT_SMALL_MS, &root);
    if (e == ESP_OK) {
        e = check_result(root);
    }
    if (e != ESP_OK) {
        cJSON_Delete(root);
        return e;
    }

    /* data[i].data.item[] ; an empty controller may omit "item" entirely. */
    const cJSON *entry = item_for_us(root);
    const cJSON *inner = entry ? cJSON_GetObjectItemCaseSensitive(entry, "data") : NULL;
    const cJSON *items = cJSON_IsObject(inner) ? cJSON_GetObjectItemCaseSensitive(inner, "item") : NULL;

    if (cJSON_IsArray(items)) {
        const cJSON *el;
        cJSON_ArrayForEach(el, items) {
            if (*total < max) {
                const char *u = str_field(el, "uuid");
                const char *n = str_field(el, "name");
                strlcpy(out[*total].uuid, u ? u : "", sizeof(out[*total].uuid));
                strlcpy(out[*total].name, n ? n : "", sizeof(out[*total].name));
            }
            (*total)++;
        }
    }
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t ctrl_adapter_programs_replace(const struct cJSON *programs)
{
    if (!cJSON_IsArray(programs)) {
        return ESP_ERR_INVALID_ARG;
    }
    if ((size_t)cJSON_GetArraySize(programs) > PROGRAMS_MAX_COUNT) {
        set_detail("too many programs");
        return APP_ERR_TOO_MANY_PROGRAMS;
    }
    return simple_set(PATH_PROGRAM, "replace", (cJSON *)programs, true, CTRL_TIMEOUT_REPLACE_MS);
}

/* ------------------------------------------------------------------ */
/* Device control                                                       */
/* ------------------------------------------------------------------ */

esp_err_t ctrl_adapter_set_scheduled_tasks(const struct cJSON *tasks)
{
    if (!cJSON_IsObject(tasks)) {
        return ESP_ERR_INVALID_ARG;
    }
    return simple_set(PATH_DEVICE, "setScheduledTask", (cJSON *)tasks, true, CTRL_TIMEOUT_SMALL_MS);
}

esp_err_t ctrl_adapter_screen(bool on)
{
    return simple_set(PATH_DEVICE, on ? "openDeviceScreen" : "closeDeviceScreen",
                      cJSON_CreateObject(), false, CTRL_TIMEOUT_SMALL_MS);
}

esp_err_t ctrl_adapter_set_brightness(uint8_t percent)
{
    if (percent > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *data = cJSON_CreateObject();
    char val[4];
    snprintf(val, sizeof(val), "%u", (unsigned)percent);
    if (data == NULL || cJSON_AddStringToObject(data, "luminance", val) == NULL) {
        cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }
    return simple_set(PATH_DEVICE, "setDeviceProperty", data, false, CTRL_TIMEOUT_SMALL_MS);
}

esp_err_t ctrl_adapter_demand_program(int32_t index)
{
    if (index < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *data = cJSON_CreateObject();
    if (data == NULL || cJSON_AddNumberToObject(data, "index", index) == NULL) {
        cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }
    return simple_set(PATH_DEVICE, "demandProgram", data, false, CTRL_TIMEOUT_SMALL_MS);
}

esp_err_t ctrl_adapter_reboot(uint32_t delay_s)
{
    if (delay_s > 3600) {
        return ESP_ERR_INVALID_ARG;
    }
    cJSON *data = cJSON_CreateObject();
    if (data == NULL || cJSON_AddNumberToObject(data, "delay", (double)delay_s) == NULL) {
        cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }
    return simple_set(PATH_DEVICE, "rebootDevice", data, false, CTRL_TIMEOUT_SMALL_MS);
}