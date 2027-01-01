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
 * Lightweight MQTT 3.1.1 Client + Home Assistant MQTT Auto-Discovery
 *
 * Designed specifically for zero-PSRAM ESP32 CYD running alongside Meta's Muse
 * Noise WebSocket session:
 *  - Pure lwIP TCP socket (~3 KB static buffers, zero heap fragmentation)
 *  - Retained LWT availability (cyd/<id>/status: online/offline)
 *  - Auto-discovers 10 native HA entities under one "Muse CYD Desk Deck" device:
 *      Sensors : Ambient Light %, Muse Status, Wi-Fi RSSI, Free Heap KB
 *      Lights  : Rear RGB Halo (RGB + effects), LCD Backlight (brightness 5-100%)
 *      Switch  : Auto Backlight (LDR)
 *      Select  : Screen View (Avatar / Deck / Card / Draw / Sys / Clock)
 *      Buttons : Speaker Chime, Sync Muse Avatar
 *  - Extra automation command topics (cyd/<id>/notify/set, ask/set, timer/set)
 *  - Touch Deck -> HA trigger topic (cyd/<id>/button for tiles prefixed "ha:")
 */

#include "cyd_mqtt.h"
#include "cyd_audio.h"
#include "cyd_avatar.h"
#include "cyd_chat.h"
#include "cyd_hw.h"
#include "cyd_prefs.h"
#include "cyd_ui.h"
#include "cJSON.h"
#include "noise_control.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

static const char *TAG = "cyd.mqtt";

#define MQTT_TX_CAP        1152
#define MQTT_RX_CAP        1152
#define MQTT_JSON_CAP      960
#define MQTT_KEEPALIVE_S   30
#define MQTT_PING_INT_US   20000000LL
#define MQTT_TELEM_INT_US  15000000LL

static SemaphoreHandle_t s_lock;
static char s_dev_id[32] = "cyd_deck";
static char s_base[48] = "cyd/cyd_deck";
static volatile bool s_connected = false;
static volatile bool s_reload_req = false;
static volatile bool s_state_dirty = true;
static volatile bool s_task_running = false;
static char s_pending_btn[64] = {0};
static char *s_pending_reply = NULL;

/* Allocated only while MQTT broker is configured (0 bytes RAM when unconfigured!) */
static uint8_t *s_tx = NULL;
static uint8_t *s_rx = NULL;
static char *s_json_buf = NULL;

/* ---- Wire Helpers ---- */

static int encode_rem_len(uint8_t *out, size_t len) {
    int n = 0;
    do {
        uint8_t b = (uint8_t)(len % 128);
        len /= 128;
        if (len > 0) b |= 0x80;
        out[n++] = b;
    } while (len > 0 && n < 4);
    return n;
}

static size_t put_str(uint8_t *dst, const char *s) {
    size_t n = s ? strlen(s) : 0;
    dst[0] = (uint8_t)((n >> 8) & 0xFF);
    dst[1] = (uint8_t)(n & 0xFF);
    if (n > 0) memcpy(dst + 2, s, n);
    return 2 + n;
}

static bool sock_write_all(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int r = send(fd, buf + off, len - off, 0);
        if (r <= 0) return false;
        off += (size_t)r;
    }
    return true;
}

static bool sock_read_exact(int fd, uint8_t *buf, size_t len, int timeout_ms) {
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t off = 0;
    while (off < len) {
        int r = recv(fd, buf + off, len - off, 0);
        if (r <= 0) return false;
        off += (size_t)r;
    }
    return true;
}

static bool mqtt_publish(int fd, const char *topic, const char *payload, bool retain) {
    if (fd < 0 || !topic) return false;
    if (!payload) payload = "";
    size_t tlen = strlen(topic);
    size_t plen = strlen(payload);
    size_t body = 2 + tlen + plen;
    uint8_t rl[4];
    int rl_n = encode_rem_len(rl, body);
    if (1 + rl_n + body > MQTT_TX_CAP) {
        ESP_LOGW(TAG, "TX overflow (%u bytes) on %s", (unsigned)(1 + rl_n + body), topic);
        return false;
    }
    size_t p = 0;
    s_tx[p++] = (uint8_t)(0x30 | (retain ? 0x01 : 0x00));
    memcpy(s_tx + p, rl, (size_t)rl_n); p += (size_t)rl_n;
    p += put_str(s_tx + p, topic);
    if (plen > 0) { memcpy(s_tx + p, payload, plen); p += plen; }
    return sock_write_all(fd, s_tx, p);
}

