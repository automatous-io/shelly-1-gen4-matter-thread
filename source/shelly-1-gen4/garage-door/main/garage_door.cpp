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

// garage_door.cpp

#include "garage_door.h"
#include "reed_switch.h"
#include "relay.h"
#include "thermal.h"

#include <app_priv.h>

#include <atomic>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_matter.h>

#include <app/ConcreteClusterPath.h>
#include <app/clusters/closure-control-server/ClosureControlCluster.h>
#include <app/clusters/closure-control-server/ClosureControlClusterDelegate.h>
#include <clusters/closure_control/integration.h>
#include <data_model_provider/esp_matter_data_model_provider.h>
#include <lib/support/CodeUtils.h>
#include <platform/CHIPDeviceLayer.h>

using namespace chip;
using namespace chip::app;
using namespace chip::app::Clusters;
using namespace chip::app::Clusters::ClosureControl;
using chip::Protocols::InteractionModel::Status;

static const char *TAG = "garage_door";

namespace {

enum class Motion : uint8_t {
    kNone,
    kOpening,
    kClosing,
};

// Everything below is only touched on the Matter thread, except s_ready
// (read by the event entry points) and the timers' own callbacks, which
// only schedule work or drive the relay off.
std::atomic<bool> s_ready{false};

uint16_t s_endpoint_id = 0;
esp_timer_handle_t s_pulse_timer = nullptr;
esp_timer_handle_t s_travel_timer = nullptr;

Motion s_motion = Motion::kNone;
// True while the motor is believed to be running (we pulsed, or the reed
// showed the door leaving "closed" by itself). False for a MoveTo that
// was already at its target and needed no pulse. Stop only pulses when
// true, since a pulse at rest would start the door.
bool s_motor_running = false;
int64_t s_motion_start_us = 0;
ElapsedS s_countdown_s = 0;
CurrentPositionEnum s_position = CurrentPositionEnum::kFullyClosed;
bool s_thermal_fault = false;

constexpr uint64_t kTravelTimeUs = (uint64_t)OPENER_TRAVEL_TIME_S * 1000 * 1000;

CurrentPositionEnum not_closed_position()
{
    return NOT_CLOSED_IS_FULLY_OPEN ? CurrentPositionEnum::kFullyOpened : CurrentPositionEnum::kPartiallyOpened;
}

const char *position_name(CurrentPositionEnum pos)
{
    switch (pos) {
    case CurrentPositionEnum::kFullyClosed:
        return "FullyClosed";
    case CurrentPositionEnum::kFullyOpened:
        return "FullyOpened";
    case CurrentPositionEnum::kPartiallyOpened:
        return "PartiallyOpened";
    default:
        return "Other";
    }
}

// The pinned esp-matter release/v1.6 builds the code-driven cluster
// itself and keeps no public accessor for it, so look it up in the data
// model provider's registry. It is registered when the server starts.
ClosureControlCluster *get_cluster()
{
    ServerClusterInterface *iface = esp_matter::data_model::provider::get_instance().registry().Get(
        ConcreteClusterPath(s_endpoint_id, ClosureControl::Id));
    if (iface == nullptr) {
        ESP_LOGE(TAG, "Closure Control cluster not registered on endpoint %u", s_endpoint_id);
        return nullptr;
    }
    return static_cast<ClosureControlCluster *>(iface);
}

// ---------------------------------------------------------------------
// Relay pulse
// ---------------------------------------------------------------------

static void pulse_off_cb(void *arg)
{
    // Turn-off is never blocked by relay_set().
    relay_set(false);
}

// Momentary trigger. Never assert the relay unless its release is already
// guaranteed: arm the auto-off first and energize only if it armed. If
// the relay then refuses to turn on (thermal lockout), cancel the pending
// auto-off. Same contract as the Opener variant (fail-open fix for #11).
esp_err_t relay_pulse()
{
    if (s_pulse_timer == nullptr) {
        ESP_LOGE(TAG, "Pulse auto-off unavailable, relay not energized");
        return ESP_ERR_INVALID_STATE;
    }
    // A stop on a timer that is not running returns an error that is
    // expected here; only the start result decides.
    esp_timer_stop(s_pulse_timer);
    esp_err_t err = esp_timer_start_once(s_pulse_timer, (uint64_t)OPENER_PULSE_MS * 1000);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Pulse auto-off unavailable, relay not energized");
        return err;
    }
    err = relay_set(true);
    if (err != ESP_OK) {
        esp_timer_stop(s_pulse_timer);
    }
    return err;
}

// ---------------------------------------------------------------------
// State publishing (Matter thread)
// ---------------------------------------------------------------------

