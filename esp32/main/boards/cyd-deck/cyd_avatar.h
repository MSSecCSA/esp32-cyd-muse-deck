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

#include "cyd_jpeg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CYD_POSE_COUNT 6

typedef enum {
    CYD_AVATAR_NONE = 0,
    CYD_AVATAR_FETCHING,
    CYD_AVATAR_READY,
    CYD_AVATAR_ERROR,
} cyd_avatar_state_t;

typedef struct {
    cyd_avatar_state_t state;
    uint32_t bytes;
    char status_msg[48];
    char agent_name[48];
    char active_pose[28];   /* Current rendered pose: "portrait", "idle", "working", etc. */
    bool auto_pose;         /* True when auto-switching (working/celebrate/idle rotation) */
    uint8_t poses_mask;     /* Bitmask of pose JPEGs currently cached on /sdcard/cyd/poses/ */
} cyd_avatar_info_t;

void cyd_avatar_init(void);

/* Trigger an async fetch of the paired Muse's still JPEG avatar from GET /api/gadget/identity.
 * If show_when_ready is true, switches the CYD UI to Avatar Companion Mode as soon as it arrives. */
bool cyd_avatar_fetch_async(bool show_when_ready);

/* Rescan /sdcard/cyd/poses/ JPEGs to refresh available cached poses. */
void cyd_avatar_scan_poses(void);

/* Set active pose: "auto", "next", "portrait", or one of the 6 pose names
 * ("idle", "waking", "working", "making_something", "waiting_for_subagents", "milestone_level_up").
 * Returns true if the displayed image changed. */
bool cyd_avatar_set_pose(const char *pose_name);

/* Cycle to the next available cached pose (and temporarily hold manual selection for 10 min). */
const char *cyd_avatar_cycle_pose(void);

/* Called periodically by ui_task when in auto-pose mode to react to thinking/timer/idle rotation.
 * Returns true if the active pose changed (caller should redraw portrait). */
bool cyd_avatar_tick_auto(bool thinking, bool timer_active, bool timer_celebrate);

/* Get current avatar status/metadata. */
void cyd_avatar_get_info(cyd_avatar_info_t *out);

/* Compact 4-5 char badge name for the 80px UI rail (e.g. "WORK", "IDLE", "MAKE", "FACE"). */
const char *cyd_avatar_pose_badge(void);

/* Render the currently selected pose (or fallback portrait) into viewport (vx, vy, vw, vh). */
bool cyd_avatar_render(int vx, int vy, int vw, int vh,
                       cyd_jpeg_blit_cb_t blit_cb, void *cb_ctx);

/* USB console helpers for cyd_cli.py sync-poses (>cyd.avatar_clips, >cyd.avatar_chunk=...) */
bool cyd_avatar_console_command(const char *line);

#ifdef __cplusplus
}
#endif
