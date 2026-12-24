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
 * CYD Bidirectional Muse Chat Client over Link's Noise Session
 *
 * Uses Meta's exact non-PSRAM Link protocol:
 *  - POST /chat/subscribe (NDJSON live reply stream)
 *  - POST /chat/stream    (text prompt JSON OR base64 16 kHz mono WAV voice note)
 *  - Appends transcripts to /sdcard/cyd/chat_log.txt
 */

#include "cyd_chat.h"
#include "cyd_audio.h"
#include "cyd_hw.h"
#include "cyd_sd.h"
#include "cyd_ui.h"
#include "identity.h"
#include "noise_control.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

static const char *TAG = "cyd.chat";

#define SUB_LINE_MAX    8192
#define CHAT_TIMEOUT_US (60LL * 1000000LL)
#define SETTLE_US       (2500000LL)
#define PTT_MAX_MS      12000

static SemaphoreHandle_t s_lock;
static char s_node_id[64];
static cyd_chat_snapshot_t s_snap;

/* Active turn state */
static volatile bool s_ptt_held;
static volatile bool s_ptt_cancel;
static bool s_turn_busy;

/* Subscription stream receiver (shared between Noise session task and chat worker) */
static struct {
    int64_t sub_id;
    int64_t post_id;
    int post_status;
    bool post_done;
    char ack_body[1024];
    size_t ack_len;

    int sub_status;
    bool sub_done;
    char *line_buf;
    size_t line_len;
    bool line_overflow;

    char note_id[80];
    char parent_id[80];
    char delta_msg[80];
    char reply_buf[1536];
    bool replied;
    int64_t last_reply_us;
} s_rx;

static void set_state(cyd_chat_state_t st, const char *status_line) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.state = st;
    if (status_line) strlcpy(s_snap.status_line, status_line, sizeof(s_snap.status_line));
    s_snap.seq++;
    xSemaphoreGive(s_lock);
    cyd_ui_request_redraw();
}

static void append_reply_text(const char *txt, bool replace) {
    if (!txt || !txt[0]) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (replace) {
        strlcpy(s_snap.reply, txt, sizeof(s_snap.reply));
    } else {
        size_t cur = strlen(s_snap.reply);
        size_t add = strlen(txt);
        if (cur + add >= sizeof(s_snap.reply)) {
            add = sizeof(s_snap.reply) - cur - 1;
        }
        memcpy(s_snap.reply + cur, txt, add);
        s_snap.reply[cur + add] = '\0';
    }
    s_snap.seq++;
    xSemaphoreGive(s_lock);
    cyd_ui_request_redraw();
}

/* ---- Lightweight JSON line extractor for /chat/subscribe NDJSON ---- */

static void handle_sub_line(const char *line) {
    if (!line || line[0] != '{') return;
    cJSON *root = cJSON_Parse(line);
    if (!root) return;

    const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(root, "type"));
    if (!type || strcmp(type, "event") != 0) {
        cJSON_Delete(root);
        return;
    }
    const char *ev = cJSON_GetStringValue(cJSON_GetObjectItem(root, "event_name"));
    if (!ev) ev = cJSON_GetStringValue(cJSON_GetObjectItem(root, "event"));
    cJSON *payload = cJSON_GetObjectItem(root, "payload");
    if (!ev || !cJSON_IsObject(payload)) {
        cJSON_Delete(root);
        return;
    }

    const char *msg_id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "message_id"));
    if (!msg_id) msg_id = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "id"));
    const char *reply_to = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "reply_to_message_id"));
    if (!reply_to) reply_to = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "parent_message_id"));

    /* Filter to replies belonging to our message once ACK'd */
    bool matches = true;
    if (s_rx.note_id[0] && reply_to && reply_to[0]) {
        matches = (strcmp(reply_to, s_rx.note_id) == 0 ||
                   (s_rx.parent_id[0] && strcmp(reply_to, s_rx.parent_id) == 0));
    }

    if (strcmp(ev, "delta.text_append") == 0 && matches) {
        const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (txt && txt[0]) {
            if (msg_id && strcmp(s_rx.delta_msg, msg_id) != 0) {
                strlcpy(s_rx.delta_msg, msg_id, sizeof(s_rx.delta_msg));
                s_rx.reply_buf[0] = '\0';
            }
            size_t cur = strlen(s_rx.reply_buf);
            strlcpy(s_rx.reply_buf + cur, txt, sizeof(s_rx.reply_buf) - cur);
            s_rx.replied = true;
            s_rx.last_reply_us = esp_timer_get_time();
            append_reply_text(s_rx.reply_buf, true);
        }
    } else if ((strcmp(ev, "message.assistant") == 0 || strcmp(ev, "delta.message_done") == 0) && matches) {
        const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "display_text"));
        if (!txt || !txt[0]) txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
        if (!txt || !txt[0]) txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (txt && txt[0]) {
            strlcpy(s_rx.reply_buf, txt, sizeof(s_rx.reply_buf));
            s_rx.replied = true;
            s_rx.last_reply_us = esp_timer_get_time();
            append_reply_text(s_rx.reply_buf, true);
        }
    } else if (strcmp(ev, "message.user") == 0) {
        /* Voice note transcript echo */
        const char *txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "content"));
        if (!txt) txt = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "text"));
        if (txt && txt[0] && strcmp(txt, "[Voice note]") != 0) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_snap.prompt, txt, sizeof(s_snap.prompt));
            char *att = strstr(s_snap.prompt, "\n[file:");
            if (att) *att = '\0';
            s_snap.seq++;
            xSemaphoreGive(s_lock);
            cyd_ui_request_redraw();
        }
    }

    cJSON_Delete(root);
}

