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

/*
 * CYD Hardware Drivers:
 *  - Active-low PWM RGB LED (R=4, G=16, B=17)
 *  - PWM LCD Backlight (GPIO21)
 *  - ADC1 LDR Ambient Light Sensor (GPIO34)
 *  - Bit-banged XPT2046 Resistive Touch (CLK=25, MOSI=32, MISO=39, CS=33, IRQ=36)
 */

#include "cyd_hw.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "cyd.hw";

/* Pin definitions for ESP32-2432S028R */
#define PIN_BL          21
#define PIN_LED_R       4
#define PIN_LED_G       16
#define PIN_LED_B       17
#define LDR_ADC_CH      ADC_CHANNEL_6   /* GPIO34 on ESP32 */

#define PIN_TOUCH_CLK   25
#define PIN_TOUCH_MOSI  32
#define PIN_TOUCH_MISO  39
#define PIN_TOUCH_CS    33
#define PIN_TOUCH_IRQ   36

/* Default XPT2046 calibration for CYD 2.8" landscape (320x240) */
#define TOUCH_RAW_X_MIN 260
#define TOUCH_RAW_X_MAX 3820
#define TOUCH_RAW_Y_MIN 280
#define TOUCH_RAW_Y_MAX 3820
#define TOUCH_Z_THRESH  240

static SemaphoreHandle_t s_lock;
static adc_oneshot_unit_handle_t s_adc;

/* Backlight & LDR state */
static bool s_auto_bl = true;
static int s_bl_pct = 85;
static int s_ldr_smooth = 1800;
static cyd_ldr_reading_t s_ldr = {
    .raw_adc = 1800,
    .raw_mv = 1400,
    .light_pct = 55,
    .backlight_pct = 85,
    .auto_backlight = true,
};

/* RGB LED state */
static uint8_t s_auto_r = 0, s_auto_g = 40, s_auto_b = 90;
static cyd_led_pattern_t s_auto_pat = CYD_LED_BREATHE;
static uint8_t s_ovr_r = 0, s_ovr_g = 0, s_ovr_b = 0;
static cyd_led_pattern_t s_ovr_pat = CYD_LED_AUTO;

static void apply_backlight_hw(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    uint32_t duty = (uint32_t)(pct * 255 / 100);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

static void apply_rgb_hw(uint8_t r, uint8_t g, uint8_t b) {
    /* Active-low RGB LED on CYD: 255 = off, 0 = full brightness */
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 255 - r);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2, 255 - g);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2);
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3, 255 - b);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_3);
}

static void hsv_to_rgb(uint16_t hue, uint8_t *r, uint8_t *g, uint8_t *b) {
    uint8_t sector = (hue / 60) % 6;
    uint8_t rem = (uint8_t)((hue % 60) * 255 / 60);
    uint8_t val = 120; /* comfortable desk glow */
    uint8_t up = (uint8_t)((val * rem) / 255);
    uint8_t dn = (uint8_t)((val * (255 - rem)) / 255);
    switch (sector) {
    case 0: *r = val; *g = up;  *b = 0;   break;
    case 1: *r = dn;  *g = val; *b = 0;   break;
    case 2: *r = 0;   *g = val; *b = up;  break;
    case 3: *r = 0;   *g = dn;  *b = val; break;
    case 4: *r = up;  *g = 0;   *b = val; break;
    default:*r = val; *g = 0;   *b = dn;  break;
    }
}

