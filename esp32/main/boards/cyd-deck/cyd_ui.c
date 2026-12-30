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
 * CYD Desk Command Deck — Direct-DMA 320x240 Landscape Touch UI (v2)
 *
 * Features:
 *  - 4 swipe/tap tabs: DECK (6 macro tiles + PTT + reply card), CARD (Focus Timer /
 *    Notifications / Muse JPEGs / SD Gallery), DRAW (300x140 sketchpad -> BMP -> Muse VM),
 *    SYS (live telemetry, brightness, RGB halo, speaker/mic test, Touch Calibration, display cfg)
 *  - Full-screen Reply Reader modal (tap reply card on DECK to read long Muse responses)
 *  - Interactive 2-point Touch Calibration wizard persisted to NVS
 *  - Ambient Desk Clock HUD with SNTP time sync (auto-activates on idle, instant tap wake)
 *  - All display/audio/touch/timezone preferences persisted in NVS ("cyd_deck")
 */

#include "cyd_ui.h"
#include "cyd_audio.h"
#include "cyd_avatar.h"
#include "cyd_chat.h"
#include "cyd_deck.h"
#include "cyd_hw.h"
#include "cyd_jpeg.h"
#include "cyd_mqtt.h"
#include "cyd_prefs.h"
#include "cyd_sd.h"
#include "led_status.h"
#include "noise_control.h"
#include "pixel_font.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_ili9341.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "cyd.ui";

#define LCD_HOST      SPI2_HOST
#define LCD_PIN_SCLK  14
#define LCD_PIN_MOSI  13
#define LCD_PIN_MISO  12
#define LCD_PIN_CS    15
#define LCD_PIN_DC    2
#define LCD_PIN_RST   -1
#define LCD_PCLK_HZ   (40 * 1000 * 1000)

#define SCR_W         320
#define SCR_H         240
#define STRIPE_H      8
#define TOP_BAR_H     24
#define NAV_BAR_Y     206
#define NAV_BAR_H     34

/* 1-bit sketchpad canvas (300x140 = 5250 bytes) */
#define SKETCH_X      10
#define SKETCH_Y      28
#define SKETCH_W      300
#define SKETCH_H      140
#define SKETCH_ROW_B  ((SKETCH_W + 7) / 8)

/* Theme palette (native RGB565) */
#define COL_BG        0x0842  /* deep studio navy */
#define COL_SURFACE   0x10C5  /* elevated card */
#define COL_SURFACE2  0x1947  /* header/button */
#define COL_BORDER    0x29E9  /* crisp slate border */
#define COL_TEXT      0xF7BE  /* crisp white */
#define COL_MUTED     0x94B2  /* muted slate */
#define COL_CYAN      0x3DFD  /* #38bdf8 */
#define COL_GREEN     0x262B  /* #22c55e */
#define COL_AMBER     0xFCD2  /* #f59e0b */
#define COL_RED       0xEA28  /* #ef4444 */
#define COL_PURPLE    0x9B3F  /* #a855f7 */
#define COL_ORANGE    0xFB62  /* #f97316 */

static inline uint16_t to_be565(uint16_t c) {
    return (uint16_t)((c >> 8) | (c << 8));
}

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

uint16_t cyd_color_from_str(const char *name, uint16_t fallback) {
    if (!name || !name[0]) return fallback;
    if (name[0] == '#' && strlen(name) == 7) {
        unsigned r = 0, g = 0, b = 0;
        if (sscanf(name + 1, "%02x%02x%02x", &r, &g, &b) == 3) {
            return rgb565((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    }
    if (strcasecmp(name, "cyan") == 0 || strcasecmp(name, "blue") == 0) return COL_CYAN;
    if (strcasecmp(name, "green") == 0) return COL_GREEN;
    if (strcasecmp(name, "red") == 0) return COL_RED;
    if (strcasecmp(name, "amber") == 0 || strcasecmp(name, "yellow") == 0) return COL_AMBER;
    if (strcasecmp(name, "purple") == 0) return COL_PURPLE;
    if (strcasecmp(name, "orange") == 0) return COL_ORANGE;
    if (strcasecmp(name, "white") == 0) return COL_TEXT;
    return fallback;
}

/* Panel & synchronization */
static esp_lcd_panel_io_handle_t s_io;
static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_draw_done;
static SemaphoreHandle_t s_lcd_lock;
static SemaphoreHandle_t s_state_lock;
static uint16_t *s_stripe; /* SCR_W * STRIPE_H DMA buffer (10 KB) */

/* App / UI state */
static led_state_t s_link_state = LED_STATE_BOOT;
static char s_agent_name[48] = "Muse";
static cyd_tab_t s_tab = CYD_TAB_DECK;
static bool s_image_mode = false;
static bool s_clock_mode = false;
static bool s_avatar_mode = false;
static bool s_avatar_drawn = false;
static bool s_avatar_auto_fetched = false;
static int64_t s_timer_celebrate_until_us = 0;
static int s_last_clock_min = -1;
static led_state_t s_last_hud_link = LED_STATE_BOOT;
static cyd_chat_state_t s_last_hud_chat = CYD_CHAT_IDLE;
static bool s_reader_mode = false;
static int s_reader_scroll = 0;
static bool s_rot180 = false;
static bool s_invert = false;
static bool s_bgr = false;
static bool s_sntp_started = false;
static volatile bool s_dirty = true;
static int64_t s_last_activity_us = 0;

/* 3-point Touch Calibration Wizard (auto-detects X/Y swap & axis inversion!) */
static int s_cal_step = 0; /* 0=off, 1=top-left, 2=top-right, 3=bottom-right */
static uint16_t s_cal_rx1, s_cal_ry1;
static uint16_t s_cal_rx2, s_cal_ry2;

/* Deck buttons */
static cyd_deck_button_t s_buttons[CYD_DECK_MAX_BUTTONS];

/* Notification card */
static struct {
    bool active;
    char title[48];
    char body[384];
    uint16_t accent;
    int64_t expire_us;
} s_notif;

/* Focus Timer */
static cyd_timer_state_t s_timer = {
    .active = false,
    .paused = false,
    .label = "FOCUS",
    .total_sec = 25 * 60,
    .remaining_sec = 25 * 60,
    .color565 = COL_RED,
};

/* 1-bit Sketchpad buffer + static chat snapshot (keeps ui_task stack tiny!) */
static uint8_t *s_sketch;
static cyd_chat_snapshot_t s_ui_chat;
static char s_sketch_msg[48] = "Draw with stylus or finger";
static int s_last_sx = -1, s_last_sy = -1;

/* Mic live test state on SYS tab */
static bool s_mic_testing = false;
static int s_mic_test_vu = 0;
static int64_t s_mic_test_end_us = 0;

static void touch_activity(void) {
    s_last_activity_us = esp_timer_get_time();
}

static void apply_madctl_hw(void) {
    if (!s_io) return;
    /* Landscape: MV=1 (0x20). rot180 flips MX(0x40)|MY(0x80). BGR bit is 0x08. */
    uint8_t madctl = 0x20 | (s_rot180 ? (0x40 | 0x80) : 0x00) | (s_bgr ? 0x08 : 0x00);
    esp_lcd_panel_io_tx_param(s_io, 0x36, &madctl, 1);
}

static void save_current_prefs(void) {
    cyd_prefs_t p = *cyd_prefs_get();
    p.rot180 = s_rot180;
    p.invert = s_invert;
    p.bgr = s_bgr;
    p.bl_auto = cyd_hw_get_auto_backlight();
    p.bl_pct = (uint8_t)cyd_hw_get_backlight_pct();
    p.volume = (uint8_t)cyd_audio_get_volume();
    cyd_prefs_save(&p);
}

static void maybe_start_sntp(void) {
    if (s_sntp_started) return;
    s_sntp_started = true;
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.nist.gov");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP clock sync started");
}

/* ---- Low-level DMA Drawing Primitives (caller holds s_lcd_lock) ---- */

static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata, void *ctx) {
    (void)io; (void)edata; (void)ctx;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_draw_done, &woken);
    return woken == pdTRUE;
}

static void lcd_blit(int x0, int y0, int x1, int y1, const uint16_t *buf) {
    if (!s_panel || x0 >= x1 || y0 >= y1) return;
    if (esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, buf) == ESP_OK) {
        xSemaphoreTake(s_draw_done, portMAX_DELAY);
    }
}

static void fill_rect(int x, int y, int w, int h, uint16_t native565) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SCR_W) w = SCR_W - x;
    if (y + h > SCR_H) h = SCR_H - y;
    if (w <= 0 || h <= 0) return;

    uint16_t be = to_be565(native565);
    int max_rows = (SCR_W * STRIPE_H) / w;
    if (max_rows < 1) max_rows = 1;
    int fill_n = w * (h < max_rows ? h : max_rows);
    for (int i = 0; i < fill_n; i++) s_stripe[i] = be;

    int drawn = 0;
    while (drawn < h) {
        int rows = h - drawn;
        if (rows > max_rows) rows = max_rows;
        lcd_blit(x, y + drawn, x + w, y + drawn + rows, s_stripe);
        drawn += rows;
    }
}

static void draw_box(int x, int y, int w, int h, uint16_t fill, uint16_t border) {
    fill_rect(x + 1, y + 1, w - 2, h - 2, fill);
    fill_rect(x, y, w, 1, border);
    fill_rect(x, y + h - 1, w, 1, border);
    fill_rect(x, y, 1, h, border);
    fill_rect(x + w - 1, y, 1, h, border);
}

