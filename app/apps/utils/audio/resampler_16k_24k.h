#pragma once
/*
 * Resampler16to24 — 16k→24k 线性重采样。
 *
 * xiaozhi 的输出固定 24kHz, 比率恰为 2:3: 每个输出样本步进 2/3 个输入样本,
 * 每 3 个输出消耗 2 个输入。相位状态跨块保持 (prev_/phase_), 换流时 reset()。
 * 输出直接 xiaozhi_codec_write (阻塞式: DMA 满即背压)。
 *
 * 收音机 / 油管原本各抄一份逐行相同的实现 (2026-12-28 合并, 算法不变)。
 * 想法 / Hermes 的两处接口不同 (回调式 / 调用方自备缓冲), 未合并。
 *
 * ⚠️ 内含 6KB 输出缓冲: 实例请落 PSRAM (utils/psram_static.h), 勿做内部 .bss
 *    —— 同一 T 全程序只有一份, 两个调用方要各自独立的状态就用不同的子类型:
 *        struct RadioRs : Resampler16to24 {};
 *        auto& rs = psram_static<RadioRs>();
 */
#include <cstdint>
#include <cstddef>
#include <xiaozhi_ctl.h>

class Resampler16to24 {
public:
    void reset()
    {
        prev_  = 0;
        phase_ = 0;
    }
    void process(const int16_t* in, int n, bool reset)
    {
        if (reset) this->reset();
        int oc = 0;
        for (int i = 0; i < n; i++) {
            int32_t cur = in[i];
            while (phase_ < 3) {
                out_[oc++] = (int16_t)(prev_ + (cur - prev_) * phase_ / 3);
                if (oc == (int)(sizeof(out_) / sizeof(out_[0]))) {
                    xiaozhi_codec_write(out_, oc);
                    oc = 0;
                }
                phase_ += 2;
            }
            phase_ -= 3;
            prev_ = cur;
        }
        if (oc > 0) xiaozhi_codec_write(out_, oc);
    }

private:
    int32_t prev_  = 0;   // 上一输入样本
    int     phase_ = 0;   // 下一输出点在 (prev, cur) 区间的 1/3 步位置
    int16_t out_[3072];   // 输出缓冲 (2048 输入样本最多产 3072)
};
