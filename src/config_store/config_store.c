#include "config_store/config_store.h"

#include <ctype.h>
#include <string.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "common/app_config.h"
#include "common/app_errors.h"

/* Optional development defaults (gitignored file, dev builds only). */
#if defined(APP_ENV_DEV) && defined(__has_include)
#  if __has_include("config_store/dev_defaults.h")
#    include "config_store/dev_defaults.h"
#    define HAVE_DEV_DEFAULTS 1
#  endif
#endif

static const char *TAG = "config_store";

/* ------------------------------------------------------------------ */
/* NVS keys (max 15 characters each)                                   */
/* ------------------------------------------------------------------ */
#define KEY_SCHEMA          "cfg_ver"
#define KEY_DEVICE_ID       "device_id"
#define KEY_CLOUD_URL       "cloud_url"
#define KEY_CLOUD_TOKEN     "cloud_token"
#define KEY_CLOUD_CERT      "cloud_cert"
#define KEY_CLOUD_KEY       "cloud_key"
#define KEY_CTRL_ID         "ctrl_id"
#define KEY_CTRL_IP         "ctrl_ip"
#define KEY_SDK_KEY         "sdk_key"
#define KEY_SDK_SECRET      "sdk_secret"
#define KEY_APPLIED         "applied"
#define KEY_CMD_RING        "cmd_ring"
#define KEY_POLL_S          "cfg_poll_s"
#define KEY_TELEM_S         "cfg_telem_s"
#define KEY_DELIVERY        "cfg_delivery"
#define KEY_NET_MODE        "cfg_net_mode"
#define KEY_TZ              "cfg_tz"

#define CFG_SCHEMA_VERSION  1
#define TELEMETRY_MIN_S     60
#define TELEMETRY_MAX_S     3600
#define DEFAULT_TIMEZONE    "UTC"

/* ------------------------------------------------------------------ */
/* Stored blob layouts. Explicit, versioned and packed, so a change to  */
/* an in-memory struct elsewhere can never silently corrupt flash data. */
/* ------------------------------------------------------------------ */
#define APPLIED_BLOB_VERSION    1
typedef struct __attribute__((packed)) {
    uint32_t version;
    uint32_t revision;
    uint8_t  payload_hash[APP_SHA256_BIN_LEN];
    int64_t  applied_at;
} applied_blob_t;

#define CMD_RING_VERSION        1
_Static_assert(EXECUTED_CMDS_RING_SIZE > 0 && EXECUTED_CMDS_RING_SIZE <= 255,
               "EXECUTED_CMDS_RING_SIZE must fit in a uint8_t");
typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t head;       /* next slot to write                */
    uint8_t count;      /* number of valid entries           */
    char    ids[EXECUTED_CMDS_RING_SIZE][APP_ID_MAX_LEN + 1];
} cmd_ring_t;

/* ------------------------------------------------------------------ */
/* Module state                                                        */
/* ------------------------------------------------------------------ */
static bool              s_inited;
static SemaphoreHandle_t s_lock;
static nvs_handle_t      s_handle;
static cmd_ring_t        s_ring;        /* RAM copy of the command history */

static bool lock(void)
{
    if (!s_inited) {
        return false;
    }
    return xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE;
}

