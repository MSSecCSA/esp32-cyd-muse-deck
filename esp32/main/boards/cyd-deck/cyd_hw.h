/*
 * Copyright (c) 2026 Ben Moore (MSSecCSA)
 * Built on Meta's Muse Gadget SDK (https://github.com/facebookincubator/muse-gadget-sdk).
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CYD_LED_AUTO = 0,     /* Follows Muse link / deck activity state */
    CYD_LED_SOLID,
    CYD_LED_BREATHE,
    CYD_LED_BLINK,
    CYD_LED_RAINBOW,
    CYD_LED_OFF,
} cyd_led_pattern_t;

typedef struct {
    int raw_adc;          /* 0..4095 */
    int raw_mv;           /* approximate mV */
    int light_pct;        /* 0 (dark) .. 100 (bright) */
    int backlight_pct;    /* 5..100 */
    bool auto_backlight;
    int64_t updated_us;
} cyd_ldr_reading_t;

typedef struct {
    bool pressed;
    int x;                /* 0..319 (landscape) */
    int y;                /* 0..239 (landscape) */
    uint16_t raw_x;
    uint16_t raw_y;
    uint16_t z;
} cyd_touch_point_t;

void cyd_hw_init(void);

/* Backlight PWM (GPIO21) */
void cyd_hw_set_auto_backlight(bool enable);
bool cyd_hw_get_auto_backlight(void);
void cyd_hw_set_backlight_pct(int pct);   /* disables auto-backlight */
int  cyd_hw_get_backlight_pct(void);

/* LDR Ambient Light Sensor (GPIO34) */
void cyd_hw_read_ldr(cyd_ldr_reading_t *out);

/* Rear RGB LED (GPIO4/16/17, active-low PWM) */
void cyd_hw_led_set_override(uint8_t r, uint8_t g, uint8_t b, cyd_led_pattern_t pattern);
void cyd_hw_led_set_auto_color(uint8_t r, uint8_t g, uint8_t b, cyd_led_pattern_t pattern);
void cyd_hw_led_get_state(uint8_t *r, uint8_t *g, uint8_t *b, cyd_led_pattern_t *pattern);

/* XPT2046 Resistive Touch (CLK=25, MOSI=32, MISO=39, CS=33, IRQ=36) */
bool cyd_hw_touch_read(cyd_touch_point_t *pt, bool rotated_180);
void cyd_hw_set_touch_cal(int16_t x_min, int16_t x_max, int16_t y_min, int16_t y_max, bool swap_xy);

#ifdef __cplusplus
}
#endif
