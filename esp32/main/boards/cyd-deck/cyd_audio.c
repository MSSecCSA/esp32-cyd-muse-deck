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
 *    driven via dac_oneshot + 16 kHz hardware gptimer IRAM ISR + 1 KB ring buffer.
 *    Uses 0 bytes of DMA RAM, never touches GPIO25 (XPT2046 touch CLK) or I2S0,
 *    and is enabled strictly on demand (zero idle hiss, zero idle RAM).
 *  - Microphone Input: External INMP441 I2S MEMS Mic on I2S_NUM_1
 *    (SCK=GPIO27 [CN1], WS=GPIO22 [CN1], SD=GPIO35 [P3], L/R=GND).
 *    Completely independent of DAC speaker.
 */

#include "cyd_audio.h"
#include "cyd_sd.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "driver/dac_oneshot.h"
#include "driver/gpio.h"
#include "driver/gptimer.h"
#include "driver/i2s_std.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "hal/dac_ll.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include <fcntl.h>

static const char *TAG = "cyd.audio";

/* 1.6 MHz timer (exact 80 MHz / 50) / 100 ticks = 16,000.000 Hz exact (zero DMA RAM) */
#define DAC_TIMER_RES_HZ  1600000
#define DAC_ALARM_TICKS   100
#define DAC_SAMPLE_RATE   (DAC_TIMER_RES_HZ / DAC_ALARM_TICKS)
#define DAC_RING_SIZE     4096
#define DAC_RING_MASK     (DAC_RING_SIZE - 1)

#define MIC_SAMPLE_RATE   16000
#define PIN_MIC_SCK       27
#define PIN_MIC_WS        22
#define PIN_MIC_SD        35

typedef enum {
    AUDIO_CMD_SFX,
    AUDIO_CMD_TONE,
    AUDIO_CMD_WAV,
    AUDIO_CMD_URL,
} audio_cmd_kind_t;

typedef struct {
    audio_cmd_kind_t kind;
    cyd_sfx_t sfx;
    int freq_hz;
    int duration_ms;
    char wav_path[192];
} audio_cmd_t;

static QueueHandle_t s_audio_q;
static int s_volume_pct = 75;

static SemaphoreHandle_t s_mic_lock;
static i2s_chan_handle_t s_mic_rx;
static bool s_mic_active;
static int32_t s_hp_prev_x;
static int32_t s_hp_prev_y;

/* ---- Speaker (DAC CH1 = GPIO26 via dac_oneshot + gptimer ISR) ---- */

typedef struct {
    dac_oneshot_handle_t dac;
    gptimer_handle_t timer;
    uint8_t *ring;
    uint32_t ring_mask;
    uint32_t ring_size;
    volatile uint32_t rpos;
    volatile uint32_t wpos;
    volatile uint8_t last_sample;
    bool started;
} dac_stream_t;

static bool IRAM_ATTR dac_timer_cb(gptimer_handle_t timer,
                                   const gptimer_alarm_event_data_t *edata,
                                   void *user_ctx) {
    (void)timer;
    (void)edata;
    dac_stream_t *st = (dac_stream_t *)user_ctx;
    uint32_t r = st->rpos;
    if (r != st->wpos) {
        uint8_t v = st->ring[r & st->ring_mask];
        st->rpos = r + 1;
        st->last_sample = v;
        dac_ll_update_output_value(DAC_CHAN_1, v);
    }
    return false;
}

static void dac_write_samples(dac_stream_t *st, const uint8_t *data, size_t len) {
    if (!st || !data || len == 0) return;
    size_t off = 0;
    while (off < len) {
        uint32_t used = st->wpos - st->rpos;
        uint32_t space = (used < st->ring_size) ? (st->ring_size - used) : 0;
        if (space == 0) {
            vTaskDelay(1);
            continue;
        }
        size_t chunk = len - off;
        if (chunk > space) chunk = space;
        uint32_t w = st->wpos;
        for (size_t i = 0; i < chunk; i++) {
            st->ring[(w + i) & st->ring_mask] = data[off + i];
        }
        st->wpos = w + (uint32_t)chunk;
        off += chunk;
    }
}

static void dac_start_if_needed(dac_stream_t *st) {
    if (!st || st->started) return;
    if (gptimer_start(st->timer) == ESP_OK) {
        st->started = true;
    }
}