static void hw_bg_task(void *arg) {
    (void)arg;
    uint32_t tick = 0;
    for (;;) {
        /* Update LDR every ~480 ms (12 ticks * 40ms) — 4x oversampled at 0 dB attenuation
         * (CYD uses a 1 MOhm pull-up + GL5516 LDR to GND on GPIO34, so indoor voltages sit in 20..950 mV) */
        if ((tick % 12) == 0 && s_adc) {
            int sum = 0, valid = 0;
            for (int k = 0; k < 4; k++) {
                int sample = 0;
                if (adc_oneshot_read(s_adc, LDR_ADC_CH, &sample) == ESP_OK) {
                    sum += sample;
                    valid++;
                }
            }
            if (valid > 0) {
                int raw = sum / valid;
                /* Fast responsive smoothing (~1s settle) */
                s_ldr_smooth = (s_ldr_smooth + raw) / 2;
                /* On CYD, bright light lowers GPIO34 voltage toward 0; dark raises it.
                 * With the LCD backlight on, edge light bleed caps covered/dark readings
                 * around raw ~1050 (at 0 dB attenuation), so scale 0..1050 -> 100%..0%. */
                float norm = (float)s_ldr_smooth / 1050.0f;
                if (norm < 0.0f) norm = 0.0f;
                if (norm > 1.0f) norm = 1.0f;
                int pct = (int)(100.0f * (1.0f - sqrtf(norm)) + 0.5f);
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                int mv = s_ldr_smooth * 950 / 4095;

                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_ldr.raw_adc = s_ldr_smooth;
                s_ldr.raw_mv = mv;
                s_ldr.light_pct = pct;
                s_ldr.updated_us = esp_timer_get_time();
                s_ldr.auto_backlight = s_auto_bl;
                if (s_auto_bl) {
                    int target = 20 + (pct * 80) / 100;
                    if (target > 100) target = 100;
                    /* Smooth backlight slew so it doesn't flicker */
                    if (s_bl_pct < target) s_bl_pct += (target - s_bl_pct + 2) / 3;
                    else if (s_bl_pct > target) s_bl_pct -= (s_bl_pct - target + 2) / 3;
                    s_ldr.backlight_pct = s_bl_pct;
                    apply_backlight_hw(s_bl_pct);
                } else {
                    s_ldr.backlight_pct = s_bl_pct;
                }
                xSemaphoreGive(s_lock);
            }
        }

        /* Update RGB LED pattern at 25 Hz */
        uint8_t r, g, b;
        cyd_led_pattern_t pat;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_ovr_pat == CYD_LED_AUTO) {
            r = s_auto_r; g = s_auto_g; b = s_auto_b; pat = s_auto_pat;
        } else {
            r = s_ovr_r; g = s_ovr_g; b = s_ovr_b; pat = s_ovr_pat;
        }
        xSemaphoreGive(s_lock);

        switch (pat) {
        case CYD_LED_OFF:
            apply_rgb_hw(0, 0, 0);
            break;
        case CYD_LED_SOLID:
            apply_rgb_hw(r, g, b);
            break;
        case CYD_LED_BLINK: {
            bool on = ((tick / 10) % 2) == 0;
            apply_rgb_hw(on ? r : 0, on ? g : 0, on ? b : 0);
            break;
        }
        case CYD_LED_BREATHE: {
            float phase = (float)(tick % 64) * (6.283185f / 64.0f);
            float scale = 0.15f + 0.85f * (0.5f - 0.5f * cosf(phase));
            apply_rgb_hw((uint8_t)(r * scale), (uint8_t)(g * scale), (uint8_t)(b * scale));
            break;
        }
        case CYD_LED_RAINBOW: {
            uint8_t rr, gg, bb;
            hsv_to_rgb((uint16_t)((tick * 4) % 360), &rr, &gg, &bb);
            apply_rgb_hw(rr, gg, bb);
            break;
        }
        default:
            apply_rgb_hw(r, g, b);
            break;
        }

        tick++;
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

/* ---- XPT2046 Bit-Bang SPI (zero SPI peripheral conflicts!) ---- */

static uint16_t xpt_xfer12(uint8_t cmd) {
    /* Clock out 8-bit command MSB first */
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(PIN_TOUCH_MOSI, (cmd >> i) & 1);
        gpio_set_level(PIN_TOUCH_CLK, 1);
        esp_rom_delay_us(2);
        gpio_set_level(PIN_TOUCH_CLK, 0);
        esp_rom_delay_us(2);
    }
    gpio_set_level(PIN_TOUCH_MOSI, 0);
    /* Clock in 16 bits; bits 14..3 hold the 12-bit ADC result */
    uint16_t val = 0;
    for (int i = 0; i < 16; i++) {
        gpio_set_level(PIN_TOUCH_CLK, 1);
        esp_rom_delay_us(2);
        val = (uint16_t)((val << 1) | (gpio_get_level(PIN_TOUCH_MISO) & 1));
        gpio_set_level(PIN_TOUCH_CLK, 0);
        esp_rom_delay_us(2);
    }
    return (val >> 3) & 0x0FFF;
}

