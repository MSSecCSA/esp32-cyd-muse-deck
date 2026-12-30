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

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool configured;
    bool connected;
    char host[64];
    uint16_t port;
    char base_topic[48];
} cyd_mqtt_status_t;

void cyd_mqtt_init(void);
void cyd_mqtt_set_node_id(const char *node_id);

/* Notify MQTT worker that broker settings in NVS changed (reconnects immediately). */
void cyd_mqtt_reload_config(void);

/* Notify MQTT worker that CYD UI/LED/view/Muse state changed so HA updates immediately. */
void cyd_mqtt_notify_state_changed(void);

/* Publish a touch button trigger from CYD Deck (for tiles with prompt "ha:<action>") to cyd/<id>/button. */
bool cyd_mqtt_publish_button(const char *action);

/* Publish Muse's completed reply text to cyd/<id>/reply (e.g. for LAN Kokoro/Piper TTS). */
bool cyd_mqtt_publish_reply(const char *text);

void cyd_mqtt_get_status(cyd_mqtt_status_t *out);

#ifdef __cplusplus
}
#endif
