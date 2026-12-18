#include "verify/verify.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "mbedtls/base64.h"
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"

#include "common/app_config.h"
#include "common/app_errors.h"
#include "time_svc/time_svc.h"

/* Trusted keys: the generated dev header in dev builds when present,
 * otherwise the committed production list. */
#if defined(APP_ENV_DEV) && defined(__has_include)
#  if __has_include("verify/verify_keys_dev.h")
#    include "verify/verify_keys_dev.h"
#    define KEYS_FROM_DEV 1
#  endif
#endif
#ifndef KEYS_FROM_DEV
#  include "verify/verify_keys.h"
#endif

static const char *TAG = "verify";

#define VERIFY_ASSETS_MAX       256
#define VERIFY_COMMANDS_MAX     16
#define VERIFY_SIG_MAX_BYTES    80      /* a DER P-256 signature is at most 72 */
#define VERIFY_KID_MAX_LEN      32

/* ------------------------------------------------------------------ */
/* Failure detail                                                       */
/* ------------------------------------------------------------------ */
static portMUX_TYPE s_detail_mux = portMUX_INITIALIZER_UNLOCKED;
static char         s_detail[APP_ERR_DETAIL_MAX_LEN + 1];

static void set_detail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void set_detail(const char *fmt, ...)
{
    char tmp[sizeof(s_detail)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);

    portENTER_CRITICAL(&s_detail_mux);
    memcpy(s_detail, tmp, sizeof(s_detail));
    portEXIT_CRITICAL(&s_detail_mux);
}

void verify_last_detail(char *buf, size_t len)
{
    if (buf == NULL || len == 0) {
        return;
    }
    portENTER_CRITICAL(&s_detail_mux);
    strlcpy(buf, s_detail, len);
    portEXIT_CRITICAL(&s_detail_mux);
}

#define FAIL(code, ...)                 \
    do {                                \
        set_detail(__VA_ARGS__);        \
        return (code);                  \
    } while (0)

/* ------------------------------------------------------------------ */
/* Small JSON and text helpers                                          */
/* ------------------------------------------------------------------ */

static const cJSON *obj_get(const cJSON *o, const char *key)
{
    return cJSON_GetObjectItemCaseSensitive(o, key);
}

static bool get_str(const cJSON *o, const char *key, const char **out)
{
    const cJSON *v = obj_get(o, key);
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        *out = v->valuestring;
        return true;
    }
    return false;
}

/* Whole, non-negative number up to `max`. */
static bool get_uint(const cJSON *o, const char *key, uint32_t max, uint32_t *out)
{
    const cJSON *v = obj_get(o, key);
    if (!cJSON_IsNumber(v)) {
        return false;
    }
    double d = v->valuedouble;
    if (d < 0 || d > (double)max || d != (double)(uint32_t)d) {
        return false;
    }
    *out = (uint32_t)d;
    return true;
}

static bool get_time(const cJSON *o, const char *key, app_epoch_t *out)
{
    const char *s;
    return get_str(o, key, &s) && time_svc_parse_iso8601(s, out) == ESP_OK;
}

/* Copy that refuses to truncate. */
static bool copy_str(char *dst, size_t dst_size, const char *src)
{
    if (strlen(src) >= dst_size) {
        return false;
    }
    strcpy(dst, src);
    return true;
}

