#include "time_svc/rtc_ds3231.h"

#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_check.h"
#include "esp_log.h"

#include "board/board_pins.h"

static const char *TAG = "rtc_ds3231";

#define I2C_TIMEOUT_MS      100
#define REG_TIME            0x00        /* seconds, 7 registers in a row */
#define REG_STATUS          0x0F
#define STATUS_OSF          0x80

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;

static uint8_t to_bcd(int v)
{
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static int from_bcd(uint8_t b)
{
    return ((b >> 4) * 10) + (b & 0x0F);
}

esp_err_t rtc_ds3231_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port          = RTC_I2C_PORT,
        .sda_io_num        = RTC_PIN_SDA,
        .scl_io_num        = RTC_PIN_SCL,
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,   /* modules usually have their own */
    };
    ESP_RETURN_ON_ERROR(i2c_new_master_bus(&bus_cfg, &s_bus), TAG, "I2C bus init failed");

    esp_err_t e = i2c_master_probe(s_bus, RTC_I2C_ADDR, I2C_TIMEOUT_MS);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "no device at 0x%02X: %s", RTC_I2C_ADDR, esp_err_to_name(e));
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return e;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = RTC_I2C_ADDR,
        .scl_speed_hz    = RTC_I2C_FREQ_HZ,
    };
    e = i2c_master_bus_add_device(s_bus, &dev_cfg, &s_dev);
    if (e != ESP_OK) {
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return e;
    }
    ESP_LOGI(TAG, "DS3231 found at 0x%02X", RTC_I2C_ADDR);
    return ESP_OK;
}

static esp_err_t read_reg(uint8_t reg, uint8_t *buf, size_t len)
{
    return i2c_master_transmit_receive(s_dev, &reg, 1, buf, len, I2C_TIMEOUT_MS);
}

esp_err_t rtc_ds3231_read(rtc_datetime_t *dt, bool *osc_stopped)
{
    if (dt == NULL || osc_stopped == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t b[7];
    uint8_t status;
    ESP_RETURN_ON_ERROR(read_reg(REG_TIME, b, sizeof(b)), TAG, "time read failed");
    ESP_RETURN_ON_ERROR(read_reg(REG_STATUS, &status, 1), TAG, "status read failed");

    int hour;
    if (b[2] & 0x40) {                          /* chip is in 12-hour mode */
        hour = from_bcd(b[2] & 0x1F);
        bool pm = (b[2] & 0x20) != 0;
        if (pm && hour < 12)  hour += 12;
        if (!pm && hour == 12) hour = 0;
    } else {
        hour = from_bcd(b[2] & 0x3F);
    }

    dt->second  = from_bcd(b[0] & 0x7F);
    dt->minute  = from_bcd(b[1] & 0x7F);
    dt->hour    = hour;
    dt->weekday = from_bcd(b[3] & 0x07);
    dt->day     = from_bcd(b[4] & 0x3F);
    dt->month   = from_bcd(b[5] & 0x1F);
    dt->year    = 2000 + from_bcd(b[6]) + ((b[5] & 0x80) ? 100 : 0);

    /* A floating or dead bus reads as 0xFF: reject garbage. */
    if (dt->second > 59 || dt->minute > 59 || dt->hour > 23 ||
        dt->day < 1 || dt->day > 31 || dt->month < 1 || dt->month > 12) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    *osc_stopped = (status & STATUS_OSF) != 0;
    return ESP_OK;
}

esp_err_t rtc_ds3231_write(const rtc_datetime_t *dt)
{
    if (dt == NULL || dt->year < 2000 || dt->year > 2099 ||
        dt->month < 1 || dt->month > 12 || dt->day < 1 || dt->day > 31 ||
        dt->weekday < 1 || dt->weekday > 7 ||
        dt->hour < 0 || dt->hour > 23 || dt->minute < 0 || dt->minute > 59 ||
        dt->second < 0 || dt->second > 59) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t buf[8] = {
        REG_TIME,
        to_bcd(dt->second),
        to_bcd(dt->minute),
        to_bcd(dt->hour),               /* bit 6 = 0: 24-hour mode */
        to_bcd(dt->weekday),
        to_bcd(dt->day),
        to_bcd(dt->month),              /* century bit stays 0 (2000..2099) */
        to_bcd(dt->year - 2000),
    };
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_dev, buf, sizeof(buf), I2C_TIMEOUT_MS),
                        TAG, "time write failed");

    /* The time is valid now: clear the oscillator-stop flag. */
    uint8_t status;
    ESP_RETURN_ON_ERROR(read_reg(REG_STATUS, &status, 1), TAG, "status read failed");
    uint8_t w[2] = { REG_STATUS, (uint8_t)(status & ~STATUS_OSF) };
    return i2c_master_transmit(s_dev, w, sizeof(w), I2C_TIMEOUT_MS);
}