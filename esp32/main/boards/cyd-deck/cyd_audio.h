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

typedef enum {
    CYD_SFX_TAP = 0,
    CYD_SFX_SEND,
    CYD_SFX_REPLY,
    CYD_SFX_ALERT,
    CYD_SFX_TIMER_DONE,
    CYD_SFX_ERROR,
} cyd_sfx_t;

void cyd_audio_init(void);

/* Non-blocking speaker tone/SFX/WAV playback on DAC GPIO26 (SC8002B amp). */
void cyd_audio_set_volume(int pct);   /* 0..100 */
int  cyd_audio_get_volume(void);
void cyd_audio_play_sfx(cyd_sfx_t sfx);
bool cyd_audio_play_tone(int freq_hz, int duration_ms);
bool cyd_audio_play_wav(const char *sd_rel_path);
bool cyd_audio_play_url(const char *http_url);

/* INMP441 I2S MEMS Microphone on I2S_NUM_1 (SCK=27, WS=22, SD=35).
 * Initializes on demand, reads 16 kHz 16-bit mono PCM. */
bool cyd_mic_start(void);
void cyd_mic_stop(void);
/* Reads up to max_frames of 16-bit mono PCM; returns frames read and updates peak_pct (0..100). */
size_t cyd_mic_read(int16_t *out_pcm, size_t max_frames, int *peak_pct);
bool cyd_mic_is_active(void);

#ifdef __cplusplus
}
#endif