void publish_position(CurrentPositionEnum pos)
{
    s_position = pos;
    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }
    // No latch, so the door is secure exactly when it is fully closed.
    GenericOverallCurrentState state(MakeOptional(DataModel::MakeNullable(pos)), NullOptional, NullOptional,
                                     DataModel::MakeNullable(pos == CurrentPositionEnum::kFullyClosed));
    CHIP_ERROR err = cluster->SetOverallCurrentState(DataModel::MakeNullable(state));
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "SetOverallCurrentState failed: %" CHIP_ERROR_FORMAT, err.Format());
        return;
    }
    ESP_LOGI(TAG, "Position: %s", position_name(pos));
}

void publish_target(TargetPositionEnum target)
{
    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }
    GenericOverallTargetState state(MakeOptional(DataModel::MakeNullable(target)));
    CHIP_ERROR err = cluster->SetOverallTargetState(DataModel::MakeNullable(state));
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "SetOverallTargetState failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

void set_main_state(MainStateEnum state)
{
    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }
    CHIP_ERROR err = cluster->SetMainState(state);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "SetMainState(%u) failed: %" CHIP_ERROR_FORMAT, static_cast<unsigned>(state), err.Format());
    }
}

void generate_movement_completed()
{
    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }
    CHIP_ERROR err = cluster->GenerateMovementCompletedEvent();
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "MovementCompleted event failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

// Emits OperationalError, which also moves MainState to Error.
void generate_operational_error(ClosureErrorEnum error)
{
    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }
    const ClosureErrorEnum errors[] = { error };
    CHIP_ERROR err = cluster->GenerateOperationalErrorEvent(DataModel::List<const ClosureErrorEnum>(errors));
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "OperationalError event failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

// ---------------------------------------------------------------------
// Motion tracking (Matter thread)
// ---------------------------------------------------------------------

void end_motion()
{
    s_motion = Motion::kNone;
    s_motor_running = false;
    s_countdown_s = 0;
    if (s_travel_timer != nullptr) {
        esp_timer_stop(s_travel_timer);
    }
}

// Motion finished (target reached, or stopped): publish where the door
// is, go back to Stopped and report MovementCompleted.
void complete_motion(CurrentPositionEnum pos)
{
    end_motion();
    publish_position(pos);
    if (!s_thermal_fault) {
        set_main_state(MainStateEnum::kStopped);
    }
    generate_movement_completed();
}

// Motion failed: report OperationalError, then return to Stopped so the
// controller can retry. The error is an event, not a standing condition,
// so CurrentErrorList stays empty.
void fail_motion(ClosureErrorEnum error, CurrentPositionEnum pos)
{
    end_motion();
    publish_position(pos);
    generate_operational_error(error);
    generate_movement_completed();
    if (!s_thermal_fault) {
        set_main_state(MainStateEnum::kStopped);
    }
}

// Start tracking a motion. pulse = true fires the relay; false is for a
// door already moving on its own, or a target already reached (in which
// case the caller completes it right away). The caller sets MainState and
// OverallTargetState (the cluster does it for MoveTo).
Status start_motion(Motion direction, bool pulse)
{
    if (pulse && relay_pulse() != ESP_OK) {
        return Status::Failure;
    }
    s_motion = direction;
    s_motor_running = true;
    s_countdown_s = OPENER_TRAVEL_TIME_S;
    s_motion_start_us = esp_timer_get_time();
    if (s_travel_timer != nullptr) {
        esp_timer_stop(s_travel_timer);
        if (esp_timer_start_once(s_travel_timer, kTravelTimeUs) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to arm travel timer");
        }
    }
    ESP_LOGI(TAG, "%s (%s)", direction == Motion::kOpening ? "Opening" : "Closing", pulse ? "pulse" : "no pulse");
    return Status::Success;
}

// Stop a motion in progress. A pulse stops a single-button opener.
Status stop_motion()
{
    if (s_motor_running && relay_pulse() != ESP_OK) {
        return Status::Failure;
    }
    complete_motion(reed_switch_is_closed() ? CurrentPositionEnum::kFullyClosed : CurrentPositionEnum::kPartiallyOpened);
    return Status::Success;
}

static void noop_complete_work(intptr_t)
{
    // MoveTo to the position the door is already in: the cluster has just
    // set Moving, finish without touching the relay.
    if (s_motion != Motion::kNone && !s_motor_running) {
        complete_motion(reed_switch_is_closed() ? CurrentPositionEnum::kFullyClosed : s_position);
    }
}

