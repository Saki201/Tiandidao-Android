#include "e32_game.h"
#include "port.h"

#include <algorithm>
#include <array>
#include <errno.h>
#include <inttypes.h>
#include <jni.h>
#include <stdio.h>
#include <string>
#include <string.h>
#include <unistd.h>
#include <SDL3/SDL.h>

extern const bool *touch_keyboard(int *count);
extern void touch_frame_finished();

namespace {

struct KeyBinding {
    SDL_Scancode scan;
    uint32_t game_key;
};

constexpr KeyBinding kBindings[] = {
    {SDL_SCANCODE_KP_MULTIPLY, 1}, {SDL_SCANCODE_NONUSHASH, 2},
    {SDL_SCANCODE_0, 3}, {SDL_SCANCODE_KP_0, 3},
    {SDL_SCANCODE_1, 4}, {SDL_SCANCODE_KP_1, 4},
    {SDL_SCANCODE_2, 5}, {SDL_SCANCODE_KP_2, 5},
    {SDL_SCANCODE_3, 6}, {SDL_SCANCODE_KP_3, 6},
    {SDL_SCANCODE_4, 7}, {SDL_SCANCODE_KP_4, 7},
    {SDL_SCANCODE_5, 8}, {SDL_SCANCODE_KP_5, 8},
    {SDL_SCANCODE_6, 9}, {SDL_SCANCODE_KP_6, 9},
    {SDL_SCANCODE_7, 10}, {SDL_SCANCODE_KP_7, 10},
    {SDL_SCANCODE_8, 11}, {SDL_SCANCODE_KP_8, 11},
    {SDL_SCANCODE_9, 12}, {SDL_SCANCODE_KP_9, 12},
    {SDL_SCANCODE_LEFT, 15}, {SDL_SCANCODE_RIGHT, 16},
    {SDL_SCANCODE_UP, 14}, {SDL_SCANCODE_DOWN, 13},
    {SDL_SCANCODE_A, 15}, {SDL_SCANCODE_D, 16},
    {SDL_SCANCODE_W, 14}, {SDL_SCANCODE_S, 13},
    {SDL_SCANCODE_M, 17}, {SDL_SCANCODE_F1, 17},
    {SDL_SCANCODE_ESCAPE, 18}, {SDL_SCANCODE_F2, 18}, {SDL_SCANCODE_AC_BACK, 18},
    {SDL_SCANCODE_F4, 19},
    // 便捷键映射到原模式 2 的 T9 数字键，不修改原始动作表。
    {SDL_SCANCODE_K, 3}, {SDL_SCANCODE_E, 11}, {SDL_SCANCODE_TAB, 2},
    {SDL_SCANCODE_J, 8}, {SDL_SCANCODE_RETURN, 8}, {SDL_SCANCODE_SPACE, 8},
};

struct AndroidVideo {
    SDL_Window *window = nullptr;
    SDL_Renderer *renderer = nullptr;
    SDL_Texture *texture = nullptr;
    SDL_Texture *resolved_texture = nullptr;
    SDL_AudioStream *audio = nullptr;
    uint64_t audio_frames = 0;
    uint64_t audio_nonzero_samples = 0;
    int audio_peak = 0;
    double audio_energy = 0;
    FILE *audio_capture = nullptr;
    size_t audio_capture_frames = 0;
    uint32_t width = 320;
    uint32_t height = 240;

    ~AndroidVideo() {
        finish_audio_capture("shutdown");
        SDL_DestroyAudioStream(audio);
        SDL_DestroyTexture(texture);
        SDL_DestroyTexture(resolved_texture);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        port_window = nullptr;
    }

    void finish_audio_capture(const char *reason) {
        if (!audio_capture) return;
        if (fclose(audio_capture)) port_log("E32_AUDIO_CAPTURE_ERROR close=%s", strerror(errno));
        audio_capture = nullptr;
        port_log("E32_AUDIO_CAPTURE_END reason=%s frames=%u bytes=%u", reason,
                 static_cast<unsigned>(audio_capture_frames), static_cast<unsigned>(audio_capture_frames * sizeof(int16_t)));
    }

