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
 * CYD Audio Subsystem:
 *  - Speaker Output: ESP32 internal DAC CH1 (GPIO26 -> onboard SC8002B amp)
 *    via dac_continuous (enabled on demand so zero idle hiss & zero idle DMA RAM).
 *  - Microphone Input: External INMP441 I2S MEMS Mic on I2S_NUM_1
 *    (SCK=GPIO27 [CN1], WS=GPIO22 [CN1], SD=GPIO35 [P3], L/R=GND).
 *    Completely independent of I2S0 / DAC speaker.
 */

#include "cyd_audio.h"
#include "cyd_sd.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/dac_continuous.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "cyd.audio";

#define DAC_SAMPLE_RATE   22050
#define MIC_SAMPLE_RATE   16000
#define PIN_MIC_SCK       27
#define PIN_MIC_WS        22
#define PIN_MIC_SD        35

typedef enum {
    AUDIO_CMD_SFX,
    AUDIO_CMD_TONE,
    AUDIO_CMD_WAV,
} audio_cmd_kind_t;

typedef struct {
    audio_cmd_kind_t kind;
    cyd_sfx_t sfx;
    int freq_hz;
    int duration_ms;
    char wav_path[96];
} audio_cmd_t;

static QueueHandle_t s_audio_q;
static int s_volume_pct = 75;

static SemaphoreHandle_t s_mic_lock;
static i2s_chan_handle_t s_mic_rx;
static bool s_mic_active;

/* ---- Speaker (DAC CH1 = GPIO26) ---- */

static dac_continuous_handle_t dac_open(void) {
    /* Guard DMA headroom so audio chimes never starve TLS handshakes or SD SPI */
    if (heap_caps_get_free_size(MALLOC_CAP_DMA) < 14336) return NULL;
    dac_continuous_config_t cfg = {
        .chan_mask = DAC_CHANNEL_MASK_CH1, /* GPIO26! (CH0 is GPIO25 touch CLK) */
        .desc_num = 2,
        .buf_size = 512,
        .freq_hz = DAC_SAMPLE_RATE,
        .offset = 0,
        .clk_src = DAC_DIGI_CLK_SRC_APLL,
        .chan_mode = DAC_CHANNEL_MODE_SIMUL,
    };
    dac_continuous_handle_t h = NULL;
    if (dac_continuous_new_channels(&cfg, &h) != ESP_OK) return NULL;
    if (dac_continuous_enable(h) != ESP_OK) {
        dac_continuous_del_channels(h);
        return NULL;
    }
    return h;
}

static void dac_close(dac_continuous_handle_t h) {
    if (!h) return;
    /* Ramp gently to mid-scale silence before disabling to minimize pop */
    uint8_t silence[128];
    memset(silence, 128, sizeof(silence));
    size_t loaded = 0;
    dac_continuous_write(h, silence, sizeof(silence), &loaded, 200);
    dac_continuous_disable(h);
    dac_continuous_del_channels(h);
}

static void play_sine_segment(dac_continuous_handle_t h, int freq_hz, int ms, int vol_pct) {
    if (!h || ms <= 0 || vol_pct <= 0) return;
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 8000) freq_hz = 8000;
    if (ms > 5000) ms = 5000;

    uint8_t buf[512];
    int total = (DAC_SAMPLE_RATE * ms) / 1000;
    float amp = 110.0f * ((float)vol_pct / 100.0f);
    float step = 6.2831853f * (float)freq_hz / (float)DAC_SAMPLE_RATE;
    float phase = 0.0f;
    int fade = DAC_SAMPLE_RATE / 120; /* ~8 ms soft attack/release */
    if (fade > total / 3) fade = total / 3;
    if (fade < 1) fade = 1;

    int done = 0;
    while (done < total) {
        int n = total - done;
        if (n > (int)sizeof(buf)) n = (int)sizeof(buf);
        for (int i = 0; i < n; i++) {
            int idx = done + i;
            float env = 1.0f;
            if (idx < fade) env = (float)idx / (float)fade;
            else if (idx > total - fade) env = (float)(total - idx) / (float)fade;
            int s = 128 + (int)(sinf(phase) * amp * env);
            if (s < 0) s = 0;
            if (s > 255) s = 255;
            buf[i] = (uint8_t)s;
            phase += step;
            if (phase >= 6.2831853f) phase -= 6.2831853f;
        }
        size_t loaded = 0;
        dac_continuous_write(h, buf, (size_t)n, &loaded, 500);
        done += n;
    }
}

