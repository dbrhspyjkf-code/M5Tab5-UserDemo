/*
 * SPDX-FileCopyrightText: 2025 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal/hal_esp32.h"
extern "C" {
#include "utils/rx8130/rx8130.h"
}
#include <mooncake_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_netif_sntp.h>
#include <esp_pthread.h>
#include <bsp/m5stack_tab5.h>
#include <lv_demos.h>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <new>
#include <pthread.h>
#include <esp_heap_caps.h>
#include <cJSON.h>

extern esp_lcd_touch_handle_t _lcd_touch_handle;

// ── 多点触控快照 (lvgl_read_cb 每轮读取时刷新, 供 app 层双指捏合手势用,
//    如行情 K 线图缩放)。indev 只把点 0 交给 LVGL, 点 1 落在这里。
//    单 16/32 位读写的撕裂消费方可容忍 (距离量级, 不致误判); 距离与两点
//    顺序无关, GT911 点序翻转不影响捏合。extern 挂法沿 _lcd_touch_handle 先例。
volatile int      g_touch_mt_cnt = 0;               // 当前触点数 (0..2)
volatile uint16_t g_touch_mt_x[2] = {0, 0};         // 两点坐标 (屏幕坐标系)
volatile uint16_t g_touch_mt_y[2] = {0, 0};
volatile int64_t  g_touch_mt_ms  = 0;               // 最近一次有触点的读取时刻 (esp_timer ms)

static const std::string _tag = "hal";

static void set_local_timezone()
{
    setenv("TZ", "CST-8", 1);
    tzset();
}

void sync_network_time()
{
    set_local_timezone();

    static bool sntp_initialized = false;
    if (!sntp_initialized) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
        esp_err_t ret = esp_netif_sntp_init(&config);
        if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) {
            sntp_initialized = true;
        } else {
            mclog::tagWarn(_tag, "sntp init failed: {}", esp_err_to_name(ret));
            return;
        }
    }

    esp_err_t ret = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000));
    if (ret == ESP_OK) {
        time_t now = time(nullptr);
        struct tm local_now;
        localtime_r(&now, &local_now);
        mclog::tagInfo(_tag, "network time synced: {:04d}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}",
                       local_now.tm_year + 1900, local_now.tm_mon + 1, local_now.tm_mday,
                       local_now.tm_hour, local_now.tm_min, local_now.tm_sec);
        // Persist network time into the hardware RTC (RX8130) so the clock stays
        // correct across reboots and before WiFi reconnects on the next boot.
        // Without this the system clock is right only this session; on the next
        // cold boot update_system_time() would read the stale RTC again.
        GetHAL()->setRtcTime(local_now);
    } else {
        mclog::tagWarn(_tag, "sntp sync timeout: {}", esp_err_to_name(ret));
    }
}

static void lvgl_read_cb(lv_indev_t* indev, lv_indev_data_t* data)
{
    if (_lcd_touch_handle == NULL) {
        data->state = LV_INDEV_STATE_REL;
        return;
    }

    uint16_t touch_x[2];
    uint16_t touch_y[2];
    uint16_t touch_strength[2];
    uint8_t touch_cnt = 0;

    esp_lcd_touch_read_data(_lcd_touch_handle);
    bool touchpad_pressed =
        esp_lcd_touch_get_coordinates(_lcd_touch_handle, touch_x, touch_y, touch_strength, &touch_cnt, 2);
    // mclog::tagInfo(_tag, "touchpad pressed: {}", touchpad_pressed);

    // 多点快照: 双指捏合手势数据源 (单指行为不变, LVGL 仍只见点 0)
    if (touchpad_pressed && touch_cnt > 0) {
        g_touch_mt_cnt = touch_cnt > 2 ? 2 : touch_cnt;
        g_touch_mt_x[0] = touch_x[0];
        g_touch_mt_y[0] = touch_y[0];
        if (touch_cnt > 1) {
            g_touch_mt_x[1] = touch_x[1];
            g_touch_mt_y[1] = touch_y[1];
        }
        g_touch_mt_ms = esp_timer_get_time() / 1000;
    } else {
        g_touch_mt_cnt = 0;
    }

    if (!touchpad_pressed) {
        data->state = LV_INDEV_STATE_REL;
    } else {
        data->state   = LV_INDEV_STATE_PR;
        data->point.x = touch_x[0];
        data->point.y = touch_y[0];
    }
}

void HalEsp32::init()
{
    mclog::tagInfo(_tag, "init");

    // cJSON 全局钩到 PSRAM: xiaozhi 协议/MCP/语音链路的消息 DOM 每条都在
    // 内部堆构建销毁, 是碎片化常驻搅拌源之一 (nlohmann 系已迁 PsramJson,
    // 见 app/apps/utils/psram_json.h)。PSRAM 32MB 余量大; 必须在任何
    // cJSON 使用前设置, 本 init 是 app 侧最早的公共入口。
    cJSON_Hooks cJSON_psram_hooks;
    cJSON_psram_hooks.malloc_fn = [](size_t sz) -> void* {
        return heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    };
    cJSON_psram_hooks.free_fn = [](void* ptr) { heap_caps_free(ptr); };
    cJSON_InitHooks(&cJSON_psram_hooks);

    // 复位原因判别 (2026-11-01 拍照崩溃排查: 无 panic 打印的静默复位定位)
    {
        const char* why = "?";
        switch (esp_reset_reason()) {
            case ESP_RST_POWERON:  why = "POWERON 上电"; break;
            case ESP_RST_SW:       why = "SW 软件复位(断言/abort)"; break;
            case ESP_RST_PANIC:    why = "PANIC 异常"; break;
            case ESP_RST_INT_WDT:  why = "INT_WDT 中断看门狗"; break;
            case ESP_RST_TASK_WDT: why = "TASK_WDT 任务看门狗"; break;
            case ESP_RST_WDT:      why = "RTC_WDT"; break;
            case ESP_RST_BROWNOUT: why = "BROWNOUT 欠压"; break;
            case ESP_RST_SDIO:     why = "SDIO"; break;
            default: break;
        }
        mclog::tagWarn(_tag, "RESET REASON: {} ({})", why, (int)esp_reset_reason());
        // (2026-11-08) 白屏案注记: USB 域复位 (刷机后 esptool 自动重启) 后 MIPI-DSI
        // 面板偶发无信号=白屏 (显示日志全正常但面板没视频)。**esp_restart 软复位
        // 救不回** (数字域复位不清 DSI PHY 模拟域状态), **实体复位键 (EN) 3/3 恢复**
        // —— 刷机后白屏的标准恢复=按一下复位键。已试: 双脉冲 LCD_RST 加固(BSP)、
        // USB 域复位检测+软复位自愈, 均无效; 深挖需 DSI PHY 域级复位(无公开 API)。
        // 串口 watcher 在设备重启时丢头部日志 — 10s 后 (watcher 已接上) 重打
        static char s_rr[64] = "?";
        snprintf(s_rr, sizeof(s_rr), "%s (%d)", why, (int)esp_reset_reason());
        static esp_timer_handle_t s_rr_timer = nullptr;
        if (!s_rr_timer) {
            const esp_timer_create_args_t a = {
                .callback = [](void*) { mclog::tagWarn("hal", "RESET REASON (repeat): {}", s_rr); },
                .name = "rr",
            };
            esp_timer_create(&a, &s_rr_timer);
        }
        esp_timer_stop(s_rr_timer);
        esp_timer_start_once(s_rr_timer, 10 * 1000 * 1000);
    }

    mclog::tagInfo(_tag, "camera init");
    bsp_cam_osc_init();

    mclog::tagInfo(_tag, "i2c init");
    bsp_i2c_init();

    mclog::tagInfo(_tag, "io expander init");
    i2c_master_bus_handle_t i2c_bus_handle = bsp_i2c_get_handle();
    bsp_io_expander_pi4ioe_init(i2c_bus_handle);

    // 2026-10-30 灯阵 Brownout 重启循环修复: 若上次在 WS2812 点亮状态崩溃/掉电,
    // EXT5V 跨复位保持导通, 矩阵锁存的图案持续吃 1~2A, 开机到背光 100% 一叠加
    // 就再次 Brownout → 无限重启 (实测连刷 67 次). 开机先断放一次 EXT5V 清掉
    // WS2812 锁存, 保证每次都从矩阵全灭状态起背光; 口上设备 (NFC 等) 之后
    // 各自重新初始化, 不受影响.
    mclog::tagInfo(_tag, "ext5v power cycle (clear ws2812 latch)");
    bsp_set_ext_5v_en(false);
    delay(200);
    bsp_set_ext_5v_en(true);
    delay(50);

    mclog::tagInfo(_tag, "wifi power on");
    bsp_set_wifi_power_enable(true);
    delay(500);  // give C6 time to boot before SDIO transport connects

    setChargeQcEnable(true);
    delay(50);
    setChargeEnable(true);
    // setChargeEnable(false);

    mclog::tagInfo(_tag, "i2c scan");
    bsp_i2c_scan();

    // bsp_codec_init() uses legacy I2C API incompatible with BSP new driver; skip for HA panel
    // mclog::tagInfo(_tag, "codec init");
    // delay(200);
    // bsp_codec_init();

    mclog::tagInfo(_tag, "imu init");
    imu_init();

    mclog::tagInfo(_tag, "ina226 init");
    ina226.begin(i2c_bus_handle, 0x41);
    ina226.configure(INA226_AVERAGES_16, INA226_BUS_CONV_TIME_1100US, INA226_SHUNT_CONV_TIME_1100US,
                     INA226_MODE_SHUNT_BUS_CONT);
    ina226.calibrate(0.005, 8.192);
    mclog::tagInfo(_tag, "bus voltage: {}", ina226.readBusVoltage());

    mclog::tagInfo(_tag, "rx8130 init");
    rx8130.begin(i2c_bus_handle, 0x32);
    rx8130.initBat();
    clearRtcIrq();
    set_local_timezone();
    update_system_time();

    mclog::tagInfo(_tag, "display init");
    bsp_reset_tp();
    bsp_display_cfg_t cfg = {.lvgl_port_cfg = ESP_LVGL_PORT_INIT_CONFIG(),
                             .buffer_size   = BSP_LCD_H_RES * BSP_LCD_V_RES,
                             .double_buffer = true,
                             .flags         = {
#if CONFIG_BSP_LCD_COLOR_FORMAT_RGB888
                                 .buff_dma = false,
#else
                                 .buff_dma = true,
#endif
                                 .buff_spiram = true,
                                 .sw_rotate   = true,
                             }};
    // 主页卡片文字用 transform_scale 缩放 → LVGL 层渲染 + SW 变换调用栈深,
    // 默认 7168 栈实测溢出 (Stack protection fault 循环重启), 加大到 32K
    cfg.lvgl_port_cfg.task_stack = 32768;
    lvDisp = bsp_display_start_with_config(&cfg);
    lv_display_set_rotation(lvDisp, LV_DISPLAY_ROTATION_90);
    bsp_display_backlight_on();

    // // Touchpad lvgl indev
    // mclog::tagInfo(_tag, "create lvgl touchpad indev");
    // lvTouchpad = lv_indev_create();
    // lv_indev_set_type(lvTouchpad, LV_INDEV_TYPE_POINTER);
    // lv_indev_set_read_cb(lvTouchpad, lvgl_read_cb);
    // lv_indev_set_display(lvTouchpad, lvDisp);

    mclog::tagInfo(_tag, "usb host init");
    bsp_usb_host_start(BSP_USB_HOST_POWER_MODE_USB_DEV, true);
    mclog::tagInfo(_tag, "hid init");
    hid_init();

    mclog::tagInfo(_tag, "rs485 init");
    rs485_init();

    mclog::tagInfo(_tag, "set gpio output capability");
    set_gpio_output_capability();

    bsp_display_unlock();

    // WiFi is managed by xiaozhi's Tab5BridgeBoard::StartNetwork().
    // sync_network_time() is called after WiFi connects via the event handler.
}

static const gpio_num_t _driver_gpios[] = {
    // EXT I2C
    GPIO_NUM_0,
    GPIO_NUM_1,
    // esp-hosted esp32c6
    GPIO_NUM_8,
    GPIO_NUM_9,
    GPIO_NUM_10,
    GPIO_NUM_11,
    GPIO_NUM_12,
    GPIO_NUM_13,
    GPIO_NUM_15,
    // Display
    GPIO_NUM_22,
    GPIO_NUM_23,
    // Audio
    GPIO_NUM_26,
    GPIO_NUM_27,
    GPIO_NUM_28,
    GPIO_NUM_29,
    GPIO_NUM_30,
    // SYS I2C
    GPIO_NUM_31,
    GPIO_NUM_32,
    // uSD card
    GPIO_NUM_39,
    GPIO_NUM_40,
    GPIO_NUM_41,
    GPIO_NUM_42,
    GPIO_NUM_43,
    GPIO_NUM_44,
};

void HalEsp32::set_gpio_output_capability()
{
    // gpio_set_drive_capability((gpio_num_t)48, GPIO_DRIVE_CAP_0);
    for (int i = 0; i < sizeof(_driver_gpios) / sizeof(_driver_gpios[0]); i++) {
        gpio_num_t gpio = _driver_gpios[i];
        esp_err_t ret   = gpio_set_drive_capability(gpio, GPIO_DRIVE_CAP_0);
        if (ret == ESP_OK) {
            printf("GPIO %d drive capability set to GPIO_DRIVE_CAP_0\n", gpio);
        } else {
            printf("Failed to set GPIO %d drive capability: %s\n", gpio, esp_err_to_name(ret));
        }
    }
}

/* -------------------------------------------------------------------------- */
/*                                   System                                   */
/* -------------------------------------------------------------------------- */
#include <driver/temperature_sensor.h>
static temperature_sensor_handle_t _temp_sensor = nullptr;