static bool mqtt_subscribe(int fd, uint16_t pkt_id, const char *filter) {
    size_t flen = strlen(filter);
    size_t body = 2 + 2 + flen + 1;
    uint8_t rl[4];
    int rl_n = encode_rem_len(rl, body);
    if (1 + rl_n + body > MQTT_TX_CAP) return false;
    size_t p = 0;
    s_tx[p++] = 0x82; /* SUBSCRIBE QoS 1 header */
    memcpy(s_tx + p, rl, (size_t)rl_n); p += (size_t)rl_n;
    s_tx[p++] = (uint8_t)((pkt_id >> 8) & 0xFF);
    s_tx[p++] = (uint8_t)(pkt_id & 0xFF);
    p += put_str(s_tx + p, filter);
    s_tx[p++] = 0x00; /* QoS 0 */
    return sock_write_all(fd, s_tx, p);
}

static bool mqtt_send_connect(int fd, const char *client_id,
                              const char *will_topic, const char *will_msg,
                              const char *user, const char *pass) {
    bool has_user = (user && user[0]);
    bool has_pass = (has_user && pass && pass[0]);
    uint8_t flags = 0x02 /* CleanSession */ | 0x04 /* Will */ | 0x20 /* WillRetain */;
    if (has_user) flags |= 0x80;
    if (has_pass) flags |= 0x40;

    size_t body = 10 + (2 + strlen(client_id)) + (2 + strlen(will_topic)) + (2 + strlen(will_msg));
    if (has_user) body += 2 + strlen(user);
    if (has_pass) body += 2 + strlen(pass);

    uint8_t rl[4];
    int rl_n = encode_rem_len(rl, body);
    if (1 + rl_n + body > MQTT_TX_CAP) return false;

    size_t p = 0;
    s_tx[p++] = 0x10; /* CONNECT */
    memcpy(s_tx + p, rl, (size_t)rl_n); p += (size_t)rl_n;
    /* Protocol name "MQTT" + level 4 */
    s_tx[p++] = 0x00; s_tx[p++] = 0x04;
    s_tx[p++] = 'M'; s_tx[p++] = 'Q'; s_tx[p++] = 'T'; s_tx[p++] = 'T';
    s_tx[p++] = 0x04;
    s_tx[p++] = flags;
    s_tx[p++] = (uint8_t)((MQTT_KEEPALIVE_S >> 8) & 0xFF);
    s_tx[p++] = (uint8_t)(MQTT_KEEPALIVE_S & 0xFF);

    p += put_str(s_tx + p, client_id);
    p += put_str(s_tx + p, will_topic);
    p += put_str(s_tx + p, will_msg);
    if (has_user) p += put_str(s_tx + p, user);
    if (has_pass) p += put_str(s_tx + p, pass);
    return sock_write_all(fd, s_tx, p);
}

static bool mqtt_send_ping(int fd) {
    static const uint8_t ping[2] = { 0xC0, 0x00 };
    return sock_write_all(fd, ping, sizeof(ping));
}

/* ---- Home Assistant MQTT Auto-Discovery ---- */

