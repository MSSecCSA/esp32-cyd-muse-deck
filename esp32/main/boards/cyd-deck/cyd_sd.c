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
 * CYD MicroSD Card Vault (/sdcard on SPI3_HOST VSPI: SCK=18, MOSI=23, MISO=19, CS=5)
 *
 * Capabilities:
 *  - FAT32 mount + capacity/free-space reporting
 *  - Persistent macro deck config (/sdcard/cyd/deck.json) & chat history (/sdcard/cyd/chat_log.txt)
 *  - Bidirectional Muse VM sync over Link's Noise session (GET /fs/raw/... & POST /fs/upload)
 *  - Direct USB serial console file tools (>sd.info, >sd.ls, >sd.cat, >sd.rm, >sd.write_b64, >sd.append_b64)
 */

#include "cyd_sd.h"
#include "cyd_ui.h"
#include "noise_control.h"
#include "vm_file_path.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "sdmmc_cmd.h"

static const char *TAG = "cyd.sd";

#define PIN_SD_MISO  19
#define PIN_SD_MOSI  23
#define PIN_SD_CLK   18
#define PIN_SD_CS    5

static sdmmc_card_t *s_card;
static bool s_mounted;
static SemaphoreHandle_t s_sd_lock;

static const cyd_deck_button_t s_default_deck[CYD_DECK_MAX_BUTTONS] = {
    { "BRIEFING",   "Give me a concise 3-bullet briefing for right now.", 0x05BF, false, false },
    { "FOCUS 25m",  "",                                                    0xC186, false, true  },
    { "WEATHER",    "What is the weather like right now? Answer in 2 short lines.", 0x2589, false, false },
    { "CHECK-IN",   "Quick status check: any reminders or urgent tasks for me?", 0x927C, false, false },
    { "HOLD TALK",  "",                                                    0xD2A0, true,  false },
    { "IDEAS",      "Give me one sharp, inspiring creative or tech idea in 2 sentences.", 0x0515, false, false },
};

static void ensure_dir(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        (void)mkdir(path, 0775);
    }
}

bool cyd_sd_safe_path(const char *rel_path, char *out, size_t cap) {
    if (!rel_path || !out || cap < 16) return false;
    while (*rel_path == '/') rel_path++;
    if (strstr(rel_path, "..") != NULL) return false;
    int n;
    if (!rel_path[0] || strcmp(rel_path, ".") == 0) {
        n = snprintf(out, cap, "%s", CYD_SD_MOUNT_POINT);
    } else {
        n = snprintf(out, cap, "%s/%s", CYD_SD_MOUNT_POINT, rel_path);
    }
    return n > 0 && (size_t)n < cap;
}

bool cyd_sd_init(void) {
    if (!s_sd_lock) s_sd_lock = xSemaphoreCreateMutex();
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = PIN_SD_MOSI,
        .miso_io_num = PIN_SD_MISO,
        .sclk_io_num = PIN_SD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };

    esp_err_t err = spi_bus_initialize(SPI3_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "VSPI bus init failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_sd_lock);
        return false;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI3_HOST;
    host.max_freq_khz = 16000; /* rock-solid on CYD PCB traces */

    sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_cfg.gpio_cs = PIN_SD_CS;
    slot_cfg.host_id = SPI3_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = 5,
        .allocation_unit_size = 16 * 1024,
    };

    err = esp_vfs_fat_sdspi_mount(CYD_SD_MOUNT_POINT, &host, &slot_cfg, &mount_cfg, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "MicroSD not mounted (%s) — continuing without SD card", esp_err_to_name(err));
        s_mounted = false;
        xSemaphoreGive(s_sd_lock);
        return false;
    }

    s_mounted = true;
    uint64_t total_b = 0, free_b = 0;
    esp_vfs_fat_info(CYD_SD_MOUNT_POINT, &total_b, &free_b);
    ESP_LOGI(TAG, "MicroSD mounted at %s: name='%s' total=%uMB free=%uMB",
             CYD_SD_MOUNT_POINT, s_card->cid.name,
             (unsigned)(total_b / (1024 * 1024)), (unsigned)(free_b / (1024 * 1024)));

    ensure_dir(CYD_SD_MOUNT_POINT "/cyd");
    ensure_dir(CYD_SD_MOUNT_POINT "/cyd/images");
    ensure_dir(CYD_SD_MOUNT_POINT "/cyd/audio");
    xSemaphoreGive(s_sd_lock);

    /* Ensure default deck.json exists */
    struct stat st;
    if (stat(CYD_SD_MOUNT_POINT "/cyd/deck.json", &st) != 0) {
        cyd_sd_save_deck(s_default_deck);
    }
    return true;
}

