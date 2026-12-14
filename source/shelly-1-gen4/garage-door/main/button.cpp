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

// button.cpp

#include "button.h"
#include "garage_door.h"

#include <esp_log.h>
#include <driver/gpio.h>
#include <button_gpio.h>
#include <iot_button.h>

static const char *TAG = "button";

// Shelly 1 Gen4 onboard button is on GPIO4, active low.
#define BUTTON_GPIO         GPIO_NUM_4
#define BUTTON_ACTIVE_LEVEL 0

static void button_trigger_cb(void *arg, void *data)
{
    ESP_LOGI(TAG, "Trigger button pressed");
    // Stop if moving, else open or close: see garage_door.h. The relay
    // pulse runs on the Matter thread, through relay_set().
    garage_door_on_button();
}

shelly_button_handle_t button_init(void)
{
    button_handle_t handle = NULL;
    const button_config_t btn_cfg = {0};

    const button_gpio_config_t btn_gpio_cfg = {
        .gpio_num = BUTTON_GPIO,
        .active_level = BUTTON_ACTIVE_LEVEL,
    };

    if (iot_button_new_gpio_device(&btn_cfg, &btn_gpio_cfg, &handle) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create button device");
        return NULL;
    }

    iot_button_register_cb(handle, BUTTON_PRESS_DOWN, NULL, button_trigger_cb, NULL);
    ESP_LOGI(TAG, "Button initialized on GPIO%d", BUTTON_GPIO);
    return (shelly_button_handle_t)handle;
}