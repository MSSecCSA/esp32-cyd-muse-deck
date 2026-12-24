#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CYD_CHAT_IDLE = 0,
    CYD_CHAT_RECORDING,
    CYD_CHAT_SENDING,
    CYD_CHAT_THINKING,
    CYD_CHAT_REPLY_READY,
    CYD_CHAT_ERROR,
} cyd_chat_state_t;

typedef struct {
    cyd_chat_state_t state;
    char prompt[160];
    char reply[1536];
    char status_line[64];
    int mic_level_pct;
    uint32_t seq;         /* increments whenever UI should redraw */
} cyd_chat_snapshot_t;

void cyd_chat_init(void);
void cyd_chat_set_node_id(const char *node_id);

/* Fire a text prompt turn to Muse over Link's Noise session. */
bool cyd_chat_send_text(const char *prompt);

/* Upload a sketch file from /sdcard and ask Muse to look at it. */
bool cyd_chat_send_sketch(const char *sd_rel_path, const char *vm_path);

/* Push-to-talk voice note via INMP441 mic -> POST /chat/stream. */
bool cyd_chat_ptt_start(void);
void cyd_chat_ptt_stop(void);
void cyd_chat_ptt_cancel(void);

/* Thread-safe snapshot for the UI renderer. */
void cyd_chat_get_snapshot(cyd_chat_snapshot_t *out);

#ifdef __cplusplus
}
#endif
