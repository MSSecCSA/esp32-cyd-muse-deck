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
 * Persistent CYD Desk Command Deck settings stored in NVS namespace "cyd_deck".
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool rot180;
    bool invert;
    bool bgr;
    bool bl_auto;
    uint8_t bl_pct;
    uint8_t volume;
    uint16_t clock_idle_s;   /* 0 = disabled, default 120s */
    char tz[48];             /* POSIX TZ string, e.g. EST5EDT,M3.2.0,M11.1.0 */

    /* Resistive touch calibration */
    bool cal_valid;
    int16_t cal_x_min;
    int16_t cal_x_max;
    int16_t cal_y_min;
    int16_t cal_y_max;
    bool cal_swap_xy;

    /* Home Assistant MQTT broker (empty mqtt_host = disabled) */
    char mqtt_host[64];
    uint16_t mqtt_port;
    char mqtt_user[48];
    char mqtt_pass[64];
} cyd_prefs_t;

void cyd_prefs_load(cyd_prefs_t *out);
bool cyd_prefs_save(const cyd_prefs_t *in);
const cyd_prefs_t *cyd_prefs_get(void);
void cyd_prefs_apply_tz(const char *tz);

#ifdef __cplusplus
}
#endif