static dac_stream_t *dac_open_ex(bool auto_start) {
    dac_stream_t *st = calloc(1, sizeof(dac_stream_t));
    if (!st) return NULL;
    st->ring_size = DAC_RING_SIZE;
    st->ring = malloc(st->ring_size);
    if (!st->ring) {
        /* Fallback to 2 KB ring if contiguous heap is temporarily tight */
        st->ring_size = 2048;
        st->ring = malloc(st->ring_size);
    }
    if (!st->ring) {
        ESP_LOGW(TAG, "dac_open OOM for ring buffer");
        free(st);
        return NULL;
    }
    st->ring_mask = st->ring_size - 1;

    dac_oneshot_config_t dac_cfg = {
        .chan_id = DAC_CHAN_1, /* GPIO26! (CH0 is GPIO25 touch CLK) */
    };
    esp_err_t err = dac_oneshot_new_channel(&dac_cfg, &st->dac);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "dac_oneshot_new_channel(CH1) failed: %s", esp_err_to_name(err));
        free(st->ring);
        free(st);
        return NULL;
    }
    dac_oneshot_output_voltage(st->dac, 0);
    st->last_sample = 0;

    gptimer_config_t tcfg = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_UP,
        .resolution_hz = DAC_TIMER_RES_HZ,
    };
    err = gptimer_new_timer(&tcfg, &st->timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gptimer_new_timer failed: %s", esp_err_to_name(err));
        dac_oneshot_del_channel(st->dac);
        free(st->ring);
        free(st);
        return NULL;
    }

    gptimer_alarm_config_t acfg = {
        .alarm_count = DAC_ALARM_TICKS,
        .reload_count = 0,
        .flags.auto_reload_on_alarm = true,
    };
    gptimer_event_callbacks_t cbs = {
        .on_alarm = dac_timer_cb,
    };
    /* Pre-fill gentle 0 -> 128 DC ramp (~12 ms) BEFORE starting timer so ring starts primed */
    uint8_t ramp[192];
    for (int i = 0; i < (int)sizeof(ramp); i++) {
        ramp[i] = (uint8_t)((i * 128) / (int)sizeof(ramp));
    }
    for (size_t i = 0; i < sizeof(ramp); i++) {
        st->ring[(st->wpos + i) & st->ring_mask] = ramp[i];
    }
    st->wpos += (uint32_t)sizeof(ramp);

    if (gptimer_register_event_callbacks(st->timer, &cbs, st) != ESP_OK ||
        gptimer_set_alarm_action(st->timer, &acfg) != ESP_OK ||
        gptimer_enable(st->timer) != ESP_OK) {
        ESP_LOGE(TAG, "gptimer init failed");
        gptimer_del_timer(st->timer);
        dac_oneshot_del_channel(st->dac);
        free(st->ring);
        free(st);
        return NULL;
    }

    if (auto_start) {
        dac_start_if_needed(st);
    }
    return st;
}

static dac_stream_t *dac_open(void) {
    return dac_open_ex(true);
}

static void dac_close(dac_stream_t *st) {
    if (!st) return;
    dac_start_if_needed(st);
    /* Gentle 128 -> 0 DC ramp (~12 ms) */
    uint8_t ramp[192];
    for (int i = 0; i < (int)sizeof(ramp); i++) {
        ramp[i] = (uint8_t)(((int)sizeof(ramp) - 1 - i) * 128 / (int)sizeof(ramp));
    }
    dac_write_samples(st, ramp, sizeof(ramp));

    /* Wait for full 8 KB ring buffer (up to 512 ms) to drain cleanly */
    int wait_ms = 0;
    while (st->rpos != st->wpos && wait_ms < 650) {
        vTaskDelay(pdMS_TO_TICKS(5));
        wait_ms += 5;
    }

    if (st->started) gptimer_stop(st->timer);
    gptimer_disable(st->timer);
    gptimer_del_timer(st->timer);
    dac_oneshot_output_voltage(st->dac, 0);
    dac_oneshot_del_channel(st->dac);
    free(st->ring);
    free(st);
}

static void play_sine_segment(dac_stream_t *st, int freq_hz, int ms, int vol_pct) {
    if (!st || ms <= 0 || vol_pct <= 0) return;
    if (freq_hz < 80) freq_hz = 80;
    if (freq_hz > 6500) freq_hz = 6500;
    if (ms > 5000) ms = 5000;

    uint8_t buf[256];
    int total = (DAC_SAMPLE_RATE * ms) / 1000;
    float amp = 115.0f * ((float)vol_pct / 100.0f);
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
        dac_write_samples(st, buf, (size_t)n);
        done += n;
    }
}