static bool is_ident(const char *s, size_t max_len)
{
    size_t n = strlen(s);
    if (n == 0 || n > max_len) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool is_hex(const char *s, size_t n)
{
    if (strlen(s) != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool is_timezone(const char *s)
{
    size_t n = strlen(s);
    if (n == 0 || n > APP_TZ_MAX_LEN) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '+' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

static bool url_ok(const char *u)
{
    if (strncmp(u, "https://", 8) == 0 && u[8] != '\0') {
        return true;
    }
#ifdef APP_ENV_DEV
    /* The mock cloud on the bench has no TLS. Production refuses this. */
    if (strncmp(u, "http://", 7) == 0 && u[7] != '\0') {
        return true;
    }
#endif
    return false;
}

/* ------------------------------------------------------------------ */
/* Hash helpers                                                         */
/* ------------------------------------------------------------------ */

esp_err_t verify_sha256(const void *data, size_t len, uint8_t out[APP_SHA256_BIN_LEN])
{
    if (out == NULL || (data == NULL && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    return mbedtls_sha256((const unsigned char *)data, len, out, 0) == 0 ? ESP_OK : ESP_FAIL;
}

void verify_hex(const uint8_t *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i]     = hex[in[i] >> 4];
        out[2 * i + 1] = hex[in[i] & 0x0F];
    }
    out[2 * n] = '\0';
}

/* ------------------------------------------------------------------ */
/* Signature                                                            */
/* ------------------------------------------------------------------ */

esp_err_t verify_manifest_signature(const uint8_t *body, size_t body_len,
                                    const char *key_id, const char *sig_b64)
{
    if (body == NULL || key_id == NULL || sig_b64 == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (g_trusted_keys[0].kid == NULL) {
        FAIL(APP_ERR_SIG_INVALID, "no trusted signing keys in this firmware");
    }
    if (strlen(key_id) == 0 || strlen(key_id) > VERIFY_KID_MAX_LEN) {
        FAIL(APP_ERR_SIG_INVALID, "bad signing key id");
    }

    const verify_key_t *key = NULL;
    for (const verify_key_t *k = g_trusted_keys; k->kid != NULL; k++) {
        if (strcmp(k->kid, key_id) == 0) {
            key = k;
            break;
        }
    }
    if (key == NULL) {
        FAIL(APP_ERR_SIG_INVALID, "unknown signing key id");
    }

    uint8_t sig[VERIFY_SIG_MAX_BYTES + 8];
    size_t sig_len = 0;
    int rc = mbedtls_base64_decode(sig, sizeof(sig), &sig_len,
                                   (const unsigned char *)sig_b64, strlen(sig_b64));
    if (rc != 0 || sig_len == 0 || sig_len > VERIFY_SIG_MAX_BYTES) {
        FAIL(APP_ERR_SIG_INVALID, "bad signature encoding");
    }

    uint8_t hash[APP_SHA256_BIN_LEN];
    if (mbedtls_sha256(body, body_len, hash, 0) != 0) {
        return ESP_FAIL;
    }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    rc = mbedtls_pk_parse_public_key(&pk, (const unsigned char *)key->pem, strlen(key->pem) + 1);
    if (rc != 0) {
        ESP_LOGE(TAG, "trusted key '%s' could not be parsed (-0x%04x)", key_id, (unsigned)-rc);
        mbedtls_pk_free(&pk);
        FAIL(APP_ERR_SIG_INVALID, "trusted key could not be parsed");
    }
    if (mbedtls_pk_get_type(&pk) != MBEDTLS_PK_ECKEY || mbedtls_pk_get_bitlen(&pk) != 256) {
        mbedtls_pk_free(&pk);
        FAIL(APP_ERR_SIG_INVALID, "trusted key is not an EC P-256 key");
    }

    /* mbedtls_pk_verify expects a DER-encoded ECDSA signature. */
    rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sig_len);
    mbedtls_pk_free(&pk);
    if (rc != 0) {
        FAIL(APP_ERR_SIG_INVALID, "signature check failed");
    }
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Manifest parsing                                                     */
/* ------------------------------------------------------------------ */

void manifest_free(app_manifest_t *m)
{
    if (m == NULL) {
        return;
    }
    free(m->assets);
    free(m->programs);
    free(m->commands);
    if (m->root != NULL) {
        cJSON_Delete(m->root);
    }
    free(m->raw);
    memset(m, 0, sizeof(*m));
}

static esp_err_t parse_meta(const cJSON *root, const verify_ctx_t *ctx, app_manifest_t *m)
{
    uint32_t u;
    const char *s;

    if (!get_uint(root, "schema", UINT32_MAX, &u) || u == 0) {
        FAIL(APP_ERR_MANIFEST_PARSE, "schema missing or invalid");
    }
    if (u > MANIFEST_SCHEMA_SUPPORTED) {
        FAIL(APP_ERR_SCHEMA_UNSUPPORTED, "manifest schema %u is newer than supported (%d)",
             (unsigned)u, MANIFEST_SCHEMA_SUPPORTED);
    }
    m->meta.schema = u;

    if (!get_str(root, "device_id", &s) || !copy_str(m->meta.device_id, sizeof(m->meta.device_id), s)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "device_id missing or too long");
    }
    if (strcmp(m->meta.device_id, ctx->device_id) != 0) {
        FAIL(APP_ERR_DEVICE_MISMATCH, "manifest is for another device");
    }

    if (!get_uint(root, "revision", UINT32_MAX, &u)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "revision missing or invalid");
    }
    m->meta.revision = u;

    if (!get_time(root, "generated_at", &m->meta.generated_at) ||
        !get_time(root, "valid_until", &m->meta.valid_until)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "generated_at or valid_until missing or malformed");
    }
    if (m->meta.valid_until <= m->meta.generated_at) {
        FAIL(APP_ERR_MANIFEST_PARSE, "valid_until is not after generated_at");
    }

    /* Replay: an older revision than the one already applied is refused.
     * The same revision is fine (the cloud re-issues URLs without bumping it). */
    if (ctx->applied != NULL && ctx->applied->valid && m->meta.revision < ctx->applied->revision) {
        FAIL(APP_ERR_REPLAY, "revision %u is older than applied %u",
             (unsigned)m->meta.revision, (unsigned)ctx->applied->revision);
    }

    if (ctx->now == 0) {
        FAIL(APP_ERR_TIME_INVALID, "clock not valid, cannot check manifest expiry");
    }
    if (ctx->now > m->meta.valid_until) {
        FAIL(APP_ERR_MANIFEST_STALE, "manifest expired");
    }

    const cJSON *c = obj_get(root, "controller");
    if (!cJSON_IsObject(c)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "controller block missing");
    }
    if (!get_str(c, "controller_id", &s) || !is_ident(s, APP_CTRL_ID_MAX_LEN) ||
        !copy_str(m->meta.controller_id, sizeof(m->meta.controller_id), s)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "controller_id missing or invalid");
    }

    const cJSON *scr = obj_get(c, "screen");
    uint32_t w, h;
    if (!cJSON_IsObject(scr) || !get_uint(scr, "width", 65535, &w) ||
        !get_uint(scr, "height", 65535, &h) || w == 0 || h == 0) {
        FAIL(APP_ERR_MANIFEST_PARSE, "screen size missing or invalid");
    }
    m->meta.screen_width  = (uint16_t)w;
    m->meta.screen_height = (uint16_t)h;

    if (!get_str(c, "timezone", &s) || !is_timezone(s) ||
        !copy_str(m->meta.timezone, sizeof(m->meta.timezone), s)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "timezone missing or invalid");
    }

    if (!get_str(c, "delivery_mode", &s)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "delivery_mode missing");
    }
    if (strcmp(s, "controller_pull") == 0) {
        m->meta.delivery_mode = APP_DELIVERY_CONTROLLER_PULL;
    } else if (strcmp(s, "agent_upload") == 0) {
        m->meta.delivery_mode = APP_DELIVERY_AGENT_UPLOAD;
    } else {
        FAIL(APP_ERR_MANIFEST_PARSE, "unknown delivery_mode");
    }
    return ESP_OK;
}