static void unlock(void)
{
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------ */
/* Helpers (the *_locked ones assume the lock is already held)          */
/* ------------------------------------------------------------------ */

static esp_err_t map_err(esp_err_t e)
{
    switch (e) {
    case ESP_ERR_NVS_NOT_FOUND:      return APP_ERR_CONFIG_MISSING;
    case ESP_ERR_NVS_INVALID_LENGTH: return ESP_ERR_INVALID_SIZE;
    default:                         return e;
    }
}

static bool key_exists_locked(const char *key)
{
    size_t len = 0;
    esp_err_t e = nvs_get_str(s_handle, key, NULL, &len);
    return e == ESP_OK && len > 1;   /* len includes the NUL */
}

static bool key_exists(const char *key)
{
    if (!lock()) {
        return false;
    }
    bool r = key_exists_locked(key);
    unlock();
    return r;
}

static esp_err_t get_string(const char *key, char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    size_t len = buf_len;
    esp_err_t e = nvs_get_str(s_handle, key, buf, &len);
    unlock();
    return map_err(e);
}

/* PEM-style getter: NVS length convention (buf may be NULL to query size). */
static esp_err_t get_string_sized(const char *key, char *buf, size_t *len)
{
    if (len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = nvs_get_str(s_handle, key, buf, len);
    unlock();
    return map_err(e);
}

static esp_err_t set_string(const char *key, const char *value)
{
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = nvs_set_str(s_handle, key, value);
    if (e == ESP_OK) {
        e = nvs_commit(s_handle);
    }
    unlock();
    return e;
}

/* ---- Validation ---------------------------------------------------- */

/* Letters, digits, '-' and '_' only. Ids end up in URLs and log lines, so
 * anything else (slashes, dots, spaces, control characters) is refused. */
static bool valid_ident(const char *s, size_t max_len)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0 || n > max_len) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

static bool valid_timezone(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0 || n > APP_TZ_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '/' || c == '_' || c == '+' || c == '-')) {
            return false;
        }
    }
    return true;
}

/* Printable ASCII without spaces (keys, secrets, tokens). */
static bool valid_secret(const char *s, size_t max_len)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    if (n == 0 || n > max_len) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x21 || c > 0x7E) {
            return false;
        }
    }
    return true;
}

static bool valid_url(const char *s)
{
    if (!valid_secret(s, CFG_CLOUD_URL_MAX_LEN)) {   /* printable, no spaces */
        return false;
    }
    size_t n = strlen(s);
    if (s[n - 1] == '/') {                           /* avoid "//v1/..." later */
        return false;
    }
    if (strncmp(s, "https://", 8) == 0) {
        return n > 8;
    }
#if defined(APP_ENV_DEV)
    /* The mock cloud on the bench has no TLS. Production builds refuse this. */
    if (strncmp(s, "http://", 7) == 0) {
        return n > 7;
    }
#endif
    return false;
}

static bool valid_ipv4(const char *s)
{
    if (s == NULL) {
        return false;
    }
    esp_ip4_addr_t addr;
    if (esp_netif_str_to_ip4(s, &addr) != ESP_OK) {
        return false;
    }
    return addr.addr != 0;
}

static bool valid_pem(const char *s)
{
    if (s == NULL) {
        return false;
    }
    size_t n = strlen(s);
    return n > 0 && n <= CFG_PEM_MAX_LEN &&
           strncmp(s, "-----BEGIN ", 11) == 0;
}

/* Generic "validate, then store" used by most setters. */
#define SET_VALIDATED(key, ok_expr, value)                         \
    do {                                                           \
        if (!(ok_expr)) {                                          \
            return APP_ERR_CONFIG_INVALID;                         \
        }                                                          \
        return set_string((key), (value));                         \
    } while (0)

/* ------------------------------------------------------------------ */
/* Command ring (RAM copy, persisted to NVS on change)                  */
/* ------------------------------------------------------------------ */

static void ring_reset(void)
{
    memset(&s_ring, 0, sizeof(s_ring));
    s_ring.version = CMD_RING_VERSION;
}

static void ring_load_locked(void)
{
    cmd_ring_t tmp;
    size_t len = sizeof(tmp);
    esp_err_t e = nvs_get_blob(s_handle, KEY_CMD_RING, &tmp, &len);

    if (e == ESP_OK && len == sizeof(tmp) && tmp.version == CMD_RING_VERSION &&
        tmp.head < EXECUTED_CMDS_RING_SIZE && tmp.count <= EXECUTED_CMDS_RING_SIZE) {
        for (int i = 0; i < EXECUTED_CMDS_RING_SIZE; i++) {
            tmp.ids[i][APP_ID_MAX_LEN] = '\0';   /* defend against corruption */
        }
        s_ring = tmp;
        return;
    }
    if (e != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "command history unreadable (%s), starting empty",
                 esp_err_to_name(e));
    }
    ring_reset();
}