static void play_silence_ms(dac_stream_t *st, int ms) {
    if (!st || ms <= 0) return;
    uint8_t mid[128];
    memset(mid, 128, sizeof(mid));
    int total = (DAC_SAMPLE_RATE * ms) / 1000;
    while (total > 0) {
        int n = total > (int)sizeof(mid) ? (int)sizeof(mid) : total;
        dac_write_samples(st, mid, (size_t)n);
        total -= n;
    }
}

static void play_sfx_sync(cyd_sfx_t sfx, int vol) {
    if (vol <= 0) return;
    dac_stream_t *st = dac_open();
    if (!st) return;
    switch (sfx) {
    case CYD_SFX_TAP:
        play_sine_segment(st, 1400, 22, vol / 2);
        break;
    case CYD_SFX_SEND:
        play_sine_segment(st, 660, 55, vol);
        play_sine_segment(st, 880, 75, vol);
        break;
    case CYD_SFX_REPLY:
        play_sine_segment(st, 587, 65, vol);
        play_sine_segment(st, 880, 95, vol);
        break;
    case CYD_SFX_ALERT:
        play_sine_segment(st, 880, 90, vol);
        play_sine_segment(st, 1175, 110, vol);
        play_sine_segment(st, 880, 90, vol);
        break;
    case CYD_SFX_TIMER_DONE:
        for (int i = 0; i < 3; i++) {
            play_sine_segment(st, 1046, 110, vol);
            play_sine_segment(st, 1318, 130, vol);
            play_sine_segment(st, 1568, 170, vol);
            play_silence_ms(st, 120);
        }
        break;
    case CYD_SFX_ERROR:
        play_sine_segment(st, 330, 110, vol);
        play_sine_segment(st, 247, 160, vol);
        break;
    }
    dac_close(st);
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

    dac_stream_t *st = dac_open();
    if (!st) {
        fclose(f);
        return;
    }

    uint8_t *in_buf = malloc(1536);
    uint8_t out_buf[512];
    if (!in_buf) {
        dac_close(st);
        fclose(f);
        return;
    }
    size_t out_pos = 0;
    uint32_t bytes_per_frame = (uint32_t)channels * (bits / 8);
    uint32_t remaining = data_bytes;
    uint32_t accum = 0;

    while (remaining >= bytes_per_frame) {
        size_t want = remaining < 1536 ? remaining : 1536;
        want = (want / bytes_per_frame) * bytes_per_frame;
        size_t got = fread(in_buf, 1, want, f);
        if (got < bytes_per_frame) break;
        remaining -= (uint32_t)got;

        /* Fast bit-exact path for native 16 kHz mono 8-bit PCM (zero resampling jitter) */
        if (channels == 1 && bits == 8 && sample_rate == DAC_SAMPLE_RATE && vol >= 100) {
            dac_write_samples(st, in_buf, got);
            continue;
        }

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

            if (sample_rate == DAC_SAMPLE_RATE) {
                out_buf[out_pos++] = (uint8_t)scaled;
                if (out_pos == sizeof(out_buf)) {
                    dac_write_samples(st, out_buf, out_pos);
                    out_pos = 0;
                }
            } else {
                /* Integer-ratio resample from WAV sample_rate to DAC_SAMPLE_RATE */
                accum += DAC_SAMPLE_RATE;
                while (accum >= sample_rate) {
                    accum -= sample_rate;
                    out_buf[out_pos++] = (uint8_t)scaled;
                    if (out_pos == sizeof(out_buf)) {
                        dac_write_samples(st, out_buf, out_pos);
                        out_pos = 0;
                    }
                }
            }
        }
    }
    if (out_pos > 0) {
        dac_write_samples(st, out_buf, out_pos);
    }

    free(in_buf);
    dac_close(st);
    fclose(f);
}

/* Real-time zero-SD LAN HTTP/1.0 WAV streaming directly into the 16 kHz DAC ring!
 * Supports fixed Content-Length WAVs AND live chunkless streaming WAVs (Kokoro/ffmpeg pipes). */