static esp_err_t parse_assets(const cJSON *root, app_manifest_t *m)
{
    const cJSON *arr = obj_get(root, "assets");
    if (arr == NULL) {
        return ESP_OK;                      /* no media referenced */
    }
    if (!cJSON_IsArray(arr)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "assets must be an array");
    }
    int n = cJSON_GetArraySize(arr);
    if (n > VERIFY_ASSETS_MAX) {
        FAIL(APP_ERR_MANIFEST_PARSE, "too many assets (%d)", n);
    }
    if (n == 0) {
        return ESP_OK;
    }
    m->assets = calloc((size_t)n, sizeof(app_asset_t));
    if (m->assets == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int i = 0;
    const cJSON *el;
    cJSON_ArrayForEach(el, arr) {
        app_asset_t *a = &m->assets[i];
        const char *s;
        uint32_t u;

        if (!cJSON_IsObject(el)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset[%d] is not an object", i);
        }
        if (!get_str(el, "id", &s) || !is_ident(s, APP_ID_MAX_LEN) ||
            !copy_str(a->id, sizeof(a->id), s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset[%d]: bad id", i);
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(m->assets[j].id, a->id) == 0) {
                FAIL(APP_ERR_MANIFEST_PARSE, "asset[%d]: duplicate id", i);
            }
        }
        if (!get_str(el, "type", &s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: type missing", a->id);
        }
        if (strcmp(s, "video") == 0) {
            a->type = APP_ASSET_VIDEO;
        } else if (strcmp(s, "image") == 0) {
            a->type = APP_ASSET_IMAGE;
        } else {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: unknown type", a->id);
        }
        if (!get_str(el, "url", &s) || !url_ok(s) || !copy_str(a->url, sizeof(a->url), s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: url missing, too long or not https", a->id);
        }
        if (!get_time(el, "url_expires_at", &a->url_expires_at)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: url_expires_at missing or malformed", a->id);
        }
        if (!get_uint(el, "bytes", UINT32_MAX, &u) || u == 0) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: bytes missing or zero", a->id);
        }
        a->bytes = u;
        if (!get_str(el, "md5", &s) || !is_hex(s, APP_MD5_HEX_LEN)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: md5 must be 32 hex characters", a->id);
        }
        strcpy(a->md5, s);
        if (!get_str(el, "sha256", &s) || !is_hex(s, APP_SHA256_HEX_LEN)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "asset %s: sha256 must be 64 hex characters", a->id);
        }
        strcpy(a->sha256, s);
        i++;
    }
    m->asset_count = (size_t)n;
    return ESP_OK;
}