static void post_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    (void)ctx;
    if (status != 0) s_rx.post_status = status;
    if (data && len && s_rx.ack_len + len < sizeof(s_rx.ack_body)) {
        memcpy(s_rx.ack_body + s_rx.ack_len, data, len);
        s_rx.ack_len += len;
        s_rx.ack_body[s_rx.ack_len] = '\0';
    }
    if (end || status < 0) s_rx.post_done = true;
}

static void sub_cb(void *ctx, int status, const uint8_t *data, size_t len, bool end) {
    (void)ctx;
    if (status != 0) s_rx.sub_status = status;
    if (data && len && s_rx.line_buf) {
        for (size_t i = 0; i < len; i++) {
            char ch = (char)data[i];
            if (ch == '\n') {
                if (!s_rx.line_overflow && s_rx.line_len > 0) {
                    s_rx.line_buf[s_rx.line_len] = '\0';
                    handle_sub_line(s_rx.line_buf);
                }
                s_rx.line_len = 0;
                s_rx.line_overflow = false;
            } else if (!s_rx.line_overflow) {
                if (s_rx.line_len + 1 < SUB_LINE_MAX) {
                    s_rx.line_buf[s_rx.line_len++] = ch;
                } else {
                    s_rx.line_overflow = true;
                }
            }
        }
    }
    if (end || status < 0) s_rx.sub_done = true;
}

static void reset_rx(void) {
    if (s_rx.post_id) noise_ctrl_req_cancel(s_rx.post_id);
    if (s_rx.sub_id) noise_ctrl_req_cancel(s_rx.sub_id);
    free(s_rx.line_buf);
    memset(&s_rx, 0, sizeof(s_rx));
}

static void wait_for_reply_loop(void) {
    int64_t t_start = esp_timer_get_time();
    bool ack_parsed = false;

    set_state(CYD_CHAT_THINKING, "Muse is thinking...");
    while (true) {
        int64_t now = esp_timer_get_time();

        if (!ack_parsed && s_rx.post_done) {
            ack_parsed = true;
            if (s_rx.post_status != 200) {
                ESP_LOGW(TAG, "POST /chat/stream failed: %d", s_rx.post_status);
                set_state(CYD_CHAT_ERROR, "Muse didn't accept turn");
                cyd_audio_play_sfx(CYD_SFX_ERROR);
                break;
            }
            cJSON *root = cJSON_Parse(s_rx.ack_body);
            if (root) {
                cJSON *res = cJSON_GetObjectItem(root, "result");
                cJSON *obj = cJSON_IsObject(res) ? res : root;
                const char *mid = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "message_id"));
                const char *pid = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "reply_to_message_id"));
                if (mid) strlcpy(s_rx.note_id, mid, sizeof(s_rx.note_id));
                if (pid) strlcpy(s_rx.parent_id, pid, sizeof(s_rx.parent_id));
                cJSON_Delete(root);
            }
        }

        if (s_rx.sub_status < 0 || s_rx.sub_status >= 400) {
            set_state(CYD_CHAT_ERROR, "Reply stream disconnected");
            cyd_audio_play_sfx(CYD_SFX_ERROR);
            break;
        }

        if (s_rx.replied && (now - s_rx.last_reply_us) >= SETTLE_US) {
            set_state(CYD_CHAT_REPLY_READY, "Reply from Muse");
            cyd_audio_play_sfx(CYD_SFX_REPLY);
            cyd_sd_append_chat_log("muse", s_rx.reply_buf);
            break;
        }

        if (s_rx.sub_done && s_rx.replied) {
            set_state(CYD_CHAT_REPLY_READY, "Reply from Muse");
            cyd_audio_play_sfx(CYD_SFX_REPLY);
            cyd_sd_append_chat_log("muse", s_rx.reply_buf);
            break;
        }

        if (s_rx.sub_done || (now - t_start) > CHAT_TIMEOUT_US) {
            set_state(CYD_CHAT_ERROR, "No reply (timed out)");
            cyd_audio_play_sfx(CYD_SFX_ERROR);
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(60));
    }
}

