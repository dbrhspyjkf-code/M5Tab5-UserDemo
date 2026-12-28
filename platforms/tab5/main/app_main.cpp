/*
 * SPDX-FileCopyrightText: 2025 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal/hal_esp32.h"
#include "hal/components/hal_tab5_keyboard.h"
#include <app.h>
#include <hal/hal.h>
#include <memory>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

extern "C" void app_main(void)
{
    // 应用层初始化回调
    app::InitCallback_t callback;

    callback.onHalInjection = []() {
        // 注入桌面平台的硬件抽象
        hal::Inject(std::make_unique<HalEsp32>());
    };

    // 应用层启动
    app::Init(callback);
    // Bring up the M5Stack Tab5 official keyboard (TCA8418 over the
    // external I2C bus) and start forwarding key events into the LVGL
    // keyboard group. No-op if the keyboard isn't attached.
    hal_tab5_keyboard_init();
    // 200Hz (2026-12-28, 原 vTaskDelay(1) = 1000Hz): 每轮持 LVGL 锁调一遍所有
    // app 的 onRunning, 1000 次唤醒/秒只是空转 (各 app 自身都按 millis 节流,
    // 最快的音频/租约逻辑走各自 worker 线程); 触摸读取在 LVGL 任务里另有 30ms 周期。
    while (!app::IsDone()) {
        app::Update();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    app::Destroy();
}
