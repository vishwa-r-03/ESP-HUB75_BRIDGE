#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "common/app_types.h"

/*
 * Manifest verification and parsing (ARCHITECTURE 5.4, 5.5).
 *
 * Order of work in verify_manifest():
 *   1. size limit
 *   2. ECDSA P-256 / SHA-256 signature over the RAW body bytes
 *      (nothing is parsed before the signature is proven good)
 *   3. JSON parse, schema, device id, replay, expiry
 *   4. field-by-field validation into app_manifest_t
 *   5. payload hash
 *
 * Error codes: APP_ERR_MANIFEST_TOO_LARGE, APP_ERR_SIG_INVALID,
 * APP_ERR_MANIFEST_PARSE, APP_ERR_SCHEMA_UNSUPPORTED, APP_ERR_DEVICE_MISMATCH,
 * APP_ERR_REPLAY, APP_ERR_TIME_INVALID, APP_ERR_MANIFEST_STALE,
 * APP_ERR_TOO_MANY_PROGRAMS, APP_ERR_ASSET_MISSING.
 * After a failure verify_last_detail() says which check failed and why.
 *
 * Trusted public keys are compiled in (verify_keys.h, or the generated
 * verify_keys_dev.h in dev builds). The key id arrives with the manifest.
 */

#define MANIFEST_SCHEMA_SUPPORTED   1

/* One trusted signing key. g_trusted_keys[] in the key headers is a list of
 * these, ended by { NULL, NULL }. */
typedef struct {
    const char *kid;        /* key id, e.g. "k1"                              */
    const char *pem;        /* PEM "PUBLIC KEY" (SubjectPublicKeyInfo), P-256 */
} verify_key_t;

typedef struct {
    const char                *device_id;   /* this device's id (required)          */
    const app_applied_state_t *applied;     /* last applied state, NULL if unknown  */
    app_epoch_t                now;         /* current UTC; 0 = clock not valid     */
} verify_ctx_t;

/** Verify and parse a manifest. On success `out` owns memory: release it with
 *  manifest_free(). On failure `out` is left empty (nothing to free).
 *  key_id and sig_b64 come from the X-Manifest-Key-Id and
 *  X-Manifest-Signature headers. */
esp_err_t verify_manifest(const uint8_t *body, size_t body_len,
                          const char *key_id, const char *sig_b64,
                          const verify_ctx_t *ctx, app_manifest_t *out);

/** Signature check only (also used for other signed blobs later). */
esp_err_t verify_manifest_signature(const uint8_t *body, size_t body_len,
                                    const char *key_id, const char *sig_b64);

/** Free everything a successful verify_manifest() allocated. Safe on an
 *  empty struct and safe to call twice. */
void      manifest_free(app_manifest_t *m);

/** Short human-readable reason for the most recent failure. */
void      verify_last_detail(char *buf, size_t len);

/* ---- Hash helpers ----------------------------------------------------- */

esp_err_t verify_sha256(const void *data, size_t len, uint8_t out[APP_SHA256_BIN_LEN]);

/** Lowercase hex of `n` bytes into out (needs 2*n + 1 bytes). */
void      verify_hex(const uint8_t *in, size_t n, char *out);