void cyd_sd_get_info(cyd_sd_info_t *out) {
    memset(out, 0, sizeof(*out));
    if (!s_sd_lock) return;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    out->mounted = s_mounted;
    if (s_mounted && s_card) {
        strlcpy(out->card_name, s_card->cid.name, sizeof(out->card_name));
        uint64_t total_b = 0, free_b = 0;
        if (esp_vfs_fat_info(CYD_SD_MOUNT_POINT, &total_b, &free_b) == ESP_OK) {
            out->total_mb = (uint32_t)(total_b / (1024 * 1024));
            out->free_mb = (uint32_t)(free_b / (1024 * 1024));
        }
    }
    xSemaphoreGive(s_sd_lock);
}

cJSON *cyd_sd_list_json(const char *rel_dir) {
    cJSON *arr = cJSON_CreateArray();
    if (!s_mounted || !arr) return arr;
    char full[128];
    if (!cyd_sd_safe_path(rel_dir ? rel_dir : "", full, sizeof(full))) return arr;

    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    DIR *d = opendir(full);
    if (d) {
        struct dirent *ent;
        int count = 0;
        while ((ent = readdir(d)) != NULL && count < 64) {
            if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", ent->d_name);
            char child[400];
            snprintf(child, sizeof(child), "%s/%s", full, ent->d_name);
            struct stat st;
            if (stat(child, &st) == 0) {
                cJSON_AddBoolToObject(item, "dir", S_ISDIR(st.st_mode));
                cJSON_AddNumberToObject(item, "bytes", (double)st.st_size);
            }
            cJSON_AddItemToArray(arr, item);
            count++;
        }
        closedir(d);
    }
    xSemaphoreGive(s_sd_lock);
    return arr;
}

static void ensure_parent_dirs(const char *full_path) {
    char tmp[160];
    strlcpy(tmp, full_path, sizeof(tmp));
    char *p = tmp + strlen(CYD_SD_MOUNT_POINT) + 1;
    while ((p = strchr(p, '/')) != NULL) {
        *p = '\0';
        ensure_dir(tmp);
        *p = '/';
        p++;
    }
}

bool cyd_sd_write_bytes(const char *rel_path, const uint8_t *data, size_t len, bool append) {
    if (!s_mounted) return false;
    char full[160];
    if (!cyd_sd_safe_path(rel_path, full, sizeof(full))) return false;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    ensure_parent_dirs(full);
    FILE *f = fopen(full, append ? "ab" : "wb");
    bool ok = false;
    if (f) {
        ok = (len == 0) || (fwrite(data, 1, len, f) == len);
        fclose(f);
    }
    xSemaphoreGive(s_sd_lock);
    return ok;
}

bool cyd_sd_delete(const char *rel_path) {
    if (!s_mounted) return false;
    char full[160];
    if (!cyd_sd_safe_path(rel_path, full, sizeof(full))) return false;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    bool ok = (remove(full) == 0);
    xSemaphoreGive(s_sd_lock);
    return ok;
}

void cyd_sd_append_chat_log(const char *role, const char *text) {
    if (!s_mounted || !role || !text || !text[0]) return;
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    FILE *f = fopen(CYD_SD_MOUNT_POINT "/cyd/chat_log.txt", "a");
    if (f) {
        fprintf(f, "[%s] %s\n", role, text);
        fclose(f);
    }
    xSemaphoreGive(s_sd_lock);
}

