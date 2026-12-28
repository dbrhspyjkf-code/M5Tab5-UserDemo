#pragma once
/*
 * wifi_ps_hold — 「正在用无线就别省电」的统一入口 (2026-12-28, 仅设备)。
 *
 * 背景: Tab5 的 WiFi 默认省电 (MIN_MODEM), 路由器把下行帧攒到信标时刻才交付, 入站时延
 * 平均 ~65ms (逐包 95~200ms), 下载被 TCP 窗口/信标节拍卡住; 关省电后时延 ~24ms, 图库
 * 全屏图 0.6s 出图 (省电下约 2s), 收音机/油管的小包流也只有关省电才不卡。
 * 但省电关着不恢复也不行: 空闲约 60 秒后路由器会发 deauth (reason=3 AUTH_LEAVE) 把设备
 * 踢下线 —— 图库停在前台 (仪表盘轮询暂停、设备空闲) 时每 60~76 秒断一次, 持续 ping 保活
 * (10Hz) 期间一次不断 (2026-12-28 真机实锤)。所以改成「用时关、闲时恢复」: 同样的空闲
 * 条件下, 停用 3s 恢复省电后空闲 5 分钟零断线。
 *
 * 用法: 播放 / 下载期间调 wifi_ps::touch() —— 没关省电就关掉, 并记下时刻; 之后 3 秒内
 * 再没人 touch, 自动恢复省电。已关省电时 touch 只做一次原子读, 可以放在读流循环里每圈
 * 调; 多个使用方 (收音机 / 油管 / 图库取图) 各自 touch, 不需要配对 release。
 *
 * esp_wifi_set_ps 走 esp_hosted RPC, 只能在任务上下文调 (别在 WiFi 事件回调里调)。
 * 只在设备的编译分支里包含; 桌面 / web 构建不引用本头。
 */
#ifndef PLATFORM_BUILD_DESKTOP
#include <atomic>
#include <esp_wifi.h>
#include <hal/hal.h>

namespace wifi_ps {

inline std::atomic<uint32_t>& last_touch_ms() { static std::atomic<uint32_t> s{0}; return s; }
inline std::atomic<bool>& ps_off()           { static std::atomic<bool> s{false}; return s; }
inline std::atomic<bool>& watcher_busy()     { static std::atomic<bool> s{false}; return s; }

// 恢复系统默认档 (开机即此档)
inline void restore_ps() {
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    ps_off().store(false);
}

inline void touch() {
    last_touch_ms().store(GetHAL()->millis());
    if (!ps_off().load()) {
        esp_wifi_set_ps(WIFI_PS_NONE);
        ps_off().store(true);
    }
    // 看门狗: 等到 3 秒没人 touch 再恢复; 期间有人 touch 就一直守着 (每 500ms 看一眼)。
    // 看门狗刚恢复省电的那一瞬若又来 touch, 下一次 touch 会重新关掉, 最多慢一圈。
    if (watcher_busy().exchange(true)) return;
    if (!GetHAL()->tryRunDetached([] {
            while (GetHAL()->millis() - last_touch_ms().load() < 3000) GetHAL()->delay(500);
            watcher_busy().store(false);
            if (GetHAL()->millis() - last_touch_ms().load() >= 3000) restore_ps();
        }, 8192)) {
        watcher_busy().store(false);
    }
}

}  // namespace wifi_ps
#endif  // !PLATFORM_BUILD_DESKTOP
