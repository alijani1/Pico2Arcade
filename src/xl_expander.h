/* xl_expander.h — the Duo Ultimate XL PCB's PCA9555 I/O expander (PICO_DUO_XL).
 *
 * Taken from GameAdapterRGBPico src/xl_expander.cpp / include/xl_expander.hpp
 * (keep the two in step). Header-only: included once, by pico_input.cpp, so
 * the other boards get no extra object file (an extra object can reorder their
 * linker veneers).
 *
 * 0x20 on I2C0 (GPIO 20 / 21, shared with the TLV320 codec), INT# on GPIO 0.
 * Bits (P00-P07 = 0-7, P10-P17 = 8-15):
 *   0-6  buttons red, green, blue, yellow, black, white, menu (to GND, pressed = 0)
 *   7    Joy-Con click
 *   8/9  left / right side buttons
 *   10   ESP32-C3 EN    (left an input: its 10 kOhm pull-up runs the C3)
 *   11   ESP32-C3 BOOT  (left an input: normal start)
 *   12   USB-A 5 V enable (output, high = ports on)
 *   13   SD card detect
 *   14/15 pin-8 read-back, port 1 / port 2
 *
 * The buttons are virtual pins XL_EXP_PIN(bit) (pico_board.h) in g_pins.
 * All I2C here runs on core 0 only (the codec driver, pico_audio.cpp, uses the
 * same bus from core 0); core 1 (the emulator's buttons_get) reads the cache.
 */
#ifndef XL_EXPANDER_H
#define XL_EXPANDER_H

#include <Arduino.h>
#include "hardware/i2c.h"
#include "hardware/gpio.h"
#include "pico_board.h"

static i2c_inst_t *const XL_I2C = i2c0;
static const uint XL_I2C_SDA = 20;
static const uint XL_I2C_SCL = 21;
static const uint XL_EXP_INT = 0;        /* INT# (open drain, 10 kOhm to 3V3) */
static const uint8_t XL_EXP_ADDR = 0x20;

/* PCA9555 registers: INPUT0/1, OUTPUT0/1, POLARITY0/1, CONFIG0/1 (1 = input). */
static const uint8_t XL_REG_INPUT0  = 0x00;
static const uint8_t XL_REG_OUTPUT0 = 0x02;
static const uint8_t XL_REG_CONFIG0 = 0x06;

static const uint32_t XL_I2C_TIMEOUT_US = 2000;

static bool xl_present = false;
static volatile uint16_t xl_inputs = 0xFFFF;   /* released / pulled up until read */
static uint16_t xl_outputs = 0xFFFF;           /* the output latch (power-on: all 1) */
static uint32_t xl_lastRead = 0;
static uint32_t xl_lastTry = 0;                /* last (re)try to find the expander */

static bool xl_writeReg16(uint8_t reg, uint16_t v) {
    const uint8_t b[3] = { reg, (uint8_t)(v & 0xFF), (uint8_t)(v >> 8) };
    return i2c_write_timeout_us(XL_I2C, XL_EXP_ADDR, b, 3, false, XL_I2C_TIMEOUT_US) == 3;
}

static bool xl_readReg16(uint8_t reg, uint16_t &v) {
    uint8_t b[2];
    if (i2c_write_timeout_us(XL_I2C, XL_EXP_ADDR, &reg, 1, true, XL_I2C_TIMEOUT_US) != 1) return false;
    if (i2c_read_timeout_us(XL_I2C, XL_EXP_ADDR, b, 2, false, XL_I2C_TIMEOUT_US) != 2) return false;
    v = (uint16_t)b[0] | ((uint16_t)b[1] << 8);
    return true;
}

/* Free a bus a half-finished transfer left with SDA held low: up to 9 clocks
 * by hand, then a stop. Then (re)start I2C0 on its pins at 100 kHz, internal
 * pull-ups on too (the adapter's bring-up: harmless next to the board's 4.7 k). */