static void play_sfx_sync(cyd_sfx_t sfx, int vol) {
    if (vol <= 0) return;
    dac_continuous_handle_t h = dac_open();
    if (!h) return;
    switch (sfx) {
    case CYD_SFX_TAP:
        play_sine_segment(h, 1400, 22, vol / 2);
        break;
    case CYD_SFX_SEND:
        play_sine_segment(h, 660, 55, vol);
        play_sine_segment(h, 880, 75, vol);
        break;
    case CYD_SFX_REPLY:
        play_sine_segment(h, 587, 65, vol);
        play_sine_segment(h, 880, 95, vol);
        break;
    case CYD_SFX_ALERT:
        play_sine_segment(h, 880, 90, vol);
        play_sine_segment(h, 1175, 110, vol);
        play_sine_segment(h, 880, 90, vol);
        break;
    case CYD_SFX_TIMER_DONE:
        for (int i = 0; i < 3; i++) {
            play_sine_segment(h, 1046, 110, vol);
            play_sine_segment(h, 1318, 130, vol);
            play_sine_segment(h, 1568, 170, vol);
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        break;
    case CYD_SFX_ERROR:
        play_sine_segment(h, 330, 110, vol);
        play_sine_segment(h, 247, 160, vol);
        break;
    }
    dac_close(h);
}

static void play_wav_sync(const char *rel_path, int vol) {
    if (vol <= 0) return;
    char full[128];
    if (!cyd_sd_safe_path(rel_path, full, sizeof(full))) return;
    FILE *f = fopen(full, "rb");
    if (!f) {
        ESP_LOGW(TAG, "WAV open failed: %s", full);
        return;
    }

    /* Minimal RIFF/WAVE header parser */
    uint8_t hdr[44];
    if (fread(hdr, 1, sizeof(hdr), f) < 44 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        ESP_LOGW(TAG, "Not a standard PCM WAV: %s", full);
        return;
    }
    uint16_t channels = (uint16_t)(hdr[22] | (hdr[23] << 8));
    uint32_t sample_rate = (uint32_t)(hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | (hdr[27] << 24));
    uint16_t bits = (uint16_t)(hdr[34] | (hdr[35] << 8));
    if (channels < 1 || channels > 2 || sample_rate < 4000 || sample_rate > 48000 || (bits != 8 && bits != 16)) {
        fclose(f);
        ESP_LOGW(TAG, "Unsupported WAV fmt: ch=%u sr=%lu bits=%u", channels, (unsigned long)sample_rate, bits);
        return;
    }

    /* Locate 'data' chunk */
    fseek(f, 12, SEEK_SET);
    uint32_t data_bytes = 0;
    while (!feof(f)) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, f) < 8) break;
        uint32_t sz = (uint32_t)(ch[4] | (ch[5] << 8) | (ch[6] << 16) | (ch[7] << 24));
        if (memcmp(ch, "data", 4) == 0) {
            data_bytes = sz;
            break;
        }
        fseek(f, (long)sz, SEEK_CUR);
    }
    if (!data_bytes) {
        fclose(f);
        return;
    }

    dac_continuous_handle_t h = dac_open();
    if (!h) {
        fclose(f);
        return;
    }

    uint8_t in_buf[512];
    uint8_t out_buf[512];
    size_t out_pos = 0;
    uint32_t bytes_per_frame = (uint32_t)channels * (bits / 8);
    uint32_t remaining = data_bytes;
    uint32_t accum = 0;

    while (remaining >= bytes_per_frame) {
        size_t want = remaining < sizeof(in_buf) ? remaining : sizeof(in_buf);
        want = (want / bytes_per_frame) * bytes_per_frame;
        size_t got = fread(in_buf, 1, want, f);
        if (got < bytes_per_frame) break;
        remaining -= (uint32_t)got;

        for (size_t off = 0; off + bytes_per_frame <= got; off += bytes_per_frame) {
            int s8 = 0;
            if (bits == 8) {
                s8 = (int)in_buf[off] - 128;
            } else {
                int16_t s16 = (int16_t)(in_buf[off] | (in_buf[off + 1] << 8));
                s8 = s16 >> 8;
            }
            int scaled = 128 + (s8 * vol) / 100;
            if (scaled < 0) scaled = 0;
            if (scaled > 255) scaled = 255;

            /* Integer-ratio resample from WAV sample_rate to DAC_SAMPLE_RATE */
            accum += DAC_SAMPLE_RATE;
            while (accum >= sample_rate) {
                accum -= sample_rate;
                out_buf[out_pos++] = (uint8_t)scaled;
                if (out_pos == sizeof(out_buf)) {
                    size_t loaded = 0;
                    dac_continuous_write(h, out_buf, out_pos, &loaded, 500);
                    out_pos = 0;
                }
            }
        }
    }
    if (out_pos > 0) {
        size_t loaded = 0;
        dac_continuous_write(h, out_buf, out_pos, &loaded, 500);
    }

    dac_close(h);
    fclose(f);
}

static void audio_task(void *arg) {
    (void)arg;
    audio_cmd_t cmd;
    for (;;) {
        if (xQueueReceive(s_audio_q, &cmd, portMAX_DELAY) == pdTRUE) {
            int vol = s_volume_pct;
            if (cmd.kind == AUDIO_CMD_SFX) {
                play_sfx_sync(cmd.sfx, vol);
            } else if (cmd.kind == AUDIO_CMD_TONE) {
                if (vol > 0) {
                    dac_continuous_handle_t h = dac_open();
                    if (h) {
                        play_sine_segment(h, cmd.freq_hz, cmd.duration_ms, vol);
                        dac_close(h);
                    }
                }
            } else if (cmd.kind == AUDIO_CMD_WAV) {
                play_wav_sync(cmd.wav_path, vol);
            }
        }
    }
}