static void publish_ha_discovery(int fd) {
    char dev[240];
    snprintf(dev, sizeof(dev),
             "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Muse CYD Desk Deck\","
             "\"mf\":\"ESP32-2432S028R\",\"mdl\":\"CYD Desk Command Deck\"}",
             s_dev_id);

    char avty[96];
    snprintf(avty, sizeof(avty), "\"avty_t\":\"%s/status\"", s_base);

    char topic[112];

    /* 1. Ambient Light Sensor (%) */
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/light/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Ambient Light\",\"uniq_id\":\"%s_light\","
             "\"stat_t\":\"%s/state\",\"val_tpl\":\"{{value_json.light_pct}}\","
             "\"unit_of_meas\":\"%%\",\"stat_cla\":\"measurement\",\"ic\":\"mdi:brightness-6\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 2. Muse Status Sensor */
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/muse_status/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Muse Status\",\"uniq_id\":\"%s_muse_status\","
             "\"stat_t\":\"%s/state\",\"val_tpl\":\"{{value_json.muse}}\","
             "\"ic\":\"mdi:robot-happy-outline\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 3. Wi-Fi RSSI (diagnostic) */
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/rssi/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Wi-Fi Signal\",\"uniq_id\":\"%s_rssi\","
             "\"stat_t\":\"%s/state\",\"val_tpl\":\"{{value_json.rssi}}\","
             "\"dev_cla\":\"signal_strength\",\"unit_of_meas\":\"dBm\",\"ent_cat\":\"diagnostic\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 4. Free Heap KB (diagnostic) */
    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/heap/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Free Memory\",\"uniq_id\":\"%s_heap\","
             "\"stat_t\":\"%s/state\",\"val_tpl\":\"{{value_json.heap_kb}}\","
             "\"unit_of_meas\":\"KB\",\"ent_cat\":\"diagnostic\",\"ic\":\"mdi:memory\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 5. Rear RGB LED Halo (JSON Light with RGB + Effects) */
    snprintf(topic, sizeof(topic), "homeassistant/light/%s/rgb/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"RGB Halo\",\"uniq_id\":\"%s_rgb\",\"schema\":\"json\","
             "\"stat_t\":\"%s/rgb/state\",\"cmd_t\":\"%s/rgb/set\","
             "\"sup_clrm\":[\"rgb\"],\"effect\":true,"
             "\"fx_list\":[\"auto\",\"solid\",\"breathe\",\"blink\",\"rainbow\"],"
             "\"ic\":\"mdi:led-strip-variant\",%s,%s}",
             s_dev_id, s_base, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 6. LCD Backlight (JSON Light with brightness 5..100) */
    snprintf(topic, sizeof(topic), "homeassistant/light/%s/backlight/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Screen Backlight\",\"uniq_id\":\"%s_bl\",\"schema\":\"json\","
             "\"stat_t\":\"%s/backlight/state\",\"cmd_t\":\"%s/backlight/set\","
             "\"sup_clrm\":[\"brightness\"],\"brightness\":true,\"bri_scl\":100,"
             "\"ic\":\"mdi:monitor-shimmer\",%s,%s}",
             s_dev_id, s_base, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 7. Auto-Backlight Switch */
    snprintf(topic, sizeof(topic), "homeassistant/switch/%s/auto_bl/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Auto Brightness\",\"uniq_id\":\"%s_auto_bl\","
             "\"stat_t\":\"%s/auto_bl/state\",\"cmd_t\":\"%s/auto_bl/set\","
             "\"ic\":\"mdi:brightness-auto\",%s,%s}",
             s_dev_id, s_base, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 8. Screen View Select */
    snprintf(topic, sizeof(topic), "homeassistant/select/%s/view/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Screen View\",\"uniq_id\":\"%s_view\","
             "\"stat_t\":\"%s/view/state\",\"cmd_t\":\"%s/view/set\","
             "\"ops\":[\"Avatar\",\"Deck\",\"Card\",\"Draw\",\"Sys\",\"Clock\"],"
             "\"ic\":\"mdi:monitor-dashboard\",%s,%s}",
             s_dev_id, s_base, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 9. Speaker Chime Button */
    snprintf(topic, sizeof(topic), "homeassistant/button/%s/beep/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Chime\",\"uniq_id\":\"%s_beep\","
             "\"cmd_t\":\"%s/beep/set\",\"ic\":\"mdi:bell-ring\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 10. Sync Muse Avatar Button */
    snprintf(topic, sizeof(topic), "homeassistant/button/%s/sync_avatar/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Sync Muse Avatar\",\"uniq_id\":\"%s_sync_avatar\","
             "\"cmd_t\":\"%s/sync_avatar/set\",\"ic\":\"mdi:face-recognition\",%s,%s}",
             s_dev_id, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);

    /* 11. Avatar Pose Select */
    snprintf(topic, sizeof(topic), "homeassistant/select/%s/pose/config", s_dev_id);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"name\":\"Avatar Pose\",\"uniq_id\":\"%s_pose\","
             "\"stat_t\":\"%s/pose/state\",\"cmd_t\":\"%s/pose/set\","
             "\"ops\":[\"Auto\",\"Portrait\",\"Idle\",\"Working\",\"Waking\",\"Making\",\"Waiting\",\"Level Up\"],"
             "\"ic\":\"mdi:account-reactivate\",%s,%s}",
             s_dev_id, s_base, s_base, avty, dev);
    mqtt_publish(fd, topic, s_json_buf, true);
}

static const char *led_pat_name(cyd_led_pattern_t p) {
    switch (p) {
    case CYD_LED_OFF:     return "off";
    case CYD_LED_SOLID:   return "solid";
    case CYD_LED_BLINK:   return "blink";
    case CYD_LED_BREATHE: return "breathe";
    case CYD_LED_RAINBOW: return "rainbow";
    default:              return "auto";
    }
}

static void publish_all_states(int fd) {
    char topic[96];

    cyd_ldr_reading_t ldr;
    cyd_hw_read_ldr(&ldr);

    int rssi = 0;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) rssi = ap.rssi;

    unsigned heap_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024);
    const char *muse_st = cyd_ui_get_muse_status_str();
    const char *view_st = cyd_ui_get_view_name();

    /* Combined sensor JSON */
    snprintf(topic, sizeof(topic), "%s/state", s_base);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"light_pct\":%d,\"bl_pct\":%d,\"rssi\":%d,\"heap_kb\":%u,\"muse\":\"%s\",\"view\":\"%s\"}",
             ldr.light_pct, ldr.backlight_pct, rssi, heap_kb, muse_st, view_st);
    mqtt_publish(fd, topic, s_json_buf, false);

    /* RGB Halo state */
    uint8_t r = 0, g = 0, b = 0;
    cyd_led_pattern_t pat = CYD_LED_AUTO;
    cyd_hw_led_get_state(&r, &g, &b, &pat);
    snprintf(topic, sizeof(topic), "%s/rgb/state", s_base);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"state\":\"%s\",\"color_mode\":\"rgb\",\"color\":{\"r\":%u,\"g\":%u,\"b\":%u},\"effect\":\"%s\"}",
             (pat == CYD_LED_OFF) ? "OFF" : "ON", r, g, b,
             (pat == CYD_LED_OFF) ? "auto" : led_pat_name(pat));
    mqtt_publish(fd, topic, s_json_buf, false);

    /* Backlight state */
    snprintf(topic, sizeof(topic), "%s/backlight/state", s_base);
    snprintf(s_json_buf, MQTT_JSON_CAP,
             "{\"state\":\"%s\",\"color_mode\":\"brightness\",\"brightness\":%d}",
             ldr.backlight_pct > 5 ? "ON" : "OFF", ldr.backlight_pct);
    mqtt_publish(fd, topic, s_json_buf, false);

    /* Auto-BL switch state */
    snprintf(topic, sizeof(topic), "%s/auto_bl/state", s_base);
    mqtt_publish(fd, topic, ldr.auto_backlight ? "ON" : "OFF", false);

    /* Screen view select state */
    snprintf(topic, sizeof(topic), "%s/view/state", s_base);
    mqtt_publish(fd, topic, view_st, false);

    /* Avatar pose select state */
    cyd_avatar_info_t av;
    cyd_avatar_get_info(&av);
    const char *ha_pose = "Auto";
    if (!av.auto_pose) {
        if (strcmp(av.active_pose, "portrait") == 0) ha_pose = "Portrait";
        else if (strcmp(av.active_pose, "idle") == 0) ha_pose = "Idle";
        else if (strcmp(av.active_pose, "working") == 0) ha_pose = "Working";
        else if (strcmp(av.active_pose, "waking") == 0) ha_pose = "Waking";
        else if (strcmp(av.active_pose, "making_something") == 0) ha_pose = "Making";
        else if (strcmp(av.active_pose, "waiting_for_subagents") == 0) ha_pose = "Waiting";
        else if (strcmp(av.active_pose, "milestone_level_up") == 0) ha_pose = "Level Up";
    }
    snprintf(topic, sizeof(topic), "%s/pose/state", s_base);
    mqtt_publish(fd, topic, ha_pose, false);
}