static uint16_t median5(uint16_t a[5]) {
    for (int i = 1; i < 5; i++) {
        uint16_t v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
    return a[2];
}

static void touch_gpio_init(void) {
    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_CLK) | (1ULL << PIN_TOUCH_MOSI) | (1ULL << PIN_TOUCH_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&out_cfg);
    gpio_set_level(PIN_TOUCH_CS, 1);
    gpio_set_level(PIN_TOUCH_CLK, 0);
    gpio_set_level(PIN_TOUCH_MOSI, 0);

    gpio_config_t in_cfg = {
        .pin_bit_mask = (1ULL << PIN_TOUCH_MISO) | (1ULL << PIN_TOUCH_IRQ),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE, /* GPIO36/39 have no internal pull-ups */
    };
    gpio_config(&in_cfg);

    /* Arm PENIRQ */
    gpio_set_level(PIN_TOUCH_CS, 0);
    (void)xpt_xfer12(0x80);
    gpio_set_level(PIN_TOUCH_CS, 1);
}

/* Runtime-adjustable XPT2046 calibration (persisted in NVS) */
static int16_t s_cal_x_min = TOUCH_RAW_X_MIN;
static int16_t s_cal_x_max = TOUCH_RAW_X_MAX;
static int16_t s_cal_y_min = TOUCH_RAW_Y_MIN;
static int16_t s_cal_y_max = TOUCH_RAW_Y_MAX;
static bool s_cal_swap_xy = false;

void cyd_hw_set_touch_cal(int16_t x_min, int16_t x_max, int16_t y_min, int16_t y_max, bool swap_xy) {
    if (x_max == x_min) x_max = (int16_t)(x_min + 100);
    if (y_max == y_min) y_max = (int16_t)(y_min + 100);
    s_cal_x_min = x_min;
    s_cal_x_max = x_max;
    s_cal_y_min = y_min;
    s_cal_y_max = y_max;
    s_cal_swap_xy = swap_xy;
}

bool cyd_hw_touch_read(cyd_touch_point_t *pt, bool rotated_180) {
    memset(pt, 0, sizeof(*pt));
    if (gpio_get_level(PIN_TOUCH_IRQ) != 0) {
        return false;
    }

    gpio_set_level(PIN_TOUCH_CS, 0);
    uint16_t z1 = xpt_xfer12(0xB1);
    uint16_t z2 = xpt_xfer12(0xC1);
    int z = (int)z1 + 4095 - (int)z2;
    if (z < TOUCH_Z_THRESH) {
        (void)xpt_xfer12(0x80);
        gpio_set_level(PIN_TOUCH_CS, 1);
        return false;
    }

    /* Settled separate X & Y bursts (discard 1st sample after mux switch to eliminate cross-axis bleed) */
    uint16_t xs[5], ys[5];
    (void)xpt_xfer12(0xD1); /* mux settle X */
    for (int i = 0; i < 5; i++) {
        xs[i] = xpt_xfer12(0xD1);
    }
    (void)xpt_xfer12(0x91); /* mux settle Y */
    for (int i = 0; i < 5; i++) {
        ys[i] = xpt_xfer12(0x91);
    }
    (void)xpt_xfer12(0x80); /* power down ADC, re-enable IRQ */
    gpio_set_level(PIN_TOUCH_CS, 1);

    uint16_t rx = median5(xs);
    uint16_t ry = median5(ys);

    int raw_u = s_cal_swap_xy ? (int)ry : (int)rx;
    int raw_v = s_cal_swap_xy ? (int)rx : (int)ry;
    int x = (raw_u - (int)s_cal_x_min) * 320 / ((int)s_cal_x_max - (int)s_cal_x_min);
    int y = (raw_v - (int)s_cal_y_min) * 240 / ((int)s_cal_y_max - (int)s_cal_y_min);
    if (x < 0) x = 0;
    if (x > 319) x = 319;
    if (y < 0) y = 0;
    if (y > 239) y = 239;

    if (rotated_180) {
        x = 319 - x;
        y = 239 - y;
    }

    pt->pressed = true;
    pt->x = x;
    pt->y = y;
    pt->raw_x = rx;
    pt->raw_y = ry;
    pt->z = (uint16_t)z;
    return true;
}

