#include "net_mgr/net_mgr.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_eth.h"
#include "esp_eth_netif_glue.h"
#if __has_include("esp_eth_mac_spi.h")
#include "esp_eth_mac_spi.h"
#endif
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"

#include "board/board_pins.h"
#include "common/app_config.h"
#include "common/app_errors.h"

static const char *TAG = "net_mgr";

#define NET_HOSTNAME        "ledbridge"
#define EVT_UPLINK_UP       (1 << 0)

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */
static bool               s_inited;
static bool               s_started;
static app_net_mode_t     s_mode;                /* set once in init, then read-only */
static SemaphoreHandle_t  s_lock;
static EventGroupHandle_t s_events;
static net_mgr_status_t   s_st;                  /* protected by s_lock */
static net_mgr_cb_t       s_cb;
static void              *s_cb_ctx;

static esp_netif_t       *s_netif;
static esp_eth_handle_t   s_eth;
static esp_eth_netif_glue_handle_t s_glue;

/* ------------------------------------------------------------------ */
/* State changes                                                       */
/* ------------------------------------------------------------------ */

static void fire(net_mgr_event_t evt)
{
    if (s_cb != NULL) {
        s_cb(evt, s_cb_ctx);
    }
}

/*
 * Single place where network state changes.
 *   link, has_ip : -1 = leave unchanged, 0 = false, 1 = true
 *   ip           : address info to store (only used when the port has an IP)
 * Events are fired AFTER the lock is released, in a sensible order.
 */
static void state_change(int link, int has_ip, const esp_netif_ip_info_t *ip)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    bool eth_before = s_st.eth_has_ip;
    bool up_before  = s_st.uplink_up;

    if (link >= 0) {
        if (s_st.eth_link_up && !link) {
            s_st.link_flaps++;
        }
        s_st.eth_link_up = (link != 0);
    }
    if (has_ip >= 0) {
        s_st.eth_has_ip = (has_ip != 0);
    }
    if (!s_st.eth_link_up) {
        s_st.eth_has_ip = false;            /* no cable, no address */
    }

    if (s_st.eth_has_ip && ip != NULL) {
        esp_ip4addr_ntoa(&ip->ip,      s_st.ip,      sizeof(s_st.ip));
        esp_ip4addr_ntoa(&ip->netmask, s_st.netmask, sizeof(s_st.netmask));
        esp_ip4addr_ntoa(&ip->gw,      s_st.gateway, sizeof(s_st.gateway));
    } else if (!s_st.eth_has_ip) {
        s_st.ip[0] = s_st.netmask[0] = s_st.gateway[0] = '\0';
    }

    /* Ethernet is the uplink only in shared-LAN mode. */
    s_st.uplink_up = (s_mode == APP_NET_MODE_SHARED_LAN) && s_st.eth_has_ip;
    s_st.uplink    = s_st.uplink_up ? APP_UPLINK_ETH : APP_UPLINK_NONE;

    bool eth_after = s_st.eth_has_ip;
    bool up_after  = s_st.uplink_up;

    xSemaphoreGive(s_lock);

    if (up_after) {
        xEventGroupSetBits(s_events, EVT_UPLINK_UP);
    } else {
        xEventGroupClearBits(s_events, EVT_UPLINK_UP);
    }

    if (eth_after && !eth_before)   fire(NET_MGR_EVT_ETH_UP);
    if (up_after && !up_before)     fire(NET_MGR_EVT_UPLINK_UP);
    if (!up_after && up_before)     fire(NET_MGR_EVT_UPLINK_DOWN);
    if (!eth_after && eth_before)   fire(NET_MGR_EVT_ETH_DOWN);
}

/* ------------------------------------------------------------------ */
/* Event handlers (system event task)                                   */
/* ------------------------------------------------------------------ */