static void draw_text(int x, int y, const char *str, int scale, uint16_t fg, uint16_t bg) {
    if (!str || !str[0] || scale < 1) return;
    if (scale > 5) scale = 5;
    int ch_w = (PIXEL_FONT_WIDTH + 1) * scale;
    int ch_h = PIXEL_FONT_HEIGHT * scale;
    if (y < 0 || y + ch_h > SCR_H) return;

    int max_chars = (SCR_W - x) / ch_w;
    if (max_chars <= 0) return;
    int len = (int)strlen(str);
    if (len > max_chars) len = max_chars;
    int total_w = len * ch_w;

    uint16_t fg_be = to_be565(fg);
    uint16_t bg_be = to_be565(bg);

    int max_rows = (SCR_W * STRIPE_H) / total_w;
    if (max_rows < 1) max_rows = 1;

    for (int ry = 0; ry < ch_h; ry += max_rows) {
        int rows = ch_h - ry;
        if (rows > max_rows) rows = max_rows;
        for (int r = 0; r < rows; r++) {
            int font_row = (ry + r) / scale;
            uint16_t *dst = s_stripe + r * total_w;
            for (int ci = 0; ci < len; ci++) {
                unsigned char ch = (unsigned char)str[ci];
                if (ch < PIXEL_FONT_FIRST || ch > PIXEL_FONT_LAST) ch = '?';
                const uint8_t *glyph = pixel_font[ch - PIXEL_FONT_FIRST];
                for (int col = 0; col < PIXEL_FONT_WIDTH; col++) {
                    bool bit = (glyph[col] >> font_row) & 1;
                    uint16_t px = bit ? fg_be : bg_be;
                    for (int s = 0; s < scale; s++) *dst++ = px;
                }
                for (int s = 0; s < scale; s++) *dst++ = bg_be;
            }
        }
        lcd_blit(x, y + ry, x + total_w, y + ry + rows, s_stripe);
    }
}

static void draw_text_centered(int bx, int by, int bw, int bh, const char *str,
                               int scale, uint16_t fg, uint16_t bg) {
    int ch_w = (PIXEL_FONT_WIDTH + 1) * scale;
    int ch_h = PIXEL_FONT_HEIGHT * scale;
    int len = (int)strlen(str);
    int max_c = (bw - 4) / ch_w;
    if (len > max_c) len = max_c;
    char tmp[64];
    if (len >= (int)sizeof(tmp)) len = (int)sizeof(tmp) - 1;
    memcpy(tmp, str, (size_t)len);
    tmp[len] = '\0';
    int tx = bx + (bw - len * ch_w) / 2;
    int ty = by + (bh - ch_h) / 2;
    draw_text(tx, ty, tmp, scale, fg, bg);
}

static int draw_wrapped_text(int x, int y, int w, int h, const char *text,
                             int scale, uint16_t fg, uint16_t bg, int skip_lines) {
    if (!text || !text[0]) return 0;
    int ch_w = (PIXEL_FONT_WIDTH + 1) * scale;
    int line_h = (PIXEL_FONT_HEIGHT + 3) * scale;
    int cols = w / ch_w;
    if (cols < 4) return 0;
    int max_lines = h / line_h;

    const char *p = text;
    int line_idx = 0;
    int drawn = 0;
    char line[64];

    while (*p) {
        while (*p == ' ') p++;
        if (!*p) break;

        int take = 0;
        int last_space = -1;
        while (p[take] && p[take] != '\n' && take < cols && take < (int)sizeof(line) - 1) {
            if (p[take] == ' ') last_space = take;
            take++;
        }
        if (p[take] && p[take] != '\n' && last_space > 0) {
            take = last_space;
        }
        memcpy(line, p, (size_t)take);
        line[take] = '\0';
        p += take;
        if (*p == '\n') p++;

        if (line_idx >= skip_lines && drawn < max_lines) {
            draw_text(x, y + drawn * line_h, line, scale, fg, bg);
            drawn++;
        }
        line_idx++;
    }
    return line_idx; /* total wrapped lines */
}

/* ---- Status Helpers ---- */

static void link_state_visual(led_state_t st, const char **label, uint16_t *col,
                              uint8_t *r, uint8_t *g, uint8_t *b, cyd_led_pattern_t *pat) {
    *pat = CYD_LED_SOLID;
    switch (st) {
    case LED_STATE_WS_CONNECTED:
        *label = "ONLINE"; *col = COL_GREEN;  *r = 0;   *g = 55; *b = 15; break;
    case LED_STATE_BLE_ADVERTISING:
        *label = "PAIR IN APP"; *col = COL_ORANGE; *r = 90; *g = 35; *b = 0; *pat = CYD_LED_BREATHE; break;
    case LED_STATE_PAIRING_CONFIRM_REQUIRED:
        *label = "PRESS BOOT!"; *col = COL_CYAN;   *r = 0;  *g = 60; *b = 120; *pat = CYD_LED_BLINK; break;
    case LED_STATE_BLE_CONNECTED:
        *label = "PAIRING...";  *col = COL_AMBER;  *r = 80; *g = 40; *b = 0; *pat = CYD_LED_BREATHE; break;
    case LED_STATE_WIFI_CONNECTING:
    case LED_STATE_WIFI_CONNECTED:
    case LED_STATE_AUTH_OK:
    case LED_STATE_VM_OK:
        *label = "CONNECTING";  *col = COL_CYAN;   *r = 0;  *g = 40; *b = 90; *pat = CYD_LED_BREATHE; break;
    case LED_STATE_WS_DISCONNECTED:
    case LED_STATE_VM_SWITCHING:
        *label = "RECONNECT";   *col = COL_AMBER;  *r = 80; *g = 50; *b = 0; *pat = CYD_LED_BLINK; break;
    case LED_STATE_UNPAIRED:
    case LED_STATE_DEVICE_RELINK_NEEDED:
        *label = "UNPAIRED";    *col = COL_PURPLE; *r = 65; *g = 0;  *b = 95; *pat = CYD_LED_BREATHE; break;
    case LED_STATE_ERROR:
    case LED_STATE_DEVICE_REJECTED:
        *label = "ERROR";       *col = COL_RED;    *r = 100;*g = 0;  *b = 0; *pat = CYD_LED_BLINK; break;
    default:
        *label = "BOOTING";     *col = COL_MUTED;  *r = 30; *g = 30; *b = 60; *pat = CYD_LED_BREATHE; break;
    }
}

/* ---- Sketchpad Helpers ---- */

static bool ensure_sketch_buf(void) {
    if (!s_sketch) {
        s_sketch = calloc(1, SKETCH_ROW_B * SKETCH_H);
    }
    return s_sketch != NULL;
}

static void release_sketch_buf(void) {
    if (s_sketch) {
        free(s_sketch);
        s_sketch = NULL;
    }
}

static void sketch_set_px(int sx, int sy) {
    if (!ensure_sketch_buf()) return;
    for (int dy = 0; dy <= 1; dy++) {
        for (int dx = 0; dx <= 1; dx++) {
            int px = sx + dx, py = sy + dy;
            if (px >= 0 && px < SKETCH_W && py >= 0 && py < SKETCH_H) {
                s_sketch[py * SKETCH_ROW_B + (px >> 3)] |= (uint8_t)(0x80 >> (px & 7));
            }
        }
    }
}

static void sketch_draw_line_hw(int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
    for (;;) {
        sketch_set_px(x0, y0);
        fill_rect(SKETCH_X + x0, SKETCH_Y + y0, 2, 2, COL_CYAN);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    xSemaphoreGive(s_lcd_lock);
}

static bool sketch_save_bmp(const char *sd_rel_path) {
    if (!s_sketch) return false;
    int row_stride = ((SKETCH_W + 31) / 32) * 4;
    uint32_t img_size = (uint32_t)(row_stride * SKETCH_H);
    uint32_t file_size = 62 + img_size;
    uint8_t *bmp = calloc(1, file_size);
    if (!bmp) return false;

    bmp[0] = 'B'; bmp[1] = 'M';
    bmp[2] = file_size & 0xFF; bmp[3] = (file_size >> 8) & 0xFF;
    bmp[4] = (file_size >> 16) & 0xFF; bmp[5] = (file_size >> 24) & 0xFF;
    bmp[10] = 62;
    bmp[14] = 40;
    bmp[18] = SKETCH_W & 0xFF; bmp[19] = (SKETCH_W >> 8) & 0xFF;
    bmp[22] = SKETCH_H & 0xFF; bmp[23] = (SKETCH_H >> 8) & 0xFF;
    bmp[26] = 1;
    bmp[28] = 1;
    bmp[34] = img_size & 0xFF; bmp[35] = (img_size >> 8) & 0xFF;
    bmp[54] = 0xFF; bmp[55] = 0xFF; bmp[56] = 0xFF; bmp[57] = 0x00;
    bmp[58] = 0x20; bmp[59] = 0x10; bmp[60] = 0x08; bmp[61] = 0x00;

    for (int y = 0; y < SKETCH_H; y++) {
        uint8_t *dst = bmp + 62 + (SKETCH_H - 1 - y) * row_stride;
        memcpy(dst, s_sketch + y * SKETCH_ROW_B, SKETCH_ROW_B);
    }

    bool ok = cyd_sd_write_bytes(sd_rel_path, bmp, file_size, false);
    free(bmp);
    return ok;
}

/* ---- Special Fullscreen Modes (caller holds s_lcd_lock) ---- */

static void render_calibration_screen(void) {
    fill_rect(0, 0, SCR_W, SCR_H, COL_BG);
    draw_text_centered(0, 68, SCR_W, 24, "TOUCH CALIBRATION", 2, COL_CYAN, COL_BG);
    const char *msg = (s_cal_step == 1) ? "1/3: Tap TOP-LEFT crosshair"
                    : (s_cal_step == 2) ? "2/3: Tap TOP-RIGHT crosshair"
                                        : "3/3: Tap BOTTOM-RIGHT crosshair";
    draw_text_centered(0, 104, SCR_W, 20, msg, 1, COL_TEXT, COL_BG);
    draw_text_centered(0, 128, SCR_W, 16, "Auto-detects axis swap & saves to NVS", 1, COL_MUTED, COL_BG);

    int cx = (s_cal_step == 1) ? 24 : 296;
    int cy = (s_cal_step == 3) ? 216 : 24;
    fill_rect(cx - 14, cy - 1, 29, 3, COL_RED);
    fill_rect(cx - 1, cy - 14, 3, 29, COL_RED);
    fill_rect(cx - 3, cy - 3, 7, 7, COL_CYAN);
}

static void render_clock_hud(void) {
    fill_rect(0, 0, SCR_W, SCR_H, COL_BG);

    const char *st_lbl;
    uint16_t st_col;
    uint8_t lr, lg, lb;
    cyd_led_pattern_t lpat;
    link_state_visual(s_link_state, &st_lbl, &st_col, &lr, &lg, &lb, &lpat);

    /* Subtle top status */
    fill_rect(14, 14, 10, 10, st_col);
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "%.18s  |  %s", s_agent_name, st_lbl);
    draw_text(30, 15, hdr, 1, COL_MUTED, COL_BG);

    time_t now_t = time(NULL);
    struct tm tm_info;
    localtime_r(&now_t, &tm_info);

    char tbuf[24];
    char dbuf[48];
    if (tm_info.tm_year + 1900 >= 2024) {
        int hr = tm_info.tm_hour % 12;
        if (hr == 0) hr = 12;
        snprintf(tbuf, sizeof(tbuf), "%2d:%02d", hr, tm_info.tm_min);
        strftime(dbuf, sizeof(dbuf), "%a  %b %d, %Y  %p", &tm_info);
    } else {
        uint32_t up_s = (uint32_t)(esp_timer_get_time() / 1000000ULL);
        snprintf(tbuf, sizeof(tbuf), "%02u:%02u", (unsigned)((up_s / 60u) % 100u), (unsigned)(up_s % 60u));
        strlcpy(dbuf, "UPTIME (CONNECT WI-FI FOR NTP)", sizeof(dbuf));
    }

    draw_text_centered(0, 56, SCR_W, 56, tbuf, 5, COL_TEXT, COL_BG);
    fill_rect(60, 126, 200, 2, COL_CYAN);
    draw_text_centered(0, 140, SCR_W, 20, dbuf, 1, COL_CYAN, COL_BG);

    cyd_ldr_reading_t ldr;
    cyd_hw_read_ldr(&ldr);
    cyd_sd_info_t sd;
    cyd_sd_get_info(&sd);
    char foot[64];
    snprintf(foot, sizeof(foot), "LIGHT %d%%   |   SD: %s   |   TAP TO WAKE",
             ldr.light_pct, sd.mounted ? "OK" : "--");
    draw_text_centered(0, 208, SCR_W, 18, foot, 1, COL_MUTED, COL_BG);
}

