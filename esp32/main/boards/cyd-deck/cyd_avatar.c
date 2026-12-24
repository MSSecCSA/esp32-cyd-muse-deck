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
 * Muse Live Avatar Fetcher, Multi-Pose Manager & Authenticated Clip Exporter (Zero-PSRAM ESP32)
 *
 * - Streams Nyx's still JPEG from GET /api/gadget/identity directly to /sdcard/cyd/avatar.jpg
 *   (0 bytes permanent SRAM, preloads instantly on cold boot).
 * - Manages up to 6 pose JPEGs extracted from avatar.video_variants on /sdcard/cyd/poses/:
 *     idle.jpg, waking.jpg, working.jpg, making_something.jpg,
 *     waiting_for_subagents.jpg, milestone_level_up.jpg
 * - Auto-switches poses based on Muse activity (working during thinking/Focus Timer,
 *   milestone_level_up on timer completion, gentle periodic rotation while idle).
 * - Exposes authenticated USB console commands (>cyd.avatar_clips, >cyd.avatar_chunk=...)
 *   so tools/cyd_cli.py sync-poses can extract crisp 240x240 pose JPEGs using local ffmpeg
 *   without any credentials ever leaving the ESP32.
 */

#include "cyd_avatar.h"
#include "cyd_mqtt.h"
#include "cyd_sd.h"
#include "cyd_ui.h"
#include "noise_control.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "cyd.avatar";

#define AVATAR_ID_CAP       6144
#define AVATAR_CHUNK_BYTES  3072
#define AVATAR_SD_MAX_BYTES (128 * 1024)
#define AVATAR_RAM_CAP      20480
#define AVATAR_REQ_TIMEOUT  15000000LL
#define AVATAR_SD_REL       "cyd/avatar.jpg"
#define AVATAR_SD_TMP_REL   "cyd/avatar.tmp"
#define AVATAR_REV_REL      "cyd/avatar_rev.txt"
#define POSES_REV_REL       "cyd/poses_rev.txt"
#define POSE_ROTATE_US      (10LL * 60LL * 1000000LL) /* 10 min idle pose swap */
#define POSE_MANUAL_HOLD_US (10LL * 60LL * 1000000LL) /* Hold manual tap for 10 min */
#define AVATAR_POLL_US      (30LL * 60LL * 1000000LL) /* 30 min auto updated_ms check */

static const char *const k_pose_names[CYD_POSE_COUNT] = {
    "idle",
    "waking",
    "working",
    "making_something",
    "waiting_for_subagents",
    "milestone_level_up",
};

static const char *const k_pose_badges[CYD_POSE_COUNT] = {
    "IDLE",
    "WAKE",
    "WORK",
    "MAKE",
    "WAIT",
    "LVL!",
};

enum {
    POSE_IDLE = 0,
    POSE_WAKING = 1,
    POSE_WORKING = 2,
    POSE_MAKING = 3,
    POSE_WAITING = 4,
    POSE_LEVELUP = 5,
};

static SemaphoreHandle_t s_lock;
static cyd_avatar_state_t s_state = CYD_AVATAR_NONE;
static char s_status_msg[48] = "Not synced";
static char s_agent_name[48] = "";
static uint8_t *s_jpg_buf = NULL;
static size_t s_jpg_len = 0;
static bool s_sd_cached = false;
static uint32_t s_sd_bytes = 0;
static volatile bool s_worker_running = false;
static volatile bool s_show_after_fetch = false;
static volatile bool s_force_download = false;

/* Revision tracking (result.updated_ms from /api/gadget/identity) */
static char s_avatar_rev[24] = "";
static char s_poses_rev[24] = "";
static int64_t s_last_poll_us = 0;

static void read_rev_file(const char *rel, char *out, size_t cap) {
    out[0] = '\0';
    char full[128];
    if (!cyd_sd_safe_path(rel, full, sizeof(full))) return;
    FILE *f = fopen(full, "rb");
    if (!f) return;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
}

static void write_rev_file(const char *rel, const char *rev) {
    if (!rev || !rev[0]) return;
    cyd_sd_write_bytes(rel, (const uint8_t *)rev, strlen(rev), false);
}

static void parse_updated_ms(const cJSON *res, char *out, size_t cap) {
    out[0] = '\0';
    const cJSON *u = cJSON_GetObjectItemCaseSensitive(res, "updated_ms");
    if (!cJSON_IsNumber(u) || u->valuedouble <= 0) return;
    uint64_t v = (uint64_t)u->valuedouble;
    snprintf(out, cap, "%llu", (unsigned long long)v);
}

static bool poses_are_stale_locked(void) {
    return s_avatar_rev[0] && s_poses_rev[0] && strcmp(s_avatar_rev, s_poses_rev) != 0;
}

/* Multi-pose state */
static uint8_t s_poses_mask = 0;      /* Bit i set if /sdcard/cyd/poses/<name>.jpg exists */
static bool s_auto_pose = true;       /* True = auto-react + idle rotate */
static int s_active_pose_idx = -1;    /* -1 = portrait (/sdcard/cyd/avatar.jpg), 0..5 = k_pose_names */
static int s_rot_cursor = 0;
static int64_t s_last_rotate_us = 0;
static int64_t s_manual_until_us = 0; /* If > now, temporary hold after manual POSE tap */

