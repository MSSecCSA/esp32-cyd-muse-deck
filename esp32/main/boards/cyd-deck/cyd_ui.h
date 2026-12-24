#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cyd_sd.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CYD_TAB_DECK = 0,
    CYD_TAB_CARD,
    CYD_TAB_DRAW,
    CYD_TAB_SYS,
} cyd_tab_t;

typedef struct {
    bool active;
    bool paused;
    char label[32];
    int total_sec;
    int remaining_sec;
    uint16_t color565;
    int64_t last_tick_us;
} cyd_timer_state_t;

/* Called by cyd_commands.c to drive rich UI features from Muse tools. */
void cyd_ui_show_notification(const char *title, const char *body,
                              uint16_t accent565, int duration_s);
void cyd_ui_timer_start(int seconds, const char *label, uint16_t accent565);
void cyd_ui_timer_pause(bool pause);
void cyd_ui_timer_reset(void);
void cyd_ui_timer_get(cyd_timer_state_t *out);
void cyd_ui_reload_deck(void);
void cyd_ui_set_tab(cyd_tab_t tab);
void cyd_ui_set_rotation_180(bool rot180);
bool cyd_ui_get_rotation_180(void);
void cyd_ui_set_invert(bool invert);
void cyd_ui_set_bgr(bool bgr);
void cyd_ui_start_calibration(void);
void cyd_ui_enter_clock(bool enter);
void cyd_ui_enter_avatar(bool enter);
void cyd_ui_request_redraw(void);
const char *cyd_ui_get_view_name(void);
const char *cyd_ui_get_muse_status_str(void);

/* Parse CSS/hex color ("#38bdf8" or "cyan"/"red"/"green"/"amber"/"purple") to native RGB565. */
uint16_t cyd_color_from_str(const char *name, uint16_t fallback);

#ifdef __cplusplus
}
#endif
