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
 * CYD Desk Command Deck — Muse Agent Tools & USB Console Commands
 *
 * Advertises and handles:
 *  - sensors.read        : ambient light (LDR GPIO34), backlight %, SD status, free heap
 *  - cyd.notify          : rich notification card + optional chime & RGB pulse
 *  - cyd.timer           : focus/Pomodoro timer control (start/pause/reset/status)
 *  - cyd.deck            : update the 6 touch macro buttons on /sdcard/cyd/deck.json
 *  - led.set             : onboard RGB LED (solid/breathe/blink/rainbow/auto/off)
 *  - audio.tone          : DAC speaker tone/SFX (GPIO26)
 *  - audio.play          : play PCM WAV file from /sdcard on DAC speaker
 *  - sdcard.list         : list files on the microSD card
 *  - sdcard.sync_from_vm : pull file from Muse VM -> /sdcard (async)
 *  - sdcard.upload_to_vm : push file from /sdcard -> Muse VM (async)
 */

#include "cyd_deck.h"
#include "cyd_audio.h"
#include "cyd_avatar.h"
#include "cyd_chat.h"
#include "cyd_hw.h"
#include "cyd_jpeg.h"
#include "cyd_mqtt.h"
#include "cyd_prefs.h"
#include "cyd_sd.h"
#include "cyd_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/dns.h"
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

static const char *TAG = "cyd.cmd";

/* ---- JSON helpers ---- */

static cJSON *str_param(const char *desc) {
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", "string");
    if (desc) cJSON_AddStringToObject(p, "description", desc);
    return p;
}

static cJSON *int_param(const char *desc) {
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "type", "integer");
    if (desc) cJSON_AddStringToObject(p, "description", desc);
    return p;
}

static void add_cmd(cJSON *commands, const char *name, const char *desc,
                    cJSON *req, cJSON *opt, int timeout_ms) {
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "description", desc);
    if (req) cJSON_AddItemToObject(c, "required", req);
    if (opt) cJSON_AddItemToObject(c, "optional", opt);
    if (timeout_ms > 0) cJSON_AddNumberToObject(c, "timeout_ms", timeout_ms);
    cJSON_AddItemToObject(commands, name, c);
}

static cJSON *ok_res(cJSON *payload) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", true);
    cJSON_AddItemToObject(r, "payload", payload ? payload : cJSON_CreateObject());
    return r;
}

static cJSON *err_res(const char *code, const char *msg) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", false);
    cJSON *e = cJSON_AddObjectToObject(r, "error");
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "message", msg);
    return r;
}

static cyd_led_pattern_t parse_pattern(const char *s) {
    if (!s || !s[0]) return CYD_LED_SOLID;
    if (strcasecmp(s, "auto") == 0) return CYD_LED_AUTO;
    if (strcasecmp(s, "breathe") == 0) return CYD_LED_BREATHE;
    if (strcasecmp(s, "blink") == 0) return CYD_LED_BLINK;
    if (strcasecmp(s, "rainbow") == 0) return CYD_LED_RAINBOW;
    if (strcasecmp(s, "off") == 0) return CYD_LED_OFF;
    return CYD_LED_SOLID;
}

/* ---- Register Tools in link.register (keep total concise < 8 KB!) ---- */