static bool ring_contains_locked(const char *id)
{
    /* While the ring is not full, valid entries occupy slots 0..count-1;
     * once full, all slots are valid. Either way: scan 0..count-1. */
    for (int i = 0; i < s_ring.count; i++) {
        if (strncmp(s_ring.ids[i], id, APP_ID_MAX_LEN) == 0) {
            return true;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

static void log_usage(void)
{
    nvs_stats_t st;
    if (nvs_get_stats(NULL, &st) == ESP_OK) {
        ESP_LOGI(TAG, "NVS usage: %u used / %u free / %u total entries",
                 (unsigned)st.used_entries, (unsigned)st.free_entries,
                 (unsigned)st.total_entries);
    }
}

esp_err_t config_store_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGE(TAG, "NVS unusable (%s): ERASING it. Provisioning is lost!",
                 esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return err;
    }

    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &s_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return err;
    }

    /* Schema version: lets a future firmware migrate old data. */
    uint32_t ver = 0;
    err = nvs_get_u32(s_handle, KEY_SCHEMA, &ver);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_ERROR_CHECK(nvs_set_u32(s_handle, KEY_SCHEMA, CFG_SCHEMA_VERSION));
        ESP_ERROR_CHECK(nvs_commit(s_handle));
    } else if (err == ESP_OK && ver > CFG_SCHEMA_VERSION) {
        ESP_LOGW(TAG, "stored schema v%u is newer than this firmware (v%u)",
                 (unsigned)ver, (unsigned)CFG_SCHEMA_VERSION);
    }

    ring_load_locked();      /* nobody else can call us yet, lock not needed */
    s_inited = true;

    log_usage();
    return ESP_OK;
}

esp_err_t config_store_factory_reset(void)
{
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = nvs_erase_all(s_handle);
    if (e == ESP_OK) {
        e = nvs_set_u32(s_handle, KEY_SCHEMA, CFG_SCHEMA_VERSION);
    }
    if (e == ESP_OK) {
        e = nvs_commit(s_handle);
    }
    ring_reset();
    unlock();

    ESP_LOGW(TAG, "factory reset: %s", esp_err_to_name(e));
    return e;
}

esp_err_t config_store_seed_dev_defaults(void)
{
#ifdef HAVE_DEV_DEFAULTS
    esp_err_t err = ESP_OK;
    int seeded = 0;

#define SEED(key, setter, value)                                                   \
    do {                                                                           \
        if (!key_exists(key)) {                                                    \
            esp_err_t se = setter(value);                                          \
            if (se == ESP_OK) {                                                    \
                seeded++;                                                          \
                ESP_LOGI(TAG, "seeded dev default for '%s'", key);                 \
            } else {                                                               \
                ESP_LOGE(TAG, "seeding '%s' failed: %s", key, app_err_to_name(se)); \
                err = se;                                                          \
            }                                                                      \
        }                                                                          \
    } while (0)

#ifdef DEV_DEVICE_ID
    SEED(KEY_DEVICE_ID,   config_store_set_device_id,   DEV_DEVICE_ID);
#endif
#ifdef DEV_CLOUD_URL
    SEED(KEY_CLOUD_URL,   config_store_set_cloud_url,   DEV_CLOUD_URL);
#endif
#ifdef DEV_CLOUD_TOKEN
    SEED(KEY_CLOUD_TOKEN, config_store_set_cloud_token, DEV_CLOUD_TOKEN);
#endif
#ifdef DEV_CTRL_ID
    SEED(KEY_CTRL_ID,     config_store_set_ctrl_id,     DEV_CTRL_ID);
#endif
#ifdef DEV_CTRL_IP
    SEED(KEY_CTRL_IP,     config_store_set_ctrl_ip,     DEV_CTRL_IP);
#endif
#ifdef DEV_SDK_KEY
    SEED(KEY_SDK_KEY,     config_store_set_sdk_key,     DEV_SDK_KEY);
#endif
#ifdef DEV_SDK_SECRET
    SEED(KEY_SDK_SECRET,  config_store_set_sdk_secret,  DEV_SDK_SECRET);
#endif
#undef SEED

    ESP_LOGI(TAG, "dev defaults: %d value(s) seeded", seeded);
    return err;
#else
    ESP_LOGI(TAG, "no dev defaults available (production build or no dev_defaults.h)");
    return ESP_OK;
#endif
}