void cyd_audio_init(void) {
    s_mic_lock = xSemaphoreCreateMutex();
    s_audio_q = xQueueCreate(6, sizeof(audio_cmd_t));
    xTaskCreate(audio_task, "cyd_audio", 3584, NULL, 3, NULL);
    ESP_LOGI(TAG, "Audio ready: Speaker=DAC_CH1(GPIO26), INMP441=I2S1(SCK=%d WS=%d SD=%d)",
             PIN_MIC_SCK, PIN_MIC_WS, PIN_MIC_SD);
}

void cyd_audio_set_volume(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_volume_pct = pct;
}

int cyd_audio_get_volume(void) {
    return s_volume_pct;
}

void cyd_audio_play_sfx(cyd_sfx_t sfx) {
    if (!s_audio_q || s_volume_pct <= 0) return;
    audio_cmd_t cmd = { .kind = AUDIO_CMD_SFX, .sfx = sfx };
    (void)xQueueSend(s_audio_q, &cmd, 0);
}

bool cyd_audio_play_tone(int freq_hz, int duration_ms) {
    if (!s_audio_q) return false;
    audio_cmd_t cmd = {
        .kind = AUDIO_CMD_TONE,
        .freq_hz = freq_hz,
        .duration_ms = duration_ms,
    };
    return xQueueSend(s_audio_q, &cmd, pdMS_TO_TICKS(50)) == pdTRUE;
}

bool cyd_audio_play_wav(const char *sd_rel_path) {
    if (!s_audio_q || !sd_rel_path || !sd_rel_path[0]) return false;
    audio_cmd_t cmd = { .kind = AUDIO_CMD_WAV };
    strlcpy(cmd.wav_path, sd_rel_path, sizeof(cmd.wav_path));
    return xQueueSend(s_audio_q, &cmd, pdMS_TO_TICKS(50)) == pdTRUE;
}

/* ---- INMP441 I2S MEMS Microphone on I2S_NUM_1 ---- */

bool cyd_mic_start(void) {
    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    if (s_mic_active) {
        xSemaphoreGive(s_mic_lock);
        return true;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 256;
    chan_cfg.auto_clear = true;

    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_mic_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "INMP441 i2s_new_channel failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_mic_lock);
        return false;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = PIN_MIC_SCK,
            .ws = PIN_MIC_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = PIN_MIC_SD,
        },
    };
    /* INMP441 with L/R tied to GND outputs on the Left slot */
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;

    err = i2s_channel_init_std_mode(s_mic_rx, &std_cfg);
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_mic_rx);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "INMP441 init/enable failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_mic_rx);
        s_mic_rx = NULL;
        xSemaphoreGive(s_mic_lock);
        return false;
    }

    s_mic_active = true;
    xSemaphoreGive(s_mic_lock);
    return true;
}

void cyd_mic_stop(void) {
    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    if (s_mic_rx) {
        i2s_channel_disable(s_mic_rx);
        i2s_del_channel(s_mic_rx);
        s_mic_rx = NULL;
    }
    s_mic_active = false;
    xSemaphoreGive(s_mic_lock);
}

size_t cyd_mic_read(int16_t *out_pcm, size_t max_frames, int *peak_pct) {
    if (peak_pct) *peak_pct = 0;
    if (!out_pcm || max_frames == 0) return 0;

    xSemaphoreTake(s_mic_lock, portMAX_DELAY);
    if (!s_mic_active || !s_mic_rx) {
        xSemaphoreGive(s_mic_lock);
        return 0;
    }

    /* Read in small chunks of 32-bit I2S samples into stack buffer */
    int32_t raw[128];
    size_t want_frames = max_frames < 128 ? max_frames : 128;
    size_t bytes_read = 0;
    esp_err_t err = i2s_channel_read(s_mic_rx, raw, want_frames * sizeof(int32_t),
                                     &bytes_read, pdMS_TO_TICKS(100));
    xSemaphoreGive(s_mic_lock);

    if (err != ESP_OK || bytes_read < sizeof(int32_t)) return 0;

    size_t frames = bytes_read / sizeof(int32_t);
    int32_t peak = 0;
    for (size_t i = 0; i < frames; i++) {
        /* INMP441 24-bit sample left-aligned in 32-bit word; shift right 14 gives ~4x voice gain */
        int32_t s = raw[i] >> 14;
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        out_pcm[i] = (int16_t)s;
        int32_t a = s < 0 ? -s : s;
        if (a > peak) peak = a;
    }
    if (peak_pct) {
        int p = (int)(peak * 100 / 24000);
        if (p > 100) p = 100;
        *peak_pct = p;
    }
    return frames;
}

bool cyd_mic_is_active(void) {
    return s_mic_active;
}