    bool initialize_video(E32RenderMode mode) {
        window = SDL_CreateWindow("天地道", width, height, SDL_WINDOW_FULLSCREEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
        if (!window) return false;
        port_window = window;
        renderer = SDL_CreateRenderer(window, nullptr);
        if (!renderer) return false;
        int output_width = 0;
        int output_height = 0;
        if (!SDL_GetRenderOutputSize(renderer, &output_width, &output_height) ||
            output_width <= 0 || output_height <= 0) return false;
        const int factor = mode == E32RenderMode::Supersample ? 2 : 1;
        int base_width = width;
        int base_height = height;
        if (mode != E32RenderMode::Original) {
            // 用整数单位保持 4:3，使超采样源尺寸恰好为解析目标的两倍。
            const Sint64 texture_limit = SDL_GetNumberProperty(SDL_GetRendererProperties(renderer),
                SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0);
            const int source_limit = texture_limit > 0 ? static_cast<int>(std::min<Sint64>(4096, texture_limit)) : 4096;
            const int max_units = source_limit / (4 * factor);
            if (max_units < 80) return SDL_SetError("设备纹理上限过低，无法建立原比例画布");
            const int units = std::clamp(std::min(output_width / 4, output_height / 3), 80, max_units);
            base_width = 4 * units;
            base_height = 3 * units;
        }
        width = base_width * factor;
        height = base_height * factor;
        if (!SDL_SetRenderLogicalPresentation(renderer, base_width, base_height, SDL_LOGICAL_PRESENTATION_LETTERBOX)) return false;
        texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, width, height);
        if (!texture || !SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE) ||
            !SDL_SetTextureScaleMode(texture, mode == E32RenderMode::Original ? SDL_SCALEMODE_NEAREST : SDL_SCALEMODE_LINEAR)) return false;
        if (factor == 2) {
            // 线性采样恰好对相邻 2×2 个场景像素求平均，再将目标显示到窗口。
            resolved_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET,
                                                 base_width, base_height);
            if (!resolved_texture || !SDL_SetTextureBlendMode(resolved_texture, SDL_BLENDMODE_NONE) ||
                !SDL_SetTextureScaleMode(resolved_texture, SDL_SCALEMODE_LINEAR)) return false;
        }
        port_log("E32_VIDEO_CONFIG source=%ux%u target=%dx%d output=%dx%d scale=%d renderer=%s",
                 width, height, base_width, base_height, output_width, output_height, factor, SDL_GetRendererName(renderer));
        return true;
    }

    bool initialize(const char *root, E32RenderMode mode) {
        if (!initialize_video(mode)) return false;
        SDL_AudioSpec input{SDL_AUDIO_S16LE, 1, 16000};
        audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &input, nullptr, nullptr);
        if (!audio) {
            port_log("E32_AUDIO_OPEN_ERROR driver=%s error=%s", SDL_GetCurrentAudioDriver(), SDL_GetError());
            return false;
        }
        if (!SDL_ResumeAudioStreamDevice(audio)) {
            port_log("E32_AUDIO_RESUME_ERROR driver=%s error=%s", SDL_GetCurrentAudioDriver(), SDL_GetError());
            return false;
        }
        SDL_AudioSpec actual{};
        int frames = 0;
        if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(audio), &actual, &frames)) return false;
        port_log("E32_AUDIO_SDL driver=%s input=16000/mono/S16LE output=%d/%d format=%x frames=%d",
                 SDL_GetCurrentAudioDriver(), actual.freq, actual.channels, actual.format, frames);
        // 仅诊断旗标存在时抓取原混音 PCM，最多保留 15 秒单声道 S16LE。
        std::string directory = root;
        if (access((directory + "/capture-audio.flag").c_str(), F_OK) == 0) {
            audio_capture = fopen((directory + "/audio-s16le.pcm").c_str(), "wb");
            if (audio_capture) port_log("E32_AUDIO_CAPTURE_BEGIN rate=16000 channels=1 format=S16LE max_frames=240000");
            else port_log("E32_AUDIO_CAPTURE_ERROR open=%s", strerror(errno));
        }
        return true;
    }

    static bool present(void *context, const tiandidao_e32::Framebuffer &framebuffer) {
        auto *video = static_cast<AndroidVideo *>(context);
        if (framebuffer.pixel_format != tiandidao_e32::PixelFormat::Argb8888 ||
            framebuffer.width != video->width || framebuffer.height != video->height) return false;
        if (!SDL_UpdateTexture(video->texture, nullptr, framebuffer.pixels, static_cast<int>(framebuffer.pitch))) return false;
        SDL_Texture *output = video->texture;
        if (video->resolved_texture) {
            if (!SDL_SetRenderTarget(video->renderer, video->resolved_texture)) return false;
            const bool resolved = SDL_RenderTexture(video->renderer, video->texture, nullptr, nullptr);
            if (!SDL_SetRenderTarget(video->renderer, nullptr) || !resolved) return false;
            output = video->resolved_texture;
        }
        return SDL_SetRenderDrawColor(video->renderer, 0, 0, 0, 255) && SDL_RenderClear(video->renderer) &&
               SDL_RenderTexture(video->renderer, output, nullptr, nullptr) && SDL_RenderPresent(video->renderer);
    }

    static void log(void *, const char *message) { port_log("%s", message); }

    static bool write_audio(void *context, const int16_t *samples, size_t frames) {
        auto *video = static_cast<AndroidVideo *>(context);
        if (!SDL_PutAudioStreamData(video->audio, samples, static_cast<int>(frames * sizeof(int16_t)))) return false;
        video->audio_frames += frames;
        for (size_t index = 0; index < frames; ++index) {
            int value = samples[index];
            if (value) ++video->audio_nonzero_samples;
            video->audio_peak = std::max(video->audio_peak, value < 0 ? -value : value);
            video->audio_energy += static_cast<double>(value) * value;
        }
        if (video->audio_capture) {
            size_t count = std::min(frames, static_cast<size_t>(240000) - video->audio_capture_frames);
            size_t written = fwrite(samples, sizeof(*samples), count, video->audio_capture);
            video->audio_capture_frames += written;
            if (written != count || fflush(video->audio_capture)) {
                port_log("E32_AUDIO_CAPTURE_ERROR write=%s", strerror(errno));
                video->finish_audio_capture("write_error");
            } else if (video->audio_capture_frames == 240000) video->finish_audio_capture("limit");
        }
        uint64_t deadline = SDL_GetTicks() + 1000;
        while (SDL_GetAudioStreamQueued(video->audio) > 8000) {
            if (SDL_GetTicks() >= deadline) {
                port_log("E32_AUDIO_SDL_ERROR 音频设备未及时消耗原 PCM 队列");
                return false;
            }
            SDL_Delay(2);
        }
        if (video->audio_frames % 32000 < frames) {
            port_log("E32_AUDIO_SDL frames=%" PRIu64 " nonzero_samples=%" PRIu64 " peak=%d energy=%.0f mean_square=%.1f queued_bytes=%d paused=%d",
                     video->audio_frames, video->audio_nonzero_samples, video->audio_peak, video->audio_energy,
                     video->audio_frames ? video->audio_energy / video->audio_frames : 0,
                     SDL_GetAudioStreamQueued(video->audio), SDL_AudioStreamDevicePaused(video->audio));
        }
        return true;
    }
};

