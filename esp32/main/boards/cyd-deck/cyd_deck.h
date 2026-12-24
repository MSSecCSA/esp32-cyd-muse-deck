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
 * CYD Desk Command Deck — Meta Muse Gadget SDK integration for ESP32-2432S028R
 *
 * Maximizes every onboard peripheral of the Cheap Yellow Display:
 *  - 320x240 ILI9341 TFT (SPI2 DMA) + PWM backlight (GPIO21)
 *  - XPT2046 resistive touchscreen (bit-bang SPI: 25/32/39/33/36)
 *  - MicroSD FAT32 vault (SPI3 VSPI: 18/23/19/5)
 *  - Onboard RGB LED (active-low PWM: 4/16/17)
 *  - Onboard LDR light sensor (ADC1 GPIO34)
 *  - Onboard SC8002B speaker amp (DAC1 GPIO26)
 *  - External INMP441 I2S MEMS mic (I2S1: SCK=27, WS=22, SD=35)
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "noise_control.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register CYD Desk Command Deck tools in link.register (called from noise_control.cpp). */
void cyd_commands_register(cJSON *commands);

/* Handle CYD Desk Command Deck invocations (called from app.c on_ws_command).
 * Returns NULL if command is not handled by cyd-deck. */
cJSON *cyd_commands_handle(const char *command, cJSON *params,
                           const char *request_id,
                           noise_ctrl_session_generation_t session_generation);

/* Handle USB serial console commands (>sd.*, >cyd.*, >audio.*, >led.*).
 * Returns true if the line was handled. */
bool cyd_console_command(const char *line);

/* Notify CYD Deck of Link/Wi-Fi state or chat updates. */
void cyd_deck_on_session_ready(bool connected);
void cyd_deck_set_node_id(const char *node_id);

#ifdef __cplusplus
}
#endif