/* Cached video_variants URLs populated by >cyd.avatar_clips (dynamically allocated on demand) */
static char (*s_clip_urls)[280] = NULL;
static uint8_t s_clip_mask = 0;

/* ---- Synchronous Gadget API GET helper ---- */

typedef struct {
    SemaphoreHandle_t done;
    int status;
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
    int64_t total_len;
    unsigned retry_after;
} gadget_req_t;

static void on_req_hdr(void *ctx, const char *name, size_t nlen, const char *val, size_t vlen) {
    gadget_req_t *r = (gadget_req_t *)ctx;
    if (!r || !name || !val) return;
    if (nlen == 13 && strncasecmp(name, "content-range", 13) == 0) {
        char tmp[64];
        size_t copy = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
        memcpy(tmp, val, copy);
        tmp[copy] = '\0';
        const char *slash = strchr(tmp, '/');
        if (slash && slash[1] && slash[1] != '*') {
            r->total_len = strtoll(slash + 1, NULL, 10);
        }
    } else if (nlen == 11 && strncasecmp(name, "retry-after", 11) == 0) {
        char tmp[16];
        size_t copy = vlen < sizeof(tmp) - 1 ? vlen : sizeof(tmp) - 1;
        memcpy(tmp, val, copy);
        tmp[copy] = '\0';
        unsigned sec = (unsigned)atoi(tmp);
        if (sec > 0 && sec <= 30) r->retry_after = sec;
    }
}

static void on_req_data(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    gadget_req_t *r = (gadget_req_t *)ctx;
    if (!r) return;
    if (status) r->status = status;
    if (data && len > 0) {
        if (r->len + len <= r->cap) {
            memcpy(r->buf + r->len, data, len);
            r->len += len;
        } else {
            r->overflow = true;
        }
    }
    if (end || status < 0) {
        xSemaphoreGive(r->done);
    }
}

static int gadget_api_get(const char *path, const char *range_hdr,
                          uint8_t *buf, size_t cap,
                          size_t *out_len, int64_t *out_total, unsigned *out_retry_after) {
    gadget_req_t *r = calloc(1, sizeof(*r));
    if (!r) return -1;
    r->done = xSemaphoreCreateBinary();
    r->buf = buf;
    r->cap = cap;
    r->total_len = -1;
    if (!r->done) {
        free(r);
        return -1;
    }

    const char *hdrs[3] = {NULL, NULL, NULL};
    if (range_hdr && range_hdr[0]) {
        hdrs[0] = "Range";
        hdrs[1] = range_hdr;
    }

    int64_t id = noise_ctrl_req_open_gadget_api_hdr(
        "GET", path, range_hdr ? hdrs : NULL, true, on_req_data, on_req_hdr, r);
    if (id <= 0) {
        vSemaphoreDelete(r->done);
        free(r);
        return -2;
    }

    bool got = (xSemaphoreTake(r->done, pdMS_TO_TICKS(AVATAR_REQ_TIMEOUT / 1000)) == pdTRUE);
    if (!got) {
        noise_ctrl_req_cancel(id);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    int st = got ? r->status : -3;
    if (out_len) *out_len = r->len;
    if (out_total) *out_total = r->total_len;
    if (out_retry_after) *out_retry_after = r->retry_after;
    bool ovf = r->overflow;

    vSemaphoreDelete(r->done);
    free(r);
    return ovf ? -4 : st;
}

static void set_status(cyd_avatar_state_t st, const char *msg) {
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!(st == CYD_AVATAR_FETCHING && (s_sd_cached || s_jpg_buf || s_poses_mask != 0))) {
        s_state = st;
    }
    if (msg) strlcpy(s_status_msg, msg, sizeof(s_status_msg));
    xSemaphoreGive(s_lock);
    cyd_ui_request_redraw();
}

/* ---- Pose Scanning & Selection ---- */

static void pose_rel_path(int idx, char *out, size_t cap) {
    if (idx >= 0 && idx < CYD_POSE_COUNT) {
        snprintf(out, cap, "cyd/poses/%s.jpg", k_pose_names[idx]);
    } else {
        strlcpy(out, AVATAR_SD_REL, cap);
    }
}

void cyd_avatar_scan_poses(void) {
    /* Never wipe cached poses_mask if DMA RAM is momentarily tight during a TLS burst */
    if (heap_caps_get_free_size(MALLOC_CAP_DMA) < 6144 && s_poses_mask != 0) {
        return;
    }
    cyd_sd_info_t sd_info;
    cyd_sd_get_info(&sd_info);
    uint8_t mask = 0;
    if (sd_info.mounted) {
        for (int i = 0; i < CYD_POSE_COUNT; i++) {
            char rel[64], full[128];
            pose_rel_path(i, rel, sizeof(rel));
            struct stat st;
            if (cyd_sd_safe_path(rel, full, sizeof(full)) &&
                stat(full, &st) == 0 && st.st_size > 256) {
                mask |= (uint8_t)(1u << i);
            }
        }
    }
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_poses_mask = mask;
        if (mask != 0 && s_state == CYD_AVATAR_NONE) {
            s_state = CYD_AVATAR_READY;
            strlcpy(s_status_msg, "Poses ready", sizeof(s_status_msg));
        }
        xSemaphoreGive(s_lock);
    } else {
        s_poses_mask = mask;
    }
    ESP_LOGI(TAG, "Scanned SD poses: mask=0x%02x", mask);
}