static void render_reader_modal(void) {
    cyd_chat_get_snapshot(&s_ui_chat);
    fill_rect(0, 0, SCR_W, SCR_H, COL_BG);
    draw_box(6, 6, SCR_W - 12, 194, COL_SURFACE, COL_CYAN);
    fill_rect(7, 7, SCR_W - 14, 22, COL_SURFACE2);
    draw_text(14, 14, s_ui_chat.status_line[0] ? s_ui_chat.status_line : "MUSE REPLY", 1, COL_CYAN, COL_SURFACE2);

    const char *body = s_ui_chat.reply[0] ? s_ui_chat.reply : "No Muse reply yet.";
    int total_lines = draw_wrapped_text(14, 34, SCR_W - 28, 160, body, 1, COL_TEXT, COL_SURFACE, s_reader_scroll);
    if (s_reader_scroll > total_lines) s_reader_scroll = 0;

    draw_box(6,   206, 98, 28, COL_SURFACE2, COL_AMBER);
    draw_text_centered(6,   206, 98, 28, "PAGE UP", 1, COL_AMBER, COL_SURFACE2);
    draw_box(111, 206, 98, 28, COL_SURFACE2, COL_CYAN);
    draw_text_centered(111, 206, 98, 28, "PAGE DN", 1, COL_CYAN, COL_SURFACE2);
    draw_box(216, 206, 98, 28, COL_SURFACE2, COL_GREEN);
    draw_text_centered(216, 206, 98, 28, "CLOSE", 1, COL_GREEN, COL_SURFACE2);
}

/* ---- Standard 4-Tab Renderers (caller holds s_lcd_lock) ---- */

static void render_top_bar(void) {
    const char *st_lbl;
    uint16_t st_col;
    uint8_t lr, lg, lb;
    cyd_led_pattern_t lpat;
    link_state_visual(s_link_state, &st_lbl, &st_col, &lr, &lg, &lb, &lpat);

    fill_rect(0, 0, SCR_W, TOP_BAR_H - 1, COL_SURFACE2);
    fill_rect(0, TOP_BAR_H - 1, SCR_W, 1, COL_BORDER);

    fill_rect(6, 7, 10, 10, st_col);
    char left[72];
    if (s_link_state == LED_STATE_WS_CONNECTED && s_agent_name[0]) {
        snprintf(left, sizeof(left), "%.18s | %s", s_agent_name, st_lbl);
    } else {
        snprintf(left, sizeof(left), "MUSE | %s", st_lbl);
    }
    draw_text(22, 8, left, 1, COL_TEXT, COL_SURFACE2);

    int rx = SCR_W - 6;
    cyd_ldr_reading_t ldr;
    cyd_hw_read_ldr(&ldr);
    char ltxt[12];
    snprintf(ltxt, sizeof(ltxt), "L:%d%%", ldr.light_pct);
    rx -= (int)strlen(ltxt) * 6;
    draw_text(rx, 8, ltxt, 1, COL_MUTED, COL_SURFACE2);
    rx -= 8;

    cyd_sd_info_t sd;
    cyd_sd_get_info(&sd);
    const char *sdtxt = sd.mounted ? "SD" : "--";
    rx -= 12;
    draw_text(rx, 8, sdtxt, 1, sd.mounted ? COL_GREEN : COL_MUTED, COL_SURFACE2);

    if (s_timer.active) {
        char ttxt[24];
        unsigned rem = s_timer.remaining_sec > 0 ? (unsigned)s_timer.remaining_sec : 0u;
        snprintf(ttxt, sizeof(ttxt), "%02u:%02u", rem / 60u, rem % 60u);
        rx -= (int)strlen(ttxt) * 6 + 10;
        draw_box(rx - 3, 3, (int)strlen(ttxt) * 6 + 6, 17, COL_BG, s_timer.color565);
        draw_text(rx, 8, ttxt, 1, s_timer.color565, COL_BG);
    }
}

static void render_nav_bar(void) {
    static const char *labels[4] = { "DECK", "CARD", "DRAW", "SYS" };
    fill_rect(0, NAV_BAR_Y, SCR_W, 1, COL_BORDER);
    for (int i = 0; i < 4; i++) {
        int x = i * 80;
        bool sel = (s_tab == (cyd_tab_t)i);
        uint16_t bg = sel ? COL_SURFACE2 : COL_BG;
        uint16_t fg = sel ? COL_CYAN : COL_MUTED;
        fill_rect(x, NAV_BAR_Y + 1, 80, NAV_BAR_H - 1, bg);
        if (sel) {
            fill_rect(x + 8, NAV_BAR_Y + 1, 64, 3, COL_CYAN);
        }
        draw_text_centered(x, NAV_BAR_Y + 4, 80, NAV_BAR_H - 5, labels[i], 2, fg, bg);
    }
}

static void render_tab_deck(void) {
    fill_rect(0, TOP_BAR_H, SCR_W, NAV_BAR_Y - TOP_BAR_H, COL_BG);

    cyd_chat_get_snapshot(&s_ui_chat);
    const cyd_chat_snapshot_t *chat = &s_ui_chat;

    uint16_t card_border = (chat->state == CYD_CHAT_RECORDING) ? COL_RED
                         : (chat->state == CYD_CHAT_THINKING || chat->state == CYD_CHAT_SENDING) ? COL_AMBER
                         : (chat->state == CYD_CHAT_REPLY_READY) ? COL_CYAN : COL_BORDER;
    draw_box(6, 28, SCR_W - 12, 76, COL_SURFACE, card_border);

    if (chat->state == CYD_CHAT_RECORDING) {
        draw_text(14, 35, chat->status_line[0] ? chat->status_line : "RECORDING VOICE NOTE...", 1, COL_RED, COL_SURFACE);
        draw_text(14, 49, "Speak now - tap STOP & SEND when done", 1, COL_MUTED, COL_SURFACE);
        draw_box(14, 67, SCR_W - 28, 22, COL_BG, COL_BORDER);
        int bw = (SCR_W - 32) * chat->mic_level_pct / 100;
        uint16_t vu_col = chat->mic_level_pct > 82 ? COL_RED : (chat->mic_level_pct > 45 ? COL_AMBER : COL_GREEN);
        if (bw > 0) fill_rect(16, 69, bw, 18, vu_col);
    } else if (chat->reply[0]) {
        draw_text(12, 33, chat->status_line, 1, COL_CYAN, COL_SURFACE);
        draw_text(SCR_W - 72, 33, "[EXPAND]", 1, COL_MUTED, COL_SURFACE);
        draw_wrapped_text(12, 46, SCR_W - 24, 54, chat->reply, 1, COL_TEXT, COL_SURFACE, 0);
    } else {
        draw_text(14, 38, chat->status_line, 1, COL_CYAN, COL_SURFACE);
        if (s_link_state == LED_STATE_BLE_ADVERTISING) {
            draw_text(14, 56, "1. Open Muse app > Settings > Devices", 1, COL_TEXT, COL_SURFACE);
            draw_text(14, 70, "2. Enable Developer Mode & Add Device", 1, COL_MUTED, COL_SURFACE);
            draw_text(14, 84, "3. Press BOOT button when prompted", 1, COL_AMBER, COL_SURFACE);
        } else if (s_link_state == LED_STATE_PAIRING_CONFIRM_REQUIRED) {
            draw_text(14, 62, "PRESS BOOT BUTTON TO CONFIRM!", 1, COL_CYAN, COL_SURFACE);
        } else {
            draw_text(14, 58, "Tap any tile below to query Muse,", 1, COL_MUTED, COL_SURFACE);
            draw_text(14, 74, "or hold TALK for INMP441 voice note.", 1, COL_MUTED, COL_SURFACE);
        }
    }

    const int bw = 98, bh = 43, gap_x = 7, gap_y = 6;
    for (int i = 0; i < CYD_DECK_MAX_BUTTONS; i++) {
        int col = i % 3;
        int row = i / 3;
        int bx = 6 + col * (bw + gap_x);
        int by = 108 + row * (bh + gap_y);
        bool is_rec_btn = s_buttons[i].is_ptt && (chat->state == CYD_CHAT_RECORDING);
        uint16_t accent = is_rec_btn ? COL_RED : (s_buttons[i].color565 ? s_buttons[i].color565 : COL_CYAN);
        uint16_t bg = is_rec_btn ? COL_RED : COL_SURFACE;
        uint16_t fg = is_rec_btn ? COL_BG : COL_TEXT;
        draw_box(bx, by, bw, bh, bg, accent);
        fill_rect(bx + 1, by + 1, bw - 2, 4, accent);
        draw_text_centered(bx, by + 5, bw, bh - 6, is_rec_btn ? "STOP & SEND" : s_buttons[i].label, 1, fg, bg);
    }
}

