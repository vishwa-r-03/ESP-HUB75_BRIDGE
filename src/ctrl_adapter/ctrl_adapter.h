#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "common/app_types.h"

struct cJSON;

/*
 * Huidu controller client (HTTP SDK on port 30080).
 *
 * Conventions:
 *  - Call ctrl_adapter_init() once, after config_store_init(). It loads the
 *    controller id, IP and SDK key/secret. Returns APP_ERR_NOT_PROVISIONED
 *    when any of them is missing (the module then stays "not ready").
 *  - Every call is signed fresh (HMAC-MD5 over body + sdkKey + date). The
 *    clock must be valid (time_svc) or the call fails with APP_ERR_TIME_INVALID.
 *  - Only ONE request runs at a time. A second caller waits briefly, then gets
 *    APP_ERR_CTRL_BUSY.
 *  - Unanswered requests are retried automatically (CTRL_RETRY_COUNT times with
 *    CTRL_RETRY_DELAYS_MS). Every operation here is idempotent, so a retry
 *    after a lost reply is safe. Auth errors and rejections are NOT retried.
 *  - The calls block for as long as that takes (up to ~25 s worst case).
 *    Call them from the apply/command tasks, never from event callbacks.
 *  - The SDK secret is never logged.
 *
 * Error mapping:
 *   APP_ERR_NET_CTRL_LINK_DOWN  Ethernet has no address
 *   APP_ERR_CTRL_UNREACHABLE    no answer / connection refused / timeout
 *   APP_ERR_CTRL_AUTH           HTTP 401 or 403 (bad key, secret or clock)
 *   APP_ERR_CTRL_HTTP           any other HTTP status
 *   APP_ERR_CTRL_REJECTED       controller answered but reported a failure
 *   APP_ERR_CTRL_BAD_RESPONSE   reply was not what the spec describes
 *   APP_ERR_CTRL_BUSY           another request is in progress
 *
 * After a failure, ctrl_adapter_last_detail() holds a short human-readable
 * reason (suitable for the "detail" field of an ack).
 */

#define CTRL_SIGN_HEX_LEN   33      /* 32 hex digits + NUL */

typedef struct {
    char uuid[APP_ID_MAX_LEN + 1];
    char name[APP_NAME_MAX_LEN + 1];
} ctrl_program_ref_t;

/* ---- Lifecycle ---------------------------------------------------------- */

esp_err_t ctrl_adapter_init(void);

/** Reload credentials from config_store (after provisioning changes them).
 *  Waits for any request in flight to finish. */
esp_err_t ctrl_adapter_reload(void);

bool      ctrl_adapter_is_ready(void);

/** Copy the reason for the most recent failure into buf. */
void      ctrl_adapter_last_detail(char *buf, size_t len);

/* ---- Signing (pure; public so it can be unit-tested) ---------------------- */

/** out_hex = lowercase hex of HMAC-MD5(key = sdk_secret,
 *  message = body || sdk_key || date). body may be NULL when body_len is 0. */
esp_err_t ctrl_adapter_sign(const char *body, size_t body_len,
                            const char *sdk_key, const char *date,
                            const char *sdk_secret, char out_hex[CTRL_SIGN_HEX_LEN]);

/* ---- Health ------------------------------------------------------------------ */

/** GET /api/device/list/: succeeds when the controller answers AND our
 *  configured controller id is in its online list. */
esp_err_t ctrl_adapter_ping(void);

/** Read properties, status and program count. On failure `out` has
 *  reachable == false. */
esp_err_t ctrl_adapter_get_status(app_ctrl_status_t *out);

/* ---- Programs ------------------------------------------------------------------ */

/** List the programs on the controller. Copies up to `max` entries into
 *  `out` and sets *total to how many the controller has. */
esp_err_t ctrl_adapter_programs_get_all(ctrl_program_ref_t *out, size_t max, size_t *total);

/** Replace the controller's program list with `programs` (a cJSON array of
 *  Huidu program objects; may be empty to clear everything).
 *  `programs` is only read, never modified or freed. */
esp_err_t ctrl_adapter_programs_replace(const struct cJSON *programs);

/* ---- Device control --------------------------------------------------------------- */

/** setScheduledTask. WARNING: replaces ALL scheduled tasks. `tasks` is an
 *  object with any of the arrays "luminance", "volume", "screen", "relay";
 *  anything you leave out is deleted on the controller. */
esp_err_t ctrl_adapter_set_scheduled_tasks(const struct cJSON *tasks);

esp_err_t ctrl_adapter_screen(bool on);
esp_err_t ctrl_adapter_set_brightness(uint8_t percent);     /* 0..100 */
esp_err_t ctrl_adapter_demand_program(int32_t index);       /* >= 0; positional (Q9) */
esp_err_t ctrl_adapter_reboot(uint32_t delay_s);            /* 0..3600 */