void cyd_commands_register(cJSON *commands) {
    add_cmd(commands, "sensors.read",
            "Read CYD ambient light (LDR 0-100%), backlight %, microSD status, and free RAM.",
            NULL, NULL, 0);

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "body", str_param("Notification body text."));
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "title", str_param("Card heading."));
        cJSON_AddItemToObject(opt, "color", str_param("Accent: cyan|green|red|amber|purple|#RRGGBB."));
        cJSON_AddItemToObject(opt, "duration_s", int_param("Auto-dismiss seconds (0 = stay until tapped)."));
        cJSON_AddItemToObject(opt, "chime", str_param("SFX: alert|reply|timer|none."));
        add_cmd(commands, "cyd.notify",
                "Show a notification card on the 320x240 CYD screen with optional chime.",
                req, opt, 0);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "action", str_param("start|pause|resume|reset|status"));
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "seconds", int_param("Duration in seconds for start (default 1500)."));
        cJSON_AddItemToObject(opt, "label", str_param("Short timer title (e.g. FOCUS, BREAK)."));
        cJSON_AddItemToObject(opt, "color", str_param("Accent color."));
        add_cmd(commands, "cyd.timer",
                "Control the CYD Desk Focus/Pomodoro countdown timer.",
                req, opt, 0);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "buttons", str_param("JSON array of up to 6 {label,prompt,color,ptt,timer} objects."));
        add_cmd(commands, "cyd.deck",
                "Update the 6 touch macro buttons on the CYD Deck (persisted on microSD).",
                req, NULL, 0);
    }

    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "r", int_param("Red 0-255."));
        cJSON_AddItemToObject(opt, "g", int_param("Green 0-255."));
        cJSON_AddItemToObject(opt, "b", int_param("Blue 0-255."));
        cJSON_AddItemToObject(opt, "pattern", str_param("solid|breathe|blink|rainbow|auto|off"));
        cJSON_AddItemToObject(opt, "backlight_pct", int_param("Manual LCD brightness 5-100, or -1 for auto LDR."));
        add_cmd(commands, "led.set",
                "Control the CYD rear RGB LED halo and/or LCD backlight brightness.",
                NULL, opt, 0);
    }

    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "sfx", str_param("Preset: tap|send|reply|alert|timer|error"));
        cJSON_AddItemToObject(opt, "freq_hz", int_param("Tone frequency 80-8000 Hz."));
        cJSON_AddItemToObject(opt, "duration_ms", int_param("Tone duration 20-3000 ms."));
        cJSON_AddItemToObject(opt, "volume", int_param("Speaker volume 0-100."));
        add_cmd(commands, "audio.tone",
                "Play a chime or tone on the CYD onboard speaker amp (GPIO26).",
                NULL, opt, 0);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "path", str_param("Relative WAV path on microSD, e.g. cyd/audio/chime.wav."));
        add_cmd(commands, "audio.play",
                "Stream an 8-bit or 16-bit PCM WAV file from the microSD card to the speaker.",
                req, NULL, 0);
    }

    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "dir", str_param("Relative folder on microSD (default root)."));
        add_cmd(commands, "sdcard.list",
                "List files and free space on the CYD microSD card.",
                NULL, opt, 0);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "vm_path", str_param("Source path on Muse VM."));
        cJSON_AddItemToObject(req, "sd_path", str_param("Destination relative path on microSD."));
        add_cmd(commands, "sdcard.sync_from_vm",
                "Download a file from this Muse VM onto the CYD microSD card.",
                req, NULL, 60000);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "sd_path", str_param("Source relative path on microSD."));
        cJSON_AddItemToObject(req, "vm_path", str_param("Destination path on Muse VM."));
        add_cmd(commands, "sdcard.upload_to_vm",
                "Upload a file from the CYD microSD card to this Muse VM.",
                req, NULL, 60000);
    }

    {
        cJSON *req = cJSON_CreateObject();
        cJSON_AddItemToObject(req, "path", str_param("Relative baseline JPEG path on microSD, e.g. cyd/images/pic.jpg."));
        add_cmd(commands, "cyd.show_sd_image",
                "Decode and display a cached baseline JPEG straight from the CYD microSD card.",
                req, NULL, 15000);
    }

    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "action", str_param("show | sync | hide (default show)."));
        cJSON_AddItemToObject(opt, "pose", str_param("Optional pose: auto|next|portrait|idle|working|waking|making_something|waiting_for_subagents|milestone_level_up."));
        add_cmd(commands, "cyd.avatar",
                "Display, switch pose, or refresh this Muse's avatar on the CYD screen.",
                NULL, opt, 0);
    }

    {
        cJSON *opt = cJSON_CreateObject();
        cJSON_AddItemToObject(opt, "tz", str_param("POSIX timezone, e.g. EST5EDT,M3.2.0,M11.1.0."));
        cJSON_AddItemToObject(opt, "clock_idle_s", int_param("Idle seconds before Ambient Clock HUD (0=off)."));
        cJSON_AddItemToObject(opt, "rot180", int_param("1 to rotate 180 deg, 0 normal."));
        cJSON_AddItemToObject(opt, "invert", int_param("1 to invert display colors, 0 normal."));
        cJSON_AddItemToObject(opt, "bgr", int_param("1 for BGR color order, 0 for RGB."));
        cJSON_AddItemToObject(opt, "volume", int_param("Speaker volume 0-100."));
        add_cmd(commands, "cyd.settings",
                "Read or update persistent NVS display, timezone, clock, and audio settings.",
                NULL, opt, 0);
    }
}

/* ---- Async SD Sync Worker ---- */

typedef struct {
    bool is_upload;
    char vm_path[128];
    char sd_path[128];
    char request_id[80];
    noise_ctrl_session_generation_t gen;
} sd_sync_task_args_t;

static void sd_sync_worker(void *arg) {
    sd_sync_task_args_t *a = (sd_sync_task_args_t *)arg;
    size_t bytes = 0;
    char err[80] = {0};
    bool ok = a->is_upload
        ? cyd_sd_upload_to_vm(a->sd_path, a->vm_path, true, &bytes, err, sizeof(err))
        : cyd_sd_sync_from_vm(a->vm_path, a->sd_path, &bytes, err, sizeof(err));

    cJSON *res;
    if (ok) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "bytes", (double)bytes);
        cJSON_AddStringToObject(p, "vm_path", a->vm_path);
        cJSON_AddStringToObject(p, "sd_path", a->sd_path);
        res = ok_res(p);
    } else {
        res = err_res("sd_sync_failed", err[0] ? err : "transfer failed");
    }
    noise_ctrl_send_command_result(a->gen, a->request_id, res);
    free(a);
    vTaskDelete(NULL);
}