/* ---- Worker Tasks ---- */

static void text_turn_task(void *arg) {
    char *prompt = (char *)arg;
    const char *nid = identity_node_id();
    if (nid && nid[0]) strlcpy(s_node_id, nid, sizeof(s_node_id));
    if (!noise_ctrl_is_connected() || !s_node_id[0]) {
        set_state(CYD_CHAT_ERROR, "Pair & connect Muse first");
        cyd_audio_play_sfx(CYD_SFX_ERROR);
        free(prompt);
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_snap.prompt, prompt, sizeof(s_snap.prompt));
    s_snap.reply[0] = '\0';
    xSemaphoreGive(s_lock);
    set_state(CYD_CHAT_SENDING, "Sending to Muse...");
    cyd_audio_play_sfx(CYD_SFX_SEND);
    cyd_sd_append_chat_log("you", prompt);

    reset_rx();
    s_rx.line_buf = malloc(SUB_LINE_MAX);
    if (!s_rx.line_buf) {
        set_state(CYD_CHAT_ERROR, "Out of memory");
        free(prompt);
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    static const char *json_hdrs[] = { "Content-Type", "application/json", NULL };
    s_rx.sub_id = noise_ctrl_req_open("POST", "/chat/subscribe", json_hdrs, false, sub_cb, NULL);
    bool ok = s_rx.sub_id && noise_ctrl_req_send(s_rx.sub_id, "{}", 2, true, 3000);

    if (ok) {
        cJSON *body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "node_id", s_node_id);
        cJSON_AddStringToObject(body, "message", prompt);
        cJSON_AddStringToObject(body, "output_modality", "text");
        char *json = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        if (json) {
            s_rx.post_id = noise_ctrl_req_open("POST", "/chat/stream", json_hdrs, false, post_cb, NULL);
            ok = s_rx.post_id && noise_ctrl_req_send(s_rx.post_id, json, strlen(json), true, 4000);
            cJSON_free(json);
        } else {
            ok = false;
        }
    }

    free(prompt);
    if (!ok) {
        set_state(CYD_CHAT_ERROR, "Can't reach Muse");
        cyd_audio_play_sfx(CYD_SFX_ERROR);
    } else {
        wait_for_reply_loop();
    }

    reset_rx();
    s_turn_busy = false;
    vTaskDelete(NULL);
}

typedef struct {
    char sd_path[96];
    char vm_path[96];
} sketch_args_t;

static void sketch_turn_task(void *arg) {
    sketch_args_t *a = (sketch_args_t *)arg;
    set_state(CYD_CHAT_SENDING, "Uploading sketch to VM...");
    size_t bytes = 0;
    char err[64] = {0};
    bool ok = cyd_sd_upload_to_vm(a->sd_path, a->vm_path, true, &bytes, err, sizeof(err));
    if (!ok) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Upload failed: %s", err);
        set_state(CYD_CHAT_ERROR, msg);
        cyd_audio_play_sfx(CYD_SFX_ERROR);
        free(a);
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    char *prompt = malloc(256);
    if (prompt) {
        snprintf(prompt, 256,
                 "I drew a sketch on my CYD desk board and uploaded it to %.80s (%u bytes). "
                 "Look at it and reply concisely!",
                 a->vm_path, (unsigned)bytes);
        free(a);
        /* Hand off to text_turn_task directly on this worker */
        text_turn_task(prompt);
        return;
    }
    free(a);
    s_turn_busy = false;
    vTaskDelete(NULL);
}