static void travel_timeout_work(intptr_t)
{
    // Ignore a timer that fired for a motion that has since ended or been
    // restarted (the stop/restart may race the callback).
    if (s_motion == Motion::kNone ||
        esp_timer_get_time() - s_motion_start_us < (int64_t)kTravelTimeUs - 100 * 1000) {
        return;
    }

    bool closed = reed_switch_is_closed();
    if (s_motion == Motion::kOpening) {
        if (closed) {
            // The door never left the closed position.
            ESP_LOGW(TAG, "Door did not open within %d s", OPENER_TRAVEL_TIME_S);
            fail_motion(ClosureErrorEnum::kPhysicallyBlocked, CurrentPositionEnum::kFullyClosed);
        } else {
            // No sensor at the top: assume the full travel was done.
            complete_motion(not_closed_position());
        }
    } else {
        if (closed) {
            complete_motion(CurrentPositionEnum::kFullyClosed);
        } else {
            ESP_LOGW(TAG, "Door did not close within %d s", OPENER_TRAVEL_TIME_S);
            fail_motion(ClosureErrorEnum::kPhysicallyBlocked, CurrentPositionEnum::kPartiallyOpened);
        }
    }
}

static void travel_timer_cb(void *arg)
{
    LogErrorOnFailure(DeviceLayer::PlatformMgr().ScheduleWork(travel_timeout_work, 0));
}

// ---------------------------------------------------------------------
// Event handlers (Matter thread)
// ---------------------------------------------------------------------

static void reed_work(intptr_t arg)
{
    bool closed = arg != 0;

    if (closed) {
        // Closed is the one position the reed knows for sure: it ends any
        // motion, including an opening that was reversed.
        if (s_motion != Motion::kNone) {
            complete_motion(CurrentPositionEnum::kFullyClosed);
        } else {
            publish_position(CurrentPositionEnum::kFullyClosed);
        }
        return;
    }

    switch (s_motion) {
    case Motion::kOpening:
        // Expected: the door is on its way up.
        publish_position(CurrentPositionEnum::kPartiallyOpened);
        break;
    case Motion::kClosing:
        // A closing door was not closed to begin with; nothing to learn.
        break;
    case Motion::kNone:
        if (s_thermal_fault) {
            publish_position(CurrentPositionEnum::kPartiallyOpened);
            break;
        }
        // The door started opening without us (remote, wall button):
        // track it like an opening so controllers see it move.
        ESP_LOGI(TAG, "Door opened externally");
        start_motion(Motion::kOpening, false);
        set_main_state(MainStateEnum::kMoving);
        publish_target(TargetPositionEnum::kMoveToFullyOpen);
        publish_position(CurrentPositionEnum::kPartiallyOpened);
        break;
    }
}

static void button_work(intptr_t)
{
    if (s_thermal_fault) {
        ESP_LOGW(TAG, "Thermal fault active, button ignored");
        return;
    }

    if (s_motion != Motion::kNone) {
        stop_motion();
        return;
    }

    bool closed = reed_switch_is_closed();
    if (start_motion(closed ? Motion::kOpening : Motion::kClosing, true) != Status::Success) {
        return;
    }
    set_main_state(MainStateEnum::kMoving);
    publish_target(closed ? TargetPositionEnum::kMoveToFullyOpen : TargetPositionEnum::kMoveToFullyClosed);
}

static void thermal_work(intptr_t arg)
{
    bool faulted = arg != 0;
    if (faulted == s_thermal_fault) {
        return;
    }
    s_thermal_fault = faulted;

    ClosureControlCluster *cluster = get_cluster();
    if (cluster == nullptr) {
        return;
    }

    if (faulted) {
        ESP_LOGE(TAG, "Thermal fault: Closure in Error (TemperatureLimited)");
        // thermal.cpp has already driven the relay off.
        bool was_moving = s_motion != Motion::kNone;
        end_motion();
        if (reed_switch_is_closed()) {
            publish_position(CurrentPositionEnum::kFullyClosed);
        } else if (was_moving) {
            publish_position(CurrentPositionEnum::kPartiallyOpened);
        }
        CHIP_ERROR err = cluster->AddErrorToCurrentErrorList(ClosureErrorEnum::kTemperatureLimited);
        if (err != CHIP_NO_ERROR) {
            ESP_LOGE(TAG, "AddErrorToCurrentErrorList failed: %" CHIP_ERROR_FORMAT, err.Format());
        }
        generate_operational_error(ClosureErrorEnum::kTemperatureLimited);
        if (was_moving) {
            generate_movement_completed();
        }
    } else {
        ESP_LOGI(TAG, "Thermal fault cleared: Closure back to Stopped");
        cluster->ClearCurrentErrorList();
        set_main_state(MainStateEnum::kStopped);
        if (reed_switch_is_closed()) {
            publish_position(CurrentPositionEnum::kFullyClosed);
        }
    }
}