static void play_url_sync(const char *url, int vol) {
    if (vol <= 0 || !url || strncmp(url, "http://", 7) != 0) {
        ESP_LOGW(TAG, "play_url requires plain LAN http:// URL");
        return;
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    const char *path = slash ? slash : "/";
    size_t hp_len = slash ? (size_t)(slash - p) : strlen(p);
    if (hp_len == 0 || hp_len >= 96) return;

    char hostport[96];
    memcpy(hostport, p, hp_len);
    hostport[hp_len] = '\0';
    char *colon = strchr(hostport, ':');
    const char *port_s = "80";
    if (colon) {
        *colon = '\0';
        if (colon[1]) port_s = colon + 1;
    }

    int64_t t0 = esp_timer_get_time();
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(hostport, port_s, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "play_url DNS/host failed: %s:%s", hostport, port_s);
        return;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { freeaddrinfo(res); return; }

    struct timeval tv = { .tv_sec = 6, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    /* Cap TCP RX window at 4 KB so lwIP doesn't buffer 16 KB of DMA RAM ahead of playback;
     * 4 KB TCP window + 4 KB DAC ring = 512 ms jitter cushion while keeping ~24 KB DMA free! */
    int rcvbuf = 4096;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    /* Non-blocking connect with strict 3s timeout (lwIP ignores SO_SNDTIMEO during connect) */
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int cr = connect(fd, res->ai_addr, res->ai_addrlen);
    bool conn_ok = (cr == 0);
    if (cr < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval ctv = { .tv_sec = 3, .tv_usec = 0 };
        if (select(fd + 1, NULL, &wfds, NULL, &ctv) > 0) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                conn_ok = true;
            }
        }
    }
    fcntl(fd, F_SETFL, flags);
    freeaddrinfo(res);
    if (!conn_ok) {
        ESP_LOGW(TAG, "play_url connect failed/timeout: %s:%s", hostport, port_s);
        close(fd);
        return;
    }

    uint8_t *buf = malloc(1024);
    if (!buf) { close(fd); return; }

    int req_len = snprintf((char *)buf, 1024,
                           "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                           path, hostport);
    if (req_len <= 0 || send(fd, buf, (size_t)req_len, 0) != req_len) {
        free(buf);
        close(fd);
        return;
    }

    /* Read HTTP response headers up to \r\n\r\n */
    size_t hdr_len = 0;
    uint8_t *body_start = NULL;
    while (hdr_len < 1023) {
        int r = recv(fd, buf + hdr_len, 1023 - hdr_len, 0);
        if (r <= 0) break;
        hdr_len += (size_t)r;
        buf[hdr_len] = '\0';
        char *sep = strstr((char *)buf, "\r\n\r\n");
        if (sep) {
            body_start = (uint8_t *)(sep + 4);
            break;
        }
    }

    int http_code = 0;
    if (hdr_len >= 12) sscanf((char *)buf, "HTTP/%*s %d", &http_code);
    if (http_code != 200 || !body_start) {
        ESP_LOGW(TAG, "play_url HTTP %d from %s", http_code, url);
        free(buf);
        close(fd);
        return;
    }

    /* Parse optional Content-Length (0 means live/indefinite stream until EOF) */
    size_t content_len = 0;
    for (char *cl = (char *)buf; cl < (char *)body_start; cl++) {
        if (strncasecmp(cl, "content-length:", 15) == 0) {
            content_len = (size_t)strtoul(cl + 15, NULL, 10);
            break;
        }
    }

    /* Shift initial body bytes to start of buf so we can parse the WAV header cleanly */
    size_t avail = hdr_len - (size_t)(body_start - buf);
    if (avail > 0) memmove(buf, body_start, avail);
    size_t http_read = avail;

    /* Ensure at least 44 bytes to parse RIFF/WAVE + fmt + data chunk header */
    while (avail < 256) {
        if (content_len > 0 && http_read >= content_len) break;
        int r = recv(fd, buf + avail, 256 - avail, 0);
        if (r <= 0) break;
        avail += (size_t)r;
        http_read += (size_t)r;
        /* Stop early once we have RIFF + fmt + data tag */
        if (avail >= 44 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 36, "data", 4) == 0) break;
    }

    uint16_t channels = 1;
    uint32_t sample_rate = DAC_SAMPLE_RATE;
    uint16_t bits = 8;
    size_t pcm_off = 0;

    if (avail >= 44 && memcmp(buf, "RIFF", 4) == 0 && memcmp(buf + 8, "WAVE", 4) == 0) {
        /* Walk RIFF chunks inside initial header bytes to find fmt and data */
        size_t pos = 12;
        bool got_fmt = false, got_data = false;
        while (pos + 8 <= avail) {
            uint32_t csz = (uint32_t)(buf[pos + 4] | (buf[pos + 5] << 8) |
                                      (buf[pos + 6] << 16) | (buf[pos + 7] << 24));
            if (memcmp(buf + pos, "fmt ", 4) == 0 && pos + 8 + 16 <= avail) {
                channels = (uint16_t)(buf[pos + 10] | (buf[pos + 11] << 8));
                sample_rate = (uint32_t)(buf[pos + 12] | (buf[pos + 13] << 8) |
                                         (buf[pos + 14] << 16) | (buf[pos + 15] << 24));
                bits = (uint16_t)(buf[pos + 22] | (buf[pos + 23] << 8));
                got_fmt = true;
            } else if (memcmp(buf + pos, "data", 4) == 0) {
                pcm_off = pos + 8;
                got_data = true;
                break;
            }
            if (csz > 1024 || pos + 8 + csz > avail) break;
            pos += 8 + csz;
        }
        if (!got_fmt || !got_data || channels < 1 || channels > 2 ||
            sample_rate < 4000 || sample_rate > 48000 || (bits != 8 && bits != 16)) {
            ESP_LOGW(TAG, "play_url unsupported WAV header (ch=%u sr=%lu bits=%u)",
                     channels, (unsigned long)sample_rate, bits);
            free(buf);
            close(fd);
            return;
        }
    } else {
        ESP_LOGW(TAG, "play_url stream is not RIFF/WAVE");
        free(buf);
        close(fd);
        return;
    }

    /* Open DAC with deferred start so we pre-fill ~200 ms before starting 16 kHz timer */
    dac_stream_t *st = dac_open_ex(false);
    if (!st) {
        free(buf);
        close(fd);
        return;
    }

    uint8_t out_buf[256];
    size_t out_pos = 0;
    uint32_t bytes_per_frame = (uint32_t)channels * (bits / 8);
    uint32_t accum = 0;
    size_t carry = avail - pcm_off;
    if (carry > 0 && pcm_off > 0) memmove(buf, buf + pcm_off, carry);
    size_t streamed_bytes = 0;
    int64_t t_first_audio_ms = -1;
    const uint32_t prefill_target = (st->ring_size >= 4096) ? 2560 : 1280; /* ~160 ms (or 80 ms fallback) */

    for (;;) {
        /* Process any whole PCM frames currently in buf */
        size_t proc = (carry / bytes_per_frame) * bytes_per_frame;
        if (proc > 0) {
            if (channels == 1 && bits == 8 && sample_rate == DAC_SAMPLE_RATE && vol >= 100) {
                dac_write_samples(st, buf, proc);
            } else {
                for (size_t off = 0; off + bytes_per_frame <= proc; off += bytes_per_frame) {
                    int s8 = (bits == 8)
                        ? ((int)buf[off] - 128)
                        : ((int16_t)(buf[off] | (buf[off + 1] << 8)) >> 8);
                    int scaled = 128 + (s8 * vol) / 100;
                    if (scaled < 0) scaled = 0;
                    if (scaled > 255) scaled = 255;

                    if (sample_rate == DAC_SAMPLE_RATE) {
                        out_buf[out_pos++] = (uint8_t)scaled;
                        if (out_pos == sizeof(out_buf)) {
                            dac_write_samples(st, out_buf, out_pos);
                            out_pos = 0;
                        }
                    } else {
                        accum += DAC_SAMPLE_RATE;
                        while (accum >= sample_rate) {
                            accum -= sample_rate;
                            out_buf[out_pos++] = (uint8_t)scaled;
                            if (out_pos == sizeof(out_buf)) {
                                dac_write_samples(st, out_buf, out_pos);
                                out_pos = 0;
                            }
                        }
                    }
                }
                if (out_pos > 0) {
                    dac_write_samples(st, out_buf, out_pos);
                    out_pos = 0;
                }
            }
            streamed_bytes += proc;
            carry -= proc;
            if (carry > 0) memmove(buf, buf + proc, carry);

            /* Start speaker the moment pre-fill cushion is reached! */
            if (!st->started && (st->wpos - st->rpos) >= prefill_target) {
                dac_start_if_needed(st);
                t_first_audio_ms = (esp_timer_get_time() - t0) / 1000;
                ESP_LOGI(TAG, "play_url live stream started in %lld ms (%uHz %ub %uch)",
                         (long long)t_first_audio_ms, (unsigned)sample_rate, bits, channels);
            }
        }

        if (content_len > 0 && http_read >= content_len) break;

        size_t space = 1024 - carry;
        if (content_len > 0 && (content_len - http_read) < space) {
            space = content_len - http_read;
        }
        int r = recv(fd, buf + carry, space, 0);
        if (r <= 0) break;
        carry += (size_t)r;
        http_read += (size_t)r;
    }

    if (!st->started && streamed_bytes > 0) {
        dac_start_if_needed(st);
        t_first_audio_ms = (esp_timer_get_time() - t0) / 1000;
    }

    dac_close(st);
    free(buf);
    close(fd);

    int64_t total_ms = (esp_timer_get_time() - t0) / 1000;
    ESP_LOGI(TAG, "play_url streamed %u B directly (first_audio=%lld ms, total=%lld ms)",
             (unsigned)streamed_bytes, (long long)t_first_audio_ms, (long long)total_ms);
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
                    dac_stream_t *st = dac_open();
                    if (st) {
                        play_sine_segment(st, cmd.freq_hz, cmd.duration_ms, vol);
                        dac_close(st);
                    }
                }
            } else if (cmd.kind == AUDIO_CMD_WAV) {
                play_wav_sync(cmd.wav_path, vol);
            } else if (cmd.kind == AUDIO_CMD_URL) {
                play_url_sync(cmd.wav_path, vol);
            }
        }
    }
}