/* ---- Inbound Command Handler (HA -> CYD) ---- */

static void handle_inbound_publish(const char *topic, const char *payload) {
    size_t blen = strlen(s_base);
    if (strncmp(topic, s_base, blen) != 0 || topic[blen] != '/') return;
    const char *sub = topic + blen + 1;

    ESP_LOGI(TAG, "HA cmd [%s] = %.96s", sub, payload);

    if (strcmp(sub, "rgb/set") == 0) {
        cJSON *root = cJSON_Parse(payload);
        if (!root) {
            ESP_LOGW(TAG, "Invalid JSON on rgb/set: %.96s", payload);
            return;
        }
        const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(root, "state"));
        const char *fx = cJSON_GetStringValue(cJSON_GetObjectItem(root, "effect"));
        cJSON *col = cJSON_GetObjectItem(root, "color");
        uint8_t r = 0, g = 0, b = 0;
        cyd_led_pattern_t cur_pat = CYD_LED_AUTO;
        cyd_hw_led_get_state(&r, &g, &b, &cur_pat);

        if (st && strcasecmp(st, "OFF") == 0) {
            cyd_hw_led_set_override(0, 0, 0, CYD_LED_OFF);
        } else {
            if (cJSON_IsObject(col)) {
                cJSON *jr = cJSON_GetObjectItem(col, "r");
                cJSON *jg = cJSON_GetObjectItem(col, "g");
                cJSON *jb = cJSON_GetObjectItem(col, "b");
                if (cJSON_IsNumber(jr)) r = (uint8_t)jr->valueint;
                if (cJSON_IsNumber(jg)) g = (uint8_t)jg->valueint;
                if (cJSON_IsNumber(jb)) b = (uint8_t)jb->valueint;
            }
            cyd_led_pattern_t pat = (cur_pat == CYD_LED_OFF || cur_pat == CYD_LED_AUTO) ? CYD_LED_SOLID : cur_pat;
            if (fx) {
                if (strcasecmp(fx, "auto") == 0) pat = CYD_LED_AUTO;
                else if (strcasecmp(fx, "solid") == 0) pat = CYD_LED_SOLID;
                else if (strcasecmp(fx, "breathe") == 0) pat = CYD_LED_BREATHE;
                else if (strcasecmp(fx, "blink") == 0) pat = CYD_LED_BLINK;
                else if (strcasecmp(fx, "rainbow") == 0) pat = CYD_LED_RAINBOW;
            } else if (cJSON_IsObject(col)) {
                pat = CYD_LED_SOLID;
            }
            cyd_hw_led_set_override(r, g, b, pat);
        }
        cJSON_Delete(root);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "backlight/set") == 0) {
        cJSON *root = cJSON_Parse(payload);
        if (!root) {
            ESP_LOGW(TAG, "Invalid JSON on backlight/set: %.96s", payload);
            return;
        }
        const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(root, "state"));
        cJSON *bri = cJSON_GetObjectItem(root, "brightness");
        if (st && strcasecmp(st, "OFF") == 0) {
            cyd_hw_set_backlight_pct(5);
        } else if (cJSON_IsNumber(bri)) {
            int v = bri->valueint;
            if (v < 5) v = 5;
            if (v > 100) v = 100;
            cyd_hw_set_backlight_pct(v);
        } else {
            cyd_hw_set_backlight_pct(85);
        }
        cJSON_Delete(root);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "auto_bl/set") == 0) {
        bool en = (strcasecmp(payload, "ON") == 0 || strcmp(payload, "1") == 0);
        cyd_hw_set_auto_backlight(en);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "view/set") == 0) {
        if (strcasecmp(payload, "Avatar") == 0) cyd_ui_enter_avatar(true);
        else if (strcasecmp(payload, "Clock") == 0) cyd_ui_enter_clock(true);
        else if (strcasecmp(payload, "Deck") == 0) cyd_ui_set_tab(CYD_TAB_DECK);
        else if (strcasecmp(payload, "Card") == 0) cyd_ui_set_tab(CYD_TAB_CARD);
        else if (strcasecmp(payload, "Draw") == 0) cyd_ui_set_tab(CYD_TAB_DRAW);
        else if (strcasecmp(payload, "Sys") == 0) cyd_ui_set_tab(CYD_TAB_SYS);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "beep/set") == 0) {
        cyd_audio_play_sfx(CYD_SFX_ALERT);
        return;
    }

    if (strcmp(sub, "sync_avatar/set") == 0) {
        cyd_avatar_fetch_async(false);
        return;
    }

    if (strcmp(sub, "pose/set") == 0) {
        if (strcasecmp(payload, "Level Up") == 0) cyd_avatar_set_pose("milestone_level_up");
        else cyd_avatar_set_pose(payload);
        cyd_ui_enter_avatar(true);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "notify/set") == 0) {
        if (payload[0] == '{') {
            cJSON *root = cJSON_Parse(payload);
            if (root) {
                const char *title = cJSON_GetStringValue(cJSON_GetObjectItem(root, "title"));
                const char *body = cJSON_GetStringValue(cJSON_GetObjectItem(root, "body"));
                const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(root, "color"));
                cJSON *dur = cJSON_GetObjectItem(root, "duration");
                cJSON *beep = cJSON_GetObjectItem(root, "beep");
                int dur_s = cJSON_IsNumber(dur) ? dur->valueint : 30;
                uint16_t c565 = cyd_color_from_str(col, 0x3DFD);
                cyd_ui_show_notification(title && title[0] ? title : "HOME ASSISTANT",
                                         body ? body : "", c565, dur_s);
                if (!beep || cJSON_IsTrue(beep)) cyd_audio_play_sfx(CYD_SFX_ALERT);
                cJSON *rgb = cJSON_GetObjectItem(root, "rgb");
                if (cJSON_IsArray(rgb) && cJSON_GetArraySize(rgb) >= 3) {
                    cyd_hw_led_set_override(
                        (uint8_t)cJSON_GetArrayItem(rgb, 0)->valueint,
                        (uint8_t)cJSON_GetArrayItem(rgb, 1)->valueint,
                        (uint8_t)cJSON_GetArrayItem(rgb, 2)->valueint,
                        CYD_LED_BREATHE);
                }
                cJSON_Delete(root);
            }
        } else if (payload[0]) {
            cyd_ui_show_notification("HOME ASSISTANT", payload, 0x3DFD, 30);
            cyd_audio_play_sfx(CYD_SFX_ALERT);
        }
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "ask/set") == 0 && payload[0]) {
        cyd_chat_send_text(payload);
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "timer/set") == 0) {
        if (strcasecmp(payload, "pause") == 0) cyd_ui_timer_pause(true);
        else if (strcasecmp(payload, "reset") == 0) cyd_ui_timer_reset();
        else if (strcasecmp(payload, "start") == 0) cyd_ui_timer_start(25 * 60, "HA TIMER", 0xEA28);
        else {
            int mins = atoi(payload);
            if (mins > 0 && mins <= 180) cyd_ui_timer_start(mins * 60, "HA TIMER", 0xEA28);
        }
        s_state_dirty = true;
        return;
    }

    if (strcmp(sub, "audio/set") == 0 && payload[0]) {
        if (strncmp(payload, "http://", 7) == 0) {
            cyd_audio_play_url(payload);
        } else {
            cyd_audio_play_wav(payload);
        }
        return;
    }

    if (strcmp(sub, "ptt/set") == 0 && payload[0]) {
        if (strcasecmp(payload, "start") == 0) {
            cyd_ui_set_tab(CYD_TAB_DECK);
            cyd_chat_ptt_start();
        } else if (strcasecmp(payload, "stop") == 0) {
            cyd_chat_ptt_stop();
        } else if (strcasecmp(payload, "cancel") == 0) {
            cyd_chat_ptt_cancel();
        } else if (strcasecmp(payload, "toggle") == 0) {
            if (cyd_chat_is_recording()) cyd_chat_ptt_stop();
            else { cyd_ui_set_tab(CYD_TAB_DECK); cyd_chat_ptt_start(); }
        }
        s_state_dirty = true;
        return;
    }
}