static int find_pose_by_name(const char *name) {
    if (!name || !name[0]) return -2;
    if (strcasecmp(name, "portrait") == 0 || strcasecmp(name, "face") == 0) return -1;
    if (strcasecmp(name, "making") == 0) return POSE_MAKING;
    if (strcasecmp(name, "waiting") == 0) return POSE_WAITING;
    if (strcasecmp(name, "level_up") == 0 || strcasecmp(name, "levelup") == 0 ||
        strcasecmp(name, "celebrate") == 0) return POSE_LEVELUP;
    for (int i = 0; i < CYD_POSE_COUNT; i++) {
        if (strcasecmp(name, k_pose_names[i]) == 0) return i;
    }
    return -2;
}

bool cyd_avatar_set_pose(const char *pose_name) {
    if (!pose_name || !pose_name[0]) return false;
    cyd_avatar_scan_poses();

    if (strcasecmp(pose_name, "next") == 0) {
        cyd_avatar_cycle_pose();
        return true;
    }
    if (strcasecmp(pose_name, "auto") == 0) {
        if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
        s_auto_pose = true;
        s_manual_until_us = 0;
        if (s_lock) xSemaphoreGive(s_lock);
        cyd_mqtt_notify_state_changed();
        return true;
    }

    int idx = find_pose_by_name(pose_name);
    if (idx == -2) return false;
    if (idx >= 0 && !(s_poses_mask & (1u << idx))) {
        /* Requested pose not cached on SD -> fall back to portrait */
        idx = -1;
    }

    bool changed = false;
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_active_pose_idx != idx || s_auto_pose) {
        s_active_pose_idx = idx;
        s_auto_pose = false;
        s_manual_until_us = 0;
        changed = true;
    }
    if (s_lock) xSemaphoreGive(s_lock);
    if (changed) cyd_mqtt_notify_state_changed();
    return changed;
}

const char *cyd_avatar_cycle_pose(void) {
    cyd_avatar_scan_poses();
    if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);

    /* Cycle through -1 (portrait) and every available bit in s_poses_mask */
    int next = s_active_pose_idx;
    for (int step = 0; step < CYD_POSE_COUNT + 1; step++) {
        next++;
        if (next >= CYD_POSE_COUNT) next = -1;
        if (next == -1) {
            if (s_sd_cached || s_jpg_buf || s_poses_mask == 0) break;
        } else if (s_poses_mask & (1u << next)) {
            break;
        }
    }
    s_active_pose_idx = next;
    s_manual_until_us = esp_timer_get_time() + POSE_MANUAL_HOLD_US;
    s_last_rotate_us = esp_timer_get_time();
    const char *label = (next >= 0 && next < CYD_POSE_COUNT) ? k_pose_names[next] : "portrait";

    if (s_lock) xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Cycled pose -> %s", label);
    cyd_mqtt_notify_state_changed();
    return label;
}

