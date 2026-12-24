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

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CYD_SD_MOUNT_POINT "/sdcard"
#define CYD_DECK_MAX_BUTTONS 6

typedef struct {
    bool mounted;
    char card_name[16];
    uint32_t total_mb;
    uint32_t free_mb;
} cyd_sd_info_t;

typedef struct {
    char label[20];
    char prompt[160];
    uint16_t color565;   /* native RGB565 */
    bool is_ptt;         /* special Push-To-Talk tile */
    bool is_timer;       /* special Focus Timer shortcut */
} cyd_deck_button_t;

bool cyd_sd_init(void);
void cyd_sd_get_info(cyd_sd_info_t *out);

/* Validate and build a safe path under /sdcard (rejects '..' and absolute escapes). */
bool cyd_sd_safe_path(const char *rel_path, char *out, size_t cap);

/* Basic file helpers */
cJSON *cyd_sd_list_json(const char *rel_dir);
bool cyd_sd_write_bytes(const char *rel_path, const uint8_t *data, size_t len, bool append);
bool cyd_sd_delete(const char *rel_path);
void cyd_sd_append_chat_log(const char *role, const char *text);

/* Deck macro buttons stored in /sdcard/cyd/deck.json */
void cyd_sd_load_deck(cyd_deck_button_t buttons[CYD_DECK_MAX_BUTTONS]);
bool cyd_sd_save_deck(const cyd_deck_button_t buttons[CYD_DECK_MAX_BUTTONS]);

/* Sync files between Muse VM and /sdcard over Link's Noise session.
 * Blocking helpers — call from a worker task, NEVER from the Noise session task! */
bool cyd_sd_sync_from_vm(const char *vm_path, const char *sd_rel_path,
                         size_t *out_bytes, char *err_buf, size_t err_cap);
bool cyd_sd_upload_to_vm(const char *sd_rel_path, const char *vm_path,
                         bool overwrite, size_t *out_bytes,
                         char *err_buf, size_t err_cap);

/* USB serial console commands (>sd.info, >sd.ls, >sd.cat, >sd.rm, >sd.write_b64, >sd.append_b64) */
bool cyd_sd_console_command(const char *line);

#ifdef __cplusplus
}
#endif
