// 使用实际 ARM 音频桥执行原混音器，验证宿主回调、声道控制和对象生命周期。
#include "e32_audio.h"

#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

__asm__(".pushsection .tbss,\"awT\",%nobits\n.balign 32\n.space 32\n.popsection\n");

namespace {

struct Capture {
    std::vector<int16_t> samples;
};

void require(bool passed, const char *operation) {
    if (!passed) {
        std::fprintf(stderr, "FAIL %s audio_error=%s\n", operation,
                     tiandidao_e32::audio_error().c_str());
        std::exit(2);
    }
    std::printf("PASS %s\n", operation);
    std::fflush(stdout);
}

bool write_pcm(void *context, const int16_t *samples, size_t frames) {
    auto *capture = static_cast<Capture *>(context);
    require(frames == 400, "原混音输出长度为 400 帧");
    capture->samples.insert(capture->samples.end(), samples, samples + frames);
    return true;
}

void log_message(void *, const char *message) {
    std::printf("%s\n", message);
    std::fflush(stdout);
}

uintptr_t resolve(const char *library, uint16_t ordinal, void *) {
    uintptr_t address = tiandidao_e32::resolve_audio_import(library, ordinal, nullptr);
    return address ? address : tiandidao_e32::resolve_basic_import(library, ordinal, nullptr);
}

uint32_t &word(void *object, size_t offset) {
    return *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(object) + offset);
}

struct Fixture {
    tiandidao_e32::Image image;
    Capture capture;
    void *device = nullptr;

    Fixture(const char *path, bool headless = false) {
        require(image.load(path, resolve, nullptr, tiandidao_e32::MissingImports::Trap), "加载原 E32");
        tiandidao_e32::AudioConfiguration configuration;
        configuration.write_callback = headless ? nullptr : write_pcm;
        configuration.log_callback = log_message;
        configuration.context = &capture;
        configuration.allow_headless = headless;
        std::string error;
        require(tiandidao_e32::install_audio(image, configuration, &error), "安装实际音频桥");
        require(image.seal(), "封存原 E32");
        device = std::malloc(268);
        require(device != nullptr, "分配原设备对象");
        using Constructor = void *(*)(void *);
        require(reinterpret_cast<Constructor>(image.address(0xbace4))(device) == device, "执行设备构造桥");
        using Master = int (*)(void *, int);
        reinterpret_cast<Master>(image.address(0xbbffc))(device, 255);
        require(word(device, 4) == 8, "原主音量通过真实互斥锁更新");
    }

    ~Fixture() {
        // 通过原虚表的 deleting destructor 测试宿主清理和原 allocator 释放。
        if (device) {
            auto *vtable = reinterpret_cast<uint32_t *>(static_cast<uintptr_t>(word(device, 0)));
            using Destructor = void (*)(void *);
            reinterpret_cast<Destructor>(vtable[1])(device);
        }
        tiandidao_e32::stop_audio();
        tiandidao_e32::stop_audio();
        require(tiandidao_e32::pump_audio(25000), "销毁后重复停止与泵送安全");
    }

    void play(const std::vector<int16_t> &samples, unsigned channel, int gain = 255,
              bool loop = false, bool linear = false) {
        word(device, 212 + channel * 4) = linear;
        using Play = int (*)(void *, const int16_t *, int, int, int, int);
        reinterpret_cast<Play>(image.address(0xbbb24))(
            device, samples.data(), static_cast<int>(samples.size()), channel, gain, loop);
    }

    void command(int command) {
        using Command = int (*)(void *, int);
        require(reinterpret_cast<Command>(image.address(0xbaff0))(device, command) == 0,
                "音频控制命令正常返回");
    }
};

