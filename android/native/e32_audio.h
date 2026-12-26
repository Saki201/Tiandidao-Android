#pragma once

#include "e32_loader.h"

#include <stddef.h>
#include <stdint.h>
#include <string>

namespace tiandidao_e32 {

constexpr uint32_t kAudioSampleRate = 16000;
constexpr uint32_t kAudioChannels = 1;
constexpr size_t kAudioFramesPerBuffer = 400;

// 输入始终是原混音器生成的单声道、小端、有符号 16 位 PCM。
using AudioWriteCallback = bool (*)(void *context, const int16_t *samples, size_t frames);
using AudioDiagnosticCallback = void (*)(void *context, const char *message);

struct AudioConfiguration {
    AudioWriteCallback write_callback = nullptr;
    AudioDiagnosticCallback log_callback = nullptr;
    void *context = nullptr;
    // 无输出设备的探针必须显式选择该模式，实际混音和样本统计仍然执行。
    bool allow_headless = false;
};

struct AudioStatistics {
    uint64_t buffers = 0;
    uint64_t frames = 0;
    uint64_t nonzero_samples = 0;
    uint32_t peak = 0;
    bool headless = false;
};

// 必须在 Image::seal 之前安装，整个音频边界由 Runtime 所在的同一线程调用。
bool install_audio(Image &image, const AudioConfiguration &configuration, std::string *error);
// 可在 Image::load 的导入解析链中使用，仅提供本音频设备的真实互斥锁 Wait/Signal。
uintptr_t resolve_audio_import(const char *library, uint16_t ordinal, void *context);
// 参数为自上次调用以来的真实微秒数，静态探针也可传入可复现的固定步长。
bool pump_audio(uint64_t elapsed_microseconds);
void stop_audio();
AudioStatistics audio_statistics();
const std::string &audio_error();

} // namespace tiandidao_e32