bool cyd_avatar_tick_auto(bool thinking, bool timer_active, bool timer_celebrate) {
    if (!s_lock) return false;
    int64_t now = esp_timer_get_time();

    /* Periodic 30-min background check of /api/gadget/identity updated_ms */
    if (!thinking && !s_worker_running && noise_ctrl_is_connected()) {
        if (s_last_poll_us == 0) s_last_poll_us = now;
        else if ((now - s_last_poll_us) >= AVATAR_POLL_US) {
            s_last_poll_us = now;
            s_force_download = false;
            cyd_avatar_fetch_async(false);
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_auto_pose || s_poses_mask == 0) {
        xSemaphoreGive(s_lock);
        return false;
    }

    int desired = s_active_pose_idx;

    /* If Nyx updated her look since poses were last extracted, prefer the fresh portrait! */
    if (poses_are_stale_locked() && (s_sd_cached || s_jpg_buf) && now >= s_manual_until_us) {
        desired = -1;
    } else if (timer_celebrate && (s_poses_mask & (1u << POSE_LEVELUP))) {
        desired = POSE_LEVELUP;
    } else if ((thinking || timer_active) && (s_poses_mask & (1u << POSE_WORKING))) {
        desired = POSE_WORKING;
    } else if (now >= s_manual_until_us) {
        /* Idle gentle pose rotation every 10 minutes (or right away if leaving working/levelup) */
        bool need_init = (s_last_rotate_us == 0);
        bool leaving_active = (desired == POSE_LEVELUP && !timer_celebrate);
        if (need_init || leaving_active || (now - s_last_rotate_us) >= POSE_ROTATE_US) {
            /* Rotation order favors relaxed/creative poses plus portrait */
            static const int rot_order[] = { POSE_IDLE, POSE_MAKING, -1, POSE_WAITING, POSE_WAKING, POSE_WORKING };
            int n = (int)(sizeof(rot_order) / sizeof(rot_order[0]));
            for (int tries = 0; tries < n; tries++) {
                int cand = rot_order[s_rot_cursor % n];
                s_rot_cursor = (s_rot_cursor + 1) % n;
                if (cand == -1) {
                    if (s_sd_cached || s_jpg_buf) { desired = -1; break; }
                } else if (s_poses_mask & (1u << cand)) {
                    desired = cand;
                    break;
                }
            }
            s_last_rotate_us = now;
        }
    }

    bool changed = (desired != s_active_pose_idx);
    if (changed) {
        s_active_pose_idx = desired;
        ESP_LOGI(TAG, "Auto-pose -> %s", desired >= 0 ? k_pose_names[desired] : "portrait");
    }
    xSemaphoreGive(s_lock);
    if (changed) cyd_mqtt_notify_state_changed();
    return changed;
}

const char *cyd_avatar_pose_badge(void) {
    int idx = s_active_pose_idx;
    if (idx >= 0 && idx < CYD_POSE_COUNT) return k_pose_badges[idx];
    return "FACE";
}

/* ---- Still Portrait Download (GET /api/gadget/identity) ---- */

static bool parse_identity_urls(const char *json, size_t len,
                                char *url_primary, size_t p_cap,
                                char *url_smaller, size_t s_cap,
                                char *agent_name, size_t n_cap,
                                char *rev_out, size_t r_cap) {
    url_primary[0] = '\0';
    url_smaller[0] = '\0';
    if (rev_out && r_cap) rev_out[0] = '\0';

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return false;

    cJSON *ok = cJSON_GetObjectItemCaseSensitive(root, "ok");
    cJSON *res = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (!cJSON_IsTrue(ok) || !cJSON_IsObject(res)) {
        cJSON_Delete(root);
        return false;
    }

    if (rev_out && r_cap) parse_updated_ms(res, rev_out, r_cap);

    cJSON *name = cJSON_GetObjectItemCaseSensitive(res, "name");
    if (cJSON_IsString(name) && name->valuestring && name->valuestring[0] && agent_name && n_cap) {
        strlcpy(agent_name, name->valuestring, n_cap);
    }

    cJSON *avatar = cJSON_GetObjectItemCaseSensitive(res, "avatar");
    cJSON *image = cJSON_GetObjectItemCaseSensitive(avatar, "image");
    if (!cJSON_IsObject(image)) {
        cJSON_Delete(root);
        return false;
    }

    cJSON *u = cJSON_GetObjectItemCaseSensitive(image, "dark");
    if (!cJSON_IsString(u) || strncmp(u->valuestring, "/api/gadget/identity/avatar?", 28) != 0) {
        u = cJSON_GetObjectItemCaseSensitive(image, "light");
    }
    if (!cJSON_IsString(u) || strncmp(u->valuestring, "/api/gadget/identity/avatar?", 28) != 0) {
        cJSON_Delete(root);
        return false;
    }

    bool has_jpeg = false;
    unsigned sz_first = 0, sz_next = 0;
    cJSON *rend = cJSON_GetObjectItemCaseSensitive(avatar, "still_renditions");
    if (cJSON_IsObject(rend)) {
        cJSON *fmts = cJSON_GetObjectItemCaseSensitive(rend, "formats");
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, fmts) {
            if (cJSON_IsString(it) && strcmp(it->valuestring, "jpeg") == 0) has_jpeg = true;
        }
        cJSON *sizes = cJSON_GetObjectItemCaseSensitive(rend, "sizes");
        unsigned above = 0, largest = 0;
        cJSON_ArrayForEach(it, sizes) {
            if (!cJSON_IsNumber(it)) continue;
            unsigned sz = (unsigned)it->valuedouble;
            if (sz < 64 || sz > 2048) continue;
            if (sz >= 240 && (!above || sz < above)) above = sz;
            if (sz > largest) largest = sz;
        }
        sz_first = above ? above : largest;
        cJSON_ArrayForEach(it, sizes) {
            if (!cJSON_IsNumber(it)) continue;
            unsigned sz = (unsigned)it->valuedouble;
            if (sz >= 64 && sz < sz_first && sz > sz_next) sz_next = sz;
        }
    }

    if (has_jpeg && sz_first > 0) {
        snprintf(url_primary, p_cap, "%s&size=%u&format=jpeg", u->valuestring, sz_first);
        if (sz_next > 0) {
            snprintf(url_smaller, s_cap, "%s&size=%u&format=jpeg", u->valuestring, sz_next);
        }
        ESP_LOGI(TAG, "Identity avatar: jpeg sizes primary=%u fallback=%u", sz_first, sz_next);
    } else {
        strlcpy(url_primary, u->valuestring, p_cap);
        ESP_LOGI(TAG, "Identity avatar: raw still URL");
    }

    cJSON_Delete(root);
    return url_primary[0] != '\0';
}