void HalEsp32::delay(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

uint32_t HalEsp32::millis()
{
    return esp_timer_get_time() / 1000;
}

int HalEsp32::getCpuTemp()
{
    if (_temp_sensor == nullptr) {
        temperature_sensor_config_t temp_sensor_config = {
            .range_min = 20,
            .range_max = 100,
        };
        temperature_sensor_install(&temp_sensor_config, &_temp_sensor);
        temperature_sensor_enable(_temp_sensor);
    }

    float temp = 0;
    temperature_sensor_get_celsius(_temp_sensor, &temp);

    return temp;
}

/* -------------------------------------------------------------------------- */
/*                                   Display                                  */
/* -------------------------------------------------------------------------- */
void HalEsp32::setDisplayBrightness(uint8_t brightness)
{
    _current_lcd_brightness = std::clamp((int)brightness, 0, 100);
    mclog::tagInfo("hal", "set display brightness: {}%", _current_lcd_brightness);
    bsp_display_brightness_set(_current_lcd_brightness);
}

uint8_t HalEsp32::getDisplayBrightness()
{
    return _current_lcd_brightness;
}

std::string HalEsp32::getDisplayPanelIc()
{
    return std::string(bsp_display_get_panel_ic());
}

void HalEsp32::lvglLock()
{
    lvgl_port_lock(0);
}

void HalEsp32::lvglUnlock()
{
    lvgl_port_unlock();
}

/* -------------------------------------------------------------------------- */
/*                                     RTC                                    */
/* -------------------------------------------------------------------------- */
void HalEsp32::clearRtcIrq()
{
    mclog::tagInfo(_tag, "clear rtc irq");
    rx8130.clearIrqFlags();
    rx8130.disableIrq();
}

void HalEsp32::setRtcTime(tm time)
{
    mclog::tagInfo(_tag, "set rtc time to {}/{}/{} {:02d}:{:02d}:{:02d}", time.tm_year + 1900, time.tm_mon + 1,
                   time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec);
    rx8130.setTime(&time);
    delay(50);

    update_system_time();
}

static void* detached_tramp(void* arg)
{
    auto* f = static_cast<std::function<void()>*>(arg);
    (*f)();
    delete f;
    return nullptr;
}

static bool spawn_detached_worker(std::function<void()> fn, size_t stack_bytes)
{
    // Heap-own the functor so it survives until the worker runs it.
    auto* heap_fn = new (std::nothrow) std::function<void()>(std::move(fn));
    if (!heap_fn) {
        return false;
    }

    // ≥6KB worker 栈优先放 PSRAM —— 内部 RAM 长时间运行后碎片化, 连续块
    // 常不可得(pthread_create ENOMEM 12)。≥16KB 深调用链(SSH/TLS 握手)
    // 2026-10-29 实测; 2026-11-12 降到 6KB: 8KB 级 HTTP worker 常驻轮询
    // (gallery/email/home)反复在内部堆建/毁栈是碎片化搅拌源之一, 而
    // app worker 无 DMA/ISR 需求, PSRAM 栈已被 opus/SSH 任务长期验证。
    // CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y 已开。set_cfg 是线程
    // 局部, 用后恢复默认。
    if (stack_bytes >= 6144) {
        esp_pthread_cfg_t pc = esp_pthread_get_default_config();
        pc.stack_size       = stack_bytes;
        pc.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
        pc.inherit_cfg      = false;
        esp_pthread_set_cfg(&pc);
        pthread_t tid;
        int r = pthread_create(&tid, nullptr, detached_tramp, heap_fn);
        esp_pthread_cfg_t def = esp_pthread_get_default_config();
        esp_pthread_set_cfg(&def);
        if (r == 0) {
            pthread_detach(tid);
            return true;
        }
        mclog::tagWarn("hal", "tryRunDetached({}B psram) failed ({}), fallback internal",
                       stack_bytes, r);
    }

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    // 栈大小设在 attr 上, 不动全局 esp_pthread 配置(HaClient poll 等线程依赖)。
    // 默认 8KB: 普通 HTTP worker 足够, 且比 16KB 更容易在内存碎片期找到
    // 连续块; TLS 握手(SSH/mbedtls)等深调用链用带参重载给 24KB+。
    pthread_attr_setstacksize(&attr, stack_bytes);

    pthread_t tid;
    int ret = pthread_create(&tid, &attr, detached_tramp, heap_fn);
    pthread_attr_destroy(&attr);

    if (ret != 0) {
        // pthread_create failed (e.g. ENOMEM). Returning false lets the caller
        // skip this work instead of aborting like std::thread would.
        delete heap_fn;
        mclog::tagWarn("hal", "tryRunDetached({}B): pthread_create failed ({})",
                       stack_bytes, ret);
        return false;
    }
    return true;
}

bool HalEsp32::tryRunDetached(std::function<void()> fn)
{
    return spawn_detached_worker(std::move(fn), 8192);
}

bool HalEsp32::tryRunDetached(std::function<void()> fn, size_t stack_bytes)
{
    return spawn_detached_worker(std::move(fn), stack_bytes);
}

void HalEsp32::update_system_time()
{
    mclog::tagInfo(_tag, "update system time");
    struct tm time;
    rx8130.getTime(&time);
    mclog::tagInfo(_tag, "sync to rtc time: {}-{:02d}-{:02d} {:02d}:{:02d}:{:02d}", time.tm_year + 1900,
                   time.tm_mon + 1, time.tm_mday, time.tm_hour, time.tm_min, time.tm_sec);
    struct timeval now;
    now.tv_sec  = mktime(&time);
    now.tv_usec = 0;
    settimeofday(&now, NULL);
}

/* -------------------------------------------------------------------------- */
/*                                   SD Card                                  */
/* -------------------------------------------------------------------------- */
#include <dirent.h>
#include <sys/types.h>

bool HalEsp32::isSdCardMounted()
{
    return true;
}

std::vector<hal::HalBase::FileEntry_t> HalEsp32::scanSdCard(const std::string& dirPath)
{
    std::vector<hal::HalBase::FileEntry_t> file_entries;

    mclog::tagInfo(_tag, "init sd card");
    if (bsp_sdcard_init("/sd", 25) != ESP_OK) {
        mclog::error("failed to mount sd card");
        return file_entries;
    }

    std::string target_path = "/sd/" + dirPath;

    DIR* dir = opendir(target_path.c_str());
    if (dir == nullptr) {
        mclog::error("failed to open directory: {}", target_path);
        return file_entries;
    }

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (std::string(entry->d_name) == "." || std::string(entry->d_name) == "..") {
            continue;
        }

        hal::HalBase::FileEntry_t file_entry;
        file_entry.name  = entry->d_name;
        file_entry.isDir = (entry->d_type == DT_DIR);
        file_entries.push_back(file_entry);
    }

    closedir(dir);

    mclog::tagInfo(_tag, "deinit sd card");
    bsp_sdcard_deinit("/sd");

    return file_entries;
}

