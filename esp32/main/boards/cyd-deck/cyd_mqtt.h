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

void cyd_mqtt_get_status(cyd_mqtt_status_t *out);

#ifdef __cplusplus
}
#endif