/* ---- Command Dispatcher ---- */

cJSON *cyd_commands_handle(const char *command, cJSON *params,
                           const char *request_id,
                           noise_ctrl_session_generation_t session_generation) {
    if (!command) return NULL;

    if (strcmp(command, "sensors.read") == 0) {
        cyd_ldr_reading_t ldr;
        cyd_hw_read_ldr(&ldr);
        cyd_sd_info_t sd;
        cyd_sd_get_info(&sd);
        int age_s = ldr.updated_us > 0 ? (int)((esp_timer_get_time() - ldr.updated_us) / 1000000LL) : 0;

        cJSON *p = cJSON_CreateObject();
        cJSON *al = cJSON_AddObjectToObject(p, "ambient_light");
        cJSON_AddNumberToObject(al, "value", ldr.light_pct);
        cJSON_AddStringToObject(al, "unit", "%");
        cJSON_AddNumberToObject(al, "age_s", age_s);

        cJSON *mv = cJSON_AddObjectToObject(p, "ldr_voltage");
        cJSON_AddNumberToObject(mv, "value", ldr.raw_mv);
        cJSON_AddStringToObject(mv, "unit", "mV");
        cJSON_AddNumberToObject(mv, "age_s", age_s);

        cJSON_AddNumberToObject(p, "backlight_pct", ldr.backlight_pct);
        cJSON_AddBoolToObject(p, "auto_backlight", ldr.auto_backlight);
        cJSON_AddBoolToObject(p, "sd_mounted", sd.mounted);
        cJSON_AddNumberToObject(p, "sd_free_mb", sd.free_mb);
        cJSON_AddNumberToObject(p, "free_heap_kb",
            (double)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
        return ok_res(p);
    }

    if (strcmp(command, "cyd.notify") == 0) {
        const char *body = cJSON_GetStringValue(cJSON_GetObjectItem(params, "body"));
        if (!body || !body[0]) return err_res("missing_param", "body is required");
        const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(params, "title"));
        const char *color = cJSON_GetStringValue(cJSON_GetObjectItem(params, "color"));
        const char *chime = cJSON_GetStringValue(cJSON_GetObjectItem(params, "chime"));
        cJSON *dur = cJSON_GetObjectItem(params, "duration_s");
        int dur_s = cJSON_IsNumber(dur) ? dur->valueint : 45;

        uint16_t accent = cyd_color_from_str(color, 0x3DFD);
        cyd_ui_show_notification(title ? title : "MUSE", body, accent, dur_s);
        if (!chime || strcasecmp(chime, "none") != 0) {
            if (chime && strcasecmp(chime, "timer") == 0) cyd_audio_play_sfx(CYD_SFX_TIMER_DONE);
            else if (chime && strcasecmp(chime, "reply") == 0) cyd_audio_play_sfx(CYD_SFX_REPLY);
            else cyd_audio_play_sfx(CYD_SFX_ALERT);
        }
        return ok_res(NULL);
    }

    if (strcmp(command, "cyd.timer") == 0) {
        const char *action = cJSON_GetStringValue(cJSON_GetObjectItem(params, "action"));
        if (!action) return err_res("missing_param", "action is required");
        if (strcasecmp(action, "start") == 0) {
            cJSON *sec = cJSON_GetObjectItem(params, "seconds");
            int s = cJSON_IsNumber(sec) ? sec->valueint : 1500;
            const char *lbl = cJSON_GetStringValue(cJSON_GetObjectItem(params, "label"));
            const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(params, "color"));
            cyd_ui_timer_start(s, lbl ? lbl : "FOCUS", cyd_color_from_str(col, 0xEA28));
            cyd_ui_set_tab(CYD_TAB_CARD);
            cyd_audio_play_sfx(CYD_SFX_SEND);
        } else if (strcasecmp(action, "pause") == 0) {
            cyd_ui_timer_pause(true);
        } else if (strcasecmp(action, "resume") == 0) {
            cyd_ui_timer_pause(false);
        } else if (strcasecmp(action, "reset") == 0) {
            cyd_ui_timer_reset();
        } else if (strcasecmp(action, "status") != 0) {
            return err_res("invalid_params", "action must be start|pause|resume|reset|status");
        }
        cyd_timer_state_t t;
        cyd_ui_timer_get(&t);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddBoolToObject(p, "active", t.active);
        cJSON_AddBoolToObject(p, "paused", t.paused);
        cJSON_AddStringToObject(p, "label", t.label);
        cJSON_AddNumberToObject(p, "remaining_sec", t.remaining_sec);
        cJSON_AddNumberToObject(p, "total_sec", t.total_sec);
        return ok_res(p);
    }

    if (strcmp(command, "cyd.deck") == 0) {
        cJSON *btns = cJSON_GetObjectItem(params, "buttons");
        cJSON *parsed = NULL;
        if (cJSON_IsString(btns) && btns->valuestring) {
            parsed = cJSON_Parse(btns->valuestring);
            btns = parsed;
        }
        if (!cJSON_IsArray(btns)) {
            cJSON_Delete(parsed);
            return err_res("invalid_params", "buttons must be a JSON array");
        }
        cyd_deck_button_t deck[CYD_DECK_MAX_BUTTONS];
        cyd_sd_load_deck(deck);
        int idx = 0;
        cJSON *it;
        cJSON_ArrayForEach(it, btns) {
            if (idx >= CYD_DECK_MAX_BUTTONS) break;
            const char *lbl = cJSON_GetStringValue(cJSON_GetObjectItem(it, "label"));
            const char *prm = cJSON_GetStringValue(cJSON_GetObjectItem(it, "prompt"));
            const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(it, "color"));
            cJSON *ptt = cJSON_GetObjectItem(it, "ptt");
            cJSON *tmr = cJSON_GetObjectItem(it, "timer");
            if (lbl && lbl[0]) strlcpy(deck[idx].label, lbl, sizeof(deck[idx].label));
            if (prm) strlcpy(deck[idx].prompt, prm, sizeof(deck[idx].prompt));
            if (col && col[0]) deck[idx].color565 = cyd_color_from_str(col, deck[idx].color565);
            deck[idx].is_ptt = cJSON_IsTrue(ptt);
            deck[idx].is_timer = cJSON_IsTrue(tmr);
            idx++;
        }
        cJSON_Delete(parsed);
        bool saved = cyd_sd_save_deck(deck);
        cyd_ui_reload_deck();
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "updated", idx);
        cJSON_AddBoolToObject(p, "saved_to_sd", saved);
        return ok_res(p);
    }

    if (strcmp(command, "led.set") == 0) {
        cJSON *jr = cJSON_GetObjectItem(params, "r");
        cJSON *jg = cJSON_GetObjectItem(params, "g");
        cJSON *jb = cJSON_GetObjectItem(params, "b");
        const char *pat_s = cJSON_GetStringValue(cJSON_GetObjectItem(params, "pattern"));
        cJSON *bl = cJSON_GetObjectItem(params, "backlight_pct");

        if (jr || jg || jb || pat_s) {
            int r = cJSON_IsNumber(jr) ? jr->valueint : 0;
            int g = cJSON_IsNumber(jg) ? jg->valueint : 0;
            int b = cJSON_IsNumber(jb) ? jb->valueint : 0;
            if (r < 0) r = 0;
            if (r > 255) r = 255;
            if (g < 0) g = 0;
            if (g > 255) g = 255;
            if (b < 0) b = 0;
            if (b > 255) b = 255;
            cyd_hw_led_set_override((uint8_t)r, (uint8_t)g, (uint8_t)b, parse_pattern(pat_s));
        }
        if (cJSON_IsNumber(bl)) {
            if (bl->valueint < 0) cyd_hw_set_auto_backlight(true);
            else cyd_hw_set_backlight_pct(bl->valueint);
        }
        return ok_res(NULL);
    }

    if (strcmp(command, "audio.tone") == 0) {
        cJSON *vol = cJSON_GetObjectItem(params, "volume");
        if (cJSON_IsNumber(vol)) cyd_audio_set_volume(vol->valueint);
        const char *sfx = cJSON_GetStringValue(cJSON_GetObjectItem(params, "sfx"));
        cJSON *fq = cJSON_GetObjectItem(params, "freq_hz");
        cJSON *ms = cJSON_GetObjectItem(params, "duration_ms");
        if (sfx && sfx[0]) {
            if (strcasecmp(sfx, "tap") == 0) cyd_audio_play_sfx(CYD_SFX_TAP);
            else if (strcasecmp(sfx, "send") == 0) cyd_audio_play_sfx(CYD_SFX_SEND);
            else if (strcasecmp(sfx, "reply") == 0) cyd_audio_play_sfx(CYD_SFX_REPLY);
            else if (strcasecmp(sfx, "timer") == 0) cyd_audio_play_sfx(CYD_SFX_TIMER_DONE);
            else if (strcasecmp(sfx, "error") == 0) cyd_audio_play_sfx(CYD_SFX_ERROR);
            else cyd_audio_play_sfx(CYD_SFX_ALERT);
        } else if (cJSON_IsNumber(fq)) {
            cyd_audio_play_tone(fq->valueint, cJSON_IsNumber(ms) ? ms->valueint : 200);
        }
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "volume", cyd_audio_get_volume());
        return ok_res(p);
    }

    if (strcmp(command, "audio.play") == 0) {
        const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(params, "path"));
        if (!path || !path[0]) return err_res("missing_param", "path is required");
        bool queued = (strncmp(path, "http://", 7) == 0) ? cyd_audio_play_url(path) : cyd_audio_play_wav(path);
        if (!queued) return err_res("audio_busy", "could not queue wav playback");
        return ok_res(NULL);
    }

    if (strcmp(command, "sdcard.list") == 0) {
        const char *dir = cJSON_GetStringValue(cJSON_GetObjectItem(params, "dir"));
        cyd_sd_info_t info;
        cyd_sd_get_info(&info);
        cJSON *p = cJSON_CreateObject();
        cJSON_AddBoolToObject(p, "mounted", info.mounted);
        cJSON_AddStringToObject(p, "card", info.card_name);
        cJSON_AddNumberToObject(p, "total_mb", info.total_mb);
        cJSON_AddNumberToObject(p, "free_mb", info.free_mb);
        cJSON_AddItemToObject(p, "entries", cyd_sd_list_json(dir));
        return ok_res(p);
    }

    if (strcmp(command, "sdcard.sync_from_vm") == 0 || strcmp(command, "sdcard.upload_to_vm") == 0) {
        const char *vp = cJSON_GetStringValue(cJSON_GetObjectItem(params, "vm_path"));
        const char *sp = cJSON_GetStringValue(cJSON_GetObjectItem(params, "sd_path"));
        if (!vp || !vp[0] || !sp || !sp[0]) {
            return err_res("missing_param", "vm_path and sd_path are required");
        }
        sd_sync_task_args_t *a = calloc(1, sizeof(*a));
        if (!a) return err_res("out_of_memory", "alloc failed");
        a->is_upload = (strcmp(command, "sdcard.upload_to_vm") == 0);
        strlcpy(a->vm_path, vp, sizeof(a->vm_path));
        strlcpy(a->sd_path, sp, sizeof(a->sd_path));
        strlcpy(a->request_id, request_id ? request_id : "", sizeof(a->request_id));
        a->gen = session_generation;
        if (xTaskCreate(sd_sync_worker, "cyd_sd_sync", 4608, a, 3, NULL) != pdPASS) {
            free(a);
            return err_res("out_of_memory", "task start failed");
        }
        cJSON *async = cJSON_CreateObject();
        cJSON_AddBoolToObject(async, "_async", true);
        return async;
    }

    if (strcmp(command, "cyd.show_sd_image") == 0) {
        const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(params, "path"));
        if (!path || !path[0]) return err_res("missing_param", "path is required");
        char err[80] = {0};
        if (!cyd_jpeg_draw_sd(path, err, sizeof(err))) {
            return err_res("jpeg_error", err[0] ? err : "failed to draw SD JPEG");
        }
        return ok_res(NULL);
    }

    if (strcmp(command, "cyd.avatar") == 0) {
        const char *act = cJSON_GetStringValue(cJSON_GetObjectItem(params, "action"));
        const char *pose = cJSON_GetStringValue(cJSON_GetObjectItem(params, "pose"));
        if (pose && pose[0]) {
            cyd_avatar_set_pose(pose);
        }
        if (!act || !act[0]) act = "show";
        if (strcmp(act, "hide") == 0) {
            cyd_ui_enter_avatar(false);
        } else if (strcmp(act, "sync") == 0) {
            cyd_ui_enter_avatar(true);
            cyd_avatar_fetch_async(true);
        } else {
            cyd_ui_enter_avatar(true);
        }
        cyd_avatar_info_t av;
        cyd_avatar_get_info(&av);
        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "action", act);
        cJSON_AddStringToObject(out, "pose", av.active_pose);
        cJSON_AddBoolToObject(out, "auto_pose", av.auto_pose);
        cJSON_AddStringToObject(out, "status", av.status_msg);
        cJSON_AddNumberToObject(out, "bytes", (double)av.bytes);
        return ok_res(out);
    }

    if (strcmp(command, "cyd.settings") == 0) {
        cyd_prefs_t p = *cyd_prefs_get();
        bool changed = false;
        const char *tz = cJSON_GetStringValue(cJSON_GetObjectItem(params, "tz"));
        cJSON *idle = cJSON_GetObjectItem(params, "clock_idle_s");
        cJSON *rot = cJSON_GetObjectItem(params, "rot180");
        cJSON *inv = cJSON_GetObjectItem(params, "invert");
        cJSON *bgr = cJSON_GetObjectItem(params, "bgr");
        cJSON *vol = cJSON_GetObjectItem(params, "volume");
        if (tz && tz[0]) { strlcpy(p.tz, tz, sizeof(p.tz)); changed = true; }
        if (cJSON_IsNumber(idle) && idle->valueint >= 0) { p.clock_idle_s = (uint16_t)idle->valueint; changed = true; }
        if (cJSON_IsNumber(rot)) { cyd_ui_set_rotation_180(rot->valueint != 0); p.rot180 = (rot->valueint != 0); changed = true; }
        if (cJSON_IsNumber(inv)) { cyd_ui_set_invert(inv->valueint != 0); p.invert = (inv->valueint != 0); changed = true; }
        if (cJSON_IsNumber(bgr)) { cyd_ui_set_bgr(bgr->valueint != 0); p.bgr = (bgr->valueint != 0); changed = true; }
        if (cJSON_IsNumber(vol)) { cyd_audio_set_volume(vol->valueint); p.volume = (uint8_t)cyd_audio_get_volume(); changed = true; }
        if (changed) cyd_prefs_save(&p);

        cJSON *out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "tz", p.tz);
        cJSON_AddNumberToObject(out, "clock_idle_s", p.clock_idle_s);
        cJSON_AddBoolToObject(out, "rot180", p.rot180);
        cJSON_AddBoolToObject(out, "invert", p.invert);
        cJSON_AddBoolToObject(out, "bgr", p.bgr);
        cJSON_AddNumberToObject(out, "volume", p.volume);
        cJSON_AddBoolToObject(out, "touch_calibrated", p.cal_valid);
        return ok_res(out);
    }

    return NULL; /* not handled by cyd-deck */
}

