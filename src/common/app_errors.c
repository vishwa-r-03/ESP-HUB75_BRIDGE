#include "common/app_errors.h"

const char *app_err_to_name(esp_err_t err)
{
    switch ((int)err) {
#define X(name, value, text) case name: return #name;
        APP_ERR_TABLE(X)
#undef X
    default:
        return esp_err_to_name(err);
    }
}

const char *app_err_describe(esp_err_t err)
{
    switch ((int)err) {
#define X(name, value, text) case name: return text;
        APP_ERR_TABLE(X)
#undef X
    default:
        return esp_err_to_name(err);
    }
}

bool app_err_is_retryable(esp_err_t err)
{
    switch ((int)err) {
    /* Transient conditions: waiting and trying again can work. */
    case ESP_ERR_TIMEOUT:
    case APP_ERR_TIME_INVALID:          /* clock gets set once NTP succeeds */
    case APP_ERR_NET_NO_UPLINK:
    case APP_ERR_NET_CTRL_LINK_DOWN:
    case APP_ERR_CLOUD_UNREACHABLE:
    case APP_ERR_CLOUD_SERVER:
    case APP_ERR_CTRL_UNREACHABLE:
    case APP_ERR_CTRL_BUSY:
    case APP_ERR_APPLY_TOO_SOON:
    case APP_ERR_DOWNLOAD_FAILED:
    case APP_ERR_UPLOAD_FAILED:
        return true;

    /* Everything else (bad signature, rejected credentials, malformed
     * data, unknown command, ...) will fail the same way again. */
    default:
        return false;
    }
}

bool app_err_is_benign(esp_err_t err)
{
    return err == ESP_OK ||
           err == APP_ERR_NOT_MODIFIED ||
           err == APP_ERR_NO_CHANGE;
}