/* Streaming WAV header matching Meta's muse_chat_text.c (16 kHz mono 16-bit PCM) */
static void make_streaming_wav_hdr(uint8_t h[44], uint32_t rate) {
    static const uint8_t tmpl[44] = {
        'R','I','F','F', 0xFF,0xFF,0xFF,0xFF, 'W','A','V','E',
        'f','m','t',' ', 16,0,0,0, 1,0, 1,0,
        0,0,0,0, 0,0,0,0, 2,0, 16,0,
        'd','a','t','a', 0xFF,0xFF,0xFF,0xFF
    };
    memcpy(h, tmpl, 44);
    uint32_t br = rate * 2;
    h[24] = rate & 0xFF; h[25] = (rate >> 8) & 0xFF; h[26] = (rate >> 16) & 0xFF; h[27] = (rate >> 24) & 0xFF;
    h[28] = br & 0xFF;   h[29] = (br >> 8) & 0xFF;   h[30] = (br >> 16) & 0xFF;   h[31] = (br >> 24) & 0xFF;
}

static void ptt_voice_task(void *arg) {
    (void)arg;
    const char *nid = identity_node_id();
    if (nid && nid[0]) strlcpy(s_node_id, nid, sizeof(s_node_id));
    if (!noise_ctrl_is_connected() || !s_node_id[0]) {
        set_state(CYD_CHAT_ERROR, "Pair & connect Muse first");
        cyd_audio_play_sfx(CYD_SFX_ERROR);
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }
    if (!cyd_mic_start()) {
        set_state(CYD_CHAT_ERROR, "INMP441 mic init failed");
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    reset_rx();
    s_rx.line_buf = malloc(SUB_LINE_MAX);
    uint8_t *stage = malloc(1536);
    char *b64 = malloc(2100);
    if (!s_rx.line_buf || !stage || !b64) {
        cyd_mic_stop();
        free(stage); free(b64); reset_rx();
        set_state(CYD_CHAT_ERROR, "Out of memory");
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_snap.prompt, "[Voice note]", sizeof(s_snap.prompt));
    s_snap.reply[0] = '\0';
    xSemaphoreGive(s_lock);
    set_state(CYD_CHAT_RECORDING, "Listening (release to send)...");

    static const char *json_hdrs[] = { "Content-Type", "application/json", NULL };
    char head[256];
    int hlen = snprintf(head, sizeof(head),
        "{\"node_id\":\"%s\",\"message\":\"\",\"output_modality\":\"text\",\"device\":\"mcu-wearable\","
        "\"items\":[{\"type\":\"file\",\"mime_type\":\"audio/wav\",\"filename\":\"voice_note.wav\",\"data_base64\":\"",
        s_node_id);

    s_rx.post_id = noise_ctrl_req_open("POST", "/chat/stream", json_hdrs, false, post_cb, NULL);
    bool ok = s_rx.post_id && noise_ctrl_req_send(s_rx.post_id, head, (size_t)hlen, false, 3000);

    make_streaming_wav_hdr(stage, 16000);
    size_t stage_len = 44;
    int64_t t0 = esp_timer_get_time();
    int max_peak = 0;
    size_t total_frames = 0;

    int16_t pcm[128];
    while (ok && s_ptt_held && !s_ptt_cancel) {
        int peak = 0;
        size_t frames = cyd_mic_read(pcm, 128, &peak);
        if (peak > max_peak) max_peak = peak;
        total_frames += frames;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_snap.mic_level_pct = peak;
        s_snap.seq++;
        xSemaphoreGive(s_lock);

        const uint8_t *p = (const uint8_t *)pcm;
        size_t n = frames * 2;
        while (ok && n > 0) {
            size_t take = (1536 - stage_len) < n ? (1536 - stage_len) : n;
            memcpy(stage + stage_len, p, take);
            stage_len += take;
            p += take;
            n -= take;
            if (stage_len == 1536) {
                size_t olen = 0;
                mbedtls_base64_encode((unsigned char *)b64, 2100, &olen, stage, stage_len);
                ok = noise_ctrl_req_send(s_rx.post_id, b64, olen, false, 1500);
                stage_len = 0;
            }
        }
        if ((esp_timer_get_time() - t0) > (PTT_MAX_MS * 1000LL)) break;
    }

    cyd_mic_stop();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_snap.mic_level_pct = 0;
    xSemaphoreGive(s_lock);

    int64_t dur_ms = (esp_timer_get_time() - t0) / 1000;
    if (s_ptt_cancel || dur_ms < 300 || !ok) {
        free(stage); free(b64); reset_rx();
        set_state(CYD_CHAT_IDLE, dur_ms < 300 ? "Hold to talk (>0.3s)" : "Voice note cancelled");
        s_turn_busy = false;
        vTaskDelete(NULL);
        return;
    }

    if (max_peak == 0 && total_frames > 1600) {
        ESP_LOGW(TAG, "INMP441 recorded digital silence (mic not wired yet?)");
    }

    /* Open subscription BEFORE sending final voice-note chunk */
    s_rx.sub_id = noise_ctrl_req_open("POST", "/chat/subscribe", json_hdrs, false, sub_cb, NULL);
    ok = s_rx.sub_id && noise_ctrl_req_send(s_rx.sub_id, "{}", 2, true, 3000);
    if (ok) {
        size_t olen = 0;
        if (stage_len > 0) {
            mbedtls_base64_encode((unsigned char *)b64, 2048, &olen, stage, stage_len);
        }
        static const char tail[] = "\"}]}";
        memcpy(b64 + olen, tail, sizeof(tail) - 1);
        olen += sizeof(tail) - 1;
        ok = noise_ctrl_req_send(s_rx.post_id, b64, olen, true, 3000);
    }

    free(stage);
    free(b64);

    if (!ok) {
        set_state(CYD_CHAT_ERROR, "Voice upload failed");
        cyd_audio_play_sfx(CYD_SFX_ERROR);
    } else {
        cyd_audio_play_sfx(CYD_SFX_SEND);
        wait_for_reply_loop();
    }

    reset_rx();
    s_turn_busy = false;
    vTaskDelete(NULL);
}

/* ---- Public API ---- */

void cyd_chat_init(void) {
    s_lock = xSemaphoreCreateMutex();
    strlcpy(s_snap.status_line, "Ready — tap a macro or hold Talk", sizeof(s_snap.status_line));
}

void cyd_chat_set_node_id(const char *node_id) {
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_node_id, node_id ? node_id : "", sizeof(s_node_id));
    xSemaphoreGive(s_lock);
}

