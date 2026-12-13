#pragma once

#include <stdbool.h>
#include "esp_err.h"

/*
 * Minimal DS3231 driver. Stores UTC in 24-hour mode, years 2000..2099.
 * Pins and bus settings come from board_pins.h (RTC_*).
 */

typedef struct {
    int year;       /* 2000..2099 */
    int month;      /* 1..12      */
    int day;        /* 1..31      */
    int weekday;    /* 1..7 (any consistent mapping; we use Mon=1..Sun=7) */
    int hour;       /* 0..23      */
    int minute;     /* 0..59      */
    int second;     /* 0..59      */
} rtc_datetime_t;

/** Create the I2C bus and probe the chip. ESP_ERR_NOT_FOUND-style errors
 *  mean no chip answered; the bus is released in that case. */
esp_err_t rtc_ds3231_init(void);

/** Read the time and the oscillator-stop flag (true = the RTC lost power or
 *  stopped at some point, so its time cannot be trusted). */
esp_err_t rtc_ds3231_read(rtc_datetime_t *dt, bool *osc_stopped);

/** Write the time and clear the oscillator-stop flag. */
esp_err_t rtc_ds3231_write(const rtc_datetime_t *dt);

