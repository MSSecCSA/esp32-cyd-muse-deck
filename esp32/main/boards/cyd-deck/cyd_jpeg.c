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
 * Baseline JPEG Viewer using ESP32 ROM TJpgDec (0 KB flash, 3.1 KB temp RAM)
 * Supports both MicroSD files and in-memory Muse avatar portraits with viewport clipping.
 */

#include "cyd_jpeg.h"
#include "cyd_sd.h"
#include "led_status.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "rom/tjpgd.h"

static const char *TAG = "cyd.jpeg";

#define JPEG_POOL_BYTES 3100
#define JPEG_MCU_PIXELS (16 * 16)

typedef struct {
    FILE *f;
    const uint8_t *mem;
    size_t mem_len;
    size_t mem_pos;
    int vx, vy, vw, vh;
    int x0, y0;
    cyd_jpeg_blit_cb_t blit_cb;
    void *cb_ctx;
    uint16_t mcu[JPEG_MCU_PIXELS];
} jpg_ctx_t;

static UINT jpg_in_file(JDEC *jd, BYTE *buf, UINT len) {
    jpg_ctx_t *ctx = (jpg_ctx_t *)jd->device;
    if (buf) {
        return (UINT)fread(buf, 1, len, ctx->f);
    }
    return (fseek(ctx->f, (long)len, SEEK_CUR) == 0) ? len : 0;
}

static UINT jpg_in_mem(JDEC *jd, BYTE *buf, UINT len) {
    jpg_ctx_t *ctx = (jpg_ctx_t *)jd->device;
    size_t rem = (ctx->mem_pos < ctx->mem_len) ? (ctx->mem_len - ctx->mem_pos) : 0;
    size_t take = (len < rem) ? len : rem;
    if (buf && take > 0) {
        memcpy(buf, ctx->mem + ctx->mem_pos, take);
    }
    ctx->mem_pos += take;
    return (UINT)take;
}

static UINT jpg_out_clipped(JDEC *jd, void *bitmap, JRECT *rect) {
    jpg_ctx_t *ctx = (jpg_ctx_t *)jd->device;
    int bw = rect->right - rect->left + 1;
    int bh = rect->bottom - rect->top + 1;
    if (bw <= 0 || bh <= 0 || bw * bh > JPEG_MCU_PIXELS) return 0;

    int dx = ctx->x0 + rect->left;
    int dy = ctx->y0 + rect->top;

    /* Clip MCU block cleanly against viewport (vx, vy, vw, vh) */
    int cx1 = dx < ctx->vx ? ctx->vx : dx;
    int cy1 = dy < ctx->vy ? ctx->vy : dy;
    int cx2 = (dx + bw) > (ctx->vx + ctx->vw) ? (ctx->vx + ctx->vw) : (dx + bw);
    int cy2 = (dy + bh) > (ctx->vy + ctx->vh) ? (ctx->vy + ctx->vh) : (dy + bh);
    if (cx2 <= cx1 || cy2 <= cy1) return 1; /* outside viewport, skip */

    int cw = cx2 - cx1;
    int ch = cy2 - cy1;
    int sx0 = cx1 - dx;
    int sy0 = cy1 - dy;

    const uint8_t *rgb = (const uint8_t *)bitmap;
    int out_i = 0;
    for (int row = 0; row < ch; row++) {
        const uint8_t *src = rgb + ((sy0 + row) * bw + sx0) * 3;
        for (int col = 0; col < cw; col++, src += 3) {
            uint16_t px = (uint16_t)(((src[0] & 0xF8) << 8) | ((src[1] & 0xFC) << 3) | (src[2] >> 3));
            ctx->mcu[out_i++] = (uint16_t)((px >> 8) | (px << 8));
        }
    }

    if (ctx->blit_cb) {
        return ctx->blit_cb(cx1, cy1, cw, ch, ctx->mcu, ctx->cb_ctx) ? 1 : 0;
    }
    return led_status_draw_rect(cx1, cy1, cw, ch, ctx->mcu) ? 1 : 0;
}

