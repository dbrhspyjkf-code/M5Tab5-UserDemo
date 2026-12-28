file(GLOB_RECURSE APP_LAYER_SRCS
    ../../../app/*.c
    ../../../app/*.cc
    ../../../app/*.cpp
)

set(APP_LAYER_INCS
    ../../../app
)

file(GLOB_RECURSE MY_HAL_SRCS
    ./hal/*.c
    ./hal/*.cc
    ./hal/*.cpp
)

idf_component_register(SRCS "app_main.cpp" ${APP_LAYER_SRCS} ${MY_HAL_SRCS}
                    INCLUDE_DIRS "." ${APP_LAYER_INCS}
                    REQUIRES
                        mooncake
                        mooncake_log
                        lvgl
                        smooth_ui_toolkit
                        m5stack_tab5
                        esp_netif
                        nvs_flash
                        esp_wifi
                        esp_timer
                        esp_event
                        power_monitor_ina226
                        imlib
                        esp_video
                        keypad_scanner_tca8418
                        espressif__usb_host_hid
                        usb
                        78__esp-ml307
                        espressif__esp-sr
                    PRIV_REQUIRES
                        xiaozhi_core
                        78__xiaozhi-fonts
                        esp_http_client
                        esp-tls
                        esp_pm
                        voice_input
                        libssh)

# LVGL assert handler: abort() instead of while(1) so crashes restart cleanly
target_compile_definitions(__idf_main PRIVATE
    "LV_ASSERT_HANDLER=abort();"
)

# LVGL 自带的 TJpgD (CONFIG_LV_USE_TJPGD) 头文件不在 LVGL 的公开 include 路径里;
# app 层图库直接用它的裸 API 做 JPEG → RGB565 (app/apps/utils/rgb565_fetch.cpp)。
# LVGL 的位置以上层 CMakeLists 的 EXTRA_COMPONENT_DIRS (../../dependencies) 为准。
target_include_directories(__idf_main PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../../dependencies/lvgl/src/libs/tjpgd"
)