static void render_tab_card(void) {
    fill_rect(0, TOP_BAR_H, SCR_W, NAV_BAR_Y - TOP_BAR_H, COL_BG);

    if (s_notif.active) {
        draw_box(10, 32, SCR_W - 20, 134, COL_SURFACE, s_notif.accent);
        fill_rect(11, 33, SCR_W - 22, 24, s_notif.accent);
        draw_text(18, 41, s_notif.title[0] ? s_notif.title : "NOTIFICATION", 1, COL_BG, s_notif.accent);
        draw_wrapped_text(18, 66, SCR_W - 36, 92, s_notif.body, 1, COL_TEXT, COL_SURFACE, 0);
        draw_box(100, 172, 120, 28, COL_SURFACE2, COL_CYAN);
        draw_text_centered(100, 172, 120, 28, "DISMISS", 1, COL_CYAN, COL_SURFACE2);
        return;
    }

    draw_box(10, 30, SCR_W - 20, 134, COL_SURFACE, s_timer.active ? s_timer.color565 : COL_BORDER);
    draw_text_centered(10, 36, SCR_W - 20, 18, s_timer.label, 2, s_timer.color565, COL_SURFACE);

    char clk[24];
    unsigned rem = s_timer.remaining_sec > 0 ? (unsigned)s_timer.remaining_sec : 0u;
    snprintf(clk, sizeof(clk), "%02u:%02u", rem / 60u, rem % 60u);
    draw_text_centered(10, 62, SCR_W - 20, 48, clk, 4, COL_TEXT, COL_SURFACE);

    draw_box(24, 126, SCR_W - 48, 18, COL_BG, COL_BORDER);
    int pct = (s_timer.total_sec > 0) ? (s_timer.remaining_sec * 100 / s_timer.total_sec) : 0;
    int pw = (SCR_W - 52) * pct / 100;
    if (pw > 0) fill_rect(26, 128, pw, 14, s_timer.color565);

    const char *st = !s_timer.active ? "READY" : (s_timer.paused ? "PAUSED" : "FOCUSING");
    draw_text_centered(10, 146, SCR_W - 20, 14, st, 1, COL_MUTED, COL_SURFACE);

    /* 4 compact buttons: START/PAUSE | +5M | RESET | GALLERY/CLOCK */
    const char *b0 = (!s_timer.active || s_timer.paused) ? "START" : "PAUSE";
    draw_box(10,  170, 72, 30, COL_SURFACE2, COL_GREEN);
    draw_text_centered(10, 170, 72, 30, b0, 1, COL_GREEN, COL_SURFACE2);

    draw_box(86,  170, 72, 30, COL_SURFACE2, COL_CYAN);
    draw_text_centered(86, 170, 72, 30, "+5 MIN", 1, COL_CYAN, COL_SURFACE2);

    draw_box(162, 170, 72, 30, COL_SURFACE2, COL_AMBER);
    draw_text_centered(162, 170, 72, 30, "RESET", 1, COL_AMBER, COL_SURFACE2);

    draw_box(238, 170, 72, 30, COL_SURFACE2, COL_PURPLE);
    draw_text_centered(238, 170, 72, 30, "SD IMG", 1, COL_PURPLE, COL_SURFACE2);
}

static void render_tab_draw(void) {
    ensure_sketch_buf();
    fill_rect(0, TOP_BAR_H, SCR_W, NAV_BAR_Y - TOP_BAR_H, COL_BG);
    draw_box(SKETCH_X - 1, SKETCH_Y - 1, SKETCH_W + 2, SKETCH_H + 2, COL_SURFACE, COL_CYAN);

    if (s_sketch) {
        uint16_t fg_be = to_be565(COL_CYAN);
        uint16_t bg_be = to_be565(COL_SURFACE);
        for (int y = 0; y < SKETCH_H; y += STRIPE_H) {
            int rows = SKETCH_H - y;
            if (rows > STRIPE_H) rows = STRIPE_H;
            for (int r = 0; r < rows; r++) {
                const uint8_t *src = s_sketch + (y + r) * SKETCH_ROW_B;
                uint16_t *dst = s_stripe + r * SKETCH_W;
                for (int x = 0; x < SKETCH_W; x++) {
                    bool set = (src[x >> 3] & (0x80 >> (x & 7))) != 0;
                    dst[x] = set ? fg_be : bg_be;
                }
            }
            lcd_blit(SKETCH_X, SKETCH_Y + y, SKETCH_X + SKETCH_W, SKETCH_Y + y + rows, s_stripe);
        }
    }

    draw_text(10, 171, s_sketch_msg, 1, COL_MUTED, COL_BG);

    draw_box(10,  182, 82, 21, COL_SURFACE2, COL_AMBER);
    draw_text_centered(10, 182, 82, 21, "CLEAR", 1, COL_AMBER, COL_SURFACE2);

    draw_box(100, 182, 92, 21, COL_SURFACE2, COL_GREEN);
    draw_text_centered(100, 182, 92, 21, "SAVE SD", 1, COL_GREEN, COL_SURFACE2);

    draw_box(200, 182, 110, 21, COL_SURFACE2, COL_CYAN);
    draw_text_centered(200, 182, 110, 21, "SEND MUSE", 1, COL_CYAN, COL_SURFACE2);
}

static void render_tab_sys(void) {
    fill_rect(0, TOP_BAR_H, SCR_W, NAV_BAR_Y - TOP_BAR_H, COL_BG);

    cyd_ldr_reading_t ldr;
    cyd_hw_read_ldr(&ldr);
    cyd_sd_info_t sd;
    cyd_sd_get_info(&sd);

    draw_box(8, 28, SCR_W - 16, 102, COL_SURFACE, COL_BORDER);
    char line[72];

    snprintf(line, sizeof(line), "Heap: %uKB (DMA %uKB) | RGB:%s",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_DMA) / 1024),
             s_bgr ? "BGR" : "RGB");
    draw_text(16, 36, line, 1, COL_TEXT, COL_SURFACE);

    if (sd.mounted) {
        snprintf(line, sizeof(line), "MicroSD: %s (%u/%u MB free)",
                 sd.card_name, (unsigned)sd.free_mb, (unsigned)sd.total_mb);
        draw_text(16, 52, line, 1, COL_GREEN, COL_SURFACE);
    } else {
        draw_text(16, 52, "MicroSD: NOT MOUNTED (FAT32 req)", 1, COL_AMBER, COL_SURFACE);
    }

    snprintf(line, sizeof(line), "LDR: %d%% (adc=%d) | BL: %d%% %s",
             ldr.light_pct, ldr.raw_adc, ldr.backlight_pct,
             ldr.auto_backlight ? "AUTO" : "MAN");
    draw_text(16, 68, line, 1, COL_CYAN, COL_SURFACE);

    draw_box(16, 82, SCR_W - 32, 12, COL_BG, COL_BORDER);
    int lw = (SCR_W - 36) * ldr.light_pct / 100;
    if (lw > 0) fill_rect(18, 84, lw, 8, COL_AMBER);

    if (s_mic_testing) {
        snprintf(line, sizeof(line), "INMP441 MIC VU: %d%%", s_mic_test_vu);
        draw_text(16, 100, line, 1, COL_RED, COL_SURFACE);
        draw_box(16, 112, SCR_W - 32, 12, COL_BG, COL_RED);
        int mw = (SCR_W - 36) * s_mic_test_vu / 100;
        if (mw > 0) fill_rect(18, 114, mw, 8, COL_GREEN);
    } else {
        cyd_mqtt_status_t mq;
        cyd_mqtt_get_status(&mq);
        snprintf(line, sizeof(line), "Spk DAC26 %d%% | HA MQTT: %s",
                 cyd_audio_get_volume(),
                 !mq.configured ? "OFF" : (mq.connected ? "ONLINE" : "CONN.."));
        draw_text(16, 106, line, 1, mq.connected ? COL_GREEN : COL_MUTED, COL_SURFACE);
    }

    /* 2x4 Compact Controls (y=134..200) */
    static const char *sys_lbls[8] = {
        "BL MODE", "RGB",   "BEEP",  "MIC",
        "ROT 180", "INVERT","CLOCK", "CALIB"
    };
    const uint16_t sys_cols[8] = {
        COL_AMBER, COL_PURPLE, COL_GREEN, COL_RED,
        COL_CYAN,  COL_MUTED,  COL_CYAN,  COL_ORANGE
    };
    for (int i = 0; i < 8; i++) {
        int bx = 8 + (i % 4) * 77;
        int by = 135 + (i / 4) * 34;
        draw_box(bx, by, 73, 29, COL_SURFACE2, sys_cols[i]);
        draw_text_centered(bx, by, 73, 29, sys_lbls[i], 1, COL_TEXT, COL_SURFACE2);
    }
}