void update_keys(tiandidao_e32::Runtime &runtime, std::array<bool, 24> &observed) {
    int count = 0;
    const bool *keyboard = touch_keyboard(&count);
    std::array<bool, 24> desired{};
    for (const auto &binding : kBindings) {
        if (static_cast<int>(binding.scan) < count && keyboard[binding.scan]) desired[binding.game_key] = true;
    }
    for (uint32_t key = 1; key <= 23; ++key) {
        if (runtime.set_key(key, desired[key]) && observed[key] != desired[key]) {
            port_log("E32_INPUT key=%u state=%s frame=%" PRIu64, key, desired[key] ? "down" : "up", runtime.frames());
            observed[key] = desired[key];
        }
    }
}

void log_key_releases(std::array<bool, 24> &observed) {
    for (uint32_t key = 1; key <= 23; ++key) {
        if (observed[key]) port_log("E32_INPUT key=%u state=up", key);
    }
    observed.fill(false);
}

uint32_t key_for_scan(int scan) {
    for (const auto &binding : kBindings) {
        if (static_cast<int>(binding.scan) == scan) return binding.game_key;
    }
    return 0;
}

} // namespace

extern "C" JNIEXPORT jint JNICALL
Java_org_tiandidao_android_GameActivity_e32KeyForScan(JNIEnv *, jclass, jint scan) {
    return static_cast<jint>(key_for_scan(scan));
}