static bool download_avatar_to_sd(const char *url, size_t *out_len, char *err_msg, size_t err_cap) {
    char tmp_full[128], dst_full[128];
    if (!cyd_sd_safe_path(AVATAR_SD_TMP_REL, tmp_full, sizeof(tmp_full)) ||
        !cyd_sd_safe_path(AVATAR_SD_REL, dst_full, sizeof(dst_full))) {
        snprintf(err_msg, err_cap, "SD path err");
        return false;
    }

    uint8_t *chunk = malloc(AVATAR_CHUNK_BYTES);
    if (!chunk) {
        snprintf(err_msg, err_cap, "Low RAM");
        return false;
    }

    FILE *f = NULL;
    size_t got_total = 0;
    size_t expected_total = 0;
    int pending_tries = 0;

    for (;;) {
        char range[48];
        size_t end_byte = got_total + AVATAR_CHUNK_BYTES - 1;
        if (expected_total > 0 && end_byte >= expected_total) end_byte = expected_total - 1;
        snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)got_total, (unsigned)end_byte);

        size_t rlen = 0;
        int64_t cr_total = -1;
        unsigned retry_after = 0;
        int st = gadget_api_get(url, range, chunk, AVATAR_CHUNK_BYTES, &rlen, &cr_total, &retry_after);

        if (st == 202 && got_total == 0 && pending_tries < 4) {
            pending_tries++;
            unsigned wait_s = retry_after ? retry_after : 3;
            if (wait_s > 10) wait_s = 10;
            vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
            continue;
        }
        if ((st != 206 && st != 200) || rlen == 0) {
            snprintf(err_msg, err_cap, "HTTP %d", st);
            goto fail;
        }
        if (got_total == 0) {
            if (rlen < 4 || chunk[0] != 0xFF || chunk[1] != 0xD8) {
                snprintf(err_msg, err_cap, "Not a JPEG");
                goto fail;
            }
            if (st == 200) expected_total = rlen;
            else if (cr_total > 0) expected_total = (size_t)cr_total;
            else expected_total = AVATAR_SD_MAX_BYTES;
            if (expected_total > AVATAR_SD_MAX_BYTES) {
                snprintf(err_msg, err_cap, "Too big (%uB)", (unsigned)expected_total);
                goto fail;
            }
            f = fopen(tmp_full, "wb");
            if (!f) { snprintf(err_msg, err_cap, "SD open fail"); goto fail; }
        }
        if (got_total + rlen > expected_total) rlen = expected_total - got_total;
        if (fwrite(chunk, 1, rlen, f) != rlen) { snprintf(err_msg, err_cap, "SD write fail"); goto fail; }
        got_total += rlen;
        if (st == 200 || got_total >= expected_total || rlen < AVATAR_CHUNK_BYTES) break;
    }

    fclose(f);
    free(chunk);
    remove(dst_full);
    if (rename(tmp_full, dst_full) != 0) {
        remove(tmp_full);
        snprintf(err_msg, err_cap, "SD rename fail");
        return false;
    }
    *out_len = got_total;
    return true;

fail:
    if (f) { fclose(f); remove(tmp_full); }
    free(chunk);
    return false;
}

static uint8_t *download_avatar_to_ram(const char *url, size_t max_bytes,
                                       size_t *out_len, char *err_msg, size_t err_cap) {
    uint8_t *chunk = malloc(AVATAR_CHUNK_BYTES);
    if (!chunk) { snprintf(err_msg, err_cap, "Low RAM"); return NULL; }
    uint8_t *full = NULL;
    size_t got_total = 0, expected_total = 0;
    int pending_tries = 0;

    for (;;) {
        char range[48];
        size_t end_byte = got_total + AVATAR_CHUNK_BYTES - 1;
        if (expected_total > 0 && end_byte >= expected_total) end_byte = expected_total - 1;
        snprintf(range, sizeof(range), "bytes=%u-%u", (unsigned)got_total, (unsigned)end_byte);
        size_t rlen = 0;
        int64_t cr_total = -1;
        unsigned retry_after = 0;
        int st = gadget_api_get(url, range, chunk, AVATAR_CHUNK_BYTES, &rlen, &cr_total, &retry_after);
        if (st == 202 && got_total == 0 && pending_tries < 4) {
            pending_tries++;
            vTaskDelay(pdMS_TO_TICKS((retry_after ? retry_after : 3) * 1000));
            continue;
        }
        if ((st != 206 && st != 200) || rlen == 0) { snprintf(err_msg, err_cap, "HTTP %d", st); free(chunk); free(full); return NULL; }
        if (got_total == 0) {
            if (rlen < 4 || chunk[0] != 0xFF || chunk[1] != 0xD8) { snprintf(err_msg, err_cap, "Not a JPEG"); free(chunk); return NULL; }
            expected_total = (st == 200) ? rlen : (cr_total > 0 ? (size_t)cr_total : max_bytes);
            if (expected_total > max_bytes) { snprintf(err_msg, err_cap, "Too big"); free(chunk); return NULL; }
            full = malloc(expected_total);
            if (!full) { snprintf(err_msg, err_cap, "OOM"); free(chunk); return NULL; }
        }
        if (got_total + rlen > expected_total) rlen = expected_total - got_total;
        memcpy(full + got_total, chunk, rlen);
        got_total += rlen;
        if (st == 200 || got_total >= expected_total || rlen < AVATAR_CHUNK_BYTES) break;
    }
    free(chunk);
    *out_len = got_total;
    return full;
}

