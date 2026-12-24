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

#include "cyd_prefs.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "cyd.prefs";
#define NVS_NS "cyd_deck"

static cyd_prefs_t s_prefs;
static bool s_loaded;

static void set_defaults(cyd_prefs_t *p) {
    memset(p, 0, sizeof(*p));
    p->rot180 = false;
    p->invert = false;
    p->bgr = false; /* RGB matches Meta's verified CYD ILI9341 driver */
    p->bl_auto = true;
    p->bl_pct = 85;
    p->volume = 75;
    p->clock_idle_s = 120;
    strlcpy(p->tz, "EST5EDT,M3.2.0,M11.1.0", sizeof(p->tz));
    p->cal_valid = false;
    p->cal_x_min = 260;
    p->cal_x_max = 3820;
    p->cal_y_min = 280;
    p->cal_y_max = 3820;
    p->cal_swap_xy = false;
    p->mqtt_host[0] = '\0';
    p->mqtt_port = 1883;
    p->mqtt_user[0] = '\0';
    p->mqtt_pass[0] = '\0';
}

void cyd_prefs_apply_tz(const char *tz) {
    if (tz && tz[0]) {
        setenv("TZ", tz, 1);
        tzset();
    }
}

void cyd_prefs_load(cyd_prefs_t *out) {
    set_defaults(&s_prefs);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t u8 = 0;
        uint16_t u16 = 0;
        int16_t i16 = 0;
        size_t sz = sizeof(s_prefs.tz);
        if (nvs_get_u8(h, "rot180", &u8) == ESP_OK) s_prefs.rot180 = (u8 != 0);
        if (nvs_get_u8(h, "invert", &u8) == ESP_OK) s_prefs.invert = (u8 != 0);
        if (nvs_get_u8(h, "bgr", &u8) == ESP_OK) s_prefs.bgr = (u8 != 0);
        if (nvs_get_u8(h, "bl_auto", &u8) == ESP_OK) s_prefs.bl_auto = (u8 != 0);
        if (nvs_get_u8(h, "bl_pct", &u8) == ESP_OK && u8 >= 5 && u8 <= 100) s_prefs.bl_pct = u8;
        if (nvs_get_u8(h, "volume", &u8) == ESP_OK && u8 <= 100) s_prefs.volume = u8;
        if (nvs_get_u16(h, "clk_idle", &u16) == ESP_OK) s_prefs.clock_idle_s = u16;
        if (nvs_get_str(h, "tz", s_prefs.tz, &sz) != ESP_OK) {
            strlcpy(s_prefs.tz, "EST5EDT,M3.2.0,M11.1.0", sizeof(s_prefs.tz));
        }
        if (nvs_get_u8(h, "cal_ok", &u8) == ESP_OK) s_prefs.cal_valid = (u8 != 0);
        if (nvs_get_i16(h, "cal_xmin", &i16) == ESP_OK) s_prefs.cal_x_min = i16;
        if (nvs_get_i16(h, "cal_xmax", &i16) == ESP_OK) s_prefs.cal_x_max = i16;
        if (nvs_get_i16(h, "cal_ymin", &i16) == ESP_OK) s_prefs.cal_y_min = i16;
        if (nvs_get_i16(h, "cal_ymax", &i16) == ESP_OK) s_prefs.cal_y_max = i16;
        if (nvs_get_u8(h, "cal_swap", &u8) == ESP_OK) s_prefs.cal_swap_xy = (u8 != 0);
        sz = sizeof(s_prefs.mqtt_host);
        if (nvs_get_str(h, "mqtt_host", s_prefs.mqtt_host, &sz) != ESP_OK) s_prefs.mqtt_host[0] = '\0';
        if (nvs_get_u16(h, "mqtt_port", &u16) == ESP_OK && u16 > 0) s_prefs.mqtt_port = u16;
        sz = sizeof(s_prefs.mqtt_user);
        if (nvs_get_str(h, "mqtt_user", s_prefs.mqtt_user, &sz) != ESP_OK) s_prefs.mqtt_user[0] = '\0';
        sz = sizeof(s_prefs.mqtt_pass);
        if (nvs_get_str(h, "mqtt_pass", s_prefs.mqtt_pass, &sz) != ESP_OK) s_prefs.mqtt_pass[0] = '\0';
        nvs_close(h);
        ESP_LOGI(TAG, "Loaded prefs: rot180=%d inv=%d bgr=%d vol=%u bl=%s(%u%%) cal=%d tz=%s",
                 s_prefs.rot180, s_prefs.invert, s_prefs.bgr, s_prefs.volume,
                 s_prefs.bl_auto ? "auto" : "man", s_prefs.bl_pct, s_prefs.cal_valid, s_prefs.tz);
    }
    cyd_prefs_apply_tz(s_prefs.tz);
    s_loaded = true;
    if (out) *out = s_prefs;
}

bool cyd_prefs_save(const cyd_prefs_t *in) {
    if (!in) return false;
    s_prefs = *in;
    s_loaded = true;
    cyd_prefs_apply_tz(s_prefs.tz);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    nvs_set_u8(h, "rot180", s_prefs.rot180 ? 1 : 0);
    nvs_set_u8(h, "invert", s_prefs.invert ? 1 : 0);
    nvs_set_u8(h, "bgr", s_prefs.bgr ? 1 : 0);
    nvs_set_u8(h, "bl_auto", s_prefs.bl_auto ? 1 : 0);
    nvs_set_u8(h, "bl_pct", s_prefs.bl_pct);
    nvs_set_u8(h, "volume", s_prefs.volume);
    nvs_set_u16(h, "clk_idle", s_prefs.clock_idle_s);
    nvs_set_str(h, "tz", s_prefs.tz);
    nvs_set_u8(h, "cal_ok", s_prefs.cal_valid ? 1 : 0);
    nvs_set_i16(h, "cal_xmin", s_prefs.cal_x_min);
    nvs_set_i16(h, "cal_xmax", s_prefs.cal_x_max);
    nvs_set_i16(h, "cal_ymin", s_prefs.cal_y_min);
    nvs_set_i16(h, "cal_ymax", s_prefs.cal_y_max);
    nvs_set_u8(h, "cal_swap", s_prefs.cal_swap_xy ? 1 : 0);
    nvs_set_str(h, "mqtt_host", s_prefs.mqtt_host);
    nvs_set_u16(h, "mqtt_port", s_prefs.mqtt_port ? s_prefs.mqtt_port : 1883);
    nvs_set_str(h, "mqtt_user", s_prefs.mqtt_user);
    nvs_set_str(h, "mqtt_pass", s_prefs.mqtt_pass);
    esp_err_t err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

const cyd_prefs_t *cyd_prefs_get(void) {
    if (!s_loaded) cyd_prefs_load(NULL);
    return &s_prefs;
}
