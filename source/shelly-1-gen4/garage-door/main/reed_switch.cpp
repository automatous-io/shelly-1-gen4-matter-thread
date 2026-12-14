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

// reed_switch.cpp

#include "reed_switch.h"
#include "garage_door.h"

#include <app_priv.h>

#include <esp_log.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

static const char *TAG = "reed_switch";

// Shelly 1 Gen4 SW terminal, used here as the reed/limit switch input.
//
// HARDWARE NOTE: GPIO_PULLUP_DISABLE and GPIO_PULLDOWN_DISABLE are
// required. The Shelly PCB has an external pull resistor on GPIO10.
// Enabling either internal pull will fight the external circuit and
// prevent the ISR from firing. Do not "fix" this by adding a pull.
#define REED_GPIO           GPIO_NUM_10
#define DEBOUNCE_MS         50
#define QUEUE_DEPTH         10
#define TASK_STACK_SIZE     4096
#define TASK_PRIORITY       10

// ISR-to-task communication queue. Written by the ISR (FromISR),
// read by the task. File-static so the ISR can reach it.
static QueueHandle_t reed_evt_queue = nullptr;

static void IRAM_ATTR reed_switch_isr(void *arg)
{
    uint32_t gpio_num = REED_GPIO;
    xQueueSendFromISR(reed_evt_queue, &gpio_num, nullptr);
}

bool reed_switch_is_closed(void)
{
    int level = gpio_get_level(REED_GPIO);
    bool is_open = (level == (CONTACT_OPEN_IS_HIGH ? 1 : 0));
    return !is_open;
}

static void reed_switch_task(void *arg)
{
    bool last_closed = reed_switch_is_closed();
    while (true) {
        uint32_t io_num;
        if (xQueueReceive(reed_evt_queue, &io_num, portMAX_DELAY)) {
            // Debounce: wait, then drain any additional events that
            // queued during the debounce window. This collapses a noisy
            // mechanical edge into a single logical event, after which we
            // read the settled level.
            vTaskDelay(pdMS_TO_TICKS(DEBOUNCE_MS));
            while (xQueueReceive(reed_evt_queue, &io_num, 0) == pdTRUE) {}

            // Only forward real changes: a bounce that settles back to
            // the previous level is not a door movement.
            bool closed = reed_switch_is_closed();
            if (closed != last_closed) {
                last_closed = closed;
                ESP_LOGI(TAG, "Reed: %s", closed ? "CLOSED" : "NOT CLOSED");
                // Schedules onto the Matter thread; safe from this task.
                garage_door_on_reed_change(closed);
            }
        }
    }
}

esp_err_t reed_switch_init(void)
{
    // Configure GPIO10 as edge-interrupt input first, so the debounce
    // task's initial read sees a configured pin. See HARDWARE NOTE above
    // for why both internal pulls are disabled.
    gpio_config_t reed_cfg = {
        .pin_bit_mask = (1ULL << REED_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    gpio_config(&reed_cfg);

    // Create the ISR-to-task communication queue and the task that
    // services it before the ISR handler is added, so no edge is queued
    // without a consumer.
    reed_evt_queue = xQueueCreate(QUEUE_DEPTH, sizeof(uint32_t));
    if (reed_evt_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create reed event queue");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(reed_switch_task, "reed_switch", TASK_STACK_SIZE,
                    nullptr, TASK_PRIORITY, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create reed task");
        return ESP_ERR_NO_MEM;
    }

    // Install the GPIO ISR service. ESP_ERR_INVALID_STATE means it was
    // already installed by another module (the Matter stack or
    // iot_button via button.cpp), which is fine — we share a single
    // ISR service across the whole app.
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to install ISR service: %d", isr_err);
    }

    esp_err_t handler_err = gpio_isr_handler_add(REED_GPIO, reed_switch_isr, nullptr);
    if (handler_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add reed ISR handler: %d", handler_err);
    }

    ESP_LOGI(TAG, "Reed switch initialized on GPIO%d (%s)", REED_GPIO,
             reed_switch_is_closed() ? "CLOSED" : "NOT CLOSED");
    return ESP_OK;
}