static void avatar_worker_task(void *arg) {
    (void)arg;
    set_status(CYD_AVATAR_FETCHING, "Fetching identity...");

    if (!noise_ctrl_is_connected()) {
        set_status(CYD_AVATAR_ERROR, "Waiting for Muse link");
        s_worker_running = false;
        vTaskDelete(NULL);
        return;
    }

    uint8_t *id_buf = malloc(AVATAR_ID_CAP);
    if (!id_buf) {
        set_status(CYD_AVATAR_ERROR, "Low RAM");
        s_worker_running = false;
        vTaskDelete(NULL);
        return;
    }

    size_t id_len = 0;
    int st = gadget_api_get("/api/gadget/identity", NULL, id_buf, AVATAR_ID_CAP, &id_len, NULL, NULL);
    if (st != 200 || id_len == 0) {
        free(id_buf);
        set_status(CYD_AVATAR_ERROR, "Identity fetch failed");
        s_worker_running = false;
        vTaskDelete(NULL);
        return;
    }

    char url_primary[320] = {0}, url_smaller[320] = {0}, name_buf[48] = {0}, remote_rev[24] = {0};
    bool ok_id = parse_identity_urls((const char *)id_buf, id_len,
                                     url_primary, sizeof(url_primary),
                                     url_smaller, sizeof(url_smaller),
                                     name_buf, sizeof(name_buf),
                                     remote_rev, sizeof(remote_rev));
    free(id_buf);

    if (!ok_id) {
        set_status(CYD_AVATAR_ERROR, "No avatar image set");
        s_worker_running = false;
        vTaskDelete(NULL);
        return;
    }

    if (name_buf[0] && s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_agent_name, name_buf, sizeof(s_agent_name));
        xSemaphoreGive(s_lock);
    }

    /* Diff check: skip re-downloading avatar.jpg if updated_ms matches cached rev and not forced */
    bool force = s_force_download;
    s_force_download = false;
    s_last_poll_us = esp_timer_get_time();
    if (!force && remote_rev[0] && s_sd_cached && s_avatar_rev[0] &&
        strcmp(remote_rev, s_avatar_rev) == 0) {
        ESP_LOGI(TAG, "Avatar unchanged (rev=%s); skipped download", remote_rev);
        if (s_show_after_fetch) {
            s_show_after_fetch = false;
            cyd_ui_enter_avatar(true);
        }
        s_worker_running = false;
        vTaskDelete(NULL);
        return;
    }

    set_status(CYD_AVATAR_FETCHING, "Downloading portrait...");

    cyd_sd_info_t sd_info;
    cyd_sd_get_info(&sd_info);

    if (sd_info.mounted) {
        size_t bytes = 0;
        char err[48] = {0};
        bool ok = download_avatar_to_sd(url_primary, &bytes, err, sizeof(err));
        if (!ok && url_smaller[0]) {
            err[0] = '\0';
            ok = download_avatar_to_sd(url_smaller, &bytes, err, sizeof(err));
        }
        if (!ok || bytes == 0) {
            if (!s_sd_cached) set_status(CYD_AVATAR_ERROR, err[0] ? err : "Download failed");
            s_worker_running = false;
            vTaskDelete(NULL);
            return;
        }
        if (remote_rev[0]) write_rev_file(AVATAR_REV_REL, remote_rev);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        free(s_jpg_buf); s_jpg_buf = NULL; s_jpg_len = 0;
        s_sd_cached = true;
        s_sd_bytes = (uint32_t)bytes;
        if (remote_rev[0]) strlcpy(s_avatar_rev, remote_rev, sizeof(s_avatar_rev));
        if (poses_are_stale_locked() && s_auto_pose) s_active_pose_idx = -1;
        s_state = CYD_AVATAR_READY;
        snprintf(s_status_msg, sizeof(s_status_msg), "SD (%u KB)", (unsigned)((bytes + 512) / 1024));
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Muse avatar updated on SD: %u bytes rev=%s (0 B SRAM)",
                 (unsigned)bytes, remote_rev[0] ? remote_rev : "none");
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        free(s_jpg_buf); s_jpg_buf = NULL; s_jpg_len = 0;
        xSemaphoreGive(s_lock);
        size_t free_blk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t max_bytes = AVATAR_RAM_CAP;
        if (free_blk > 4096 && (free_blk - 3072) < max_bytes) max_bytes = free_blk - 3072;
        size_t jpg_len = 0;
        char err[48] = {0};
        uint8_t *jpg = download_avatar_to_ram(url_primary, max_bytes, &jpg_len, err, sizeof(err));
        if (!jpg && url_smaller[0]) {
            err[0] = '\0';
            jpg = download_avatar_to_ram(url_smaller, max_bytes, &jpg_len, err, sizeof(err));
        }
        if (!jpg || jpg_len == 0) {
            set_status(CYD_AVATAR_ERROR, err[0] ? err : "Download failed");
            s_worker_running = false;
            vTaskDelete(NULL);
            return;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_jpg_buf = jpg; s_jpg_len = jpg_len; s_sd_cached = false; s_state = CYD_AVATAR_READY;
        snprintf(s_status_msg, sizeof(s_status_msg), "RAM (%u KB)", (unsigned)((jpg_len + 512) / 1024));
        xSemaphoreGive(s_lock);
    }

    cyd_avatar_scan_poses();

    if (s_show_after_fetch) {
        s_show_after_fetch = false;
        cyd_ui_enter_avatar(true);
    } else {
        cyd_ui_request_redraw();
    }

    s_worker_running = false;
    vTaskDelete(NULL);
}

