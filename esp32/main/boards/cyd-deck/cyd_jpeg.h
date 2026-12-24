#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*cyd_jpeg_blit_cb_t)(int x, int y, int w, int h, const uint16_t *be565_pixels, void *ctx);

/* Decode and render a baseline JPEG from /sdcard/<sd_rel_path> centered on the 320x240 TFT.
 * Uses ESP32 ROM TJpgDec (only 3.1 KB temporary RAM). */
bool cyd_jpeg_draw_sd(const char *sd_rel_path, char *err_buf, size_t err_cap);

/* Decode and render a baseline JPEG from /sdcard/<sd_rel_path> into viewport (vx, vy, vw, vh).
 * Streams directly from SD using only 3.1 KB temp RAM (zero permanent SRAM!). */
bool cyd_jpeg_draw_sd_viewport(const char *sd_rel_path,
                               int vx, int vy, int vw, int vh,
                               bool cover_crop,
                               cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx,
                               char *err_buf, size_t err_cap);

/* Decode and render a baseline JPEG from memory into viewport (vx, vy, vw, vh).
 * If cover_crop is true, picks a scale >= viewport (e.g. 256 -> 240 center-cropped) for full-bleed portraits.
 * If blit_cb is NULL, uses led_status_draw_rect(). */
bool cyd_jpeg_draw_mem(const uint8_t *jpg, size_t len,
                       int vx, int vy, int vw, int vh,
                       bool cover_crop,
                       cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx,
                       char *err_buf, size_t err_cap);

/* Cycle to the next .jpg in /sdcard/cyd/images/ and render it. Returns false if none found. */
bool cyd_jpeg_next_gallery(char *shown_name, size_t name_cap);

#ifdef __cplusplus
}
#endif