static bool asset_exists(const app_manifest_t *m, const char *id)
{
    for (size_t i = 0; i < m->asset_count; i++) {
        if (strcmp(m->assets[i].id, id) == 0) {
            return true;
        }
    }
    return false;
}

/* Every asset_ref inside a program must name an asset of this manifest. */
static esp_err_t check_asset_refs(const cJSON *prog, const app_manifest_t *m, const char *uuid)
{
    const cJSON *areas = obj_get(prog, "area");
    if (!cJSON_IsArray(areas)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "program %s: area must be an array", uuid);
    }
    const cJSON *area;
    cJSON_ArrayForEach(area, areas) {
        const cJSON *items = obj_get(area, "item");
        if (!cJSON_IsArray(items)) {
            continue;
        }
        const cJSON *item;
        cJSON_ArrayForEach(item, items) {
            const cJSON *ref = obj_get(item, "asset_ref");
            if (ref == NULL) {
                continue;
            }
            if (!cJSON_IsString(ref) || !asset_exists(m, ref->valuestring)) {
                FAIL(APP_ERR_ASSET_MISSING, "program %s: asset_ref not found in assets", uuid);
            }
        }
    }
    return ESP_OK;
}

static esp_err_t parse_programs(const cJSON *root, app_manifest_t *m)
{
    const cJSON *arr = obj_get(root, "programs");
    if (arr == NULL) {
        return ESP_OK;
    }
    if (!cJSON_IsArray(arr)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "programs must be an array");
    }
    int n = cJSON_GetArraySize(arr);
    if (n > PROGRAMS_MAX_COUNT) {
        FAIL(APP_ERR_TOO_MANY_PROGRAMS, "%d programs exceeds the limit of %d", n, PROGRAMS_MAX_COUNT);
    }
    if (n == 0) {
        return ESP_OK;
    }
    m->programs = calloc((size_t)n, sizeof(app_program_t));
    if (m->programs == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int i = 0;
    const cJSON *el;
    cJSON_ArrayForEach(el, arr) {
        app_program_t *p = &m->programs[i];
        const char *s;

        if (!cJSON_IsObject(el)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "program[%d] is not an object", i);
        }
        if (!get_str(el, "uuid", &s) || !is_ident(s, APP_ID_MAX_LEN) ||
            !copy_str(p->uuid, sizeof(p->uuid), s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "program[%d]: bad uuid", i);
        }
        for (int j = 0; j < i; j++) {
            if (strcmp(m->programs[j].uuid, p->uuid) == 0) {
                FAIL(APP_ERR_MANIFEST_PARSE, "program %s: duplicate uuid", p->uuid);
            }
        }
        if (!get_str(el, "name", &s) || s[0] == '\0' || !copy_str(p->name, sizeof(p->name), s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "program %s: name missing or too long", p->uuid);
        }
        esp_err_t e = check_asset_refs(el, m, p->uuid);
        if (e != ESP_OK) {
            return e;
        }
        p->json = (cJSON *)el;
        i++;
    }
    m->program_count = (size_t)n;
    return ESP_OK;
}

