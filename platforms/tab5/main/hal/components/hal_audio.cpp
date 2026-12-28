/*
 * SPDX-FileCopyrightText: 2025 M5Stack Technology Co., Ltd
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal/hal_esp32.h"
#include <mooncake_log.h>
#include <algorithm>

static const char* TAG = "audio";

static uint8_t _current_speaker_volume = 60;

void HalEsp32::setSpeakerVolume(uint8_t volume)
{
    _current_speaker_volume = std::clamp((int)volume, 0, 100);
    mclog::tagInfo(TAG, "set speaker volume: {}%", _current_speaker_volume);
}

uint8_t HalEsp32::getSpeakerVolume()
{
    return _current_speaker_volume;
}

/*
 * 2026-12-28: 原厂 demo 的 BSP 音频链路整体移除。bsp_codec_init() 在本工程被
 * 跳过 (与 IDF 5.5.2 新 I2C API 冲突, 见 hal_esp32.cpp), bsp_get_codec_handle()
 * 里的函数指针全为 NULL —— audioPlay / 双麦录音测试 / mp3 音乐测试在设备上
 * 从未出过声, 只是带着 3 个内嵌 mp3 (speaker_test / startup_sfx /
 * shutdown_sfx, 共 ~90KB flash) 和 esp-audio-player + helix mp3 解码器进了
 * 固件, 而当时 factory 分区已用 93%。
 *
 * 基类 HalBase 对这些接口都有空实现兜底: powerOff() 里的 playShutdownSfx()
 * 与 getMusicPlayTestState() (恒 IDLE, 循环立即退出) 语义不变。设备端一切
 * 音频输入输出走 xiaozhi AudioCodec (xiaozhi_ctl.h)。
 *
 * set/getSpeakerVolume 保留: utils/audio/audio.cpp 的 play_tone 用
 * getSpeakerVolume() > 0 做门 (实际的音量真值在 xiaozhi codec 里)。
 */