/* ---- USB Authenticated Pose-Clip Export Commands (>cyd.avatar_clips / >cyd.avatar_chunk) ---- */

bool cyd_avatar_console_command(const char *line) {
    if (!line) return false;

    if (strcmp(line, "cyd.avatar_clips") == 0) {
        if (!noise_ctrl_is_connected()) {
            printf("@cyd.avatar_clips error offline\n");
            fflush(stdout);
            return true;
        }
        uint8_t *id_buf = malloc(AVATAR_ID_CAP);
        if (!id_buf) {
            printf("@cyd.avatar_clips error oom\n");
            fflush(stdout);
            return true;
        }
        size_t id_len = 0;
        int st = gadget_api_get("/api/gadget/identity", NULL, id_buf, AVATAR_ID_CAP, &id_len, NULL, NULL);
        if (st != 200 || id_len == 0) {
            free(id_buf);
            printf("@cyd.avatar_clips error http_%d\n", st);
            fflush(stdout);
            return true;
        }

        cJSON *root = cJSON_ParseWithLength((const char *)id_buf, id_len);
        free(id_buf);
        if (!root) {
            printf("@cyd.avatar_clips error json\n");
            fflush(stdout);
            return true;
        }

        if (!s_clip_urls) s_clip_urls = calloc(CYD_POSE_COUNT, sizeof(*s_clip_urls));
        else memset(s_clip_urls, 0, CYD_POSE_COUNT * sizeof(*s_clip_urls));
        s_clip_mask = 0;

        cJSON *res = cJSON_GetObjectItemCaseSensitive(root, "result");
        char remote_rev[24] = {0};
        parse_updated_ms(res, remote_rev, sizeof(remote_rev));
        cJSON *av = cJSON_GetObjectItemCaseSensitive(res, "avatar");
        cJSON *vv = cJSON_GetObjectItemCaseSensitive(av, "video_variants");
        if (s_clip_urls && cJSON_IsObject(vv)) {
            for (int i = 0; i < CYD_POSE_COUNT; i++) {
                cJSON *item = cJSON_GetObjectItemCaseSensitive(vv, k_pose_names[i]);
                if (!cJSON_IsObject(item)) continue;
                /* Prefer dark theme clip to match CYD dark palette, fallback to light */
                cJSON *u = cJSON_GetObjectItemCaseSensitive(item, "dark");
                if (!cJSON_IsString(u) || strncmp(u->valuestring, "/api/gadget/identity/avatar?", 28) != 0) {
                    u = cJSON_GetObjectItemCaseSensitive(item, "light");
                }
                if (cJSON_IsString(u) && strncmp(u->valuestring, "/api/gadget/identity/avatar?", 28) == 0 &&
                    strlen(u->valuestring) < sizeof(s_clip_urls[i])) {
                    strlcpy(s_clip_urls[i], u->valuestring, sizeof(s_clip_urls[i]));
                    s_clip_mask |= (uint8_t)(1u << i);
                }
            }
        }
        cJSON_Delete(root);

        bool stale = (!s_poses_rev[0]) || (remote_rev[0] && strcmp(remote_rev, s_poses_rev) != 0);
        printf("@cyd.avatar_clips {\"mask\":%u,\"updated_ms\":\"%s\",\"avatar_rev\":\"%s\",\"poses_rev\":\"%s\",\"stale\":%s,\"clips\":[",
               (unsigned)s_clip_mask, remote_rev, s_avatar_rev, s_poses_rev, stale ? "true" : "false");
        bool first = true;
        for (int i = 0; i < CYD_POSE_COUNT; i++) {
            if (s_clip_mask & (1u << i)) {
                printf("%s\"%s\"", first ? "" : ",", k_pose_names[i]);
                first = false;
            }
        }
        printf("]}\n");
        fflush(stdout);
        return true;
    }

    if (strncmp(line, "cyd.avatar_chunk=", 17) == 0) {
        int idx = -1;
        unsigned off = 0, req_len = 2048;
        if (sscanf(line + 17, "%d,%u,%u", &idx, &off, &req_len) < 2 ||
            idx < 0 || idx >= CYD_POSE_COUNT || !s_clip_urls || !(s_clip_mask & (1u << idx))) {
            printf("@cyd.avatar_chunk error bad_arg\n");
            fflush(stdout);
            return true;
        }
        if (req_len == 0 || req_len > 2400) req_len = 2400;

        uint8_t *raw = malloc(req_len);
        char *b64 = malloc((req_len * 4) / 3 + 16);
        if (!raw || !b64) {
            free(raw); free(b64);
            printf("@cyd.avatar_chunk error oom\n");
            fflush(stdout);
            return true;
        }
        char range[48];
        snprintf(range, sizeof(range), "bytes=%u-%u", off, off + req_len - 1);

        size_t got = 0;
        int64_t total = -1;
        unsigned ra = 0;
        int st = gadget_api_get(s_clip_urls[idx], range, raw, req_len, &got, &total, &ra);
        if ((st != 200 && st != 206) || got == 0) {
            free(raw); free(b64);
            printf("@cyd.avatar_chunk error http_%d\n", st);
            fflush(stdout);
            return true;
        }

        size_t b64_len = 0;
        if (mbedtls_base64_encode((unsigned char *)b64, (req_len * 4) / 3 + 15, &b64_len, raw, got) != 0) {
            free(raw); free(b64);
            printf("@cyd.avatar_chunk error b64\n");
            fflush(stdout);
            return true;
        }
        b64[b64_len] = '\0';
        printf("@cyd.avatar_chunk %d %lld %u %s\n", st, (long long)total, (unsigned)got, b64);
        free(raw); free(b64);
        fflush(stdout);
        return true;
    }

    if (strncmp(line, "cyd.avatar_clips_free", 21) == 0) {
        free(s_clip_urls);
        s_clip_urls = NULL;
        s_clip_mask = 0;
        if (line[21] == '=' && line[22]) {
            write_rev_file(POSES_REV_REL, line + 22);
            if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_poses_rev, line + 22, sizeof(s_poses_rev));
            if (s_lock) xSemaphoreGive(s_lock);
        }
        cyd_avatar_scan_poses();
        printf("@cyd.avatar_clips_free ok mask=%u poses_rev=%s\n",
               (unsigned)s_poses_mask, s_poses_rev[0] ? s_poses_rev : "none");
        fflush(stdout);
        return true;
    }

    return false;
}