static esp_err_t parse_schedule(const cJSON *root, app_manifest_t *m)
{
    const cJSON *sch = obj_get(root, "device_schedule");
    if (sch == NULL || cJSON_IsNull(sch)) {
        return ESP_OK;                      /* leave the controller's schedules alone */
    }
    if (!cJSON_IsObject(sch)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "device_schedule must be an object");
    }
    const cJSON *kind;
    cJSON_ArrayForEach(kind, sch) {
        if (!cJSON_IsArray(kind)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "device_schedule.%s must be an array",
                 kind->string ? kind->string : "?");
        }
    }
    m->device_schedule = (cJSON *)sch;
    return ESP_OK;
}

static app_cmd_type_t cmd_type_from_str(const char *s)
{
    static const struct { const char *name; app_cmd_type_t type; } table[] = {
        { "reboot_controller", APP_CMD_TYPE_REBOOT_CONTROLLER },
        { "screen_on",         APP_CMD_TYPE_SCREEN_ON },
        { "screen_off",        APP_CMD_TYPE_SCREEN_OFF },
        { "set_brightness",    APP_CMD_TYPE_SET_BRIGHTNESS },
        { "play_program",      APP_CMD_TYPE_PLAY_PROGRAM },
        { "resync",            APP_CMD_TYPE_RESYNC },
        { "screenshot",        APP_CMD_TYPE_SCREENSHOT },
        { "reboot_agent",      APP_CMD_TYPE_REBOOT_AGENT },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
        if (strcmp(table[i].name, s) == 0) {
            return table[i].type;
        }
    }
    return APP_CMD_TYPE_UNKNOWN;
}

/*
 * Commands: the structure (id, type, times) must be well formed, but bad
 * ARGUMENTS only demote that one command to UNKNOWN, so a bad command can
 * never block a schedule update.
 */