void cyd_sd_load_deck(cyd_deck_button_t buttons[CYD_DECK_MAX_BUTTONS]) {
    memcpy(buttons, s_default_deck, sizeof(s_default_deck));
    if (!s_mounted) return;

    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    FILE *f = fopen(CYD_SD_MOUNT_POINT "/cyd/deck.json", "rb");
    if (!f) {
        xSemaphoreGive(s_sd_lock);
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 4096) {
        fclose(f);
        xSemaphoreGive(s_sd_lock);
        return;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        xSemaphoreGive(s_sd_lock);
        return;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    xSemaphoreGive(s_sd_lock);
    buf[got] = '\0';

    cJSON *root = cJSON_Parse(buf);
    free(buf);
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return;
    }
    int idx = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, root) {
        if (idx >= CYD_DECK_MAX_BUTTONS) break;
        const char *lbl = cJSON_GetStringValue(cJSON_GetObjectItem(item, "label"));
        const char *prm = cJSON_GetStringValue(cJSON_GetObjectItem(item, "prompt"));
        const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(item, "color"));
        cJSON *ptt = cJSON_GetObjectItem(item, "ptt");
        cJSON *tmr = cJSON_GetObjectItem(item, "timer");
        if (lbl && lbl[0]) strlcpy(buttons[idx].label, lbl, sizeof(buttons[idx].label));
        if (prm) strlcpy(buttons[idx].prompt, prm, sizeof(buttons[idx].prompt));
        if (col && col[0]) buttons[idx].color565 = cyd_color_from_str(col, buttons[idx].color565);
        if (cJSON_IsBool(ptt)) buttons[idx].is_ptt = cJSON_IsTrue(ptt);
        if (cJSON_IsBool(tmr)) buttons[idx].is_timer = cJSON_IsTrue(tmr);
        idx++;
    }
    cJSON_Delete(root);
}

bool cyd_sd_save_deck(const cyd_deck_button_t buttons[CYD_DECK_MAX_BUTTONS]) {
    if (!s_mounted) return false;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return false;
    for (int i = 0; i < CYD_DECK_MAX_BUTTONS; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "label", buttons[i].label);
        cJSON_AddStringToObject(o, "prompt", buttons[i].prompt);
        char hex[8];
        uint16_t c = buttons[i].color565;
        uint8_t r = (uint8_t)(((c >> 11) & 0x1F) * 255 / 31);
        uint8_t g = (uint8_t)(((c >> 5) & 0x3F) * 255 / 63);
        uint8_t b = (uint8_t)((c & 0x1F) * 255 / 31);
        snprintf(hex, sizeof(hex), "#%02x%02x%02x", r, g, b);
        cJSON_AddStringToObject(o, "color", hex);
        if (buttons[i].is_ptt) cJSON_AddBoolToObject(o, "ptt", true);
        if (buttons[i].is_timer) cJSON_AddBoolToObject(o, "timer", true);
        cJSON_AddItemToArray(arr, o);
    }
    char *txt = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    if (!txt) return false;
    bool ok = cyd_sd_write_bytes("cyd/deck.json", (const uint8_t *)txt, strlen(txt), false);
    cJSON_free(txt);
    return ok;
}

/* ---- Muse VM <-> MicroSD sync over Link's Noise session ---- */

typedef struct {
    SemaphoreHandle_t done_sem;
    int status;
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool finished;
} vm_sync_ctx_t;

static void vm_sync_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    vm_sync_ctx_t *c = (vm_sync_ctx_t *)ctx;
    if (status != 0) c->status = status;
    if (data && len && c->buf) {
        size_t take = (c->len + len <= c->cap) ? len : (c->cap > c->len ? c->cap - c->len : 0);
        if (take) {
            memcpy(c->buf + c->len, data, take);
            c->len += take;
        }
    }
    if (end || status < 0) {
        c->finished = true;
        xSemaphoreGive(c->done_sem);
    }
}