static void on_eth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;

    switch (id) {
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet started");
        break;

    case ETHERNET_EVENT_STOP:
        ESP_LOGW(TAG, "Ethernet stopped");
        state_change(0, 0, NULL);
        break;

    case ETHERNET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Ethernet link up");
        if (s_mode == APP_NET_MODE_PRIVATE_LINK) {
            /* Static address: there is no DHCP, so there may be no "got IP"
             * event either. The cable being up is what we need. */
            esp_netif_ip_info_t info;
            if (esp_netif_get_ip_info(s_netif, &info) == ESP_OK) {
                state_change(1, 1, &info);
                break;
            }
        }
        state_change(1, -1, NULL);
        break;

    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet link down");
        state_change(0, 0, NULL);
        break;

    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base;

    if (id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got IP " IPSTR "  mask " IPSTR "  gw " IPSTR,
                 IP2STR(&ev->ip_info.ip), IP2STR(&ev->ip_info.netmask),
                 IP2STR(&ev->ip_info.gw));
        state_change(-1, 1, &ev->ip_info);
    } else if (id == IP_EVENT_ETH_LOST_IP) {
        ESP_LOGW(TAG, "lost IP");
        state_change(-1, 0, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* Setup                                                                */
/* ------------------------------------------------------------------ */

static esp_err_t configure_static_ip(esp_netif_t *netif)
{
    esp_netif_ip_info_t info;
    memset(&info, 0, sizeof(info));

    if (esp_netif_str_to_ip4(CTRL_LOCAL_IP_STR, &info.ip) != ESP_OK ||
        esp_netif_str_to_ip4(CTRL_NETMASK_STR, &info.netmask) != ESP_OK) {
        ESP_LOGE(TAG, "bad static address in app_config.h");
        return ESP_ERR_INVALID_ARG;
    }
    /* info.gw stays 0.0.0.0: this link must never become a default route. */

    esp_err_t e = esp_netif_dhcpc_stop(netif);
    if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return e;
    }
    return esp_netif_set_ip_info(netif, &info);
}

esp_err_t net_mgr_init(app_net_mode_t mode)
{
    if (s_inited) {
        return ESP_OK;
    }
    if (mode != APP_NET_MODE_SHARED_LAN && mode != APP_NET_MODE_PRIVATE_LINK) {
        return APP_ERR_CONFIG_INVALID;
    }

    s_lock   = xSemaphoreCreateMutex();
    s_events = xEventGroupCreate();
    if (s_lock == NULL || s_events == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   /* already created is fine */
        return err;
    }

    s_mode = mode;
    memset(&s_st, 0, sizeof(s_st));
    s_st.mode = mode;
    s_inited = true;

    ESP_LOGI(TAG, "mode: %s", net_mgr_mode_name(mode));
    return ESP_OK;
}

void net_mgr_set_callback(net_mgr_cb_t cb, void *ctx)
{
    s_cb_ctx = ctx;
    s_cb = cb;
}

esp_err_t net_mgr_start(void)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_started) {
        return ESP_OK;
    }

    /* 1. Interrupt service (the W5500 interrupt pin needs it). */
    esp_err_t err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {   /* already installed is fine */
        ESP_LOGE(TAG, "gpio isr service: %s", esp_err_to_name(err));
        return err;
    }

    /* 2. SPI bus and the W5500 driver objects. */
    spi_bus_config_t buscfg = {
        .miso_io_num   = ETH_PIN_MISO,
        .mosi_io_num   = ETH_PIN_MOSI,
        .sclk_io_num   = ETH_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    err = spi_bus_initialize(ETH_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t devcfg = {
        .mode           = 0,
        .clock_speed_hz = ETH_SPI_CLOCK_MHZ * 1000 * 1000,
        .queue_size     = 20,
        .spics_io_num   = ETH_PIN_CS,
    };
    eth_w5500_config_t w5500_cfg = ETH_W5500_DEFAULT_CONFIG(ETH_SPI_HOST, &devcfg);
    w5500_cfg.int_gpio_num = ETH_PIN_INT;

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr       = 1;
    phy_cfg.reset_gpio_num = ETH_PIN_RST;

    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_cfg, &mac_cfg);
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);
    if (mac == NULL || phy == NULL) {
        ESP_LOGE(TAG, "could not create W5500 driver objects");
        if (mac) mac->del(mac);
        if (phy) phy->del(phy);
        spi_bus_free(ETH_SPI_HOST);
        return APP_ERR_NET_ETH_INIT;
    }

    /* 3. Install the driver. This talks to the chip, so it fails here if the
     *    W5500 is missing or the wiring/board is wrong. */
    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    err = esp_eth_driver_install(&eth_cfg, &s_eth);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Ethernet chip did not respond (%s). Is this the "
                      "Waveshare ESP32-S3-ETH board?", esp_err_to_name(err));
        mac->del(mac);
        phy->del(phy);
        spi_bus_free(ETH_SPI_HOST);
        s_eth = NULL;
        return APP_ERR_NET_ETH_INIT;
    }

    /* 4. The W5500 has no reliable burned-in MAC: derive one from the chip's. */
    uint8_t mac_addr[6];
    esp_read_mac(mac_addr, ESP_MAC_ETH);
    err = esp_eth_ioctl(s_eth, ETH_CMD_S_MAC_ADDR, mac_addr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "setting MAC failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "MAC %02x:%02x:%02x:%02x:%02x:%02x",
             mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);

    /* 5. Network interface, addressing and glue. */
    esp_netif_config_t ncfg = ESP_NETIF_DEFAULT_ETH();
    s_netif = esp_netif_new(&ncfg);
    if (s_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_netif_set_hostname(s_netif, NET_HOSTNAME);

    if (s_mode == APP_NET_MODE_PRIVATE_LINK) {
        err = configure_static_ip(s_netif);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "static IP setup failed: %s", esp_err_to_name(err));
            return err;
        }
        ESP_LOGI(TAG, "static address %s/%s, no gateway", CTRL_LOCAL_IP_STR, CTRL_NETMASK_STR);
    } else {
        ESP_LOGI(TAG, "waiting for DHCP");
    }

    s_glue = esp_eth_new_netif_glue(s_eth);
    if (s_glue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    err = esp_netif_attach(s_netif, s_glue);
    if (err != ESP_OK) {
        return err;
    }

    /* 6. Event handlers, then start. */
    err = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_eth_event, NULL);
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_ip_event, NULL);
    }
    if (err == ESP_OK) {
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP, on_ip_event, NULL);
    }
    if (err != ESP_OK) {
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_st.mac, mac_addr, sizeof(s_st.mac));
    s_st.started = true;
    xSemaphoreGive(s_lock);

    err = esp_eth_start(s_eth);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_eth_start: %s", esp_err_to_name(err));
        return err;
    }

    s_started = true;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Queries                                                              */
/* ------------------------------------------------------------------ */

bool net_mgr_is_uplink_up(void)
{
    if (!s_inited) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool r = s_st.uplink_up;
    xSemaphoreGive(s_lock);
    return r;
}

bool net_mgr_ctrl_link_up(void)
{
    if (!s_inited) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool r = s_st.eth_has_ip;
    xSemaphoreGive(s_lock);
    return r;
}

esp_err_t net_mgr_wait_uplink(uint32_t timeout_ms)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    EventBits_t bits = xEventGroupWaitBits(s_events, EVT_UPLINK_UP, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    return (bits & EVT_UPLINK_UP) ? ESP_OK : ESP_ERR_TIMEOUT;
}

void net_mgr_get_status(net_mgr_status_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_inited) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);
}

const char *net_mgr_mode_name(app_net_mode_t mode)
{
    switch (mode) {
    case APP_NET_MODE_SHARED_LAN:   return "shared_lan";
    case APP_NET_MODE_PRIVATE_LINK: return "private_link";
    default:                        return "unknown";
    }
}