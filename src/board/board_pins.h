#ifndef BOARD_PINS_H
#define BOARD_PINS_H

#include "sdkconfig.h"
#include "hal/spi_types.h"
#include "hal/i2c_types.h"
#include "hal/uart_types.h"

/*
 * Pin map for the Waveshare ESP32-S3-ETH board (ESP32-S3R8, 16 MB flash,
 * 8 MB octal PSRAM). Pins marked "on-board" are wired on the PCB and never
 * reach the header. Pins marked "header" are our own wiring choices.
 *
 * Sources: Waveshare ESP32-S3-ETH wiki, schematic and ESP-IDF demo,
 * cross-checked against community pinout references.
 */

#if !CONFIG_IDF_TARGET_ESP32S3
#error "board_pins.h is written for the ESP32-S3 (Waveshare ESP32-S3-ETH)"
#endif

#define BOARD_NAME          "Waveshare ESP32-S3-ETH"
#define BOARD_PIN_UNUSED    (-1)

/* ---- W5500 Ethernet (on-board): link to the Huidu controller ------- */
#define ETH_SPI_HOST        SPI2_HOST
#define ETH_PIN_SCLK        13
#define ETH_PIN_MOSI        11
#define ETH_PIN_MISO        12
#define ETH_PIN_CS          14
#define ETH_PIN_INT         10
#define ETH_PIN_RST         9
#define ETH_SPI_CLOCK_MHZ   20      /* conservative; tune on hardware */

/* ---- TF (SD) card, SPI mode (on-board) ----------------------------- */
/* Own SPI bus, separate from the W5500 (SPI3 vs SPI2). */
#define SD_SPI_HOST         SPI3_HOST
#define SD_PIN_SCLK         7
#define SD_PIN_MOSI         6
#define SD_PIN_MISO         5
#define SD_PIN_CS           4
#define SD_SPI_CLOCK_KHZ    20000

/* ---- DS3231 real-time clock (header) ------------------------------- */
#define RTC_I2C_PORT        I2C_NUM_0
#define RTC_PIN_SDA         16
#define RTC_PIN_SCL         17
#define RTC_I2C_FREQ_HZ     400000
#define RTC_I2C_ADDR        0x68

/* ---- 4G modem, UART + control lines (header, PROVISIONAL) ---------- */
/* Final choices depend on the modem we pick. PPP at high baud rates
 * normally wants RTS/CTS flow control, which needs two more pins; they are
 * left unassigned until then. */
#define MODEM_UART_PORT     UART_NUM_1
#define MODEM_PIN_TX        15      /* ESP TX -> modem RX */
#define MODEM_PIN_RX        18      /* ESP RX <- modem TX */
#define MODEM_PIN_PWRKEY    2
#define MODEM_PIN_STATUS    1
#define MODEM_PIN_RTS       BOARD_PIN_UNUSED
#define MODEM_PIN_CTS       BOARD_PIN_UNUSED
#define MODEM_PIN_RESET     BOARD_PIN_UNUSED
#define MODEM_UART_BAUD     115200

/* ---- Indicators and buttons (on-board) ------------------------------ */
#define STATUS_LED_PIN      21      /* WS2812 RGB LED */
#define BOOT_BUTTON_PIN     0       /* also usable as a factory-reset button */

/*
 * ---- Pins we must NOT use ------------------------------------------
 *  GPIO 33..37   octal PSRAM (not usable on this module)
 *  GPIO 19, 20   native USB (console, flashing, JTAG)
 *  GPIO 4..7     TF card
 *  GPIO 9..14    W5500
 *  GPIO 8        camera power gate (internal)
 *  GPIO 43, 44   UART0; free for use, but the console is on USB
 *
 * ---- Still free for later (keep clear of a camera, which we do not fit)
 *  GPIO 38, 3 (strapping: leave alone), 39..42 (JTAG pins, unused when
 *  debugging over USB), 45..48 (strapping; use with care)
 */

#endif /* BOARD_PINS_H */