static bool run_jpeg_decode(jpg_ctx_t *ctx, UINT (*in_fn)(JDEC *, BYTE *, UINT),
                            bool cover_crop, char *err_buf, size_t err_cap) {
    void *pool = malloc(JPEG_POOL_BYTES);
    if (!pool) {
        if (err_buf) snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    JDEC jd = {0};
    JRESULT rc = jd_prepare(&jd, in_fn, pool, JPEG_POOL_BYTES, ctx);
    bool ok = false;
    if (rc == JDR_OK) {
        uint8_t scale = 0;
        if (cover_crop) {
            /* Pick largest 1/(1<<scale) that still fills (or closely matches) viewport,
             * e.g., 256x256 -> 1:1 cropped to 240x240, 512x512 -> 1/2 (256x256) cropped to 240x240 */
            while (scale < 3 &&
                   ((int)(jd.width >> (scale + 1)) >= ctx->vw &&
                    (int)(jd.height >> (scale + 1)) >= ctx->vh)) {
                scale++;
            }
        } else {
            while (scale < 3 &&
                   ((int)(jd.width >> scale) > ctx->vw || (int)(jd.height >> scale) > ctx->vh)) {
                scale++;
            }
        }
        int w = (int)(jd.width >> scale);
        int h = (int)(jd.height >> scale);
        ctx->x0 = ctx->vx + (ctx->vw - w) / 2;
        ctx->y0 = ctx->vy + (ctx->vh - h) / 2;
        rc = jd_decomp(&jd, jpg_out_clipped, scale);
        ok = (rc == JDR_OK);
        if (ok) {
            ESP_LOGI(TAG, "Decoded JPEG %ux%u -> %dx%d (scale 1/%d) into %dx%d",
                     (unsigned)jd.width, (unsigned)jd.height, w, h, 1 << scale, ctx->vw, ctx->vh);
        }
    }
    if (!ok && err_buf && !err_buf[0]) {
        snprintf(err_buf, err_cap,
                 rc == JDR_FMT3 ? "Use baseline JPEG (not progressive)" : "JPEG decode error (%d)",
                 (int)rc);
    }

    free(pool);
    return ok;
}

bool cyd_jpeg_draw_mem(const uint8_t *jpg, size_t len,
                       int vx, int vy, int vw, int vh,
                       bool cover_crop,
                       cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx,
                       char *err_buf, size_t err_cap) {
    if (!jpg || len < 32 || vw <= 0 || vh <= 0) {
        if (err_buf) snprintf(err_buf, err_cap, "Invalid JPEG buffer");
        return false;
    }
    jpg_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        if (err_buf) snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }
    ctx->mem = jpg;
    ctx->mem_len = len;
    ctx->vx = vx;
    ctx->vy = vy;
    ctx->vw = vw;
    ctx->vh = vh;
    ctx->blit_cb = blit_cb;
    ctx->cb_ctx = cb_ctx;

    bool ok = run_jpeg_decode(ctx, jpg_in_mem, cover_crop, err_buf, err_cap);
    free(ctx);
    return ok;
}

bool cyd_jpeg_draw_sd_viewport(const char *sd_rel_path,
                               int vx, int vy, int vw, int vh,
                               bool cover_crop,
                               cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx,
                               char *err_buf, size_t err_cap) {
    char full[160];
    if (!cyd_sd_safe_path(sd_rel_path, full, sizeof(full))) {
        if (err_buf) snprintf(err_buf, err_cap, "Invalid SD path");
        return false;
    }

    FILE *f = fopen(full, "rb");
    if (!f) {
        if (err_buf) snprintf(err_buf, err_cap, "File not found on SD");
        return false;
    }

    jpg_ctx_t *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) {
        fclose(f);
        if (err_buf) snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    ctx->f = f;
    ctx->vx = vx;
    ctx->vy = vy;
    ctx->vw = vw;
    ctx->vh = vh;
    ctx->blit_cb = blit_cb;
    ctx->cb_ctx = cb_ctx;

    bool ok = run_jpeg_decode(ctx, jpg_in_file, cover_crop, err_buf, err_cap);
    if (ok && !blit_cb) led_status_draw_done();

    fclose(f);
    free(ctx);
    return ok;
}

bool cyd_jpeg_draw_sd(const char *sd_rel_path, char *err_buf, size_t err_cap) {
    int scr_w = 320, scr_h = 240;
    led_status_display_info(&scr_w, &scr_h);
    return cyd_jpeg_draw_sd_viewport(sd_rel_path, 0, 0, scr_w, scr_h, false, NULL, NULL, err_buf, err_cap);
}

static int s_gallery_idx = 0;

bool cyd_jpeg_next_gallery(char *shown_name, size_t name_cap) {
    char dir_path[128];
    if (!cyd_sd_safe_path("cyd/images", dir_path, sizeof(dir_path))) return false;
    DIR *d = opendir(dir_path);
    if (!d) return false;

    char names[16][64];
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && count < 16) {
        const char *ext = strrchr(ent->d_name, '.');
        if (ext && (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0)) {
            strlcpy(names[count++], ent->d_name, sizeof(names[0]));
        }
    }
    closedir(d);
    if (count == 0) return false;

    int pick = s_gallery_idx % count;
    s_gallery_idx = (pick + 1) % count;

    char rel[100];
    snprintf(rel, sizeof(rel), "cyd/images/%s", names[pick]);
    if (shown_name && name_cap) strlcpy(shown_name, names[pick], name_cap);
    return cyd_jpeg_draw_sd(rel, NULL, 0);
}