void cyd_hw_init(void) {
    s_lock = xSemaphoreCreateMutex();

    /* Backlight LEDC Timer 0 */
    ledc_timer_config_t bl_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&bl_timer);

    ledc_channel_config_t bl_ch = {
        .gpio_num = PIN_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 220,
    };
    ledc_channel_config(&bl_ch);

    /* RGB LED LEDC Timer 1 */
    ledc_timer_config_t rgb_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&rgb_timer);

    const int rgb_pins[3] = { PIN_LED_R, PIN_LED_G, PIN_LED_B };
    const ledc_channel_t rgb_chs[3] = { LEDC_CHANNEL_1, LEDC_CHANNEL_2, LEDC_CHANNEL_3 };
    for (int i = 0; i < 3; i++) {
        ledc_channel_config_t ch = {
            .gpio_num = rgb_pins[i],
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = rgb_chs[i],
            .timer_sel = LEDC_TIMER_1,
            .duty = 255, /* active-low off */
        };
        ledc_channel_config(&ch);
    }

    /* ADC1 for LDR (GPIO34): 0 dB attenuation (0..950 mV full scale) for CYD's 1 MOhm divider */
    adc_oneshot_unit_init_cfg_t unit_cfg = { .unit_id = ADC_UNIT_1 };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc) == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .atten = ADC_ATTEN_DB_0,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc, LDR_ADC_CH, &chan_cfg);
        int init_raw = 1800;
        if (adc_oneshot_read(s_adc, LDR_ADC_CH, &init_raw) == ESP_OK) {
            s_ldr_smooth = init_raw;
        }
    } else {
        ESP_LOGW(TAG, "LDR ADC1 init failed");
    }

    touch_gpio_init();

    xTaskCreate(hw_bg_task, "cyd_hw", 2560, NULL, 3, NULL);
    ESP_LOGI(TAG, "CYD hardware ready: BL=GPIO%d RGB=%d/%d/%d LDR=GPIO34 Touch=XPT2046",
             PIN_BL, PIN_LED_R, PIN_LED_G, PIN_LED_B);
}

void cyd_hw_set_auto_backlight(bool enable) {
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_auto_bl = enable;
    s_ldr.auto_backlight = enable;
    xSemaphoreGive(s_lock);
}

bool cyd_hw_get_auto_backlight(void) {
    if (!s_lock) return s_auto_bl;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool v = s_auto_bl;
    xSemaphoreGive(s_lock);
    return v;
}

void cyd_hw_set_backlight_pct(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_auto_bl = false;
    s_bl_pct = pct;
    s_ldr.auto_backlight = false;
    s_ldr.backlight_pct = pct;
    apply_backlight_hw(pct);
    xSemaphoreGive(s_lock);
}

int cyd_hw_get_backlight_pct(void) {
    if (!s_lock) return s_bl_pct;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int v = s_bl_pct;
    xSemaphoreGive(s_lock);
    return v;
}

void cyd_hw_read_ldr(cyd_ldr_reading_t *out) {
    if (!out) return;
    if (!s_lock) { memset(out, 0, sizeof(*out)); return; }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_ldr;
    xSemaphoreGive(s_lock);
}

void cyd_hw_led_set_override(uint8_t r, uint8_t g, uint8_t b, cyd_led_pattern_t pattern) {
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ovr_r = r;
    s_ovr_g = g;
    s_ovr_b = b;
    s_ovr_pat = pattern;
    xSemaphoreGive(s_lock);
}

void cyd_hw_led_set_auto_color(uint8_t r, uint8_t g, uint8_t b, cyd_led_pattern_t pattern) {
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_auto_r = r;
    s_auto_g = g;
    s_auto_b = b;
    s_auto_pat = pattern;
    xSemaphoreGive(s_lock);
}

void cyd_hw_led_get_state(uint8_t *r, uint8_t *g, uint8_t *b, cyd_led_pattern_t *pattern) {
    if (!s_lock) {
        if (r) *r = 0;
        if (g) *g = 0;
        if (b) *b = 0;
        if (pattern) *pattern = CYD_LED_AUTO;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ovr_pat == CYD_LED_AUTO) {
        if (r) *r = s_auto_r;
        if (g) *g = s_auto_g;
        if (b) *b = s_auto_b;
        if (pattern) *pattern = CYD_LED_AUTO;
    } else {
        if (r) *r = s_ovr_r;
        if (g) *g = s_ovr_g;
        if (b) *b = s_ovr_b;
        if (pattern) *pattern = s_ovr_pat;
    }
    xSemaphoreGive(s_lock);
}
