//
// Copyright 2026 AUTOMATOUS.IO
// Portions derived from Espressif esp-matter examples,
// originally released into the public domain / CC0.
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

// app_priv.h

#pragma once

#include <esp_err.h>
#include <esp_matter.h>

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
#include "esp_openthread_types.h"
#endif

// OPENER_PULSE_MS: how long the relay stays energized per trigger before
// auto-reverting to OFF (via relay_set, preserving the thermal-lockout
// invariant).
#define OPENER_PULSE_MS 500

// OPENER_TRAVEL_TIME_S: how long the door takes to travel fully, in
// seconds. Opening is considered complete this long after the pulse (the
// single reed cannot see "fully open"). Closing must reach the reed
// within this time, otherwise an OperationalError event is raised. It is
// also the CountdownTime reported while moving. Measure your door and
// add a few seconds of margin.
#define OPENER_TRAVEL_TIME_S 20

// CONTACT_OPEN_IS_HIGH: maps the GPIO10 level to door state.
//   1 => HIGH = OPEN, LOW  = CLOSED
//   0 => LOW  = OPEN, HIGH = CLOSED
// 0 suits a standard normally open reed (magnet near = contacts closed =
// door closed). Use 1 for a normally closed reed, or if it reads inverted.
#define CONTACT_OPEN_IS_HIGH 0

// NOT_CLOSED_IS_FULLY_OPEN: the position reported when the reed reads
// "not closed" and no motion is in progress (at boot, or once an opening
// has run its full travel time).
//   1 => FullyOpened (assumes the door always travels the whole way)
//   0 => PartiallyOpened (makes no claim the reed cannot back up)
// A door stopped mid-travel, or one that failed to close in time, is
// always reported as PartiallyOpened.
#define NOT_CLOSED_IS_FULLY_OPEN 1

#if CHIP_DEVICE_CONFIG_ENABLE_THREAD
#define ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG()                                           \
    {                                                                                   \
        .radio_mode = RADIO_MODE_NATIVE,                                                \
    }

#define ESP_OPENTHREAD_DEFAULT_HOST_CONFIG()                                            \
    {                                                                                   \
        .host_connection_mode = HOST_CONNECTION_MODE_NONE,                              \
    }

#define ESP_OPENTHREAD_DEFAULT_PORT_CONFIG()                                            \
    {                                                                                   \
        .storage_partition_name = "nvs", .netif_queue_size = 10, .task_queue_size = 10, \
    }
#endif