bool cyd_chat_send_text(const char *prompt) {
    if (!prompt || !prompt[0] || s_turn_busy) return false;
    char *copy = strdup(prompt);
    if (!copy) return false;
    s_turn_busy = true;
    if (xTaskCreate(text_turn_task, "cyd_chat", 4608, copy, 4, NULL) != pdPASS) {
        free(copy);
        s_turn_busy = false;
        return false;
    }
    return true;
}

bool cyd_chat_send_sketch(const char *sd_rel_path, const char *vm_path) {
    if (!sd_rel_path || !vm_path || s_turn_busy) return false;
    sketch_args_t *a = calloc(1, sizeof(*a));
    if (!a) return false;
    strlcpy(a->sd_path, sd_rel_path, sizeof(a->sd_path));
    strlcpy(a->vm_path, vm_path, sizeof(a->vm_path));
    s_turn_busy = true;
    if (xTaskCreate(sketch_turn_task, "cyd_sketch", 5120, a, 4, NULL) != pdPASS) {
        free(a);
        s_turn_busy = false;
        return false;
    }
    return true;
}

bool cyd_chat_ptt_start(void) {
    if (s_turn_busy) return false;
    s_ptt_held = true;
    s_ptt_cancel = false;
    s_turn_busy = true;
    if (xTaskCreate(ptt_voice_task, "cyd_ptt", 5120, NULL, 5, NULL) != pdPASS) {
        s_ptt_held = false;
        s_turn_busy = false;
        return false;
    }
    return true;
}

void cyd_chat_ptt_stop(void) {
    s_ptt_held = false;
}

void cyd_chat_ptt_cancel(void) {
    s_ptt_cancel = true;
    s_ptt_held = false;
}

void cyd_chat_get_snapshot(cyd_chat_snapshot_t *out) {
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_snap;
    xSemaphoreGive(s_lock);
}