/* Read one MQTT packet if available on socket. Returns: 1=ok, 0=none ready, -1=error/closed */
static int mqtt_poll_rx(int fd) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { .tv_sec = 0, .tv_usec = 100000 }; /* 100ms */
    int sr = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (sr < 0) return -1;
    if (sr == 0) return 0;

    uint8_t hdr = 0;
    if (!sock_read_exact(fd, &hdr, 1, 2000)) return -1;

    /* Decode variable-length Remaining Length */
    size_t rem_len = 0, mult = 1;
    for (int i = 0; i < 4; i++) {
        uint8_t b = 0;
        if (!sock_read_exact(fd, &b, 1, 2000)) return -1;
        rem_len += (size_t)(b & 0x7F) * mult;
        if ((b & 0x80) == 0) break;
        mult *= 128;
    }

    if (rem_len > MQTT_RX_CAP - 1) {
        /* Drain oversized packet cleanly */
        size_t left = rem_len;
        while (left > 0) {
            size_t chunk = left > MQTT_RX_CAP ? MQTT_RX_CAP : left;
            if (!sock_read_exact(fd, s_rx, chunk, 2000)) return -1;
            left -= chunk;
        }
        return 1;
    }
    if (rem_len > 0 && !sock_read_exact(fd, s_rx, rem_len, 2000)) return -1;

    uint8_t ptype = hdr >> 4;
    if (ptype == 3 && rem_len >= 2) { /* PUBLISH */
        uint16_t tlen = (uint16_t)((s_rx[0] << 8) | s_rx[1]);
        uint8_t qos = (hdr >> 1) & 0x03;
        size_t pos = 2 + tlen + (qos > 0 ? 2 : 0);
        if (pos <= rem_len && tlen < 128) {
            char topic[128];
            memcpy(topic, s_rx + 2, tlen);
            topic[tlen] = '\0';
            size_t plen = rem_len - pos;
            char *payload = (char *)(s_rx + pos);
            payload[plen] = '\0';
            handle_inbound_publish(topic, payload);
        }
    }
    return 1;
}