static bool avatar_blit_locked(int x, int y, int w, int h, const uint16_t *pixels, void *ctx) {
    (void)ctx;
    if (!s_panel || !pixels || w <= 0 || h <= 0) return false;
    if (x < 0 || y < 0 || x + w > SCR_W || y + h > SCR_H) return false;
    int max_rows = (SCR_W * STRIPE_H) / w;
    if (max_rows < 1) max_rows = 1;
    int done = 0;
    while (done < h) {
        int rows = h - done;
        if (rows > max_rows) rows = max_rows;
        memcpy(s_stripe, pixels + done * w, (size_t)(w * rows) * sizeof(uint16_t));
        lcd_blit(x, y + done, x + w, y + done + rows, s_stripe);
        done += rows;
    }
    return true;
}

static void render_avatar_screen(void) {
    cyd_avatar_info_t av;
    cyd_avatar_get_info(&av);

    /* Left 240x240 portrait (only re-decoded when needed to keep 1Hz clock tick flicker-free) */
    if (!s_avatar_drawn) {
        fill_rect(0, 0, 240, SCR_H, 0x0000);
        if (av.state == CYD_AVATAR_READY &&
            cyd_avatar_render(0, 0, 240, SCR_H, avatar_blit_locked, NULL)) {
            s_avatar_drawn = true;
        } else {
            draw_box(16, 76, 208, 88, COL_SURFACE, COL_CYAN);
            draw_text_centered(16, 86, 208, 22, s_agent_name, 2, COL_CYAN, COL_SURFACE);
            const char *msg = av.status_msg[0] ? av.status_msg : "Tap SYNC to fetch";
            draw_text_centered(16, 118, 208, 18, msg, 1, COL_TEXT, COL_SURFACE);
            draw_text_centered(16, 138, 208, 16, "Muse Avatar Portrait", 1, COL_MUTED, COL_SURFACE);
        }
    }

    /* Right 80x240 live companion HUD rail */
    const char *st_lbl;
    uint16_t st_col;
    uint8_t lr, lg, lb;
    cyd_led_pattern_t lpat;
    link_state_visual(s_link_state, &st_lbl, &st_col, &lr, &lg, &lb, &lpat);

    cyd_chat_get_snapshot(&s_ui_chat);
    uint16_t rail_accent = (s_ui_chat.state == CYD_CHAT_THINKING || s_ui_chat.state == CYD_CHAT_SENDING)
                         ? COL_AMBER : (s_ui_chat.state == CYD_CHAT_REPLY_READY ? COL_CYAN : st_col);

    fill_rect(240, 0, 1, SCR_H, rail_accent);
    fill_rect(241, 0, 79, SCR_H, COL_BG);

    /* Clock */
    setenv("TZ", cyd_prefs_get()->tz, 1);
    tzset();
    time_t now_t = time(NULL);
    struct tm tmv;
    localtime_r(&now_t, &tmv);

    char tbuf[12], dbuf[16];
    if (tmv.tm_year + 1900 >= 2024) {
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
        strftime(dbuf, sizeof(dbuf), "%b %d", &tmv);
    } else {
        strlcpy(tbuf, "--:--", sizeof(tbuf));
        strlcpy(dbuf, "SYNC..", sizeof(dbuf));
    }
    draw_text_centered(241, 10, 79, 20, tbuf, 2, COL_TEXT, COL_BG);
    draw_text_centered(241, 32, 79, 12, dbuf, 1, COL_MUTED, COL_BG);

    /* Agent name + live status pill */
    fill_rect(248, 50, 65, 1, COL_BORDER);
    char nm[14];
    strlcpy(nm, s_agent_name[0] ? s_agent_name : "Muse", sizeof(nm));
    draw_text_centered(241, 58, 79, 18, nm, 2, COL_CYAN, COL_BG);

    const char *pill = st_lbl;
    uint16_t pill_col = st_col;
    if (s_ui_chat.state == CYD_CHAT_THINKING || s_ui_chat.state == CYD_CHAT_SENDING) {
        pill = "THINK"; pill_col = COL_AMBER;
    } else if (s_ui_chat.state == CYD_CHAT_REPLY_READY) {
        pill = "REPLY"; pill_col = COL_CYAN;
    }
    draw_box(247, 82, 67, 20, COL_SURFACE, pill_col);
    draw_text_centered(247, 82, 67, 20, pill, 1, pill_col, COL_SURFACE);

    /* Right-rail pose label + action buttons */
    char ptxt[16];
    snprintf(ptxt, sizeof(ptxt), "%s%s", av.auto_pose ? "*" : "", cyd_avatar_pose_badge());
    draw_text_centered(241, 104, 79, 12, ptxt, 1, COL_MUTED, COL_BG);

    draw_box(245, 118, 71, 32, COL_SURFACE2, COL_CYAN);
    draw_text_centered(245, 118, 71, 32, "DECK", 1, COL_TEXT, COL_SURFACE2);

    const char *mid_lbl = (av.poses_mask != 0) ? "POSE" : "SYNC";
    draw_box(245, 158, 71, 32, COL_SURFACE2, COL_GREEN);
    draw_text_centered(245, 158, 71, 32, mid_lbl, 1, COL_GREEN, COL_SURFACE2);

    draw_box(245, 198, 71, 32, COL_SURFACE2, COL_AMBER);
    draw_text_centered(245, 198, 71, 32, "CLOCK", 1, COL_AMBER, COL_SURFACE2);
}

static void render_full(void) {
    xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
    if (s_cal_step > 0) {
        render_calibration_screen();
    } else if (s_image_mode) {
        /* Image already drawn directly on panel */
    } else if (s_avatar_mode) {
        render_avatar_screen();
    } else if (s_clock_mode) {
        render_clock_hud();
    } else if (s_reader_mode) {
        render_reader_modal();
    } else {
        render_top_bar();
        switch (s_tab) {
        case CYD_TAB_DECK: render_tab_deck(); break;
        case CYD_TAB_CARD: render_tab_card(); break;
        case CYD_TAB_DRAW: render_tab_draw(); break;
        case CYD_TAB_SYS:  render_tab_sys();  break;
        }
        render_nav_bar();
    }
    xSemaphoreGive(s_lcd_lock);
}

/* ---- Touch Event Handling ---- */

static int s_rgb_cycle = 0;

static void handle_calibration_tap(uint16_t raw_x, uint16_t raw_y) {
    cyd_audio_play_sfx(CYD_SFX_TAP);
    if (s_cal_step == 1) {
        s_cal_rx1 = raw_x;
        s_cal_ry1 = raw_y;
        ESP_LOGI(TAG, "Cal pt1 (TL 24,24): raw=(%u,%u)", raw_x, raw_y);
        s_cal_step = 2;
        s_dirty = true;
    } else if (s_cal_step == 2) {
        s_cal_rx2 = raw_x;
        s_cal_ry2 = raw_y;
        ESP_LOGI(TAG, "Cal pt2 (TR 296,24): raw=(%u,%u)", raw_x, raw_y);
        s_cal_step = 3;
        s_dirty = true;
    } else if (s_cal_step == 3) {
        ESP_LOGI(TAG, "Cal pt3 (BR 296,216): raw=(%u,%u)", raw_x, raw_y);
        /* PT1(24,24) -> PT2(296,24) is purely horizontal (+272 px X).
         * Whichever raw axis moved more is the screen X axis! */
        int h_dx = abs((int)s_cal_rx2 - (int)s_cal_rx1);
        int h_dy = abs((int)s_cal_ry2 - (int)s_cal_ry1);
        bool swap = (h_dy > h_dx);

        int u_left  = swap ? (int)s_cal_ry1 : (int)s_cal_rx1;
        int u_right = swap ? (((int)s_cal_ry2 + (int)raw_y) / 2) : (((int)s_cal_rx2 + (int)raw_x) / 2);
        int v_top   = swap ? (((int)s_cal_rx1 + (int)s_cal_rx2) / 2) : (((int)s_cal_ry1 + (int)s_cal_ry2) / 2);
        int v_bot   = swap ? (int)raw_x : (int)raw_y;

        if (abs(u_right - u_left) < 400 || abs(v_bot - v_top) < 400) {
            ESP_LOGW(TAG, "Cal aborted (points too close: du=%d dv=%d)", u_right - u_left, v_bot - v_top);
            s_cal_step = 0;
            s_dirty = true;
            return;
        }
        /* Extrapolate from (24..296 = 272px) -> (0..320) and (24..216 = 192px) -> (0..240) */
        int x_min = u_left  - (u_right - u_left) * 24 / 272;
        int x_max = u_right + (u_right - u_left) * 24 / 272;
        int y_min = v_top   - (v_bot   - v_top)  * 24 / 192;
        int y_max = v_bot   + (v_bot   - v_top)  * 24 / 192;
        if (s_rot180) {
            int tmp = x_min; x_min = x_max; x_max = tmp;
            tmp = y_min; y_min = y_max; y_max = tmp;
        }

        cyd_hw_set_touch_cal((int16_t)x_min, (int16_t)x_max, (int16_t)y_min, (int16_t)y_max, swap);
        cyd_prefs_t p = *cyd_prefs_get();
        p.cal_valid = true;
        p.cal_x_min = (int16_t)x_min;
        p.cal_x_max = (int16_t)x_max;
        p.cal_y_min = (int16_t)y_min;
        p.cal_y_max = (int16_t)y_max;
        p.cal_swap_xy = swap;
        cyd_prefs_save(&p);
        ESP_LOGI(TAG, "Touch calibrated: swap=%d X=[%d..%d] Y=[%d..%d]", swap ? 1 : 0, x_min, x_max, y_min, y_max);
        cyd_audio_play_sfx(CYD_SFX_REPLY);
        s_cal_step = 0;
        s_dirty = true;
    }
}