/* ------------------------------------------------------------------ */
/* Provisioning status                                                  */
/* ------------------------------------------------------------------ */

static bool has_cloud_credentials_locked(void)
{
    return (key_exists_locked(KEY_CLOUD_CERT) && key_exists_locked(KEY_CLOUD_KEY)) ||
           key_exists_locked(KEY_CLOUD_TOKEN);
}

static bool has_controller_credentials_locked(void)
{
    return key_exists_locked(KEY_CTRL_ID) && key_exists_locked(KEY_CTRL_IP) &&
           key_exists_locked(KEY_SDK_KEY) && key_exists_locked(KEY_SDK_SECRET);
}

bool config_store_has_cloud_credentials(void)
{
    if (!lock()) {
        return false;
    }
    bool r = has_cloud_credentials_locked();
    unlock();
    return r;
}

bool config_store_has_controller_credentials(void)
{
    if (!lock()) {
        return false;
    }
    bool r = has_controller_credentials_locked();
    unlock();
    return r;
}

bool config_store_is_provisioned(void)
{
    if (!lock()) {
        return false;
    }
    bool r = key_exists_locked(KEY_DEVICE_ID) &&
             has_cloud_credentials_locked() &&
             has_controller_credentials_locked();
    unlock();
    return r;
}

/* ------------------------------------------------------------------ */
/* Identity, cloud and controller values                                */
/* ------------------------------------------------------------------ */

esp_err_t config_store_get_device_id(char *buf, size_t buf_len)
{
    return get_string(KEY_DEVICE_ID, buf, buf_len);
}
esp_err_t config_store_set_device_id(const char *id)
{
    SET_VALIDATED(KEY_DEVICE_ID, valid_ident(id, APP_DEVICE_ID_MAX_LEN), id);
}

esp_err_t config_store_get_cloud_url(char *buf, size_t buf_len)
{
    return get_string(KEY_CLOUD_URL, buf, buf_len);
}
esp_err_t config_store_set_cloud_url(const char *url)
{
    SET_VALIDATED(KEY_CLOUD_URL, valid_url(url), url);
}

esp_err_t config_store_get_cloud_token(char *buf, size_t buf_len)
{
    return get_string(KEY_CLOUD_TOKEN, buf, buf_len);
}
esp_err_t config_store_set_cloud_token(const char *token)
{
    SET_VALIDATED(KEY_CLOUD_TOKEN, valid_secret(token, CFG_TOKEN_MAX_LEN), token);
}

esp_err_t config_store_get_cloud_cert(char *buf, size_t *len)
{
    return get_string_sized(KEY_CLOUD_CERT, buf, len);
}
esp_err_t config_store_set_cloud_cert(const char *pem)
{
    SET_VALIDATED(KEY_CLOUD_CERT, valid_pem(pem), pem);
}

esp_err_t config_store_get_cloud_key(char *buf, size_t *len)
{
    return get_string_sized(KEY_CLOUD_KEY, buf, len);
}
esp_err_t config_store_set_cloud_key(const char *pem)
{
    SET_VALIDATED(KEY_CLOUD_KEY, valid_pem(pem), pem);
}

esp_err_t config_store_get_ctrl_id(char *buf, size_t buf_len)
{
    return get_string(KEY_CTRL_ID, buf, buf_len);
}
esp_err_t config_store_set_ctrl_id(const char *id)
{
    SET_VALIDATED(KEY_CTRL_ID, valid_ident(id, APP_CTRL_ID_MAX_LEN), id);
}

esp_err_t config_store_get_ctrl_ip(char *buf, size_t buf_len)
{
    return get_string(KEY_CTRL_IP, buf, buf_len);
}
esp_err_t config_store_set_ctrl_ip(const char *ip)
{
    SET_VALIDATED(KEY_CTRL_IP, valid_ipv4(ip), ip);
}

esp_err_t config_store_get_sdk_key(char *buf, size_t buf_len)
{
    return get_string(KEY_SDK_KEY, buf, buf_len);
}
esp_err_t config_store_set_sdk_key(const char *key)
{
    SET_VALIDATED(KEY_SDK_KEY, valid_secret(key, CFG_SDK_KEY_MAX_LEN), key);
}

