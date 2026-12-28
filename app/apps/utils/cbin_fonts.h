#pragma once
/*
 * cbin_fonts — 设备共享的 cbin 字体句柄 (全程序一份)。
 *
 * zh30(): 30px 全量中文 (font_puhui_common_30_4, 2.5MB)。
 *
 * 2026-12-28 起真机不再把它内嵌进 app 镜像, 改为 res 分区资产 font_zh_30
 * (platforms/tab5/tools/pack_assets.py 打包): 固件 factory 分区已用到 93%, 这
 * 一个 blob 就占 27%; 挪走后 app 瘦 2.5MB, 也省掉同量的 PSRAM (XIP 开机拷贝)。
 * 与 24px/20px 两档同机制 —— esp_partition_mmap 原址读, 零拷贝。
 *
 * ⚠️ 依赖刷机顺序: 本改动必须连 res 分区一起刷 (0x910000 assets.img), 只
 * app-flash 的话 res 里没有 font_zh_30 → 中文全部回落默认拉丁字体 (显示成
 * 方框/问号, 不会崩)。
 *
 * 桌面/web (冻结端) 行为不变: 仍用各自镜像里内嵌的 blob。
 */
#include <lvgl.h>
#include <cbin_font.h>
#if !defined(PLATFORM_BUILD_DESKTOP)
#include <esp_log.h>
#include "assets/assets_partition.h"
#endif

namespace cbin_fonts {

inline lv_font_t* zh30()
{
#if defined(PLATFORM_BUILD_DESKTOP)
    extern const uint8_t font_puhui_common_30_4_bin_start[] asm("_binary_font_puhui_common_30_4_bin_start");
    return cbin_font_create((uint8_t*)font_puhui_common_30_4_bin_start);
#else
    static lv_font_t* f = []() -> lv_font_t* {
        const uint8_t* p = assets_part::find("font_zh_30");
        if (!p)   // 只刷 app 没刷 res: 串口直接给出原因, 免得对着满屏方框猜
            ESP_LOGW("cbin_fonts", "res partition has no font_zh_30 (assets.img not flashed?) -> fallback font, CJK will not render");
        return p ? cbin_font_create(const_cast<uint8_t*>(p)) : nullptr;
    }();
    // 资产缺失 (res 未刷): 回落默认字体, 恒非空 —— 调用方有直接解引用的写法
    return f ? f : const_cast<lv_font_t*>(LV_FONT_DEFAULT);
#endif
}

}  // namespace cbin_fonts