int run_e32_android(const char *image_path, const char *root, E32RenderMode mode) {
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO)) {
        port_log("E32_ANDROID_INIT_ERROR %s", SDL_GetError());
        return 1;
    }
    AndroidVideo video;
    if (!video.initialize(root, mode)) {
        port_log("E32_ANDROID_VIDEO_ERROR %s", SDL_GetError());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "天地道", "无法建立原程序画布或 PCM 音频的 Android 输出通道。", nullptr);
        return 1;
    }
    tiandidao_e32::Runtime runtime;
    tiandidao_e32::Configuration configuration;
    configuration.image_path = image_path;
    configuration.root = root;
    configuration.width = video.width;
    configuration.height = video.height;
    configuration.defer_start = true;
    configuration.present_callback = AndroidVideo::present;
    configuration.log_callback = AndroidVideo::log;
    configuration.callback_context = &video;
    configuration.audio.write_callback = AndroidVideo::write_audio;
    configuration.audio.log_callback = AndroidVideo::log;
    configuration.audio.context = &video;
    if (!runtime.initialize(configuration)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "天地道", runtime.error().c_str(), video.window);
        return 1;
    }
    if (!runtime.set_key_mode(2) || !runtime.start()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "天地道", runtime.error().c_str(), video.window);
        return 1;
    }
    port_set_e32_render_size(video.width, video.height);
    bool quit = false;
    bool paused = false;
    std::array<bool, 24> observed_keys{};
    uint64_t frame_log_ticks = SDL_GetTicks();
    uint64_t frame_log_frames = runtime.frames();
    while (!quit && runtime.running()) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_QUIT) quit = true;
            else if (event.type == SDL_EVENT_KEY_DOWN && event.key.repeat) {
                const uint32_t key = key_for_scan(event.key.scancode);
                if (key) runtime.repeat_key(key);
            }
            else if (event.type == SDL_EVENT_WILL_ENTER_BACKGROUND || event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
                paused = true;
                runtime.release_keys();
                log_key_releases(observed_keys);
                SDL_ClearAudioStream(video.audio);
                SDL_PauseAudioStreamDevice(video.audio);
            } else if (event.type == SDL_EVENT_DID_ENTER_FOREGROUND || event.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
                runtime.reset_timing();
                SDL_ClearAudioStream(video.audio);
                SDL_ResumeAudioStreamDevice(video.audio);
                paused = false;
                frame_log_ticks = SDL_GetTicks();
                frame_log_frames = runtime.frames();
            }
        }
        if (quit) break;
        if (paused) {
            SDL_Delay(10);
            continue;
        }
        update_keys(runtime, observed_keys);
        bool valid = runtime.frame();
        touch_frame_finished();
        if (!valid) {
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "天地道", runtime.error().c_str(), video.window);
            return 1;
        }
        uint64_t now = SDL_GetTicks();
        if (now - frame_log_ticks >= 2000) {
            uint64_t frames = runtime.frames();
            port_log("E32_FRAME frames=%" PRIu64 " interval_ms=%" PRIu64 " fps=%.2f", frames,
                     now - frame_log_ticks, (frames - frame_log_frames) * 1000.0 / (now - frame_log_ticks));
            frame_log_ticks = now;
            frame_log_frames = frames;
        }
    }
    runtime.stop();
    log_key_releases(observed_keys);
    return 0;
}