esp_err_t config_store_get_sdk_secret(char *buf, size_t buf_len)
{
    return get_string(KEY_SDK_SECRET, buf, buf_len);
}
esp_err_t config_store_set_sdk_secret(const char *secret)
{
    SET_VALIDATED(KEY_SDK_SECRET, valid_secret(secret, CFG_SDK_SECRET_MAX_LEN), secret);
}

/* ------------------------------------------------------------------ */
/* Settings                                                            */
/* ------------------------------------------------------------------ */

void config_store_settings_defaults(app_settings_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->poll_interval_s      = CLOUD_POLL_INTERVAL_S;
    out->telemetry_interval_s = TELEMETRY_INTERVAL_S;
    out->delivery_mode        = APP_DELIVERY_CONTROLLER_PULL;
    out->net_mode             = APP_DEFAULT_NET_MODE;
    strlcpy(out->timezone, DEFAULT_TIMEZONE, sizeof(out->timezone));
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static bool settings_valid(const app_settings_t *s)
{
    return s != NULL &&
           s->poll_interval_s >= CLOUD_POLL_MIN_S &&
           s->poll_interval_s <= CLOUD_POLL_MAX_S &&
           s->telemetry_interval_s >= TELEMETRY_MIN_S &&
           s->telemetry_interval_s <= TELEMETRY_MAX_S &&
           (s->delivery_mode == APP_DELIVERY_CONTROLLER_PULL ||
            s->delivery_mode == APP_DELIVERY_AGENT_UPLOAD) &&
           (s->net_mode == APP_NET_MODE_SHARED_LAN ||
            s->net_mode == APP_NET_MODE_PRIVATE_LINK) &&
           valid_timezone(s->timezone);
}

/* Read a u32 or u8 value, using the default when the key does not exist. */
static esp_err_t get_u32_or(const char *key, uint32_t def, uint32_t *out)
{
    esp_err_t e = nvs_get_u32(s_handle, key, out);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        *out = def;
        return ESP_OK;
    }
    return e;
}

static esp_err_t get_u8_or(const char *key, uint8_t def, uint8_t *out)
{
    esp_err_t e = nvs_get_u8(s_handle, key, out);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        *out = def;
        return ESP_OK;
    }
    return e;
}

esp_err_t config_store_load_settings(app_settings_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    config_store_settings_defaults(out);

    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t e;
    uint32_t u32;
    uint8_t  u8;

    e = get_u32_or(KEY_POLL_S, out->poll_interval_s, &u32);
    if (e != ESP_OK) { goto done; }
    out->poll_interval_s = clamp_u32(u32, CLOUD_POLL_MIN_S, CLOUD_POLL_MAX_S);

    e = get_u32_or(KEY_TELEM_S, out->telemetry_interval_s, &u32);
    if (e != ESP_OK) { goto done; }
    out->telemetry_interval_s = clamp_u32(u32, TELEMETRY_MIN_S, TELEMETRY_MAX_S);

    e = get_u8_or(KEY_DELIVERY, (uint8_t)out->delivery_mode, &u8);
    if (e != ESP_OK) { goto done; }
    if (u8 == APP_DELIVERY_CONTROLLER_PULL || u8 == APP_DELIVERY_AGENT_UPLOAD) {
        out->delivery_mode = (app_delivery_mode_t)u8;
    } else {
        ESP_LOGW(TAG, "stored delivery mode %u invalid, using default", u8);
    }

    e = get_u8_or(KEY_NET_MODE, (uint8_t)out->net_mode, &u8);
    if (e != ESP_OK) { goto done; }
    if (u8 == APP_NET_MODE_SHARED_LAN || u8 == APP_NET_MODE_PRIVATE_LINK) {
        out->net_mode = (app_net_mode_t)u8;
    } else {
        ESP_LOGW(TAG, "stored net mode %u invalid, using default", u8);
    }

    char tz[APP_TZ_MAX_LEN + 1];
    size_t tz_len = sizeof(tz);
    e = nvs_get_str(s_handle, KEY_TZ, tz, &tz_len);
    if (e == ESP_OK) {
        if (valid_timezone(tz)) {
            strlcpy(out->timezone, tz, sizeof(out->timezone));
        } else {
            ESP_LOGW(TAG, "stored timezone invalid, using default");
        }
    } else if (e != ESP_ERR_NVS_NOT_FOUND) {
        goto done;
    }
    e = ESP_OK;

done:
    unlock();
    return map_err(e);
}

