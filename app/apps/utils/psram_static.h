#pragma once
/*
 * psram_static — 把原本落内部 RAM .bss 的大块「纯 CPU 暂存」搬到 PSRAM。
 *
 * ESP32-P4 内部 RAM 共 435KB, 是本项目反复 OOM 的瓶颈。未开
 * CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY (没有 EXT_RAM_BSS_ATTR 可用),
 * 静态数组一律占内部 RAM。本助手给「首次使用时一次性分配、终身不释放」的
 * 暂存块提供等价写法:
 *
 *     struct XxxBuf { int16_t v[2048]; };     // 每处用一个具名类型, 别共用
 *     auto& buf = psram_static<XxxBuf>();
 *
 * 必须在函数内调用 (勿做命名空间作用域的引用初始化, 避开静态初始化期)。
 * 同一 T 全程序只有一份 —— 两个调用点想要各自独立的缓冲就用两个类型。
 *
 * 分配落 PSRAM; PSRAM 也失败时回落普通堆 (与原静态变量等价, 只是更难发生)。
 * 只适用于无 DMA / ISR 访问、可零初始化的缓冲: 数据面走 PSRAM 栈的
 * tryRunDetached worker 与 opus 任务已长期验证 PSRAM 可做通用暂存。
 * (缓冲放 PSRAM 与「任务栈」放 PSRAM 是两回事: 栈在 PSRAM 的任务不能调用
 * 任何 flash API —— IDF 关 cache 前断言调用者 SP 必须在内部 RAM, 见
 * cache_utils.c 的 esp_task_stack_is_sane_cache_disabled。)
 *
 * 桌面/web 构建回退普通静态 (冻结端不引入 heap_caps 依赖)。
 */
#ifndef PLATFORM_BUILD_DESKTOP

#include <cstdint>
#include <esp_heap_caps.h>
#include <new>

template <typename T>
inline T& psram_static()
{
    static T* p = [] {
        void* q = heap_caps_calloc(1, sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        return q ? static_cast<T*>(q) : new (std::nothrow) T();
    }();
    return *p;
}

#else

template <typename T>
inline T& psram_static()
{
    static T s{};
    return s;
}

#endif  // PLATFORM_BUILD_DESKTOP
