#include "e32_audio.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

namespace tiandidao_e32 {
namespace {

constexpr uint64_t kBufferMicroseconds = 25000;
constexpr size_t kDeviceBytes = 268;

// 仅包含原 BA140 混音函数实际访问的流对象字段，保持原始 32 位对象布局。
struct OriginalStream {
    uint32_t prefix[4]{};
    uint32_t output_object = 0;
    uint32_t reserved[11]{};
    uint32_t channel_context = 0;
    uint32_t pcm = 0;
    uint32_t accumulation = 0;
    uint32_t descriptor_length = 0;
    uint32_t descriptor_data = 0;
    uint32_t error = 0;
    uint32_t completion = 0;
};
static_assert(sizeof(OriginalStream) == 92, "原音频流布局必须为 92 字节");
static_assert(offsetof(OriginalStream, channel_context) == 64, "原共享声道字段偏移错误");
static_assert(offsetof(OriginalStream, pcm) == 68, "原 PCM 字段偏移错误");
static_assert(offsetof(OriginalStream, accumulation) == 72, "原累加缓冲字段偏移错误");

struct Device {
    uint8_t *object = nullptr;
    uint32_t mutex_handle = 0;
    OriginalStream stream;
    std::array<int16_t, kAudioFramesPerBuffer> pcm{};
    std::array<int32_t, kAudioFramesPerBuffer> accumulation{};
    std::array<uint32_t, 10> output_vtable{};
    std::array<uint32_t, 2> output_object{};
    bool paused = false;
};

struct State {
    Image *image = nullptr;
    AudioConfiguration configuration;
    AudioStatistics statistics;
    std::unique_ptr<Device> device;
    std::string error;
    uint64_t pending_microseconds = 0;
    int (*mix)(OriginalStream *) = nullptr;
    void (*original_delete)(void *) = nullptr;
};

State state;
std::mutex registry_mutex;
std::map<uint32_t, std::unique_ptr<std::recursive_mutex>> mutexes;
uint32_t next_mutex_handle = 0x54440001;

uint32_t pointer32(const void *pointer) {
    const uintptr_t value = reinterpret_cast<uintptr_t>(pointer);
    if (value > UINT32_MAX) {
        std::fprintf(stderr, "E32 audio pointer exceeds the 32-bit address space\n");
        std::abort();
    }
    return static_cast<uint32_t>(value);
}

void diagnostic(const char *message) {
    if (state.configuration.log_callback) {
        state.configuration.log_callback(state.configuration.context, message);
    }
}

bool fail(const char *message) {
    state.error = message;
    diagnostic(message);
    return false;
}

uint32_t &word(void *object, size_t offset) {
    return *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(object) + offset);
}

std::recursive_mutex *lookup_mutex(const uint32_t *handle) {
    std::lock_guard<std::mutex> lock(registry_mutex);
    const auto entry = mutexes.find(*handle);
    if (entry == mutexes.end()) {
        std::fprintf(stderr, "E32 audio unknown mutex handle %08x\n", *handle);
        std::abort();
    }
    return entry->second.get();
}

extern "C" void audio_mutex_wait(uint32_t *handle) {
    lookup_mutex(handle)->lock();
}

extern "C" void audio_mutex_signal(uint32_t *handle) {
    lookup_mutex(handle)->unlock();
}

extern "C" int audio_stream_write(void *output, const uint32_t *descriptor) {
    Device *device = state.device.get();
    if (!device || output != device->output_object.data() ||
        descriptor != &device->stream.descriptor_length ||
        (descriptor[0] & 0x0FFFFFFF) != sizeof(device->pcm) ||
        descriptor[1] != pointer32(device->pcm.data())) {
        fail("原音频混音器提交了不符合已核验布局的 PCM 缓冲");
        return -1;
    }
    ++state.statistics.buffers;
    state.statistics.frames += device->pcm.size();
    for (int16_t sample : device->pcm) {
        if (sample) ++state.statistics.nonzero_samples;
        const uint32_t magnitude = sample < 0 ? static_cast<uint32_t>(-static_cast<int32_t>(sample))
                                              : static_cast<uint32_t>(sample);
        state.statistics.peak = std::max(state.statistics.peak, magnitude);
    }
    if (state.configuration.write_callback &&
        !state.configuration.write_callback(state.configuration.context, device->pcm.data(), device->pcm.size())) {
        fail("宿主拒绝原混音器生成的 PCM 数据");
        return -1;
    }
    return 0;
}

extern "C" void *audio_device_construct(void *object) {
    if (state.device) {
        fail("当前运行实例出现了第二个活动音频设备");
        return object;
    }
    std::memset(object, 0, kDeviceBytes);
    auto device = std::make_unique<Device>();
    device->object = static_cast<uint8_t *>(object);
    {
        std::lock_guard<std::mutex> lock(registry_mutex);
        device->mutex_handle = next_mutex_handle++;
        mutexes.emplace(device->mutex_handle, std::make_unique<std::recursive_mutex>());
    }
    word(object, 0) = pointer32(state.image->address(0x161D08, 8));
    word(object, 4) = 7;
    for (unsigned channel = 0; channel < 8; ++channel) word(object, 180 + channel * 4) = 1;
    word(object, 248) = device->mutex_handle;
    static_cast<uint8_t *>(object)[264] = 1;
    device->output_vtable[9] = pointer32(reinterpret_cast<const void *>(audio_stream_write));
    device->output_object[0] = pointer32(device->output_vtable.data());
    device->stream.output_object = pointer32(device->output_object.data());
    device->stream.channel_context = pointer32(static_cast<uint8_t *>(object) + 4);
    device->stream.pcm = pointer32(device->pcm.data());
    device->stream.accumulation = pointer32(device->accumulation.data());
    device->stream.descriptor_length = 0x10000000 | sizeof(device->pcm);
    device->stream.descriptor_data = pointer32(device->pcm.data());
    state.device = std::move(device);
    state.pending_microseconds = 0;
    diagnostic(state.statistics.headless
        ? "E32 audio headless PCM diagnostic, no host playback device, 16000 Hz mono S16LE"
        : "E32 audio original mixer attached to host PCM output, 16000 Hz mono S16LE");
    return object;
}

extern "C" void *audio_device_destruct(void *object) {
    if (state.device && state.device->object == object) {
        const uint32_t handle = state.device->mutex_handle;
        state.device.reset();
        {
            std::lock_guard<std::mutex> lock(registry_mutex);
            mutexes.erase(handle);
        }
        word(object, 248) = 0;
        static_cast<uint8_t *>(object)[264] = 0;
        state.pending_microseconds = 0;
    }
    return object;
}

extern "C" void *audio_device_delete(void *object) {
    audio_device_destruct(object);
    state.original_delete(object);
    return object;
}

extern "C" int audio_device_command(void *object, int command) {
    if (!state.device || state.device->object != object) return 0;
    if (command < 0 || command > 2) {
        fail("原音频设备提交了未知控制命令");
        return -1;
    }
    // 原 B9F1C 的命令 0 为重开输出，1 为暂停，2 为结束线程。
    state.device->paused = command != 0;
    word(object, 16) = static_cast<uint32_t>(command);
    state.pending_microseconds = 0;
    return 0;
}

bool patch_function(Image &image, uint32_t address, const void *replacement) {
    const auto *original = static_cast<const uint32_t *>(image.address(address, 8));
    if (!original || original[0] != 0xE1A0C00D) {
        return fail("原音频函数入口与已核验版本不一致");
    }
    const uint32_t branch[] = {0xE51FF004, pointer32(replacement)};
    if (!image.patch(address, branch, sizeof(branch))) return fail(image.error().c_str());
    return true;
}

} // namespace

