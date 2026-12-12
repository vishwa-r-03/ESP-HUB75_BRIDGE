#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "common/app_types.h"

/*
 * Persistent configuration, credentials and small bits of state, stored in
 * NVS (flash). Everything here survives reboots and power loss.
 *
 * Conventions:
 *  - Call config_store_init() once at boot, before anything else here.
 *  - All functions are thread-safe (one internal mutex).
 *  - String getters copy into the caller's buffer and always NUL-terminate.
 *    Size the buffer with the *_MAX_LEN constants + 1.
 *  - Missing values return APP_ERR_CONFIG_MISSING. Bad input to a setter
 *    returns APP_ERR_CONFIG_INVALID. Too-small buffers return
 *    ESP_ERR_INVALID_SIZE.
 *  - Secrets (SDK secret, token, private key) are NEVER logged by this module.
 */

/* ---- Limits (prefixed CFG_ to stay clear of Kconfig's CONFIG_* names) ---- */
#define CFG_CLOUD_URL_MAX_LEN       128
#define CFG_TOKEN_MAX_LEN           256
#define CFG_SDK_KEY_MAX_LEN         64
#define CFG_SDK_SECRET_MAX_LEN      128
#define CFG_PEM_MAX_LEN             3072

/* ---- Runtime settings ---------------------------------------------------- */

typedef enum {
    APP_NET_MODE_SHARED_LAN = 0,    /* bench: board and controller on one LAN  */
    APP_NET_MODE_PRIVATE_LINK,      /* production: direct cable to controller  */
} app_net_mode_t;

#define APP_DEFAULT_NET_MODE        APP_NET_MODE_SHARED_LAN

typedef struct {
    uint32_t            poll_interval_s;        /* cloud manifest polling      */
    uint32_t            telemetry_interval_s;
    app_delivery_mode_t delivery_mode;          /* Mode A or Mode B            */
    app_net_mode_t      net_mode;
    char                timezone[APP_TZ_MAX_LEN + 1];  /* fallback IANA name   */
} app_settings_t;

/* ---- Lifecycle ----------------------------------------------------------- */

/** Initialise NVS and load cached state. Safe to call twice.
 *  If the NVS partition is full or from an incompatible version it is erased
 *  (this wipes provisioning) and a loud error is logged. */
esp_err_t config_store_init(void);

/** Erase everything this module stores (identity, credentials, settings,
 *  applied state, command history). The caller should reboot afterwards. */
esp_err_t config_store_factory_reset(void);

/** DEV BUILDS ONLY: fill in values that are still missing from
 *  config_store/dev_defaults.h (gitignored). Never overwrites stored values.
 *  Does nothing in production builds or when the file does not exist. */
esp_err_t config_store_seed_dev_defaults(void);

/* ---- Provisioning status -------------------------------------------------- */

bool config_store_has_cloud_credentials(void);       /* (cert+key) or token */
bool config_store_has_controller_credentials(void);  /* id+ip+sdkKey+secret */
bool config_store_is_provisioned(void);              /* device id + both above */

/* ---- Identity and cloud --------------------------------------------------- */

esp_err_t config_store_get_device_id(char *buf, size_t buf_len);
esp_err_t config_store_set_device_id(const char *id);      /* [A-Za-z0-9_-] */

esp_err_t config_store_get_cloud_url(char *buf, size_t buf_len);
esp_err_t config_store_set_cloud_url(const char *url);     /* https://, no trailing / */

esp_err_t config_store_get_cloud_token(char *buf, size_t buf_len);
esp_err_t config_store_set_cloud_token(const char *token);

/* PEM getters follow the NVS convention: pass buf=NULL to learn the size
 * (in *len, including the NUL); otherwise *len is the buffer size on input
 * and the stored size on output. */
esp_err_t config_store_get_cloud_cert(char *buf, size_t *len);
esp_err_t config_store_set_cloud_cert(const char *pem);
esp_err_t config_store_get_cloud_key(char *buf, size_t *len);
esp_err_t config_store_set_cloud_key(const char *pem);

/* ---- Huidu controller ------------------------------------------------------ */

esp_err_t config_store_get_ctrl_id(char *buf, size_t buf_len);
esp_err_t config_store_set_ctrl_id(const char *id);        /* e.g. C16L-D00-A000F */

esp_err_t config_store_get_ctrl_ip(char *buf, size_t buf_len);
esp_err_t config_store_set_ctrl_ip(const char *ip);        /* dotted IPv4 */

esp_err_t config_store_get_sdk_key(char *buf, size_t buf_len);
esp_err_t config_store_set_sdk_key(const char *key);

esp_err_t config_store_get_sdk_secret(char *buf, size_t buf_len);
esp_err_t config_store_set_sdk_secret(const char *secret);

/* ---- Settings -------------------------------------------------------------- */

/** Fill `out` with built-in defaults (from app_config.h). */
void config_store_settings_defaults(app_settings_t *out);

/** Load settings; any missing value falls back to its default and
 *  out-of-range values are clamped. */
esp_err_t config_store_load_settings(app_settings_t *out);

/** Validate and save all settings. Returns APP_ERR_CONFIG_INVALID if any
 *  value is out of range; nothing is written in that case. */
esp_err_t config_store_save_settings(const app_settings_t *in);

/* ---- Applied manifest state ------------------------------------------------ */

/** Load the last applied state. If nothing is stored (or it is corrupt),
 *  returns ESP_OK with out->valid == false. */
esp_err_t config_store_load_applied_state(app_applied_state_t *out);
esp_err_t config_store_save_applied_state(const app_applied_state_t *in);

/* ---- Executed command history ---------------------------------------------- */

/** true if this command id was already executed (remembers the last
 *  EXECUTED_CMDS_RING_SIZE ids). */
bool      config_store_cmd_seen(const char *id);
/** Record a command id as executed. Remembering an id twice is a no-op. */
esp_err_t config_store_cmd_remember(const char *id);