/* ---- Public Lifecycle & Render ---- */

void cyd_avatar_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    cyd_sd_info_t sd_info;
    cyd_sd_get_info(&sd_info);
    if (sd_info.mounted) {
        char full[128];
        struct stat st;
        if (cyd_sd_safe_path(AVATAR_SD_REL, full, sizeof(full)) &&
            stat(full, &st) == 0 && st.st_size > 256) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_sd_cached = true;
            s_sd_bytes = (uint32_t)st.st_size;
            s_state = CYD_AVATAR_READY;
            snprintf(s_status_msg, sizeof(s_status_msg), "SD (%u KB)",
                     (unsigned)((s_sd_bytes + 512) / 1024));
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, "Preloaded cached SD avatar (%u bytes)", (unsigned)s_sd_bytes);
        }
        read_rev_file(AVATAR_REV_REL, s_avatar_rev, sizeof(s_avatar_rev));
        read_rev_file(POSES_REV_REL, s_poses_rev, sizeof(s_poses_rev));
    }
    cyd_avatar_scan_poses();
}

bool cyd_avatar_fetch_async(bool show_when_ready) {
    if (show_when_ready) {
        s_show_after_fetch = true;
        s_force_download = true;
    }
    if (s_worker_running) return true;
    if (!noise_ctrl_is_connected()) {
        if (!s_sd_cached && !s_jpg_buf && s_poses_mask == 0) set_status(CYD_AVATAR_ERROR, "Offline");
        return false;
    }
    s_worker_running = true;
    if (xTaskCreate(avatar_worker_task, "cyd_avatar", 4608, NULL, 3, NULL) != pdPASS) {
        s_worker_running = false;
        if (!s_sd_cached && !s_jpg_buf && s_poses_mask == 0) set_status(CYD_AVATAR_ERROR, "Task OOM");
        return false;
    }
    return true;
}

void cyd_avatar_get_info(cyd_avatar_info_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    out->state = s_state;
    out->bytes = s_sd_cached ? s_sd_bytes : (uint32_t)s_jpg_len;
    strlcpy(out->status_msg, s_status_msg, sizeof(out->status_msg));
    strlcpy(out->agent_name, s_agent_name, sizeof(out->agent_name));
    strlcpy(out->active_pose,
            (s_active_pose_idx >= 0 && s_active_pose_idx < CYD_POSE_COUNT)
                ? k_pose_names[s_active_pose_idx] : "portrait",
            sizeof(out->active_pose));
    out->auto_pose = s_auto_pose;
    out->poses_mask = s_poses_mask;
    xSemaphoreGive(s_lock);
}

bool cyd_avatar_render(int vx, int vy, int vw, int vh,
                       cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx) {
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int pose_idx = s_active_pose_idx;
    bool have_pose_sd = (pose_idx >= 0 && pose_idx < CYD_POSE_COUNT && (s_poses_mask & (1u << pose_idx)));
    bool use_sd = s_sd_cached;
    const uint8_t *ram_buf = s_jpg_buf;
    size_t ram_len = s_jpg_len;
    xSemaphoreGive(s_lock);

    char err[64] = {0};
    bool ok = false;
    if (have_pose_sd) {
        char rel[64];
        pose_rel_path(pose_idx, rel, sizeof(rel));
        ok = cyd_jpeg_draw_sd_viewport(rel, vx, vy, vw, vh, true, blit_cb, cb_ctx, err, sizeof(err));
    }
    if (!ok && use_sd) {
        ok = cyd_jpeg_draw_sd_viewport(AVATAR_SD_REL, vx, vy, vw, vh, true, blit_cb, cb_ctx, err, sizeof(err));
    } else if (!ok && ram_buf && ram_len > 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_jpg_buf && s_jpg_len > 0) {
            ok = cyd_jpeg_draw_mem(s_jpg_buf, s_jpg_len, vx, vy, vw, vh, true, blit_cb, cb_ctx, err, sizeof(err));
        }
        xSemaphoreGive(s_lock);
    }
    if (!ok && err[0]) {
        ESP_LOGW(TAG, "Avatar JPEG render failed: %s", err);
    }
    return ok;
}