static int connect_tcp(const char *host, uint16_t port) {
    char port_s[8];
    snprintf(port_s, sizeof(port_s), "%u", (unsigned)port);
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port_s, &hints, &res) != 0 || !res) return -1;

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return -1; }

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        return -1;
    }
    freeaddrinfo(res);
    return fd;
}

static void mqtt_task(void *arg) {
    (void)arg;
    int last_ldr_pub = -100;

    for (;;) {
        const cyd_prefs_t *pr = cyd_prefs_get();
        if (!pr->mqtt_host[0]) {
            s_connected = false;
            s_reload_req = false;
            break; /* Exit task & free all MQTT buffers when unconfigured */
        }

        /* Wait until Wi-Fi is associated */
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            s_connected = false;
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        char host[64], user[48], pass[64];
        uint16_t port = pr->mqtt_port ? pr->mqtt_port : 1883;
        strlcpy(host, pr->mqtt_host, sizeof(host));
        strlcpy(user, pr->mqtt_user, sizeof(user));
        strlcpy(pass, pr->mqtt_pass, sizeof(pass));
        s_reload_req = false;

        int fd = connect_tcp(host, port);
        if (fd < 0) {
            ESP_LOGW(TAG, "TCP connect to %s:%u failed, retrying in 10s", host, (unsigned)port);
            for (int i = 0; i < 20 && !s_reload_req; i++) vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        char will_topic[64];
        snprintf(will_topic, sizeof(will_topic), "%s/status", s_base);
        bool ok = mqtt_send_connect(fd, s_dev_id, will_topic, "offline", user, pass);
        uint8_t ack[4] = {0};
        if (ok) ok = sock_read_exact(fd, ack, 4, 4000) && ack[0] == 0x20 && ack[3] == 0x00;

        if (!ok) {
            ESP_LOGW(TAG, "MQTT CONNACK failed (rc=%u) on %s:%u", ack[3], host, (unsigned)port);
            close(fd);
            for (int i = 0; i < 20 && !s_reload_req; i++) vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        s_connected = true;
        ESP_LOGI(TAG, "Connected to Home Assistant MQTT %s:%u (base=%s)", host, (unsigned)port, s_base);

        /* Online LWT + Auto-Discovery + Wildcard command subscription */
        mqtt_publish(fd, will_topic, "online", true);
        publish_ha_discovery(fd);

        char sub_filter[64];
        snprintf(sub_filter, sizeof(sub_filter), "%s/+/set", s_base);
        mqtt_subscribe(fd, 1, sub_filter);
        publish_all_states(fd);

        int64_t last_ping = esp_timer_get_time();
        int64_t last_telem = last_ping;
        int64_t ws_down_since = 0;
        cyd_ldr_reading_t ldr0;
        cyd_hw_read_ldr(&ldr0);
        last_ldr_pub = ldr0.light_pct;
        s_state_dirty = false;

        while (!s_reload_req) {
            /* If Muse WebSocket stays down >10s (e.g. 24h VM token refresh TLS handshake),
             * yield MQTT's socket + ~3KB buffers briefly so mbedTLS always has contiguous DMA! */
            int64_t now_chk = esp_timer_get_time();
            if (!noise_ctrl_is_connected()) {
                if (ws_down_since == 0) ws_down_since = now_chk;
                else if ((now_chk - ws_down_since) >= 10000000LL) {
                    ESP_LOGI(TAG, "Yielding MQTT briefly so Muse TLS refresh has max DMA headroom");
                    break;
                }
            } else {
                ws_down_since = 0;
            }

            int prc = mqtt_poll_rx(fd);
            if (prc < 0) break;

            int64_t now = esp_timer_get_time();

            /* Flush any Deck button HA trigger or completed Muse reply */
            char btn[64] = {0};
            char *rep = NULL;
            if (s_lock) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (s_pending_btn[0]) {
                    strlcpy(btn, s_pending_btn, sizeof(btn));
                    s_pending_btn[0] = '\0';
                }
                if (s_pending_reply) {
                    rep = s_pending_reply;
                    s_pending_reply = NULL;
                }
                xSemaphoreGive(s_lock);
            }
            if (btn[0]) {
                char btopic[64];
                snprintf(btopic, sizeof(btopic), "%s/button", s_base);
                if (!mqtt_publish(fd, btopic, btn, false)) { free(rep); break; }
            }
            if (rep) {
                char rtopic[64];
                snprintf(rtopic, sizeof(rtopic), "%s/reply", s_base);
                bool rok = mqtt_publish(fd, rtopic, rep, false);
                free(rep);
                if (!rok) break;
            }

            /* Publish state on change or periodic interval */
            cyd_ldr_reading_t cur_ldr;
            cyd_hw_read_ldr(&cur_ldr);
            if (s_state_dirty || abs(cur_ldr.light_pct - last_ldr_pub) >= 3 ||
                (now - last_telem) >= MQTT_TELEM_INT_US) {
                s_state_dirty = false;
                last_ldr_pub = cur_ldr.light_pct;
                last_telem = now;
                publish_all_states(fd);
            }

            if ((now - last_ping) >= MQTT_PING_INT_US) {
                last_ping = now;
                if (!mqtt_send_ping(fd)) break;
            }
        }

        s_connected = false;
        close(fd);
        ESP_LOGW(TAG, "MQTT disconnected from %s:%u", host, (unsigned)port);
        if (!s_reload_req) {
            /* Wait up to 25s for Muse WS reconnect (freeing buffers while waiting!) */
            if (!noise_ctrl_is_connected()) {
                free(s_tx); s_tx = NULL;
                free(s_rx); s_rx = NULL;
                free(s_json_buf); s_json_buf = NULL;
                for (int i = 0; i < 50 && !s_reload_req && !noise_ctrl_is_connected(); i++) {
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                s_tx = malloc(MQTT_TX_CAP);
                s_rx = malloc(MQTT_RX_CAP);
                s_json_buf = malloc(MQTT_JSON_CAP);
                if (!s_tx || !s_rx || !s_json_buf) break;
            } else {
                vTaskDelay(pdMS_TO_TICKS(5000));
            }
        }
    }

    free(s_tx); s_tx = NULL;
    free(s_rx); s_rx = NULL;
    free(s_json_buf); s_json_buf = NULL;
    s_task_running = false;
    vTaskDelete(NULL);
}

static void maybe_start_mqtt_task(void) {
    const cyd_prefs_t *pr = cyd_prefs_get();
    if (!pr->mqtt_host[0] || s_task_running) return;
    if (!s_tx) s_tx = malloc(MQTT_TX_CAP);
    if (!s_rx) s_rx = malloc(MQTT_RX_CAP);
    if (!s_json_buf) s_json_buf = malloc(MQTT_JSON_CAP);
    if (!s_tx || !s_rx || !s_json_buf) {
        free(s_tx); s_tx = NULL;
        free(s_rx); s_rx = NULL;
        free(s_json_buf); s_json_buf = NULL;
        ESP_LOGW(TAG, "Low RAM: cannot start MQTT task");
        return;
    }
    s_task_running = true;
    if (xTaskCreate(mqtt_task, "cyd_mqtt", 3584, NULL, 3, NULL) != pdPASS) {
        s_task_running = false;
        free(s_tx); s_tx = NULL;
        free(s_rx); s_rx = NULL;
        free(s_json_buf); s_json_buf = NULL;
    }
}

void cyd_mqtt_init(void) {
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    maybe_start_mqtt_task();
}

void cyd_mqtt_set_node_id(const char *node_id) {
    if (!node_id || !node_id[0]) return;
    /* Use last segment after '-' if present (e.g. "gadget-2e11b8" -> "cyd_2e11b8") */
    const char *dash = strrchr(node_id, '-');
    const char *suffix = (dash && dash[1]) ? (dash + 1) : node_id;
    snprintf(s_dev_id, sizeof(s_dev_id), "cyd_%s", suffix);
    snprintf(s_base, sizeof(s_base), "cyd/%s", suffix);
}

void cyd_mqtt_reload_config(void) {
    s_reload_req = true;
    maybe_start_mqtt_task();
}

void cyd_mqtt_notify_state_changed(void) {
    s_state_dirty = true;
}

bool cyd_mqtt_publish_button(const char *action) {
    if (!action || !action[0] || !s_lock || !s_connected) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_pending_btn, action, sizeof(s_pending_btn));
    xSemaphoreGive(s_lock);
    return true;
}

bool cyd_mqtt_publish_reply(const char *text) {
    if (!text || !text[0] || !s_lock || !s_connected) return false;
    size_t len = strlen(text);
    if (len > 900) len = 900; /* Fits comfortably inside MQTT_TX_CAP (1152 B) */
    char *copy = malloc(len + 1);
    if (!copy) return false;
    memcpy(copy, text, len);
    copy[len] = '\0';
    xSemaphoreTake(s_lock, portMAX_DELAY);
    free(s_pending_reply);
    s_pending_reply = copy;
    xSemaphoreGive(s_lock);
    return true;
}

void cyd_mqtt_get_status(cyd_mqtt_status_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const cyd_prefs_t *pr = cyd_prefs_get();
    out->configured = (pr->mqtt_host[0] != '\0');
    out->connected = s_connected;
    strlcpy(out->host, pr->mqtt_host, sizeof(out->host));
    out->port = pr->mqtt_port ? pr->mqtt_port : 1883;
    strlcpy(out->base_topic, s_base, sizeof(out->base_topic));
}