static void handle_tap(int x, int y) {
    touch_activity();

    if (s_avatar_mode) {
        cyd_audio_play_sfx(CYD_SFX_TAP);
        if (x >= 241) {
            if (y >= 115 && y < 154) {
                s_avatar_mode = false;
                s_avatar_drawn = false;
            } else if (y >= 154 && y < 194) {
                cyd_avatar_info_t av;
                cyd_avatar_get_info(&av);
                s_avatar_drawn = false;
                if (av.poses_mask != 0) {
                    cyd_avatar_cycle_pose();
                } else {
                    cyd_avatar_fetch_async(true);
                }
            } else if (y >= 194) {
                s_avatar_mode = false;
                s_avatar_drawn = false;
                s_clock_mode = true;
            }
        } else {
            /* Tapping the portrait opens the latest reply if available, else returns to DECK */
            cyd_chat_get_snapshot(&s_ui_chat);
            s_avatar_mode = false;
            s_avatar_drawn = false;
            if (s_ui_chat.reply[0]) {
                s_reader_mode = true;
                s_reader_scroll = 0;
            }
        }
        s_dirty = true;
        return;
    }

    if (s_clock_mode) {
        s_clock_mode = false;
        s_dirty = true;
        cyd_audio_play_sfx(CYD_SFX_TAP);
        return;
    }

    if (s_image_mode) {
        s_image_mode = false;
        s_dirty = true;
        cyd_audio_play_sfx(CYD_SFX_TAP);
        return;
    }

    if (s_reader_mode) {
        if (y >= 200) {
            cyd_audio_play_sfx(CYD_SFX_TAP);
            if (x < 108) {
                s_reader_scroll -= 8;
                if (s_reader_scroll < 0) s_reader_scroll = 0;
            } else if (x < 212) {
                s_reader_scroll += 8;
            } else {
                s_reader_mode = false;
                s_reader_scroll = 0;
            }
            s_dirty = true;
        }
        return;
    }

    /* Top bar tap on left agent badge -> open Muse Avatar Companion View */
    if (y < TOP_BAR_H + 4 && x < 180) {
        cyd_audio_play_sfx(CYD_SFX_TAP);
        cyd_ui_enter_avatar(true);
        return;
    }

    /* Bottom nav bar (forgiving 2px top margin) */
    if (y >= NAV_BAR_Y - 2) {
        cyd_tab_t next = (cyd_tab_t)(x / 80);
        if (next <= CYD_TAB_SYS && next != s_tab) {
            if (s_tab == CYD_TAB_DRAW && next != CYD_TAB_DRAW) release_sketch_buf();
            s_tab = next;
            s_dirty = true;
            cyd_audio_play_sfx(CYD_SFX_TAP);
        }
        return;
    }

    if (s_tab == CYD_TAB_DECK) {
        if (y >= 28 && y <= 105) {
            cyd_chat_get_snapshot(&s_ui_chat);
            if (s_ui_chat.reply[0]) {
                s_reader_mode = true;
                s_reader_scroll = 0;
                s_dirty = true;
                cyd_audio_play_sfx(CYD_SFX_TAP);
            }
            return;
        }
        if (y >= 106 && y < NAV_BAR_Y - 2) {
            int cx = x < 6 ? 6 : x;
            int col = (cx - 6) / 105;
            if (col > 2) col = 2;
            int row = (y - 108) / 49;
            if (row < 0) row = 0;
            if (row > 1) row = 1;
            int idx = row * 3 + col;
            cyd_deck_button_t *b = &s_buttons[idx];
            if (b->is_ptt) {
                return;
            } else if (b->is_timer) {
                cyd_audio_play_sfx(CYD_SFX_TAP);
                cyd_ui_timer_start(25 * 60, "FOCUS", COL_RED);
                s_tab = CYD_TAB_CARD;
                s_dirty = true;
            } else if (strncmp(b->prompt, "ha:", 3) == 0) {
                cyd_audio_play_sfx(CYD_SFX_TAP);
                bool ok = cyd_mqtt_publish_button(b->prompt + 3);
                cyd_ui_show_notification(ok ? "HOME ASSISTANT" : "HA MQTT OFFLINE",
                                         ok ? b->label : "Configure MQTT with >cyd.mqtt=...",
                                         ok ? COL_GREEN : COL_AMBER, 4);
                s_dirty = true;
            } else if (b->prompt[0]) {
                cyd_chat_send_text(b->prompt);
                s_dirty = true;
            }
        }
    } else if (s_tab == CYD_TAB_CARD) {
        if (s_notif.active && y >= 168 && y < NAV_BAR_Y) {
            s_notif.active = false;
            s_dirty = true;
            cyd_audio_play_sfx(CYD_SFX_TAP);
            return;
        }
        if (y >= 168 && y < NAV_BAR_Y) {
            cyd_audio_play_sfx(CYD_SFX_TAP);
            if (x < 84) {
                if (!s_timer.active) cyd_ui_timer_start(s_timer.total_sec, s_timer.label, s_timer.color565);
                else cyd_ui_timer_pause(!s_timer.paused);
            } else if (x < 160) {
                xSemaphoreTake(s_state_lock, portMAX_DELAY);
                s_timer.total_sec += 5 * 60;
                s_timer.remaining_sec += 5 * 60;
                xSemaphoreGive(s_state_lock);
            } else if (x < 236) {
                cyd_ui_timer_reset();
            } else {
                char shown[64] = {0};
                if (!cyd_jpeg_next_gallery(shown, sizeof(shown))) {
                    cyd_ui_show_notification("SD GALLERY",
                        "No JPEGs found in /sdcard/cyd/images/. Use cyd_cli.py jpg-push or Muse sdcard.sync_from_vm!",
                        COL_PURPLE, 12);
                }
            }
            s_dirty = true;
        }
    } else if (s_tab == CYD_TAB_DRAW) {
        if (y >= 178 && y < NAV_BAR_Y) {
            cyd_audio_play_sfx(CYD_SFX_TAP);
            if (x < 96) {
                if (s_sketch) memset(s_sketch, 0, SKETCH_ROW_B * SKETCH_H);
                strlcpy(s_sketch_msg, "Canvas cleared", sizeof(s_sketch_msg));
                s_dirty = true;
            } else if (x < 196) {
                bool ok = sketch_save_bmp("cyd/sketch.bmp");
                strlcpy(s_sketch_msg, ok ? "Saved /sdcard/cyd/sketch.bmp" : "SD save failed (FAT32 req)", sizeof(s_sketch_msg));
                s_dirty = true;
            } else {
                if (sketch_save_bmp("cyd/sketch.bmp")) {
                    strlcpy(s_sketch_msg, "Uploading sketch to Muse VM...", sizeof(s_sketch_msg));
                    s_tab = CYD_TAB_DECK;
                    cyd_chat_send_sketch("cyd/sketch.bmp", "cyd/sketch.bmp");
                } else {
                    strlcpy(s_sketch_msg, "Mount FAT32 SD first to upload", sizeof(s_sketch_msg));
                }
                s_dirty = true;
            }
        }
    } else if (s_tab == CYD_TAB_SYS) {
        if (y >= 132 && y < NAV_BAR_Y - 2) {
            int cx = x < 8 ? 8 : x;
            int col = (cx - 8) / 77;
            if (col > 3) col = 3;
            int row = (y - 134) / 34;
            if (row < 0) row = 0;
            if (row > 1) row = 1;
            {
                int idx = row * 4 + col;
                cyd_audio_play_sfx(CYD_SFX_TAP);
                switch (idx) {
                case 0: /* BL cycle */
                    if (cyd_hw_get_auto_backlight()) cyd_hw_set_backlight_pct(100);
                    else if (cyd_hw_get_backlight_pct() > 50) cyd_hw_set_backlight_pct(35);
                    else cyd_hw_set_auto_backlight(true);
                    save_current_prefs();
                    break;
                case 1: /* RGB cycle */
                    s_rgb_cycle = (s_rgb_cycle + 1) % 5;
                    if (s_rgb_cycle == 0) cyd_hw_led_set_override(0, 0, 0, CYD_LED_AUTO);
                    else if (s_rgb_cycle == 1) cyd_hw_led_set_override(0, 80, 120, CYD_LED_BREATHE);
                    else if (s_rgb_cycle == 2) cyd_hw_led_set_override(120, 0, 0, CYD_LED_SOLID);
                    else if (s_rgb_cycle == 3) cyd_hw_led_set_override(0, 0, 0, CYD_LED_RAINBOW);
                    else cyd_hw_led_set_override(0, 0, 0, CYD_LED_OFF);
                    break;
                case 2: /* Speaker Beep Test */
                    cyd_audio_play_sfx(CYD_SFX_ALERT);
                    break;
                case 3: /* 6s INMP441 Mic Test */
                    if (cyd_mic_start()) {
                        s_mic_testing = true;
                        s_mic_test_end_us = esp_timer_get_time() + 6000000LL;
                    }
                    break;
                case 4: /* Rotate 180 */
                    cyd_ui_set_rotation_180(!s_rot180);
                    break;
                case 5: /* Color invert toggle */
                    cyd_ui_set_invert(!s_invert);
                    break;
                case 6: /* Enter Ambient Clock HUD immediately */
                    s_clock_mode = true;
                    break;
                case 7: /* Start 2-point Touch Calibration */
                    cyd_ui_start_calibration();
                    break;
                }
                s_dirty = true;
            }
        }
    }
}

static bool point_is_ptt(int x, int y) {
    if (s_cal_step > 0 || s_clock_mode || s_avatar_mode || s_image_mode || s_reader_mode ||
        s_tab != CYD_TAB_DECK || y < 108 || y >= NAV_BAR_Y) {
        return false;
    }
    int col = (x - 6) / 105;
    int row = (y - 108) / 49;
    if (col < 0 || col >= 3 || row < 0 || row >= 2) return false;
    return s_buttons[row * 3 + col].is_ptt;
}