esp_err_t config_store_save_settings(const app_settings_t *in)
{
    if (!settings_valid(in)) {
        return APP_ERR_CONFIG_INVALID;
    }
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t e = nvs_set_u32(s_handle, KEY_POLL_S, in->poll_interval_s);
    if (e == ESP_OK) e = nvs_set_u32(s_handle, KEY_TELEM_S, in->telemetry_interval_s);
    if (e == ESP_OK) e = nvs_set_u8(s_handle, KEY_DELIVERY, (uint8_t)in->delivery_mode);
    if (e == ESP_OK) e = nvs_set_u8(s_handle, KEY_NET_MODE, (uint8_t)in->net_mode);
    if (e == ESP_OK) e = nvs_set_str(s_handle, KEY_TZ, in->timezone);
    if (e == ESP_OK) e = nvs_commit(s_handle);

    unlock();
    return e;
}

/* ------------------------------------------------------------------ */
/* Applied manifest state                                               */
/* ------------------------------------------------------------------ */

esp_err_t config_store_load_applied_state(app_applied_state_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));      /* valid = false */

    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    applied_blob_t blob;
    size_t len = sizeof(blob);
    esp_err_t e = nvs_get_blob(s_handle, KEY_APPLIED, &blob, &len);
    unlock();

    if (e == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;                 /* nothing applied yet */
    }
    if (e != ESP_OK || len != sizeof(blob) || blob.version != APPLIED_BLOB_VERSION) {
        /* Unreadable state is treated as "nothing applied": the reconciler
         * will simply re-apply, which is always safe. */
        ESP_LOGW(TAG, "applied state unreadable (%s), treating as empty",
                 esp_err_to_name(e));
        return ESP_OK;
    }

    out->valid      = true;
    out->revision   = blob.revision;
    out->applied_at = blob.applied_at;
    memcpy(out->payload_hash, blob.payload_hash, sizeof(out->payload_hash));
    return ESP_OK;
}

esp_err_t config_store_save_applied_state(const app_applied_state_t *in)
{
    if (in == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    applied_blob_t blob = {
        .version    = APPLIED_BLOB_VERSION,
        .revision   = in->revision,
        .applied_at = in->applied_at,
    };
    memcpy(blob.payload_hash, in->payload_hash, sizeof(blob.payload_hash));

    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t e = nvs_set_blob(s_handle, KEY_APPLIED, &blob, sizeof(blob));
    if (e == ESP_OK) {
        e = nvs_commit(s_handle);
    }
    unlock();
    return e;
}

/* ------------------------------------------------------------------ */
/* Executed command history                                             */
/* ------------------------------------------------------------------ */

bool config_store_cmd_seen(const char *id)
{
    if (!valid_ident(id, APP_ID_MAX_LEN) || !lock()) {
        return false;
    }
    bool r = ring_contains_locked(id);
    unlock();
    return r;
}

esp_err_t config_store_cmd_remember(const char *id)
{
    if (!valid_ident(id, APP_ID_MAX_LEN)) {
        return APP_ERR_CONFIG_INVALID;
    }
    if (!lock()) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t e = ESP_OK;
    if (!ring_contains_locked(id)) {
        strlcpy(s_ring.ids[s_ring.head], id, sizeof(s_ring.ids[0]));
        s_ring.head = (uint8_t)((s_ring.head + 1) % EXECUTED_CMDS_RING_SIZE);
        if (s_ring.count < EXECUTED_CMDS_RING_SIZE) {
            s_ring.count++;
        }
        e = nvs_set_blob(s_handle, KEY_CMD_RING, &s_ring, sizeof(s_ring));
        if (e == ESP_OK) {
            e = nvs_commit(s_handle);
        }
    }
    unlock();
    return e;
}