static esp_err_t parse_commands(const cJSON *root, app_manifest_t *m)
{
    const cJSON *arr = obj_get(root, "commands");
    if (arr == NULL) {
        return ESP_OK;
    }
    if (!cJSON_IsArray(arr)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "commands must be an array");
    }
    int n = cJSON_GetArraySize(arr);
    if (n > VERIFY_COMMANDS_MAX) {
        FAIL(APP_ERR_MANIFEST_PARSE, "too many commands (%d)", n);
    }
    if (n == 0) {
        return ESP_OK;
    }
    m->commands = calloc((size_t)n, sizeof(app_command_t));
    if (m->commands == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int i = 0;
    const cJSON *el;
    cJSON_ArrayForEach(el, arr) {
        app_command_t *c = &m->commands[i];
        const char *s;
        uint32_t u;

        if (!cJSON_IsObject(el)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "command[%d] is not an object", i);
        }
        if (!get_str(el, "id", &s) || !is_ident(s, APP_ID_MAX_LEN) ||
            !copy_str(c->id, sizeof(c->id), s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "command[%d]: bad id", i);
        }
        if (!get_str(el, "type", &s)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "command %s: type missing", c->id);
        }
        c->type = cmd_type_from_str(s);
        if (!get_time(el, "issued_at", &c->issued_at) ||
            !get_time(el, "expires_at", &c->expires_at)) {
            FAIL(APP_ERR_MANIFEST_PARSE, "command %s: issued_at or expires_at malformed", c->id);
        }

        const cJSON *args = obj_get(el, "args");
        if (c->type == APP_CMD_TYPE_SET_BRIGHTNESS) {
            bool ok = cJSON_IsObject(args) && get_uint(args, "level", 100, &u);
            if (ok) {
                c->level = (uint8_t)u;
                if (obj_get(args, "duration_s") != NULL) {
                    ok = get_uint(args, "duration_s", 86400 * 7, &u);
                    c->duration_s = ok ? u : 0;
                }
            }
            if (!ok) {
                ESP_LOGW(TAG, "command %s: bad set_brightness args, ignoring it", c->id);
                c->type = APP_CMD_TYPE_UNKNOWN;
            }
        } else if (c->type == APP_CMD_TYPE_PLAY_PROGRAM) {
            if (cJSON_IsObject(args) && get_uint(args, "index", INT32_MAX, &u)) {
                c->program_index = (int32_t)u;
            } else {
                ESP_LOGW(TAG, "command %s: bad play_program args, ignoring it", c->id);
                c->type = APP_CMD_TYPE_UNKNOWN;
            }
        }
        i++;
    }
    m->command_count = (size_t)n;
    return ESP_OK;
}

static esp_err_t parse_firmware(const cJSON *root, app_manifest_t *m)
{
    const cJSON *fw = obj_get(root, "firmware");
    if (fw == NULL || cJSON_IsNull(fw)) {
        return ESP_OK;
    }
    const char *s;
    if (!cJSON_IsObject(fw) ||
        !get_str(fw, "target_version", &s) || !copy_str(m->firmware.target_version, sizeof(m->firmware.target_version), s) ||
        !get_str(fw, "min_version", &s)    || !copy_str(m->firmware.min_version, sizeof(m->firmware.min_version), s) ||
        !get_str(fw, "url", &s)            || !url_ok(s) || !copy_str(m->firmware.url, sizeof(m->firmware.url), s) ||
        !get_str(fw, "sha256", &s)         || !is_hex(s, APP_SHA256_HEX_LEN)) {
        FAIL(APP_ERR_MANIFEST_PARSE, "firmware block is malformed");
    }
    strcpy(m->firmware.sha256, s);
    m->has_firmware = true;
    return ESP_OK;
}

/* ---- payload hash ------------------------------------------------------ */

static int hash_text(mbedtls_sha256_context *c, const char *s)
{
    return mbedtls_sha256_update(c, (const unsigned char *)s, strlen(s));
}

static int hash_json(mbedtls_sha256_context *c, const cJSON *node)
{
    if (node == NULL) {
        return hash_text(c, "null");
    }
    char *text = cJSON_PrintUnformatted(node);
    if (text == NULL) {
        return -1;
    }
    int rc = hash_text(c, text);
    cJSON_free(text);
    return rc;
}

