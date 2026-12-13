#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "common/app_types.h"
#include "config_store/config_store.h"      /* app_net_mode_t */

/*
 * Network manager (Ethernet only for now; the 4G modem comes later).
 *
 * Two modes (stored setting, see config_store):
 *
 *  APP_NET_MODE_SHARED_LAN   Bench setup. DHCP. Ethernet is BOTH the
 *                            internet uplink and the link to the controller.
 *
 *  APP_NET_MODE_PRIVATE_LINK Production setup. Static address from
 *                            app_config.h (CTRL_LOCAL_IP_STR), no gateway.
 *                            Ethernet is ONLY the cable to the controller.
 *                            There is no uplink until the modem exists, so
 *                            "uplink up" never becomes true in this mode.
 *
 * Usage:  net_mgr_init(mode)  ->  net_mgr_set_callback(...)  ->  net_mgr_start()
 *
 * Callbacks run on the system event task. Keep them short and never block.
 *
 * There is no stop function on purpose: if the Ethernet chip ever wedges, the
 * recovery path is a reboot (the watchdog design handles that).
 */

typedef enum {
    NET_MGR_EVT_ETH_UP = 0,         /* Ethernet link up AND address assigned */
    NET_MGR_EVT_ETH_DOWN,
    NET_MGR_EVT_UPLINK_UP,          /* internet path available               */
    NET_MGR_EVT_UPLINK_DOWN,
} net_mgr_event_t;

typedef void (*net_mgr_cb_t)(net_mgr_event_t evt, void *ctx);

typedef struct {
    app_net_mode_t  mode;
    bool            started;        /* driver is running                       */
    bool            eth_link_up;    /* cable connected                         */
    bool            eth_has_ip;     /* usable address on the Ethernet port     */
    bool            uplink_up;      /* internet path available                 */
    app_uplink_t    uplink;         /* APP_UPLINK_NONE or APP_UPLINK_ETH       */
    char            ip[APP_IP_STR_MAX_LEN + 1];
    char            netmask[APP_IP_STR_MAX_LEN + 1];
    char            gateway[APP_IP_STR_MAX_LEN + 1];
    uint8_t         mac[6];
    uint32_t        link_flaps;     /* number of link-down events since boot   */
} net_mgr_status_t;

/** Prepare the network stack (netif, event loop). Does not touch hardware. */
esp_err_t net_mgr_init(app_net_mode_t mode);

/** Register one callback for all events. Call before net_mgr_start(). */
void      net_mgr_set_callback(net_mgr_cb_t cb, void *ctx);

/** Bring up the W5500 and start networking. Returns APP_ERR_NET_ETH_INIT if
 *  the chip does not answer (wrong board, wiring fault). */
esp_err_t net_mgr_start(void);

bool      net_mgr_is_uplink_up(void);

/** True when the controller can be reached on this link (Ethernet has an
 *  address). In private-link mode this is the link state of the cable. */
bool      net_mgr_ctrl_link_up(void);

/** Block until the uplink is up. ESP_OK or ESP_ERR_TIMEOUT. */
esp_err_t net_mgr_wait_uplink(uint32_t timeout_ms);

void      net_mgr_get_status(net_mgr_status_t *out);
const char *net_mgr_mode_name(app_net_mode_t mode);