static void start_work(intptr_t)
{
    // Accept events from here on. Anything earlier was dropped, and is
    // covered by the reads below.
    s_ready = true;

    set_main_state(MainStateEnum::kStopped);
    publish_position(reed_switch_is_closed() ? CurrentPositionEnum::kFullyClosed : not_closed_position());
    if (thermal_is_faulted()) {
        thermal_work(1);
    }
}

void schedule(AsyncWorkFunct work, intptr_t arg)
{
    if (!s_ready) {
        return;
    }
    CHIP_ERROR err = DeviceLayer::PlatformMgr().ScheduleWork(work, arg);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "ScheduleWork failed: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

// ---------------------------------------------------------------------
// Closure Control delegate (called on the Matter thread by the cluster)
// ---------------------------------------------------------------------

class GarageDoorDelegate : public ClosureControlClusterDelegate {
public:
    // Only called while Moving or WaitingForMotion. The cluster sets
    // Stopped when this returns Success.
    Status HandleStopCommand() override
    {
        if (s_motion == Motion::kNone) {
            return Status::Success;
        }
        return stop_motion();
    }

    // The cluster has validated the fields and the MainState. On Success it
    // sets MainState to Moving and OverallTargetState to the request.
    Status HandleMoveToCommand(const Optional<TargetPositionEnum> &position, const Optional<bool> &latch,
                               const Optional<Globals::ThreeLevelAutoEnum> &speed) override
    {
        if (s_thermal_fault || thermal_is_faulted()) {
            return Status::InvalidInState;
        }
        // Only Positioning is supported: a MoveTo with no position has
        // nothing for this closure to do.
        if (!position.HasValue()) {
            return Status::InvalidCommand;
        }
        TargetPositionEnum target = position.Value();
        if (target != TargetPositionEnum::kMoveToFullyClosed && target != TargetPositionEnum::kMoveToFullyOpen) {
            return Status::ConstraintError;
        }
        // A pulse now would stop or reverse the door, not send it to the
        // new target.
        if (s_motion != Motion::kNone) {
            return Status::Busy;
        }

        bool closed = reed_switch_is_closed();
        bool already_there = (target == TargetPositionEnum::kMoveToFullyClosed)
                                 ? closed
                                 : (!closed && s_position == CurrentPositionEnum::kFullyOpened);
        Motion direction = (target == TargetPositionEnum::kMoveToFullyClosed) ? Motion::kClosing : Motion::kOpening;

        if (already_there) {
            ESP_LOGI(TAG, "MoveTo: already at target, no pulse");
            // Complete after the cluster has moved to Moving.
            if (DeviceLayer::PlatformMgr().ScheduleWork(noop_complete_work, 0) != CHIP_NO_ERROR) {
                return Status::Failure;
            }
            s_motion = direction;
            s_motor_running = false;
            s_countdown_s = 0;
            return Status::Success;
        }
        return start_motion(direction, true);
    }

    Status HandleCalibrateCommand() override { return Status::UnsupportedCommand; }

    bool IsReadyToMove() override { return true; }

    ElapsedS GetCalibrationCountdownTime() override { return 0; }

    ElapsedS GetMovingCountdownTime() override { return s_countdown_s; }

    ElapsedS GetWaitingForMotionCountdownTime() override { return 0; }
};

GarageDoorDelegate s_delegate;

} // namespace

esp_err_t garage_door_init(uint16_t endpoint_id)
{
    s_endpoint_id = endpoint_id;

    const esp_timer_create_args_t pulse_args = {
        .callback = pulse_off_cb,
        .name = "door_pulse",
    };
    esp_err_t err = esp_timer_create(&pulse_args, &s_pulse_timer);
    if (err != ESP_OK) {
        // relay_pulse() refuses to energize without it.
        ESP_LOGE(TAG, "Failed to create pulse timer");
        s_pulse_timer = nullptr;
        return err;
    }

    const esp_timer_create_args_t travel_args = {
        .callback = travel_timer_cb,
        .name = "door_travel",
    };
    err = esp_timer_create(&travel_args, &s_travel_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create travel timer");
        s_travel_timer = nullptr;
        return err;
    }

    // Must be set before esp_matter::start(), which constructs the cluster.
    MatterClosureControlSetDelegate(endpoint_id, s_delegate);
    return ESP_OK;
}

void garage_door_start(void)
{
    CHIP_ERROR err = DeviceLayer::PlatformMgr().ScheduleWork(start_work, 0);
    if (err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to schedule initial state: %" CHIP_ERROR_FORMAT, err.Format());
    }
}

void garage_door_on_reed_change(bool closed)
{
    schedule(reed_work, closed ? 1 : 0);
}

void garage_door_on_button(void)
{
    schedule(button_work, 0);
}

void garage_door_on_thermal_fault(bool faulted)
{
    schedule(thermal_work, faulted ? 1 : 0);
}