static void ui_task(void *arg) {
    (void)arg;
    bool was_pressed = false;
    bool ptt_active = false;
    bool ptt_latched = false;
    bool ptt_stop_tap = false;
    int64_t ptt_down_us = 0;
    int release_ticks = 0;
    int press_x = 0, press_y = 0;
    uint16_t press_rx = 0, press_ry = 0;
    uint16_t best_z = 0;
    int64_t last_periodic_us = 0;
    uint32_t last_chat_seq = 0;
    touch_activity();

    for (;;) {
        int64_t now = esp_timer_get_time();

        /* Clear latched state if recording hit max duration on its own */
        if (ptt_latched && s_ui_chat.state != CYD_CHAT_RECORDING && (now - ptt_down_us) > 500000LL) {
            ptt_latched = false;
        }

        /* 1. Poll Touch (settled coordinate capture + forgiving PTT release debounce) */
        cyd_touch_point_t pt;
        bool down = cyd_hw_touch_read(&pt, s_rot180);

        if (down && !was_pressed) {
            was_pressed = true;
            release_ticks = 0;
            press_x = pt.x;
            press_y = pt.y;
            press_rx = pt.raw_x;
            press_ry = pt.raw_y;
            best_z = pt.z;
            s_last_sx = -1;
            s_last_sy = -1;
            touch_activity();
            if (ptt_latched) {
                /* Second tap while latched stops recording & sends full sentence! */
                cyd_chat_ptt_stop();
                ptt_latched = false;
                ptt_stop_tap = true;
            } else if (point_is_ptt(pt.x, pt.y)) {
                ptt_active = cyd_chat_ptt_start();
                ptt_down_us = now;
            }
        } else if (down && was_pressed) {
            release_ticks = 0;
            touch_activity();
            /* Resistive touch settles after initial finger contact; keep the firmest sample */
            if (pt.z >= best_z || pt.z >= 500) {
                press_x = pt.x;
                press_y = pt.y;
                press_rx = pt.raw_x;
                press_ry = pt.raw_y;
                if (pt.z > best_z) best_z = pt.z;
            }
            if (s_cal_step == 0 && !s_clock_mode && !s_avatar_mode && !s_image_mode && !s_reader_mode &&
                s_tab == CYD_TAB_DRAW &&
                pt.x >= SKETCH_X && pt.x < SKETCH_X + SKETCH_W &&
                pt.y >= SKETCH_Y && pt.y < SKETCH_Y + SKETCH_H) {
                int sx = pt.x - SKETCH_X;
                int sy = pt.y - SKETCH_Y;
                if (s_last_sx < 0) sketch_draw_line_hw(sx, sy, sx, sy);
                else sketch_draw_line_hw(s_last_sx, s_last_sy, sx, sy);
                s_last_sx = sx;
                s_last_sy = sy;
            }
        } else if (!down && was_pressed) {
            release_ticks++;
            /* Hold-to-talk uses forgiving 350ms debounce (~23 ticks) against resistive Z dips */
            int need_ticks = (ptt_active && (now - ptt_down_us) >= 600000LL) ? 23 : 2;
            if (release_ticks >= need_ticks) {
                was_pressed = false;
                release_ticks = 0;
                best_z = 0;
                s_last_sx = -1;
                s_last_sy = -1;
                if (ptt_stop_tap) {
                    ptt_stop_tap = false;
                } else if (s_cal_step > 0) {
                    handle_calibration_tap(press_rx, press_ry);
                } else if (ptt_active) {
                    int64_t held_us = now - ptt_down_us;
                    ptt_active = false;
                    if (held_us < 600000LL) {
                        /* Quick tap (<0.6s): latch hands-free recording until next tap! */
                        ptt_latched = true;
                    } else {
                        cyd_chat_ptt_stop();
                    }
                } else if (!(s_tab == CYD_TAB_DRAW && !s_clock_mode && !s_avatar_mode && !s_image_mode &&
                             !s_reader_mode && press_y >= SKETCH_Y && press_y < SKETCH_Y + SKETCH_H)) {
                    handle_tap(press_x, press_y);
                }
            }
        }

        /* 2. Tick Focus Timer & Notification expiry */
        if (s_timer.active && !s_timer.paused && (now - s_timer.last_tick_us) >= 1000000LL) {
            s_timer.last_tick_us += 1000000LL;
            if (s_timer.remaining_sec > 0) {
                s_timer.remaining_sec--;
                s_dirty = true;
                if (s_timer.remaining_sec == 0) {
                    s_timer.active = false;
                    s_timer_celebrate_until_us = now + 60000000LL;
                    cyd_audio_play_sfx(CYD_SFX_TIMER_DONE);
                    cyd_hw_led_set_override(0, 120, 30, CYD_LED_BLINK);
                    cyd_ui_show_notification("TIMER DONE!", s_timer.label, COL_GREEN, 30);
                }
            }
        }

        if (s_notif.active && s_notif.expire_us > 0 && now >= s_notif.expire_us) {
            s_notif.active = false;
            s_dirty = true;
        }

        /* 3. Live INMP441 Mic Test on SYS tab */
        if (s_mic_testing) {
            int16_t pcm[128];
            int vu = 0;
            cyd_mic_read(pcm, 128, &vu);
            s_mic_test_vu = vu;
            if (now >= s_mic_test_end_us) {
                cyd_mic_stop();
                s_mic_testing = false;
            }
            s_dirty = true;
        }

        /* 4. Check chat updates, periodic telemetry, & idle clock HUD */
        cyd_chat_get_snapshot(&s_ui_chat);
        if (s_ui_chat.seq != last_chat_seq) {
            last_chat_seq = s_ui_chat.seq;
            s_clock_mode = false;
            touch_activity();
            s_dirty = true;
        }
        if ((now - last_periodic_us) >= 1000000LL) {
            last_periodic_us = now;
            bool thinking = (s_ui_chat.state == CYD_CHAT_THINKING || s_ui_chat.state == CYD_CHAT_SENDING);
            bool timer_run = (s_timer.active && !s_timer.paused);
            bool timer_cel = (now < s_timer_celebrate_until_us);
            if (cyd_avatar_tick_auto(thinking, timer_run, timer_cel)) {
                s_avatar_drawn = false;
                if (s_avatar_mode) s_dirty = true;
            }
            if (s_clock_mode || s_avatar_mode) {
                /* Only redraw when minute or connection/chat state actually changes (zero 1Hz flicker!) */
                time_t now_t = time(NULL);
                struct tm tmv;
                localtime_r(&now_t, &tmv);
                int cur_min = (tmv.tm_year + 1900 >= 2024) ? (tmv.tm_hour * 60 + tmv.tm_min) : -2;
                if (cur_min != s_last_clock_min || s_link_state != s_last_hud_link ||
                    s_ui_chat.state != s_last_hud_chat || (s_avatar_mode && !s_avatar_drawn)) {
                    s_last_clock_min = cur_min;
                    s_last_hud_link = s_link_state;
                    s_last_hud_chat = s_ui_chat.state;
                    s_dirty = true;
                }
            } else if (!s_image_mode && s_cal_step == 0 && !s_reader_mode) {
                uint16_t idle_s = cyd_prefs_get()->clock_idle_s;
                bool can_sleep_to_clock = (idle_s > 0) && !s_timer.active && !s_notif.active &&
                                          (s_link_state == LED_STATE_WS_CONNECTED || s_tab != CYD_TAB_DRAW);
                if (can_sleep_to_clock && (now - s_last_activity_us) >= (int64_t)idle_s * 1000000LL) {
                    s_clock_mode = true;
                    s_last_clock_min = -1;
                    s_dirty = true;
                } else if (s_tab == CYD_TAB_SYS || s_timer.active) {
                    s_dirty = true;
                } else {
                    static int s_last_topbar_ldr = -1;
                    cyd_ldr_reading_t cur_ldr;
                    cyd_hw_read_ldr(&cur_ldr);
                    if (s_last_topbar_ldr < 0 || abs(cur_ldr.light_pct - s_last_topbar_ldr) >= 4) {
                        s_last_topbar_ldr = cur_ldr.light_pct;
                        s_dirty = true;
                    }
                }
            }
        }

        if (s_dirty) {
            s_dirty = false;
            render_full();
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

/* ---- Panel Init ---- */

static esp_err_t init_ili9341_panel(const cyd_prefs_t *prefs) {
    s_draw_done = xSemaphoreCreateBinary();
    s_lcd_lock = xSemaphoreCreateMutex();
    s_state_lock = xSemaphoreCreateMutex();
    s_stripe = heap_caps_malloc(SCR_W * STRIPE_H * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!s_draw_done || !s_lcd_lock || !s_state_lock || !s_stripe) {
        return ESP_ERR_NO_MEM;
    }

    spi_bus_config_t bus_cfg = {
        .sclk_io_num = LCD_PIN_SCLK,
        .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = LCD_PIN_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SCR_W * STRIPE_H * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;

    esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_PIN_CS,
        .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_trans_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &s_io);
    if (err != ESP_OK) return err;

    s_rot180 = prefs->rot180;
    s_invert = prefs->invert;
    s_bgr = prefs->bgr;

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_PIN_RST,
        .rgb_ele_order = s_bgr ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_ili9341(s_io, &panel_cfg, &s_panel);
    if (err == ESP_OK) err = esp_lcd_panel_reset(s_panel);
    if (err == ESP_OK) err = esp_lcd_panel_init(s_panel);
    if (err == ESP_OK) err = esp_lcd_panel_swap_xy(s_panel, true);
    if (err == ESP_OK) err = esp_lcd_panel_mirror(s_panel, s_rot180, s_rot180);
    if (err == ESP_OK) err = esp_lcd_panel_invert_color(s_panel, s_invert);
    if (err == ESP_OK) err = esp_lcd_panel_disp_on_off(s_panel, true);
    return err;
}

/* ---- Public cyd_ui API ---- */

void cyd_ui_show_notification(const char *title, const char *body,
                              uint16_t accent565, int duration_s) {
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_notif.active = true;
    strlcpy(s_notif.title, title ? title : "MUSE", sizeof(s_notif.title));
    strlcpy(s_notif.body, body ? body : "", sizeof(s_notif.body));
    s_notif.accent = accent565 ? accent565 : COL_CYAN;
    s_notif.expire_us = duration_s > 0 ? (esp_timer_get_time() + (int64_t)duration_s * 1000000LL) : 0;
    s_image_mode = false;
    s_clock_mode = false;
    s_reader_mode = false;
    s_tab = CYD_TAB_CARD;
    touch_activity();
    s_dirty = true;
    xSemaphoreGive(s_state_lock);
}

void cyd_ui_timer_start(int seconds, const char *label, uint16_t accent565) {
    if (seconds < 5) seconds = 5;
    if (seconds > 35999) seconds = 35999;
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_timer.active = true;
    s_timer.paused = false;
    s_timer.total_sec = seconds;
    s_timer.remaining_sec = seconds;
    if (label && label[0]) strlcpy(s_timer.label, label, sizeof(s_timer.label));
    if (accent565) s_timer.color565 = accent565;
    s_timer.last_tick_us = esp_timer_get_time();
    s_clock_mode = false;
    touch_activity();
    s_dirty = true;
    xSemaphoreGive(s_state_lock);
}

void cyd_ui_timer_pause(bool pause) {
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    if (s_timer.active) {
        s_timer.paused = pause;
        s_timer.last_tick_us = esp_timer_get_time();
        s_dirty = true;
    }
    xSemaphoreGive(s_state_lock);
}

void cyd_ui_timer_reset(void) {
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    s_timer.active = false;
    s_timer.paused = false;
    s_timer.remaining_sec = s_timer.total_sec;
    s_dirty = true;
    xSemaphoreGive(s_state_lock);
}

void cyd_ui_timer_get(cyd_timer_state_t *out) {
    xSemaphoreTake(s_state_lock, portMAX_DELAY);
    *out = s_timer;
    xSemaphoreGive(s_state_lock);
}

void cyd_ui_reload_deck(void) {
    cyd_sd_load_deck(s_buttons);
    s_dirty = true;
}

void cyd_ui_set_tab(cyd_tab_t tab) {
    if (s_tab == CYD_TAB_DRAW && tab != CYD_TAB_DRAW) release_sketch_buf();
    s_image_mode = false;
    s_clock_mode = false;
    s_avatar_mode = false;
    s_avatar_drawn = false;
    s_reader_mode = false;
    s_tab = tab;
    touch_activity();
    cyd_mqtt_notify_state_changed();
    s_dirty = true;
}

void cyd_ui_set_rotation_180(bool rot180) {
    s_rot180 = rot180;
    s_avatar_drawn = false;
    if (s_panel) {
        xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
        apply_madctl_hw();
        xSemaphoreGive(s_lcd_lock);
        save_current_prefs();
        s_dirty = true;
    }
}

bool cyd_ui_get_rotation_180(void) {
    return s_rot180;
}

void cyd_ui_set_invert(bool invert) {
    s_invert = invert;
    s_avatar_drawn = false;
    if (s_panel) {
        xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
        esp_lcd_panel_invert_color(s_panel, invert);
        xSemaphoreGive(s_lcd_lock);
        save_current_prefs();
        s_dirty = true;
    }
}

void cyd_ui_set_bgr(bool bgr) {
    s_bgr = bgr;
    s_avatar_drawn = false;
    if (s_panel) {
        xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
        apply_madctl_hw();
        xSemaphoreGive(s_lcd_lock);
        save_current_prefs();
        s_dirty = true;
    }
}

void cyd_ui_start_calibration(void) {
    s_clock_mode = false;
    s_avatar_mode = false;
    s_avatar_drawn = false;
    s_image_mode = false;
    s_reader_mode = false;
    s_cal_step = 1;
    s_dirty = true;
}

void cyd_ui_enter_clock(bool enter) {
    s_clock_mode = enter;
    if (enter) { s_avatar_mode = false; s_avatar_drawn = false; s_image_mode = false; s_reader_mode = false; }
    else touch_activity();
    s_dirty = true;
}

void cyd_ui_enter_avatar(bool enter) {
    if (enter) release_sketch_buf();
    s_avatar_mode = enter;
    s_avatar_drawn = false;
    if (enter) {
        s_clock_mode = false;
        s_image_mode = false;
        s_reader_mode = false;
        cyd_avatar_info_t av;
        cyd_avatar_get_info(&av);
        if (av.state == CYD_AVATAR_NONE || av.state == CYD_AVATAR_ERROR) {
            cyd_avatar_fetch_async(true);
        }
    }
    touch_activity();
    s_dirty = true;
}

void cyd_ui_request_redraw(void) {
    s_dirty = true;
}

const char *cyd_ui_get_view_name(void) {
    if (s_avatar_mode) return "Avatar";
    if (s_clock_mode)  return "Clock";
    switch (s_tab) {
    case CYD_TAB_CARD: return "Card";
    case CYD_TAB_DRAW: return "Draw";
    case CYD_TAB_SYS:  return "Sys";
    default:           return "Deck";
    }
}

const char *cyd_ui_get_muse_status_str(void) {
    if (s_ui_chat.state == CYD_CHAT_THINKING || s_ui_chat.state == CYD_CHAT_SENDING) return "THINKING";
    if (s_ui_chat.state == CYD_CHAT_RECORDING) return "RECORDING";
    const char *lbl = "BOOT";
    uint16_t col;
    uint8_t r, g, b;
    cyd_led_pattern_t pat;
    link_state_visual(s_link_state, &lbl, &col, &r, &g, &b, &pat);
    return lbl;
}

/* ---- Meta Muse SDK led_status.h Implementation ---- */

bool led_status_init(void) {
    cyd_prefs_t prefs;
    cyd_prefs_load(&prefs);

    esp_err_t err = init_ili9341_panel(&prefs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CYD ILI9341 init failed: %s", esp_err_to_name(err));
        return false;
    }

    cyd_hw_init();
    if (prefs.bl_auto) cyd_hw_set_auto_backlight(true);
    else cyd_hw_set_backlight_pct(prefs.bl_pct);
    if (prefs.cal_valid) {
        cyd_hw_set_touch_cal(prefs.cal_x_min, prefs.cal_x_max,
                             prefs.cal_y_min, prefs.cal_y_max, prefs.cal_swap_xy);
    }

    cyd_sd_init();
    cyd_avatar_init();
    cyd_audio_init();
    cyd_audio_set_volume(prefs.volume);
    cyd_chat_init();
    cyd_mqtt_init();
    cyd_sd_load_deck(s_buttons);

    xTaskCreate(ui_task, "cyd_ui", 4608, NULL, 4, NULL);
    ESP_LOGI(TAG, "CYD Desk Command Deck v2 ready (320x240, RGB=%s, rot180=%d, inv=%d)",
             s_bgr ? "BGR" : "RGB", s_rot180, s_invert);
    return true;
}

void led_status_set_state(led_state_t state) {
    s_link_state = state;
    if (state == LED_STATE_WIFI_CONNECTED || state == LED_STATE_WS_CONNECTED) {
        maybe_start_sntp();
    }
    const char *lbl;
    uint16_t col;
    uint8_t r, g, b;
    cyd_led_pattern_t pat;
    link_state_visual(state, &lbl, &col, &r, &g, &b, &pat);
    cyd_hw_led_set_auto_color(r, g, b, pat);
    cyd_mqtt_notify_state_changed();
    s_dirty = true;
}

void led_status_set_title(const char *title) {
    strlcpy(s_agent_name, (title && title[0]) ? title : "Muse", sizeof(s_agent_name));
    s_dirty = true;
}

bool led_status_display_info(int *width, int *height) {
    if (width) *width = SCR_W;
    if (height) *height = SCR_H;
    return s_panel != NULL;
}

int led_status_display_bits(void) {
    return 16;
}

bool led_status_display_round(void) {
    return false;
}

bool led_status_draw_rect(int x, int y, int w, int h, const uint16_t *pixels) {
    if (!s_panel || !pixels || w <= 0 || h <= 0) return false;
    if (x < 0 || y < 0 || x + w > SCR_W || y + h > SCR_H) return false;
    xSemaphoreTake(s_lcd_lock, portMAX_DELAY);
    if (!s_image_mode) {
        s_image_mode = true;
        s_clock_mode = false;
        s_reader_mode = false;
        fill_rect(0, 0, SCR_W, SCR_H, 0x0000);
    }
    int max_rows = (SCR_W * STRIPE_H) / w;
    if (max_rows < 1) max_rows = 1;
    int done = 0;
    while (done < h) {
        int rows = h - done;
        if (rows > max_rows) rows = max_rows;
        memcpy(s_stripe, pixels + done * w, (size_t)(w * rows) * sizeof(uint16_t));
        lcd_blit(x, y + done, x + w, y + done + rows, s_stripe);
        done += rows;
    }
    xSemaphoreGive(s_lcd_lock);
    return true;
}

void led_status_draw_done(void) {}

void led_status_show_animation(void) {
    s_image_mode = false;
    touch_activity();
    s_dirty = true;
}

void led_status_set_voice(led_voice_t voice) { (void)voice; }
void led_status_set_level(float level) { (void)level; }
void led_status_show_volume(int percent) {
    cyd_audio_set_volume(percent);
    save_current_prefs();
}
void led_status_set_bench(bool on) { (void)on; }

void cyd_deck_on_session_ready(bool connected) {
    if (connected && !s_avatar_auto_fetched) {
        s_avatar_auto_fetched = true;
        cyd_avatar_fetch_async(false);
    }
    s_dirty = true;
}

void cyd_deck_set_node_id(const char *node_id) {
    cyd_chat_set_node_id(node_id);
    cyd_mqtt_set_node_id(node_id);
}