void cyd_audio_init(void) {
    s_mic_lock = xSemaphoreCreateMutex();
    s_audio_q = xQueueCreate(6, sizeof(audio_cmd_t));
    xTaskCreate(audio_task, "cyd_audio", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "Audio ready: Speaker=DAC_CH1(GPIO26 @ %uHz), INMP441=I2S1(SCK=%d WS=%d SD=%d)",
             (unsigned)DAC_SAMPLE_RATE, PIN_MIC_SCK, PIN_MIC_WS, PIN_MIC_SD);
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

bool cyd_audio_play_url(const char *http_url) {
    if (!s_audio_q || !http_url || strncmp(http_url, "http://", 7) != 0) return false;
    audio_cmd_t cmd = { .kind = AUDIO_CMD_URL };
    strlcpy(cmd.wav_path, http_url, sizeof(cmd.wav_path));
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
    chan_cfg.dma_desc_num = 3;
    chan_cfg.dma_frame_num = 128;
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

    s_hp_prev_x = 0;
    s_hp_prev_y = 0;
    /* Discard ~80 ms of INMP441 power-up settling transient so recording starts clean */
    int32_t discard[128];
    for (int i = 0; i < 10; i++) {
        size_t br = 0;
        (void)i2s_channel_read(s_mic_rx, discard, sizeof(discard), &br, pdMS_TO_TICKS(25));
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
        /* INMP441 24-bit left-aligned in 32-bit word: >> 15 gives clean +6 dB voice gain */
        int32_t x = raw[i] >> 15;
        /* 1st-order DC-blocking high-pass filter (~20 Hz cutoff at 16 kHz) removes MEMS DC bias */
        int32_t y = x - s_hp_prev_x + ((s_hp_prev_y * 253) >> 8);
        s_hp_prev_x = x;
        s_hp_prev_y = y;

        /* Soft-knee limiter above +/-24000 prevents harsh digital clipping on loud syllables */
        if (y > 24000) y = 24000 + ((y - 24000) >> 2);
        else if (y < -24000) y = -24000 + ((y + 24000) >> 2);
        if (y > 32000) y = 32000;
        if (y < -32000) y = -32000;

        out_pcm[i] = (int16_t)y;
        int32_t a = y < 0 ? -y : y;
        if (a > peak) peak = a;
    }
    if (peak_pct) {
        int p = (int)(peak * 100 / 28000);
        if (p > 100) p = 100;
        *peak_pct = p;
    }
    return frames;
}

bool cyd_mic_is_active(void) {
    return s_mic_active;
}
