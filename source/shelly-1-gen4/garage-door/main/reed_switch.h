//
// Copyright 2026 AUTOMATOUS.IO
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

// reed_switch.h

#pragma once

#include <esp_err.h>
#include <stdbool.h>

// Door-closed reed/limit switch on the Shelly 1 Gen4 SW terminal (GPIO10).
//
// In the garage door variant the SW terminal is a reed or limit switch
// that detects the CLOSED position only, NOT a wall toggle. On any edge it
// debounces (50ms) and hands the settled state to the garage_door module,
// which owns the Closure Control cluster.
//
// The level->state mapping is set by CONTACT_OPEN_IS_HIGH in app_priv.h
// (default suits a normally open reed).
//
// HARDWARE NOTE: The Shelly 1 Gen4 PCB has an external pull resistor on
// GPIO10. Do not enable the internal pullup or pulldown — internal pulls
// fight the external circuit and prevent the ISR from firing. See
// reed_switch.cpp for details.

// Initialize the reed input. Configures GPIO10 as an interrupt-driven
// input and starts the debounce task. Must be called before
// reed_switch_is_closed(). Returns ESP_OK on success.
esp_err_t reed_switch_init(void);

// Read the current reed state, applying CONTACT_OPEN_IS_HIGH.
// Returns true when the door is at the closed position.
bool reed_switch_is_closed(void);