static void xl_busStart(void) {
    gpio_init(XL_I2C_SCL); gpio_init(XL_I2C_SDA);
    gpio_pull_up(XL_I2C_SCL); gpio_pull_up(XL_I2C_SDA);
    sleep_us(50);
    for (int i = 0; i < 9 && !gpio_get(XL_I2C_SDA); i++) {
        gpio_put(XL_I2C_SCL, 0); gpio_set_dir(XL_I2C_SCL, GPIO_OUT); sleep_us(5);
        gpio_set_dir(XL_I2C_SCL, GPIO_IN); sleep_us(5);
    }
    gpio_put(XL_I2C_SDA, 0); gpio_set_dir(XL_I2C_SDA, GPIO_OUT); sleep_us(5);   /* stop */
    gpio_set_dir(XL_I2C_SDA, GPIO_IN); sleep_us(5);
    i2c_init(XL_I2C, 100000);
    gpio_set_function(XL_I2C_SDA, GPIO_FUNC_I2C);
    gpio_set_function(XL_I2C_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(XL_I2C_SDA); gpio_pull_up(XL_I2C_SCL);
}

static void xl_expRefresh(void) {
    if (!xl_present) return;
    uint16_t v;
    if (xl_readReg16(XL_REG_INPUT0, v)) xl_inputs = v;   /* reading also clears INT# */
    xl_lastRead = millis();
}

/* Configure the expander (outputs: only the USB-A 5 V); true if it answered. */
static bool xl_expSetup(void) {
    xl_lastTry = millis();
    xl_present = xl_writeReg16(XL_REG_OUTPUT0, xl_outputs)
              && xl_writeReg16(XL_REG_CONFIG0, (uint16_t)~(1u << XL_EXP_BIT_USB_5V));
    if (xl_present) xl_expRefresh();
    return xl_present;
}

/* Start I2C0 (unless running) and set the expander up, with the USB-A ports'
 * 5 V ON: a power-up straight into the arcade never ran the adapter's setup,
 * and after a chain-boot from the adapter the expander (not reset by the
 * watchdog) already has it on - writing it on again changes nothing, where
 * the adapter's "off until the host starts" would power-cycle the ports (an
 * inrush on the rev-1 board). Call on core 0 before the first button read. */
static void xl_expBegin(void) {
    if (!(i2c_get_hw(XL_I2C)->enable & 1u)) xl_busStart();
    gpio_pull_up(XL_I2C_SDA); gpio_pull_up(XL_I2C_SCL);
    gpio_init(XL_EXP_INT);
    gpio_set_dir(XL_EXP_INT, GPIO_IN);
    gpio_pull_up(XL_EXP_INT);
    xl_outputs = 0xFFFF;                         /* bit 12 (USB-A 5 V) high = on; inputs don't care */
    xl_expSetup();
    Serial.printf("[xl] PCA9555 expander at 0x%02X: %s, inputs 0x%04X, USB-A 5 V on\n",
                  XL_EXP_ADDR, xl_present ? "found" : "NOT FOUND", xl_inputs);
    xl_dbg("[xl] %5lu ms  expander %s, inputs %04x, USB-A 5 V on\n", (unsigned long)millis(),
           xl_present ? "found" : "NOT FOUND", xl_inputs);
}

/* Core 0: refresh the cached inputs when INT# says something changed (and
 * every 50 ms regardless). Not found at start: retry each second, restarting
 * the bus first. */
static void xl_expPoll(void) {
    if (!xl_present) {
        if (millis() - xl_lastTry >= 1000) {
            xl_busStart();
            if (xl_expSetup()) { Serial.printf("[xl] PCA9555 found on a retry\n"); xl_dbg("[xl] expander found on a retry\n"); }
        }
        return;
    }
    if (!gpio_get(XL_EXP_INT) || millis() - xl_lastRead >= 50) xl_expRefresh();
}

/* Cached level of one bit: 1 = high (button released), 0 = low. Any core. */
static inline int xl_expRead(uint8_t bit) {
    return (xl_inputs >> (bit & 15)) & 1;
}

#endif
