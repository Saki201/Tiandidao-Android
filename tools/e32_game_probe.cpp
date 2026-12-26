// 与安卓应用共用真实 E32 核心，在无窗口 ARM 进程中收集游戏帧。
#include "e32_game.h"
#include "e32_world_sampling.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <signal.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

__asm__(".pushsection .tbss,\"awT\",%nobits\n.balign 32\n.space 32\n.popsection\n");

namespace {
const tiandidao_e32::Image *active_image = nullptr;
volatile sig_atomic_t active_tick = -1;
int process_memory = -1;
extern "C" void edge_reciprocal_trace_summary() __attribute__((weak));

struct KeyEvent {
    uint64_t tick;
    uint32_t key;
    bool down;
};

struct Snapshot {
    uint64_t tick;
    uint64_t present_number;
    uint64_t checksum;
    uint32_t width;
    uint32_t height;
    std::string path;
};

struct ProbeOutput {
    const char *frame_path = nullptr;
    uint32_t requested_width = 320;
    uint32_t requested_height = 240;
    uint64_t requested_frames = 0;
    uint64_t sampling_start_frame = 0;
    uint64_t tick = 0;
    uint64_t presented = 0;
    uint64_t last_present_tick = 0;
    std::vector<uint64_t> capture_ticks;
    std::vector<Snapshot> snapshots;
    std::vector<KeyEvent> applied_keys;
    FILE *audio = nullptr;
    uint64_t audio_buffers = 0;
    uint64_t audio_samples = 0;
    uint64_t audio_nonzero = 0;
    uint32_t audio_peak = 0;
    double audio_sum_squares = 0;
    uint64_t first_nonzero_tick = UINT64_MAX;
    uint64_t last_nonzero_tick = UINT64_MAX;
    bool final_frame_saved = false;
    bool audio_valid = true;
    ~ProbeOutput() { if (audio) std::fclose(audio); }
};

bool parse_number(const std::string &text, uint64_t maximum, uint64_t *value) {
    if (text.empty()) return false;
    uint64_t result = 0;
    for (char digit : text) {
        if (digit < '0' || digit > '9') return false;
        const unsigned next = static_cast<unsigned>(digit - '0');
        if (next > maximum || result > (maximum - next) / 10) return false;
        result = result * 10 + next;
    }
    *value = result;
    return true;
}

bool parse_key(const char *argument, uint64_t frames, KeyEvent *event) {
    const std::string value(argument);
    const size_t first = value.find(':');
    const size_t second = first == std::string::npos ? first : value.find(':', first + 1);
    if (first == std::string::npos || second == std::string::npos) return false;
    uint64_t key = 0;
    if (!parse_number(value.substr(0, first), frames - 1, &event->tick) ||
        !parse_number(value.substr(first + 1, second - first - 1), 23, &key) || !key) return false;
    const std::string action = value.substr(second + 1);
    if (action != "down" && action != "up") return false;
    event->key = static_cast<uint32_t>(key);
    event->down = action == "down";
    return true;
}

std::string json_string(const std::string &value) {
    std::string result = "\"";
    for (unsigned char character : value) {
        if (character == '"' || character == '\\') {
            result += '\\';
            result += character;
        } else if (character < 32) {
            char escaped[7];
            std::snprintf(escaped, sizeof(escaped), "\\u%04x", character);
            result += escaped;
        } else {
            result += character;
        }
    }
    return result + '"';
}

// 故障诊断只做内核校验的读取，损坏指针不会再次触发用户态 SIGSEGV。
bool read_process_memory(uintptr_t address, void *destination, size_t bytes) {
    if (!address || !destination || !bytes) return false;
    iovec local{destination, bytes};
    iovec remote{reinterpret_cast<void *>(address), bytes};
    if (syscall(__NR_process_vm_readv, getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(bytes)) {
        return true;
    }
    return process_memory >= 0 &&
        pread64(process_memory, destination, bytes, static_cast<off64_t>(address)) == static_cast<ssize_t>(bytes);
}

void dump_process_words(const char *label, uintptr_t address, size_t count) {
    uint32_t words[32]{};
    count = std::min(count, sizeof words / sizeof words[0]);
    if (!read_process_memory(address, words, count * sizeof words[0])) {
        std::fprintf(stderr, "E32_FAULT_MEMORY label=%s address=%08x readable=0\n", label,
                     static_cast<unsigned>(address));
        return;
    }
    std::fprintf(stderr, "E32_FAULT_MEMORY label=%s address=%08x readable=1 words=", label,
                 static_cast<unsigned>(address));
    for (size_t index = 0; index < count; ++index) std::fprintf(stderr, "%s%08x", index ? "," : "", words[index]);
    std::fputc('\n', stderr);
}

void dump_edge_state(uintptr_t object, uintptr_t edge) {
    if (object) {
        dump_process_words("edge-object+33730", object + 0x33730, 25);
        dump_process_words("edge-scanline+3379c", object + 0x3379c, 1);
        dump_process_words("edge-endpoints+2f720", object + 0x2f720, 4);
    }
    uint32_t record[8]{};
    if (!read_process_memory(edge, record, sizeof record)) {
        dump_process_words("edge", edge, 8);
        return;
    }
    dump_process_words("edge", edge, 8);
    dump_process_words("edge-link+14", record[5], 8);
    dump_process_words("edge-link+18", record[6], 8);
    dump_process_words("edge-link+1c", record[7], 8);
}

void report_fault(int signal, siginfo_t *info, void *context) {
    const auto *state = static_cast<const ucontext_t *>(context);
    const uintptr_t pc = state->uc_mcontext.arm_pc;
    const uintptr_t lr = state->uc_mcontext.arm_lr;
    unsigned original_pc = 0;
    unsigned original_lr = 0;
    if (active_image && active_image->mapped_code_base()) {
        const uintptr_t base = active_image->mapped_code_base();
        const uintptr_t end = base + active_image->code_size();
        if (pc >= base && pc < end) original_pc = pc - base + active_image->original_code_base();
        if (lr >= base && lr < end) original_lr = lr - base + active_image->original_code_base();
    }
    std::fprintf(stderr,
                 "E32_FAULT signal=%d address=%p pc=%08x lr=%08x original_pc=%08x original_lr=%08x r0=%08lx r1=%08lx r2=%08lx r3=%08lx tick_index=%d\n",
                 signal, info->si_addr, static_cast<unsigned>(pc), static_cast<unsigned>(lr),
                 original_pc, original_lr, state->uc_mcontext.arm_r0, state->uc_mcontext.arm_r1,
                 state->uc_mcontext.arm_r2, state->uc_mcontext.arm_r3, static_cast<int>(active_tick));
    std::fprintf(stderr,
                 "E32_FAULT_REGISTERS r4=%08lx r5=%08lx r6=%08lx r7=%08lx r8=%08lx r9=%08lx r10=%08lx fp=%08lx ip=%08lx sp=%08lx cpsr=%08lx\n",
                 state->uc_mcontext.arm_r4, state->uc_mcontext.arm_r5, state->uc_mcontext.arm_r6,
                 state->uc_mcontext.arm_r7, state->uc_mcontext.arm_r8, state->uc_mcontext.arm_r9,
                 state->uc_mcontext.arm_r10, state->uc_mcontext.arm_fp, state->uc_mcontext.arm_ip,
                 state->uc_mcontext.arm_sp, state->uc_mcontext.arm_cpsr);
    dump_process_words("sp", state->uc_mcontext.arm_sp, 32);
    uintptr_t frame = state->uc_mcontext.arm_fp;
    for (size_t depth = 0; depth < 5 && frame >= 0x40; ++depth) {
        dump_process_words("fp-40", frame - 0x40, 20);
        uint32_t previous = 0;
        if (!read_process_memory(frame - 12, &previous, sizeof previous) || previous <= frame) break;
        frame = previous;
        if (depth == 0) {
            uint32_t object = 0;
            uint32_t edge = 0;
            read_process_memory(frame - 0x10, &object, sizeof object);
            read_process_memory(frame - 0x14, &edge, sizeof edge);
            dump_edge_state(object, edge);
        }
    }
    if (active_image) {
        const auto *site = active_image->import_for_fault(reinterpret_cast<uintptr_t>(info->si_addr));
        if (site) std::fprintf(stderr, "E32_FAULT_IMPORT dll=%s ordinal=%u addend=%u\n",
                               site->library.c_str(), site->ordinal, site->addend);
    }
    std::fflush(stderr);
    _exit(128 + signal);
}

void log_message(void *, const char *message) {
    std::printf("%s\n", message);
    std::fflush(stdout);
}

bool save_frame(ProbeOutput &output, const tiandidao_e32::Framebuffer &frame,
                uint64_t tick, const std::string &destination) {
    if (frame.pixel_format != tiandidao_e32::PixelFormat::Argb8888 ||
        !frame.pixels || frame.pitch < frame.width * 4) return false;
    FILE *file = std::fopen(destination.c_str(), "wb");
    if (!file) return false;
    bool valid = std::fprintf(file, "P6\n%u %u\n255\n", frame.width, frame.height) > 0;
    std::vector<unsigned char> rgb(static_cast<size_t>(frame.width) * frame.height * 3);
    const auto *pixels = static_cast<const unsigned char *>(frame.pixels);
    uint64_t checksum = 14695981039346656037ull;
    for (uint32_t y = 0; y < frame.height; ++y) {
        for (uint32_t x = 0; x < frame.width; ++x) {
            uint32_t color;
            std::memcpy(&color, pixels + y * frame.pitch + x * 4, sizeof(color));
            const size_t offset = (static_cast<size_t>(y) * frame.width + x) * 3;
            rgb[offset] = static_cast<unsigned char>(color >> 16);
            rgb[offset + 1] = static_cast<unsigned char>(color >> 8);
            rgb[offset + 2] = static_cast<unsigned char>(color);
            for (size_t channel = 0; channel < 3; ++channel) {
                checksum ^= rgb[offset + channel];
                checksum *= 1099511628211ull;
            }
        }
    }
    if (std::fwrite(rgb.data(), 1, rgb.size(), file) != rgb.size()) valid = false;
    if (std::fclose(file) != 0) valid = false;
    if (valid) {
        output.snapshots.push_back({tick, frame.frame_number, checksum, frame.width, frame.height, destination});
        std::printf("E32_CAPTURE tick_index=%llu present=%llu fnv1a64=%016llx path=%s\n",
                    static_cast<unsigned long long>(tick),
                    static_cast<unsigned long long>(frame.frame_number),
                    static_cast<unsigned long long>(checksum), destination.c_str());
    }
    return valid;
}

bool capture_frame(void *context, const tiandidao_e32::Framebuffer &frame) {
    auto &output = *static_cast<ProbeOutput *>(context);
    if (frame.pixel_format != tiandidao_e32::PixelFormat::Argb8888 ||
        !frame.pixels || frame.width != output.requested_width ||
        frame.height != output.requested_height || frame.pitch < frame.width * 4) return false;
    ++output.presented;
    output.last_present_tick = output.tick;
    if (std::binary_search(output.capture_ticks.begin(), output.capture_ticks.end(), output.tick)) {
        char suffix[40];
        std::snprintf(suffix, sizeof(suffix), ".frame-%06llu.ppm",
                      static_cast<unsigned long long>(output.tick));
        if (!save_frame(output, frame, output.tick, std::string(output.frame_path) + suffix)) return false;
    }
    if (output.tick + 1 == output.requested_frames) {
        if (!save_frame(output, frame, output.tick, output.frame_path)) return false;
        output.final_frame_saved = true;
    }
    if (output.presented <= 3 || output.presented % 120 == 0) {
        std::printf("E32_PRESENT tick_index=%llu present=%llu size=%ux%u pitch=%u\n",
                    static_cast<unsigned long long>(output.tick),
                    static_cast<unsigned long long>(frame.frame_number), frame.width,
                    frame.height, static_cast<unsigned>(frame.pitch));
        std::fflush(stdout);
    }
    return true;
}

bool capture_audio(void *context, const int16_t *samples, size_t frames) {
    auto &output = *static_cast<ProbeOutput *>(context);
    if (!samples || !output.audio) return false;
    ++output.audio_buffers;
    output.audio_samples += frames;
    for (size_t index = 0; index < frames; ++index) {
        const int32_t sample = samples[index];
        const uint32_t magnitude = static_cast<uint32_t>(sample < 0 ? -sample : sample);
        output.audio_peak = std::max(output.audio_peak, magnitude);
        output.audio_sum_squares += static_cast<double>(sample) * sample;
        if (sample) {
            ++output.audio_nonzero;
            if (output.first_nonzero_tick == UINT64_MAX) output.first_nonzero_tick = output.tick;
            output.last_nonzero_tick = output.tick;
        }
    }
    output.audio_valid = std::fwrite(samples, sizeof(int16_t), frames, output.audio) == frames;
    return output.audio_valid;
}

bool write_report(const ProbeOutput &output, bool initialized, uint64_t completed,
                  const std::string &error) {
    const std::string path = std::string(output.frame_path) + ".probe.json";
    FILE *file = std::fopen(path.c_str(), "wb");
    if (!file) return false;
    std::fprintf(file,
        "{\n  \"tick_origin\": 0,\n  \"input_phase\": \"before_Runtime.frame\",\n"
        "  \"initialized\": %s,\n  \"requested_width\": %u,\n  \"requested_height\": %u,\n"
        "  \"requested_frames\": %llu,\n  \"world_sampling_start_frame\": %llu,\n  \"completed_frames\": %llu,\n"
        "  \"presented_frames\": %llu,\n  \"error\": %s,\n  \"applied_keys\": [",
        initialized ? "true" : "false", output.requested_width, output.requested_height,
        static_cast<unsigned long long>(output.requested_frames),
         static_cast<unsigned long long>(output.sampling_start_frame),
        static_cast<unsigned long long>(completed), static_cast<unsigned long long>(output.presented),
        json_string(error).c_str());
    for (size_t index = 0; index < output.applied_keys.size(); ++index) {
        const auto &event = output.applied_keys[index];
        std::fprintf(file, "%s\n    {\"frame\": %llu, \"key\": %u, \"down\": %s}",
                     index ? "," : "", static_cast<unsigned long long>(event.tick),
                     event.key, event.down ? "true" : "false");
    }
    std::fprintf(file, "\n  ],\n  \"snapshots\": [");
    for (size_t index = 0; index < output.snapshots.size(); ++index) {
        const auto &snapshot = output.snapshots[index];
        std::fprintf(file,
            "%s\n    {\"frame\": %llu, \"present_number\": %llu, \"width\": %u, \"height\": %u,"
            " \"fnv1a64\": \"%016llx\", \"path\": %s}", index ? "," : "",
            static_cast<unsigned long long>(snapshot.tick),
            static_cast<unsigned long long>(snapshot.present_number), snapshot.width, snapshot.height,
            static_cast<unsigned long long>(snapshot.checksum), json_string(snapshot.path).c_str());
    }
    const double rms = output.audio_samples ? std::sqrt(output.audio_sum_squares / output.audio_samples) : 0;
    std::fprintf(file,
        "\n  ],\n  \"audio\": {\"sample_rate\": %u, \"channels\": %u, \"buffers\": %llu,"
        " \"samples\": %llu, \"nonzero_samples\": %llu, \"peak\": %u, \"rms\": %.9f,"
        " \"write_ok\": %s, \"first_nonzero_tick\": ",
        tiandidao_e32::kAudioSampleRate, tiandidao_e32::kAudioChannels,
        static_cast<unsigned long long>(output.audio_buffers),
        static_cast<unsigned long long>(output.audio_samples),
        static_cast<unsigned long long>(output.audio_nonzero), output.audio_peak, rms,
        output.audio_valid ? "true" : "false");
    if (output.first_nonzero_tick == UINT64_MAX) std::fputs("null", file);
    else std::fprintf(file, "%llu", static_cast<unsigned long long>(output.first_nonzero_tick));
    std::fputs(", \"last_nonzero_tick\": ", file);
    if (output.last_nonzero_tick == UINT64_MAX) std::fputs("null", file);
    else std::fprintf(file, "%llu", static_cast<unsigned long long>(output.last_nonzero_tick));
    std::fputs("}\n}\n", file);
    const bool valid = !std::ferror(file);
    return std::fclose(file) == 0 && valid;
}
}  // namespace

void port_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stdout, format, arguments);
    va_end(arguments);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc < 5 || (argc - 5) % 2 != 0) {
        std::fprintf(stderr, "用法 e32_game_probe 解压镜像 资源根目录 帧数 输出PPM [--width 像素] [--height 像素] [--key 帧:键:down|up] [--capture-frame 帧] [--world-sampling-start-frame 帧]\n");
        return 2;
    }
    uint64_t frames = 0;
    if (!parse_number(argv[3], 10000, &frames) || !frames) return 2;
    ProbeOutput output{};
    output.frame_path = argv[4];
    output.requested_frames = frames;
    std::vector<KeyEvent> keys;
    for (int index = 5; index < argc; index += 2) {
        if (std::strcmp(argv[index], "--width") == 0 || std::strcmp(argv[index], "--height") == 0) {
            uint64_t dimension = 0;
            if (!parse_number(argv[index + 1], 4096, &dimension) || !dimension) return 2;
            if (std::strcmp(argv[index], "--width") == 0) output.requested_width = static_cast<uint32_t>(dimension);
            else output.requested_height = static_cast<uint32_t>(dimension);
        } else if (std::strcmp(argv[index], "--key") == 0) {
            KeyEvent event{};
            if (!parse_key(argv[index + 1], frames, &event)) return 2;
            keys.push_back(event);
        } else if (std::strcmp(argv[index], "--capture-frame") == 0) {
            uint64_t tick = 0;
            if (!parse_number(argv[index + 1], frames - 1, &tick)) return 2;
            output.capture_ticks.push_back(tick);
        } else if (std::strcmp(argv[index], "--world-sampling-start-frame") == 0) {
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT) && TIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT
            if (!parse_number(argv[index + 1], frames - 1, &output.sampling_start_frame)) return 2;
#else
            std::fprintf(stderr, "当前探针没有编译地图采样试验\n");
            return 2;
#endif
        } else {
            std::fprintf(stderr, "未知探针参数 %s\n", argv[index]);
            return 2;
        }
    }
    std::stable_sort(keys.begin(), keys.end(), [](const KeyEvent &left, const KeyEvent &right) {
        return left.tick < right.tick;
    });
    std::sort(output.capture_ticks.begin(), output.capture_ticks.end());
    output.capture_ticks.erase(std::unique(output.capture_ticks.begin(), output.capture_ticks.end()),
                               output.capture_ticks.end());
    struct sigaction action = {};
    action.sa_sigaction = report_fault;
    action.sa_flags = SA_SIGINFO;
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGABRT}) sigaction(signal, &action, nullptr);
    process_memory = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    uint32_t expected_cookie = 0x32504745;
    uint32_t actual_cookie = 0;
    const bool reader_ready = read_process_memory(reinterpret_cast<uintptr_t>(&expected_cookie),
                                                   &actual_cookie, sizeof actual_cookie) &&
                              actual_cookie == expected_cookie;
    port_log("E32_FAULT_READER ready=%d", reader_ready ? 1 : 0);

    const std::string audio_path = std::string(argv[4]) + ".s16le.pcm";
    output.audio = std::fopen(audio_path.c_str(), "wb");
    if (!output.audio) return 1;
    tiandidao_e32::Runtime game;
    active_image = &game.image();
    tiandidao_e32::Configuration configuration;
    configuration.image_path = argv[1];
    configuration.root = argv[2];
    configuration.width = output.requested_width;
    configuration.height = output.requested_height;
    configuration.pixel_format = tiandidao_e32::PixelFormat::Argb8888;
    configuration.present_callback = capture_frame;
    configuration.log_callback = log_message;
    configuration.callback_context = &output;
    configuration.audio.write_callback = capture_audio;
    configuration.audio.log_callback = log_message;
    configuration.audio.context = &output;
    const bool initialized = game.initialize(configuration);
    uint64_t completed = 0;
    std::string error;
    if (!initialized) {
        error = game.error();
        std::fprintf(stderr, "E32_GAME_INIT_FAILED %s\n", game.error().c_str());
    } else {
        port_log("E32_GAME_INIT_OK");
    }
    size_t next_key = 0;
    if (output.sampling_start_frame) tiandidao_e32::set_world_sampling_enabled(false);
    for (uint64_t index = 0; initialized && error.empty() && index < frames; ++index) {
        active_tick = static_cast<sig_atomic_t>(index);
        output.tick = index;
        if (output.sampling_start_frame && index == output.sampling_start_frame) {
            tiandidao_e32::set_world_sampling_enabled(true);
            port_log("E32_WORLD_SAMPLING_START tick_index=%llu", static_cast<unsigned long long>(index));
        }
        while (next_key < keys.size() && keys[next_key].tick == index) {
            const auto &event = keys[next_key++];
            if (!game.set_key(event.key, event.down)) {
                error = "原游戏拒绝输入事件";
                break;
            }
            output.applied_keys.push_back(event);
            port_log("E32_KEY tick_index=%llu key=%u action=%s",
                     static_cast<unsigned long long>(index), event.key, event.down ? "down" : "up");
        }
        if (!error.empty()) break;
        if (!game.frame()) {
            error = game.error();
            std::fprintf(stderr, "E32_GAME_FRAME_FAILED tick_index=%llu %s\n",
                         static_cast<unsigned long long>(index), error.c_str());
            break;
        }
        ++completed;
    }
    if (initialized && !output.final_frame_saved && output.presented) {
        if (!save_frame(output, game.framebuffer(), output.last_present_tick, output.frame_path)) {
            error = "无法保存最后可用画面";
        }
    }
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH
    if (initialized && error.empty() && !tiandidao_e32::world_sampling_verification_passed()) {
        error = "地图采样深度核验未通过或没有实际核验像素";
        port_log("E32_WORLD_SAMPLING_VERIFY_FAILED");
    }
#endif
    if (initialized && completed == frames && error.empty()) {
        port_log("E32_GAME_FRAMES_OK count=%llu", static_cast<unsigned long long>(game.frames()));
    }
    // 先记录真实音频再关闭 Runtime，保留回调产生的数据与原混音器一致。
    game.stop();
    active_image = nullptr;
    if (std::fclose(output.audio) != 0) output.audio_valid = false;
    output.audio = nullptr;
    if (edge_reciprocal_trace_summary) edge_reciprocal_trace_summary();
    if (!output.audio_valid && error.empty()) error = "PCM 文件写入失败";
    port_log("E32_PCM buffers=%llu samples=%llu nonzero=%llu peak=%u rms=%.6f",
             static_cast<unsigned long long>(output.audio_buffers),
             static_cast<unsigned long long>(output.audio_samples),
             static_cast<unsigned long long>(output.audio_nonzero), output.audio_peak,
             output.audio_samples ? std::sqrt(output.audio_sum_squares / output.audio_samples) : 0);
    if (!write_report(output, initialized, completed, error)) {
        std::fprintf(stderr, "无法写入探针结果清单\n");
        return 1;
    }
    return initialized && completed == frames && error.empty() ? 0 : 1;
}