uintptr_t resolve_audio_import(const char *library, uint16_t ordinal, void *) {
    if (!library) return 0;
    constexpr char expected[] = "EUSER";
    for (size_t i = 0; i < sizeof(expected) - 1; ++i) {
        if (!library[i] || std::toupper(static_cast<unsigned char>(library[i])) != expected[i]) return 0;
    }
    if (ordinal == 922) return reinterpret_cast<uintptr_t>(audio_mutex_wait);
    if (ordinal == 923) return reinterpret_cast<uintptr_t>(audio_mutex_signal);
    return 0;
}

bool install_audio(Image &image, const AudioConfiguration &configuration, std::string *error) {
    stop_audio();
    state = State{};
    state.image = &image;
    state.configuration = configuration;
    state.statistics.headless = !configuration.write_callback;
    if (sizeof(void *) != 4 || image.is_sealed()) {
        fail("音频适配必须在 32 位 ARM 映像封存前安装");
    } else if (!configuration.write_callback && !configuration.allow_headless) {
        fail("音频输出回调缺失，探针需要显式启用 headless 模式");
    } else {
        state.mix = reinterpret_cast<int (*)(OriginalStream *)>(image.address(0xBA140, 4));
        state.original_delete = reinterpret_cast<void (*)(void *)>(image.address(0x150624, 4));
        if (!state.mix || !state.original_delete) {
            fail("原混音器或匹配的原对象释放入口不可用");
        } else if (
            patch_function(image, 0xBABF0, reinterpret_cast<const void *>(audio_device_construct)) &&
            patch_function(image, 0xBACE4, reinterpret_cast<const void *>(audio_device_construct)) &&
            patch_function(image, 0xBADD8, reinterpret_cast<const void *>(audio_device_destruct)) &&
            patch_function(image, 0xBAE88, reinterpret_cast<const void *>(audio_device_destruct)) &&
            patch_function(image, 0xBAF3C, reinterpret_cast<const void *>(audio_device_delete)) &&
            patch_function(image, 0xBAFF0, reinterpret_cast<const void *>(audio_device_command))) {
            return true;
        }
    }
    if (error) *error = state.error;
    return false;
}

bool pump_audio(uint64_t elapsed_microseconds) {
    if (!state.error.empty()) return false;
    if (!state.device || state.device->paused) return true;
    if (elapsed_microseconds > UINT64_MAX - state.pending_microseconds) return fail("音频时钟溢出");
    state.pending_microseconds += elapsed_microseconds;
    while (state.pending_microseconds >= kBufferMicroseconds) {
        state.mix(&state.device->stream);
        if (!state.error.empty()) return false;
        state.pending_microseconds -= kBufferMicroseconds;
    }
    return true;
}

void stop_audio() {
    if (state.device) audio_device_destruct(state.device->object);
}

AudioStatistics audio_statistics() { return state.statistics; }
const std::string &audio_error() { return state.error; }

} // namespace tiandidao_e32