bool cyd_sd_sync_from_vm(const char *vm_path, const char *sd_rel_path,
                         size_t *out_bytes, char *err_buf, size_t err_cap) {
    if (out_bytes) *out_bytes = 0;
    if (!s_mounted) {
        snprintf(err_buf, err_cap, "MicroSD not mounted");
        return false;
    }
    char full[160];
    if (!cyd_sd_safe_path(sd_rel_path, full, sizeof(full))) {
        snprintf(err_buf, err_cap, "Invalid SD path");
        return false;
    }
    char *req_path = vm_file_request_path(vm_path);
    if (!req_path) {
        snprintf(err_buf, err_cap, "Invalid VM path");
        return false;
    }

    size_t chunk = noise_ctrl_req_max_body();
    if (chunk > 4096) chunk = 4096;
    if (chunk < 1024) chunk = 1024;
    uint8_t *buf = malloc(chunk);
    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    if (!buf || !sem) {
        free(req_path); free(buf); if (sem) vSemaphoreDelete(sem);
        snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    ensure_parent_dirs(full);
    FILE *f = fopen(full, "wb");
    xSemaphoreGive(s_sd_lock);
    if (!f) {
        free(req_path); free(buf); vSemaphoreDelete(sem);
        snprintf(err_buf, err_cap, "Cannot open SD file for write");
        return false;
    }

    size_t offset = 0;
    bool ok = true;
    while (ok) {
        vm_sync_ctx_t ctx = { .done_sem = sem, .buf = buf, .cap = chunk };
        char range_hdr[48];
        snprintf(range_hdr, sizeof(range_hdr), "bytes=%u-%u",
                 (unsigned)offset, (unsigned)(offset + chunk - 1));
        const char *hdrs[] = { "Range", range_hdr, NULL };
        int64_t id = noise_ctrl_req_open("GET", req_path, hdrs, true, vm_sync_cb, &ctx);
        if (!id) {
            snprintf(err_buf, err_cap, "Muse session not ready");
            ok = false;
            break;
        }
        if (xSemaphoreTake(sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
            noise_ctrl_req_cancel(id);
            snprintf(err_buf, err_cap, "Timed out waiting for VM");
            ok = false;
            break;
        }
        if (ctx.status == 416 && offset > 0) {
            break; /* EOF reached cleanly */
        }
        if (ctx.status != 200 && ctx.status != 206) {
            snprintf(err_buf, err_cap, "VM HTTP %d", ctx.status);
            ok = false;
            break;
        }
        if (ctx.len > 0) {
            xSemaphoreTake(s_sd_lock, portMAX_DELAY);
            size_t wr = fwrite(buf, 1, ctx.len, f);
            xSemaphoreGive(s_sd_lock);
            if (wr != ctx.len) {
                snprintf(err_buf, err_cap, "SD write failed");
                ok = false;
                break;
            }
            offset += ctx.len;
        }
        if (ctx.status == 200 || ctx.len < chunk) {
            break; /* complete */
        }
    }

    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    fclose(f);
    xSemaphoreGive(s_sd_lock);
    free(req_path);
    free(buf);
    vSemaphoreDelete(sem);
    if (out_bytes) *out_bytes = offset;
    return ok;
}

bool cyd_sd_upload_to_vm(const char *sd_rel_path, const char *vm_path,
                         bool overwrite, size_t *out_bytes,
                         char *err_buf, size_t err_cap) {
    if (out_bytes) *out_bytes = 0;
    if (!s_mounted) {
        snprintf(err_buf, err_cap, "MicroSD not mounted");
        return false;
    }
    char full[160];
    if (!cyd_sd_safe_path(sd_rel_path, full, sizeof(full))) {
        snprintf(err_buf, err_cap, "Invalid SD path");
        return false;
    }
    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    FILE *f = fopen(full, "rb");
    xSemaphoreGive(s_sd_lock);
    if (!f) {
        snprintf(err_buf, err_cap, "SD file not found");
        return false;
    }

    static const char boundary[] = "----CydDeckUpload7f3a";
    char ctype[64];
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", boundary);
    const char *hdrs[] = { "Content-Type", ctype, NULL };

    SemaphoreHandle_t sem = xSemaphoreCreateBinary();
    uint8_t *buf = malloc(2048);
    if (!sem || !buf) {
        fclose(f); free(buf); if (sem) vSemaphoreDelete(sem);
        snprintf(err_buf, err_cap, "Out of memory");
        return false;
    }

    vm_sync_ctx_t ctx = { .done_sem = sem, .buf = NULL, .cap = 0 };
    int64_t id = noise_ctrl_req_open("POST", "/fs/upload", hdrs, false, vm_sync_cb, &ctx);
    if (!id) {
        fclose(f); free(buf); vSemaphoreDelete(sem);
        snprintf(err_buf, err_cap, "Muse session not ready");
        return false;
    }

    /* Extract filename for Content-Disposition */
    const char *fname = strrchr(vm_path, '/');
    fname = fname ? fname + 1 : vm_path;

    int hlen = snprintf((char *)buf, 2048,
        "--%s\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n%s\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"overwrite\"\r\n\r\n%s\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"create_parent\"\r\n\r\ntrue\r\n"
        "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n",
        boundary, vm_path, boundary, overwrite ? "true" : "false",
        boundary, boundary, fname);

    bool ok = hlen > 0 && hlen < 2048 &&
              noise_ctrl_req_send(id, buf, (size_t)hlen, false, 5000);

    size_t sent = 0;
    while (ok) {
        xSemaphoreTake(s_sd_lock, portMAX_DELAY);
        size_t got = fread(buf, 1, 1536, f);
        xSemaphoreGive(s_sd_lock);
        if (got == 0) break;
        if (!noise_ctrl_req_send(id, buf, got, false, 5000)) {
            ok = false;
            break;
        }
        sent += got;
    }

    xSemaphoreTake(s_sd_lock, portMAX_DELAY);
    fclose(f);
    xSemaphoreGive(s_sd_lock);

    if (ok) {
        int tlen = snprintf((char *)buf, 128, "\r\n--%s--\r\n", boundary);
        ok = noise_ctrl_req_send(id, buf, (size_t)tlen, true, 5000);
    }

    if (ok) {
        if (xSemaphoreTake(sem, pdMS_TO_TICKS(15000)) != pdTRUE) {
            noise_ctrl_req_cancel(id);
            snprintf(err_buf, err_cap, "Upload timed out");
            ok = false;
        } else if (ctx.status < 200 || ctx.status >= 300) {
            snprintf(err_buf, err_cap, "VM upload HTTP %d", ctx.status);
            ok = false;
        }
    } else {
        noise_ctrl_req_cancel(id);
        snprintf(err_buf, err_cap, "Stream send failed");
    }

    free(buf);
    vSemaphoreDelete(sem);
    if (out_bytes) *out_bytes = sent;
    return ok;
}

/* ---- Direct USB Serial Console SD Tools (>sd.*) ---- */

bool cyd_sd_console_command(const char *line) {
    if (strncmp(line, "sd.", 3) != 0) return false;

    if (strcmp(line, "sd.info") == 0) {
        cyd_sd_info_t info;
        cyd_sd_get_info(&info);
        printf("@sd.info {\"mounted\":%s,\"name\":\"%s\",\"total_mb\":%u,\"free_mb\":%u}\n",
               info.mounted ? "true" : "false", info.card_name,
               (unsigned)info.total_mb, (unsigned)info.free_mb);
        fflush(stdout);
        return true;
    }

    if (strcmp(line, "sd.format_fat32") == 0) {
        if (s_mounted) {
            printf("@sd.format already_mounted\n");
            fflush(stdout);
            return true;
        }
        xSemaphoreTake(s_sd_lock, portMAX_DELAY);
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SPI3_HOST;
        host.max_freq_khz = 16000;
        sdspi_device_config_t slot_cfg = SDSPI_DEVICE_CONFIG_DEFAULT();
        slot_cfg.gpio_cs = PIN_SD_CS;
        slot_cfg.host_id = SPI3_HOST;
        esp_vfs_fat_sdmmc_mount_config_t mcfg = {
            .format_if_mount_failed = true,
            .max_files = 5,
            .allocation_unit_size = 32 * 1024,
        };
        esp_err_t err = esp_vfs_fat_sdspi_mount(CYD_SD_MOUNT_POINT, &host, &slot_cfg, &mcfg, &s_card);
        if (err == ESP_OK) {
            s_mounted = true;
            ensure_dir(CYD_SD_MOUNT_POINT "/cyd");
            ensure_dir(CYD_SD_MOUNT_POINT "/cyd/images");
            ensure_dir(CYD_SD_MOUNT_POINT "/cyd/audio");
        }
        xSemaphoreGive(s_sd_lock);
        if (err == ESP_OK) {
            cyd_sd_save_deck(s_default_deck);
            cyd_ui_reload_deck();
            cyd_sd_info_t info;
            cyd_sd_get_info(&info);
            printf("@sd.format ok {\"name\":\"%s\",\"total_mb\":%u,\"free_mb\":%u}\n",
                   info.card_name, (unsigned)info.total_mb, (unsigned)info.free_mb);
        } else {
            printf("@sd.format error %s\n", esp_err_to_name(err));
        }
        fflush(stdout);
        return true;
    }

    if (strncmp(line, "sd.ls", 5) == 0) {
        const char *dir = (line[5] == '=' || line[5] == ' ') ? line + 6 : "";
        cJSON *arr = cyd_sd_list_json(dir);
        char *txt = arr ? cJSON_PrintUnformatted(arr) : NULL;
        printf("@sd.ls %s\n", txt ? txt : "[]");
        cJSON_free(txt);
        cJSON_Delete(arr);
        fflush(stdout);
        return true;
    }

    if (strncmp(line, "sd.rm=", 6) == 0) {
        bool ok = cyd_sd_delete(line + 6);
        printf("@sd.rm %s\n", ok ? "ok" : "error");
        fflush(stdout);
        return true;
    }

    if (strncmp(line, "sd.cat=", 7) == 0) {
        char full[160];
        if (!s_mounted || !cyd_sd_safe_path(line + 7, full, sizeof(full))) {
            printf("@sd.cat error\n");
            fflush(stdout);
            return true;
        }
        xSemaphoreTake(s_sd_lock, portMAX_DELAY);
        FILE *f = fopen(full, "rb");
        if (!f) {
            xSemaphoreGive(s_sd_lock);
            printf("@sd.cat error not_found\n");
            fflush(stdout);
            return true;
        }
        printf("@sd.cat.begin\n");
        static char cat_buf[256];
        size_t total = 0, got;
        while ((got = fread(cat_buf, 1, sizeof(cat_buf) - 1, f)) > 0 && total < 4096) {
            cat_buf[got] = '\0';
            fwrite(cat_buf, 1, got, stdout);
            total += got;
        }
        fclose(f);
        xSemaphoreGive(s_sd_lock);
        printf("\n@sd.cat.end %u\n", (unsigned)total);
        fflush(stdout);
        return true;
    }

    /* >sd.write_b64=<path>:<base64> or >sd.append_b64=<path>:<base64> */
    bool is_write = strncmp(line, "sd.write_b64=", 13) == 0;
    bool is_append = strncmp(line, "sd.append_b64=", 14) == 0;
    if (is_write || is_append) {
        const char *arg = line + (is_write ? 13 : 14);
        const char *colon = strchr(arg, ':');
        if (!colon || colon == arg) {
            printf("@sd.write error syntax\n");
            fflush(stdout);
            return true;
        }
        char rel[96];
        size_t plen = (size_t)(colon - arg);
        if (plen >= sizeof(rel)) plen = sizeof(rel) - 1;
        memcpy(rel, arg, plen);
        rel[plen] = '\0';

        const char *b64 = colon + 1;
        size_t b64_len = strlen(b64);
        static uint8_t dec[768];
        size_t out_len = 0;
        if (b64_len > 0 &&
            mbedtls_base64_decode(dec, sizeof(dec), &out_len,
                                  (const unsigned char *)b64, b64_len) != 0) {
            printf("@sd.write error base64\n");
            fflush(stdout);
            return true;
        }
        bool ok = cyd_sd_write_bytes(rel, dec, out_len, is_append);
        printf("@sd.write %s %u\n", ok ? "ok" : "error", (unsigned)out_len);
        fflush(stdout);
        return true;
    }

    return false;
}
