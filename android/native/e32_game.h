#pragma once

#include "e32_loader.h"
#include "e32_audio.h"

#include <memory>
#include <stddef.h>
#include <stdint.h>
#include <string>

namespace tiandidao_e32 {

enum class PixelFormat : uint32_t {
    Unknown = 0,
    Rgb565 = 1,
    Argb8888 = 2,
};

struct Framebuffer {
    const void *pixels = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    size_t pitch = 0;
    PixelFormat pixel_format = PixelFormat::Unknown;
    uint64_t frame_number = 0;
};

using PresentCallback = bool (*)(void *context, const Framebuffer &framebuffer);
using LogCallback = void (*)(void *context, const char *message);

struct Configuration {
    const char *image_path = "engine.e32";
    const char *root = ".";
    uint32_t width = 320;
    uint32_t height = 240;
    // 默认在 initialize 中启动，Android 原壳兼容路径可延迟启动以先设置键位模式。
    bool defer_start = false;
    // 原 C42E8 转换器已用真实 ARM 执行确认输出 32 位 0x00RRGGBB。
    PixelFormat pixel_format = PixelFormat::Argb8888;
    size_t pitch = 0;
    PresentCallback present_callback = nullptr;
    LogCallback log_callback = nullptr;
    void *callback_context = nullptr;
    // 文件、音频等宿主服务先于通用 ABI 导入解析。
    ImportResolver platform_resolver = nullptr;
    void *platform_context = nullptr;
    AudioConfiguration audio;
};

class Runtime {
public:
    Runtime();
    ~Runtime();
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    bool initialize(const Configuration &configuration);
    bool set_key_mode(uint32_t mode);
    bool start();
    bool frame();
    bool set_key(uint32_t game_key, bool down);
    bool repeat_key(uint32_t game_key);
    void release_keys();
    void reset_timing();
    void stop();

    bool running() const;
    uint64_t frames() const;
    const Framebuffer &framebuffer() const;
    const Image &image() const;
    const std::string &error() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace tiandidao_e32

// Android SDL 适配入口，核心运行库与无窗探针无需链接这个函数。
enum class E32RenderMode { Original, Native, Supersample };
int run_e32_android(const char *image_path, const char *root, E32RenderMode render_mode);