/* -------------------------------------------------------------------------- */
/*                                  Interface                                 */
/* -------------------------------------------------------------------------- */
bool HalEsp32::usbCDetect()
{
    return bsp_usb_c_detect();
    // return false;
}

bool HalEsp32::headPhoneDetect()
{
    return bsp_headphone_detect();
}

std::vector<uint8_t> HalEsp32::i2cScan(bool isInternal)
{
    i2c_master_bus_handle_t i2c_bus_handle;
    std::vector<uint8_t> addrs;

    if (isInternal) {
        i2c_bus_handle = bsp_i2c_get_handle();
    } else {
        i2c_bus_handle = bsp_ext_i2c_get_handle();
    }

    esp_err_t ret;
    uint8_t address;

    for (int i = 16; i < 128; i += 16) {
        for (int j = 0; j < 16; j++) {
            fflush(stdout);
            address = i + j;
            ret     = i2c_master_probe(i2c_bus_handle, address, 50);
            if (ret == ESP_OK) {
                addrs.push_back(address);
            }
        }
    }

    return addrs;
}

void HalEsp32::initPortAI2c()
{
    mclog::tagInfo(_tag, "init port a i2c");
    bsp_ext_i2c_init();
}

void HalEsp32::deinitPortAI2c()
{
    mclog::tagInfo(_tag, "deinit port a i2c");
    bsp_ext_i2c_deinit();
}

void HalEsp32::gpioInitOutput(uint8_t pin)
{
    gpio_set_pull_mode((gpio_num_t)pin, GPIO_PULLUP_ONLY);
    gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
}

void HalEsp32::gpioSetLevel(uint8_t pin, bool level)
{
    gpio_set_level((gpio_num_t)pin, level);
}

void HalEsp32::gpioReset(uint8_t pin)
{
    gpio_set_level((gpio_num_t)pin, false);
}
