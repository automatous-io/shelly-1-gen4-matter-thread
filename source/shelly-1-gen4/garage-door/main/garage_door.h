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

// garage_door.h

#pragma once

#include <esp_err.h>
#include <stdbool.h>
#include <stdint.h>

// Garage door logic behind the Matter Closure Control cluster.
//
// The door is driven by a single-button opener: every relay pulse starts,
// stops or reverses the motor, the same as pressing the wall button. The
// only position feedback is the reed switch on the SW terminal, which can
// tell "closed" from "not closed". The module turns that into Closure
// Control state:
//
//   MoveTo(FullyOpen)   door closed  -> pulse, Moving; FullyOpened once
//                                       OPENER_TRAVEL_TIME_S has elapsed.
//   MoveTo(FullyClosed) door open    -> pulse, Moving; FullyClosed on the
//                                       reed edge, or OperationalError if
//                                       the reed does not close in time.
//   MoveTo(already there)            -> no pulse, completes immediately.
//   MoveTo while moving              -> Busy (a pulse would stop the door).
//   Stop while moving                -> pulse (stops the motor).
//   Onboard button                   -> stop if moving, else open or close.
//   Reed leaves "closed" on its own  -> tracked as an opening (remote or
//                                       wall button used directly).
//   Thermal fault                    -> MainState Error, TemperatureLimited.
//
// SAFETY: every pulse goes through relay_set(), so the thermal lockout
// applies, and the auto-off is armed before the relay is energized (see
// relay.h and the fail-open fix for #11).
//
// THREADING: all Matter state is changed on the Matter thread. The entry
// points below can be called from any task: they only schedule work.

// Register the Closure Control delegate for the endpoint and create the
// pulse and travel timers. Call after the Closure endpoint is created and
// before esp_matter::start().
esp_err_t garage_door_init(uint16_t endpoint_id);

// Publish the initial door state (from the reed) once Matter has started.
// Call right after esp_matter::start(). Reed, button and thermal events
// received before this are dropped; the state published here already
// reflects them.
void garage_door_start(void);

// Debounced reed edge. closed = true when the door reaches the closed
// position.
void garage_door_on_reed_change(bool closed);

// Onboard button press.
void garage_door_on_button(void);

// Thermal lockout entered (true) or cleared (false).
void garage_door_on_thermal_fault(bool faulted);