/* ---- USB Serial Console Commands (>sd.*, >cyd.*) ---- */

bool cyd_console_command(const char *line) {
    if (!line || !line[0]) return false;
    if (cyd_sd_console_command(line)) return true;
    if (cyd_avatar_console_command(line)) return true;

    if (strcmp(line, "cyd.info") == 0) {
        cyd_ldr_reading_t ldr;
        cyd_hw_read_ldr(&ldr);
        cyd_sd_info_t sd;
        cyd_sd_get_info(&sd);
        const cyd_prefs_t *pr = cyd_prefs_get();
        printf("@cyd.info {\"ldr_pct\":%d,\"ldr_adc\":%d,\"ldr_mv\":%d,\"bl_pct\":%d,"
               "\"rot180\":%s,\"inv\":%s,\"bgr\":%s,\"cal\":%s,\"tz\":\"%s\","
               "\"sd_mounted\":%s,\"sd_name\":\"%s\",\"sd_total_mb\":%u,\"sd_free_mb\":%u,\"heap_kb\":%u}\n",
               ldr.light_pct, ldr.raw_adc, ldr.raw_mv, ldr.backlight_pct,
               pr->rot180 ? "true" : "false", pr->invert ? "true" : "false",
               pr->bgr ? "true" : "false", pr->cal_valid ? "true" : "false", pr->tz,
               sd.mounted ? "true" : "false", sd.card_name,
               (unsigned)sd.total_mb, (unsigned)sd.free_mb,
               (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024));
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.bgr=", 8) == 0) {
        cyd_ui_set_bgr(line[8] == '1');
        printf("@cyd.bgr %d\n", line[8] == '1' ? 1 : 0);
        fflush(stdout);
        return true;
    }
    if (strcmp(line, "cyd.cal") == 0) {
        cyd_ui_start_calibration();
        printf("@cyd.cal started\n");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.clock", 9) == 0) {
        bool en = (line[9] == '=') ? (line[10] != '0') : true;
        cyd_ui_enter_clock(en);
        printf("@cyd.clock %d\n", en ? 1 : 0);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.tz=", 7) == 0) {
        cyd_prefs_t pr = *cyd_prefs_get();
        strlcpy(pr.tz, line + 7, sizeof(pr.tz));
        cyd_prefs_save(&pr);
        printf("@cyd.tz %s\n", pr.tz);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.img=", 8) == 0) {
        char err[80] = {0};
        bool ok = cyd_jpeg_draw_sd(line + 8, err, sizeof(err));
        printf("@cyd.img %s %s\n", ok ? "ok" : "error", ok ? "" : err);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.rot=", 8) == 0) {
        cyd_ui_set_rotation_180(line[8] == '1');
        printf("@cyd.rot %d\n", cyd_ui_get_rotation_180() ? 1 : 0);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.inv=", 8) == 0) {
        cyd_ui_set_invert(line[8] == '1');
        printf("@cyd.inv ok\n");
        fflush(stdout);
        return true;
    }
    if (strcmp(line, "cyd.beep") == 0) {
        cyd_audio_play_sfx(CYD_SFX_ALERT);
        printf("@cyd.beep ok\n");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.wav=", 8) == 0) {
        bool ok = cyd_audio_play_wav(line + 8);
        printf("@cyd.wav %s\n", ok ? "ok" : "error");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.play_url=", 13) == 0) {
        bool ok = cyd_audio_play_url(line + 13);
        printf("@cyd.play_url %s\n", ok ? "ok" : "error");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.vol=", 8) == 0) {
        int v = atoi(line + 8);
        if (v < 0) v = 0;
        if (v > 100) v = 100;
        cyd_audio_set_volume(v);
        cyd_prefs_t pr = *cyd_prefs_get();
        pr.volume = v;
        cyd_prefs_save(&pr);
        printf("@cyd.vol %d\n", v);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.ptt=", 8) == 0) {
        const char *act = line + 8;
        bool ok = true;
        if (strcmp(act, "start") == 0) {
            cyd_ui_set_tab(CYD_TAB_DECK);
            ok = cyd_chat_ptt_start();
        } else if (strcmp(act, "stop") == 0) {
            cyd_chat_ptt_stop();
        } else if (strcmp(act, "cancel") == 0) {
            cyd_chat_ptt_cancel();
        } else if (strcmp(act, "toggle") == 0) {
            if (cyd_chat_is_recording()) cyd_chat_ptt_stop();
            else { cyd_ui_set_tab(CYD_TAB_DECK); ok = cyd_chat_ptt_start(); }
        } else {
            ok = false;
        }
        printf("@cyd.ptt %s\n", ok ? "ok" : "error");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.tab=", 8) == 0) {
        int t = atoi(line + 8);
        if (t >= 0 && t <= 3) cyd_ui_set_tab((cyd_tab_t)t);
        printf("@cyd.tab %d\n", t);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.notify=", 11) == 0) {
        cyd_ui_show_notification("DESK ALERT", line + 11, 0x3DFD, 30);
        cyd_audio_play_sfx(CYD_SFX_ALERT);
        printf("@cyd.notify ok\n");
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.led=", 8) == 0) {
        unsigned r = 0, g = 0, b = 0;
        char pat[16] = "solid";
        sscanf(line + 8, "%u,%u,%u,%15s", &r, &g, &b, pat);
        cyd_hw_led_set_override((uint8_t)r, (uint8_t)g, (uint8_t)b, parse_pattern(pat));
        printf("@cyd.led ok\n");
        fflush(stdout);
        return true;
    }
    if (strcmp(line, "cyd.mqtt?") == 0) {
        cyd_mqtt_status_t mq;
        cyd_mqtt_get_status(&mq);
        printf("@cyd.mqtt {\"configured\":%s,\"connected\":%s,\"host\":\"%s\",\"port\":%u,\"base\":\"%s\"}\n",
               mq.configured ? "true" : "false", mq.connected ? "true" : "false",
               mq.host, (unsigned)mq.port, mq.base_topic);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.mqtt=", 9) == 0) {
        const char *arg = line + 9;
        cyd_prefs_t pr = *cyd_prefs_get();
        if (strcmp(arg, "off") == 0 || !arg[0]) {
            pr.mqtt_host[0] = '\0';
            pr.mqtt_user[0] = '\0';
            pr.mqtt_pass[0] = '\0';
            cyd_prefs_save(&pr);
            cyd_mqtt_reload_config();
            printf("@cyd.mqtt disabled\n");
        } else {
            /* Format: host[,port[,user[,pass]]] */
            char tmp[192];
            strlcpy(tmp, arg, sizeof(tmp));
            char *p1 = strchr(tmp, ',');
            char *p2 = p1 ? strchr(p1 + 1, ',') : NULL;
            char *p3 = p2 ? strchr(p2 + 1, ',') : NULL;
            if (p1) *p1++ = '\0';
            if (p2) *p2++ = '\0';
            if (p3) *p3++ = '\0';

            strlcpy(pr.mqtt_host, tmp, sizeof(pr.mqtt_host));
            int port = (p1 && p1[0]) ? atoi(p1) : 1883;
            pr.mqtt_port = (port > 0 && port <= 65535) ? (uint16_t)port : 1883;
            strlcpy(pr.mqtt_user, (p2 && p2[0]) ? p2 : "", sizeof(pr.mqtt_user));
            strlcpy(pr.mqtt_pass, (p3 && p3[0]) ? p3 : "", sizeof(pr.mqtt_pass));
            cyd_prefs_save(&pr);
            cyd_mqtt_reload_config();
            printf("@cyd.mqtt saved host=%s port=%u user=%s\n",
                   pr.mqtt_host, (unsigned)pr.mqtt_port, pr.mqtt_user[0] ? pr.mqtt_user : "(anon)");
        }
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.pose=", 9) == 0) {
        const char *p = line + 9;
        bool ok = cyd_avatar_set_pose(p);
        cyd_ui_enter_avatar(true);
        cyd_avatar_info_t av;
        cyd_avatar_get_info(&av);
        printf("@cyd.pose %s active=\"%s\" auto=%s mask=%u\n",
               ok ? "ok" : "fallback", av.active_pose,
               av.auto_pose ? "true" : "false", (unsigned)av.poses_mask);
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.avatar", 10) == 0) {
        if (strcmp(line, "cyd.avatar=hide") == 0 || strcmp(line, "cyd.avatar=0") == 0) {
            cyd_ui_enter_avatar(false);
            printf("@cyd.avatar hidden\n");
        } else if (strcmp(line, "cyd.avatar=sync") == 0) {
            cyd_ui_enter_avatar(true);
            cyd_avatar_fetch_async(true);
            printf("@cyd.avatar syncing\n");
        } else {
            cyd_ui_enter_avatar(true);
            cyd_avatar_info_t av;
            cyd_avatar_get_info(&av);
            printf("@cyd.avatar shown status=\"%s\" bytes=%u\n", av.status_msg, (unsigned)av.bytes);
        }
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.ask=", 8) == 0) {
        bool ok = cyd_chat_send_text(line + 8);
        printf("@cyd.ask %s\n", ok ? "sent" : "busy");
        fflush(stdout);
        return true;
    }
    if (strcmp(line, "cyd.dns") == 0) {
        for (int i = 0; i < DNS_MAX_SERVERS; i++) {
            const ip_addr_t *srv = dns_getserver(i);
            printf("@cyd.dns srv[%d]=%s\n", i, srv ? ipaddr_ntoa(srv) : "null");
        }
        const char *hosts[2] = {"api.muse.ai", "hatch.metaaivm.com"};
        for (int h = 0; h < 2; h++) {
            struct addrinfo hints = {0}, *res = NULL;
            hints.ai_socktype = SOCK_STREAM;
            hints.ai_family = AF_UNSPEC;
            int r = getaddrinfo(hosts[h], NULL, &hints, &res);
            char ipbuf[64] = "none";
            if (r == 0 && res) {
                if (res->ai_family == AF_INET) {
                    inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, ipbuf, sizeof(ipbuf));
                } else if (res->ai_family == AF_INET6) {
                    inet_ntop(AF_INET6, &((struct sockaddr_in6 *)res->ai_addr)->sin6_addr, ipbuf, sizeof(ipbuf));
                }
                freeaddrinfo(res);
            }
            printf("@cyd.dns getaddrinfo(%s,UNSPEC) r=%d ip=%s\n", hosts[h], r, ipbuf);
        }
        /* Raw UDP DNS query to srv[0] for hatch.metaaivm.com A record */
        const ip_addr_t *s0 = dns_getserver(0);
        if (s0 && !ip_addr_isany(s0) && IP_IS_V4(s0)) {
            int fd = socket(AF_INET, SOCK_DGRAM, 0);
            if (fd >= 0) {
                struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                struct sockaddr_in dst = {0};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(53);
                dst.sin_addr.s_addr = ip_2_ip4(s0)->addr;
                static const uint8_t qpkt[] = {
                    0x12,0x34, 0x01,0x00, 0x00,0x01, 0x00,0x00, 0x00,0x00, 0x00,0x00,
                    5,'h','a','t','c','h', 8,'m','e','t','a','a','i','v','m', 3,'c','o','m', 0,
                    0x00,0x01, 0x00,0x01
                };
                sendto(fd, qpkt, sizeof(qpkt), 0, (struct sockaddr *)&dst, sizeof(dst));
                static uint8_t rbuf[256];
                struct sockaddr_in from = {0};
                socklen_t flen = sizeof(from);
                int n = recvfrom(fd, rbuf, sizeof(rbuf), 0, (struct sockaddr *)&from, &flen);
                close(fd);
                if (n >= 12) {
                    uint16_t flags = ((uint16_t)rbuf[2] << 8) | rbuf[3];
                    uint16_t qd = ((uint16_t)rbuf[4] << 8) | rbuf[5];
                    uint16_t an = ((uint16_t)rbuf[6] << 8) | rbuf[7];
                    printf("@cyd.dns raw from=%s len=%d flags=0x%04x rcode=%u qd=%u an=%u\n",
                           inet_ntoa(from.sin_addr), n, flags, (unsigned)(flags & 0xF), qd, an);
                } else {
                    printf("@cyd.dns raw recv=%d\n", n);
                }
            }
        }
        fflush(stdout);
        return true;
    }
    if (strncmp(line, "cyd.dns=", 8) == 0) {
        ip_addr_t ip;
        if (ipaddr_aton(line + 8, &ip)) {
            dns_setserver(1, &ip);
            printf("@cyd.dns set backup=%s\n", ipaddr_ntoa(&ip));
        } else {
            printf("@cyd.dns invalid\n");
        }
        fflush(stdout);
        return true;
    }
    return false;
}