/*
 * What decides "does the controller need a write?": the programs, the device
 * schedules, the delivery mode, and each asset's identity and content
 * (id, md5, size). Signed URLs and expiry times are deliberately excluded:
 * they rotate without the content changing.
 */
static esp_err_t compute_payload_hash(app_manifest_t *m)
{
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    int rc = mbedtls_sha256_starts(&c, 0);

    if (rc == 0) rc = hash_text(&c, "programs:");
    if (rc == 0) rc = hash_json(&c, obj_get(m->root, "programs"));
    if (rc == 0) rc = hash_text(&c, "\nschedule:");
    if (rc == 0) rc = hash_json(&c, m->device_schedule);
    if (rc == 0) rc = hash_text(&c, m->meta.delivery_mode == APP_DELIVERY_AGENT_UPLOAD
                                    ? "\nmode:agent_upload" : "\nmode:controller_pull");
    for (size_t i = 0; rc == 0 && i < m->asset_count; i++) {
        char line[APP_ID_MAX_LEN + APP_MD5_HEX_LEN + 40];
        snprintf(line, sizeof(line), "\nasset:%s:%s:%u",
                 m->assets[i].id, m->assets[i].md5, (unsigned)m->assets[i].bytes);
        rc = hash_text(&c, line);
    }
    if (rc == 0) rc = mbedtls_sha256_finish(&c, m->payload_hash);
    mbedtls_sha256_free(&c);
    return rc == 0 ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                          */
/* ------------------------------------------------------------------ */

esp_err_t verify_manifest(const uint8_t *body, size_t body_len,
                          const char *key_id, const char *sig_b64,
                          const verify_ctx_t *ctx, app_manifest_t *out)
{
    if (body == NULL || ctx == NULL || ctx->device_id == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    if (body_len == 0 || body_len > MANIFEST_MAX_BYTES) {
        FAIL(APP_ERR_MANIFEST_TOO_LARGE, "manifest size %u is outside 1..%d",
             (unsigned)body_len, MANIFEST_MAX_BYTES);
    }

    /* 1. Authenticity first: nothing is parsed until the signature is good. */
    esp_err_t e = verify_manifest_signature(body, body_len, key_id, sig_b64);
    if (e != ESP_OK) {
        return e;
    }

    /* 2. Keep an exact copy (it is the signed data) and parse it. */
    out->raw = malloc(body_len + 1);
    if (out->raw == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(out->raw, body, body_len);
    out->raw[body_len] = '\0';
    out->raw_len = body_len;

    const char *parse_end = NULL;
    out->root = cJSON_ParseWithLengthOpts(out->raw, body_len + 1, &parse_end, 1);
    if (out->root == NULL || !cJSON_IsObject(out->root)) {
        set_detail("manifest is not a valid JSON object");
        e = APP_ERR_MANIFEST_PARSE;
        goto fail;
    }

    /* 3. Checks and field validation. */
    if ((e = parse_meta(out->root, ctx, out)) != ESP_OK)    goto fail;
    if ((e = parse_assets(out->root, out)) != ESP_OK)       goto fail;
    if ((e = parse_programs(out->root, out)) != ESP_OK)     goto fail;
    if ((e = parse_schedule(out->root, out)) != ESP_OK)     goto fail;
    if ((e = parse_commands(out->root, out)) != ESP_OK)     goto fail;
    if ((e = parse_firmware(out->root, out)) != ESP_OK)     goto fail;
    if ((e = compute_payload_hash(out)) != ESP_OK) {
        set_detail("payload hash failed");
        goto fail;
    }

    ESP_LOGI(TAG, "manifest rev %u verified: %u asset(s), %u program(s), %u command(s)",
             (unsigned)out->meta.revision, (unsigned)out->asset_count,
             (unsigned)out->program_count, (unsigned)out->command_count);
    return ESP_OK;

fail:
    ESP_LOGW(TAG, "manifest rejected: %s", app_err_to_name(e));
    manifest_free(out);
    return e;
}