void verify_fixture(const char *path, const char *name,
                    const std::vector<std::vector<int16_t>> &channels,
                    const std::vector<int16_t> &expected, bool loop = false, bool linear = false) {
    Fixture fixture(path);
    for (size_t channel = 0; channel < channels.size(); ++channel) {
        fixture.play(channels[channel], channel, 255, loop, linear);
    }
    require(tiandidao_e32::pump_audio(24999), "不足 25 毫秒保留时钟余数");
    require(fixture.capture.samples.empty(), "不足一个完整缓冲时无输出");
    require(tiandidao_e32::pump_audio(1), "跨越边界调用原混音器");
    require(fixture.capture.samples == expected, name);
    auto statistics = tiandidao_e32::audio_statistics();
    require(statistics.buffers == 1 && statistics.frames == 400 && !statistics.headless,
            "实际宿主回调统计一致");
}

} // namespace

void port_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    std::vprintf(format, arguments);
    va_end(arguments);
    std::putchar('\n');
    std::fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "用法 script_vm_audio_host_probe 原 E32 镜像\n");
        return 2;
    }
    std::vector<int16_t> waveform;
    for (int repetition = 0; repetition < 50; ++repetition) {
        for (int sample : {-32768, -20000, -1, 0, 1, 20000, 32767, 12345}) waveform.push_back(sample);
    }
    verify_fixture(argv[1], "inactive_channels", {}, std::vector<int16_t>(400, 0));
    verify_fixture(argv[1], "single_channel_identity", {waveform}, waveform);
    verify_fixture(argv[1], "positive_clipping", {std::vector<int16_t>(400, 30000),
                   std::vector<int16_t>(400, 30000)}, std::vector<int16_t>(400, 32767));
    verify_fixture(argv[1], "negative_clipping", {std::vector<int16_t>(400, -30000),
                   std::vector<int16_t>(400, -30000)}, std::vector<int16_t>(400, -32768));
    std::vector<int16_t> linear_expected;
    for (int sample : waveform) {
        const int scaled = sample * 255;
        linear_expected.push_back(scaled >= 0 ? scaled / 256 : -((-scaled + 255) / 256));
    }
    verify_fixture(argv[1], "linear_gain_255", {waveform}, linear_expected, false, true);
    std::vector<int16_t> loop_expected;
    const std::vector<int16_t> loop_samples = {123, -456, 789};
    for (unsigned index = 0; index < 400; ++index) loop_expected.push_back(loop_samples[index % 3]);
    verify_fixture(argv[1], "looping_source", {loop_samples}, loop_expected, true);

    {
        Fixture fixture(argv[1]);
        fixture.play(loop_samples, 0, 255, true);
        fixture.command(1);
        require(tiandidao_e32::pump_audio(1000000) && fixture.capture.samples.empty(), "暂停期间不推进混音");
        fixture.command(0);
        require(tiandidao_e32::pump_audio(25000), "恢复后从新时钟边界输出");
        require(fixture.capture.samples == loop_expected, "暂停恢复后的原 PCM 一致");
        using Stop = int (*)(void *, int);
        reinterpret_cast<Stop>(fixture.image.address(0xbbcc0))(fixture.device, 0);
        require(tiandidao_e32::pump_audio(25000), "原停止声道后再次混音");
        require(fixture.capture.samples.size() == 800, "两次原混音输出帧数正确");
        bool silence = true;
        for (size_t index = 400; index < fixture.capture.samples.size(); ++index) {
            silence = silence && fixture.capture.samples[index] == 0;
        }
        require(silence, "原停止声道后输出静音样本");
    }
    {
        Fixture fixture(argv[1], true);
        fixture.play(waveform, 0);
        require(tiandidao_e32::pump_audio(25000), "显式 headless 仍执行原混音器");
        auto statistics = tiandidao_e32::audio_statistics();
        require(statistics.headless && statistics.frames == 400 && statistics.nonzero_samples == 350 &&
                statistics.peak == 32768 && fixture.capture.samples.empty(), "headless 统计真实样本且无设备回调");
    }
    std::puts("E32_AUDIO_HOST_PROBE_OK fixture_groups=8");
    return 0;
}
