#include "e32_game.h"
#include "e32_files.h"
#include "e32_ui.h"
#include "e32_world_sampling.h"

#include <array>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vector>

void port_log(const char *format, ...);

namespace tiandidao_e32 {

namespace {
constexpr size_t kEngineBytes = 36212;
constexpr size_t kCanvasBytes = 168;
constexpr size_t kGuardBytes = 64;
constexpr uint8_t kGuardValue = 0xa5;
constexpr size_t kRasterizerScanlineOffset = 0x2000;
constexpr size_t kRasterizerScanlineBytes = 24;
constexpr size_t kEdgeTableMetadataOffset = 0x3ff80;
constexpr size_t kEdgeTableFirstOffset = 0x40000;
constexpr uint32_t kEdgeTableMetadataMagic = 0x45444745;
constexpr size_t kWorldSpanBytes = 16;
constexpr size_t kWorldSpanAlignment = 32;
constexpr size_t kWorldSpanBase = 0x2f6a8;
constexpr size_t kWorldSpanLimit = 0x2f6ac;
constexpr size_t kWorldSpanCursor = 0x2f6b0;

uint32_t read_word(const void *object, size_t offset) {
    uint32_t value;
    memcpy(&value, static_cast<const uint8_t *>(object) + offset, sizeof value);
    return value;
}

void write_word(void *object, size_t offset, uintptr_t value) {
    uint32_t word = static_cast<uint32_t>(value);
    memcpy(static_cast<uint8_t *>(object) + offset, &word, sizeof word);
}
} // namespace

struct Runtime::State {
    static State *active;

    Image image;
    Configuration configuration;
    Framebuffer framebuffer;
    std::vector<uint8_t> pixels;
    std::vector<uint32_t> upright_pixels;
    std::array<bool, 24> keys{};
    std::string error;
    std::string root;
    std::string image_path;
    std::string previous_directory;
    void *engine = nullptr;
    void *canvas = nullptr;
    void *display_wrapper = nullptr;
    int32_t video_info[3]{};
    void *symbian_triple[3]{};
    bool constructed = false;
    bool initialized = false;
    bool started = false;
    bool canvas_started = false;
    bool files_initialized = false;
    uint32_t output_rotation = 1;
    uint64_t last_audio_microseconds = 0;
    bool audio_installed = false;
    bool ui_installed = false;
    bool world_sampling_installed = false;
    size_t rasterizer_scanline_capacity = 0;
    bool rasterizer_guard_ready = false;
    size_t edge_table_capacity = 0;
    size_t edge_table_second_offset = 0;
    size_t world_span_offset = 0;
    size_t world_span_bytes = 0;
    uint32_t edge_table_generation = 0;
    uint32_t edge_table_logged_generation = 0;
    uint64_t edge_table_guard_checks = 0;

    void log(const char *format, ...) const {
        char message[1024];
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, sizeof message, format, arguments);
        va_end(arguments);
        if (configuration.log_callback) configuration.log_callback(configuration.callback_context, message);
        else port_log("%s", message);
    }

    bool fail(const std::string &message) {
        error = message;
        log("E32_GAME_ERROR %s", message.c_str());
        return false;
    }

    static uintptr_t resolve(const char *library, uint16_t ordinal, void *context) {
        auto *state = static_cast<State *>(context);
        if (state->configuration.platform_resolver) {
            uintptr_t result = state->configuration.platform_resolver(library, ordinal, state->configuration.platform_context);
            if (result) return result;
        }
        uintptr_t result = resolve_audio_import(library, ordinal, nullptr);
        if (result) return result;
        result = e32_file_symbol(library, ordinal, nullptr);
        return result ? result : resolve_basic_import(library, ordinal, nullptr);
    }

    static bool audio_write(void *context, const int16_t *samples, size_t frames) {
        auto *state = static_cast<State *>(context);
        return state->configuration.audio.write_callback &&
               state->configuration.audio.write_callback(state->configuration.audio.context, samples, frames);
    }

    static void audio_log(void *context, const char *message) {
        auto *state = static_cast<State *>(context);
        if (state->configuration.audio.log_callback) {
            state->configuration.audio.log_callback(state->configuration.audio.context, message);
        } else state->log("%s", message);
    }

    bool bridge(uint32_t address, uintptr_t target, uint32_t second_instruction) {
        const auto *original = static_cast<const uint32_t *>(image.address(address, 8));
        if (!original || original[0] != 0xe1a0c00d || original[1] != second_instruction) {
            return fail("平台函数原指令与已分析版本不一致");
        }
        const uint32_t instructions[2] = {0xe51ff004, static_cast<uint32_t>(target)};
        if (!image.patch(address, instructions, sizeof instructions)) return fail("写入平台函数桥失败");
        return true;
    }

    bool install_platform() {
        return bridge(0xbcd54, reinterpret_cast<uintptr_t>(&canvas_create), 0xe92dd810) &&
               bridge(0xbce04, reinterpret_cast<uintptr_t>(&canvas_start), 0xe92dd800) &&
               bridge(0xbcec8, reinterpret_cast<uintptr_t>(&canvas_buffer), 0xe92dd800) &&
               bridge(0xbcef8, reinterpret_cast<uintptr_t>(&canvas_present), 0xe92dd800) &&
               bridge(0xbce34, reinterpret_cast<uintptr_t>(&canvas_stop), 0xe92dd800) &&
               bridge(0xbce64, reinterpret_cast<uintptr_t>(&canvas_destroy), 0xe92dd800) &&
               bridge(0xbd2ac, reinterpret_cast<uintptr_t>(&clock_microseconds), 0xe92dd810) &&
               bridge(0xbd3a8, reinterpret_cast<uintptr_t>(&sleep_microseconds), 0xe92dd800);
    }

    bool replace_instruction(uint32_t address, uint32_t expected, uint32_t replacement) {
        const void *source = image.address(address, sizeof expected);
        uint32_t actual = 0;
        if (source) memcpy(&actual, source, sizeof actual);
        if (!source || actual != expected) return fail("高分辨率适配点原指令不匹配 " + std::to_string(address));
        if (!image.patch(address, &replacement, sizeof replacement)) return fail("写入高分辨率适配指令失败");
        return true;
    }

    bool install_scanline_capacity() {
        if (configuration.height <= 240) return true;
        // 原对象 +0x248 内嵌 257 条扫描线，之后紧跟活动字段。高画布须同时迁移读写基址。
        // 尾部数组保留原 24 字节记录与原光栅算法，原对象全部成员偏移保持不变。
        rasterizer_scanline_capacity = static_cast<size_t>(configuration.height) + 1;
        const uint32_t allocation = static_cast<uint32_t>(kRasterizerScanlineOffset +
                rasterizer_scanline_capacity * kRasterizerScanlineBytes + kGuardBytes);
        for (uint32_t address : {0xc5874u, 0xc5ef0u}) {
            const uint32_t low = allocation & 0xffffu;
            const uint32_t high = allocation >> 16;
            const uint32_t movw = 0xe3000000u | ((low & 0xf000u) << 4) | (low & 0xfffu);
            const uint32_t movt = 0xe3400000u | ((high & 0xf000u) << 4) | (high & 0xfffu);
            if (!replace_instruction(address, 0xe3a00d79u, movw) ||
                !replace_instruction(address + 4, 0xe280002cu, movt)) return false;
        }
        struct Site { uint32_t address; uint32_t instruction; };
        const Site bases[] = {
            {0xde2f0, 0xe2822f92}, {0xdf0dc, 0xe2822f92},
            {0xdf15c, 0xe3a00f92}, {0xdf188, 0xe3a00f92},
            {0xdf24c, 0xe2833f92}, {0xdf294, 0xe2833f92},
            {0xdf380, 0xe3a00f92}, {0xdfc94, 0xe2822f92},
            {0xe06b8, 0xe2833f92}, {0xe06c8, 0xe3a00f92},
            {0xe08a8, 0xe3a00f92}, {0xe08d4, 0xe3a00f92},
            {0xe09b4, 0xe2822f92}, {0xe13d8, 0xe2833f92},
            {0xe13e8, 0xe3a00f92}, {0xe15c8, 0xe3a00f92},
            {0xe15f4, 0xe3a00f92},
        };
        // ARM 立即数 0x2000 编码为 ROR(2,20)，其余操作码和寄存器位保留。
        for (const Site &site : bases) {
            if (!replace_instruction(site.address, site.instruction, (site.instruction & ~0xfffu) | 0xa02u)) return false;
        }
        // 两个首记录读取原先使用 LDR 的12位偏移。使用下一条重复 this 加载的位置
        // 容纳 ADD，再让循环回边跳过仅执行一次的首记录保存。R1 已在读取前加载 this。
        const Site first_record_expected[] = {
            {0xe05d8, 0xe5933248}, {0xe05dc, 0xe50b3030}, {0xe05e0, 0xe51b0020},
            {0xe05f8, 0xe7902002}, {0xe0760, 0xeaffff9e}, {0xe09a0, 0xeaffff0e},
            {0xe12f8, 0xe5933248}, {0xe12fc, 0xe50b302c}, {0xe1300, 0xe51b0020},
            {0xe1318, 0xe7902002}, {0xe1480, 0xeaffff9e}, {0xe16c0, 0xeaffff0e},
        };
        const uint32_t first_record_replacement[] = {
            0xe2833a02, 0xe5933000, 0xe50b3030,
            0xe7912002, 0xeaffff9f, 0xeaffff0f,
            0xe2833a02, 0xe5933000, 0xe50b302c,
            0xe7912002, 0xeaffff9f, 0xeaffff0f,
        };
        for (size_t index = 0; index < sizeof first_record_replacement / sizeof first_record_replacement[0]; ++index) {
            if (!replace_instruction(first_record_expected[index].address,
                    first_record_expected[index].instruction, first_record_replacement[index])) return false;
        }
        log("E32_RASTERIZER_SCANLINES capacity=%u offset=%u object_bytes=%u",
            static_cast<unsigned>(rasterizer_scanline_capacity),
            static_cast<unsigned>(kRasterizerScanlineOffset), allocation);
        return true;
    }

    bool install_world_rasterizer_capacity() {
        if (configuration.width == 320 && configuration.height == 240) return true;
        // 另一光栅器在 +0x31730/+0x32730 各内嵌 1024 个 4 字节桶头。
        // +0x33730 起已有活动成员，因此保留原 0x37510 字节布局，将两表迁至对象尾部。
        if (configuration.height > 1024) {
            edge_table_capacity = static_cast<size_t>(configuration.height) + 1;
        }
        const size_t table_bytes = edge_table_capacity * sizeof(uint32_t);
        size_t object_end = 0x37510;
        if (edge_table_capacity) {
            const size_t stride = (table_bytes + 2 * kGuardBytes + 4095) & ~static_cast<size_t>(4095);
            edge_table_second_offset = kEdgeTableFirstOffset + stride;
            object_end = edge_table_second_offset + table_bytes + kGuardBytes;
        }
        // 每条可见跨度至少覆盖一个整数像素，同一行的可见跨度互不重叠。
        // 保留原扫描器检查阈值后的整行余量，避免地图在帧中途停止绘制。
        world_span_offset = object_end + kGuardBytes;
        world_span_bytes = static_cast<size_t>(configuration.width) * (configuration.height + 1) * kWorldSpanBytes;
        const uint32_t allocation = static_cast<uint32_t>(
                world_span_offset + kWorldSpanAlignment - 1 + world_span_bytes + kGuardBytes);
        for (uint32_t address : {0x39880u, 0x39e7cu}) {
            const uint32_t low = allocation & 0xffffu;
            const uint32_t high = allocation >> 16;
            const uint32_t movw = 0xe3000000u | ((low & 0xf000u) << 4) | (low & 0xfffu);
            const uint32_t movt = 0xe3400000u | ((high & 0xf000u) << 4) | (high & 0xfffu);
            if (!replace_instruction(address, 0xe3a00bddu, movw) ||
                !replace_instruction(address + 4, 0xe2800e11u, movt)) return false;
        }
        log("E32_WORLD_SPANS capacity=%u row_reserve=%u",
            static_cast<unsigned>(world_span_bytes / kWorldSpanBytes), configuration.width);
        if (!install_world_rasterizer_constructor()) return false;
        return !edge_table_capacity || install_edge_table_capacity(table_bytes);
    }

    bool install_edge_table_capacity(size_t table_bytes) {
        struct Site { uint32_t address; uint32_t instruction; bool second; };
        const Site indexed_bases[] = {
            {0x1173e8, 0xe3a02bc5, false}, {0x117410, 0xe3a02bc5, false},
            {0x117450, 0xe3a02bc5, false}, {0x117474, 0xe3a02bc5, false},
            {0x11749c, 0xe3a02bc5, false}, {0x117520, 0xe3a02bc9, true},
            {0x117544, 0xe3a02bc9, true}, {0x117858, 0xe3a02bc5, false},
            {0x117880, 0xe3a02bc5, false}, {0x1178f8, 0xe3a02bc9, true},
            {0x117920, 0xe3a02bc9, true}, {0x117a04, 0xe3a02bc5, false},
            {0x117a2c, 0xe3a02bc5, false},
        };
        // 新基址均为 4096 的倍数，且不超过 0x45000，ARM 旋转立即数可直接表示。
        for (const Site &site : indexed_bases) {
            const uint32_t offset = static_cast<uint32_t>(site.second ? edge_table_second_offset : kEdgeTableFirstOffset);
            if (!replace_instruction(site.address, site.instruction, 0xe3a02a00u | (offset >> 12)) ||
                !replace_instruction(site.address + 4, 0xe2822e33u, 0xe2822000u)) return false;
        }
        const uint32_t clear_length = static_cast<uint32_t>(table_bytes);
        const uint32_t length_movw = 0xe3002000u | ((clear_length & 0xf000u) << 4) | (clear_length & 0xfffu);
        for (uint32_t address : {0x114948u, 0x114960u}) {
            const bool second = address == 0x114960u;
            const uint32_t offset = static_cast<uint32_t>(second ? edge_table_second_offset : kEdgeTableFirstOffset);
            // 先装入 R2 的完整清零长度，再装 R1=0。原 memset 调用和 R0 对象基址保持原语义。
            if (!replace_instruction(address, second ? 0xe2830bc9u : 0xe2830bc5u, 0xe2830a00u | (offset >> 12)) ||
                !replace_instruction(address + 4, 0xe2800e33u, 0xe2800000u) ||
                !replace_instruction(address + 8, 0xe3a01000u, length_movw) ||
                !replace_instruction(address + 12, 0xe3a02a01u, 0xe3a01000u)) return false;
        }

        log("E32_EDGE_TABLES capacity=%u first_offset=%u second_offset=%u table_bytes=%u",
            static_cast<unsigned>(edge_table_capacity), static_cast<unsigned>(kEdgeTableFirstOffset),
            static_cast<unsigned>(edge_table_second_offset), clear_length);
        return true;
    }

    bool install_world_rasterizer_constructor() {
        // 构造成功尾原来只清零 +0x35858 的 0x800 字节，然后跳至统一 this 返回。
        // 复用这段空间调用桥，桥先执行同一原清零函数，再为每次构造建立保护区。
        // 原构造序言、异常路径及统一返回保留，malloc 复用同址也会重新建立保护区。
        const uint32_t constructor_expected[] = {
            0xe51b3018, 0xe2830bd6, 0xe2800058, 0xe3a01000,
            0xe3a02b02, 0xebfe7117, 0xea000017,
        };
        const uint32_t constructor_replacement[] = {
            0xe51b0018, 0xe59fc004, 0xe12fff3c, 0xea00001a,
            static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&world_rasterizer_constructed)),
            0xe1a00000, 0xea000017,
        };
        for (size_t index = 0; index < sizeof constructor_expected / sizeof constructor_expected[0]; ++index) {
            if (!replace_instruction(0x121208 + static_cast<uint32_t>(index * 4),
                    constructor_expected[index], constructor_replacement[index])) return false;
        }
        return true;
    }

    bool install_edge_reciprocal_range() {
        if (configuration.height < 512) return true;
        // 原正倒数最后一档仅按 >>9 归一化，随后转成 uint16_t 查同一张表。
        // 跨度达到 512 像素时索引回绕，使边交点增量错误并最终溢出。
        // 继续原来的奇数位归一化档位，输入 <512 像素的每个原计算保持一致。
        const uint32_t lookup_expected[] = {
            0xe1a0c00d, 0xe92dd800, 0xe24cb004, 0xe24dd008,
            0xe14b00be, 0xe59f2010, 0xe15b30be, 0xe7923103,
            0xe1a00003, 0xe24bd00c, 0xe89da800,
        };
        const void *lookup = image.address(0x13a270, sizeof lookup_expected);
        if (!lookup || memcmp(lookup, lookup_expected, sizeof lookup_expected)) {
            return fail("原倒数查表函数与已验证的寄存器保持规则不符");
        }
        // 查表函数已逐指令核实不写 R1，可将动态位移跨越原 BL 保留。
        const uint32_t expected[] = {
            0xe51b3010, 0xe1a034a3, 0xe1a03803, 0xe1a00823, 0xeb007676,
            0xe1a033c0, 0xe50b3010, 0xe51b3010, 0xe50b3014,
        };
        const uint32_t replacement[] = {
            0xe51b3010, // LDR r3,[fp,#-0x10]
            0xe16f1f13, // CLZ r1,r3
            0xe2611010, // RSB r1,r1,#16
            0xe3811001, // ORR r1,r1,#1
            0xe1a00133, // LSR r0,r3,r1
            0xeb007675, // BL 原倒数表 0x13A270
            0xe2411002, // SUB r1,r1,#2
            0xe1a03150, // ASR r3,r0,r1
            0xe50b3014, // STR r3,[fp,#-0x14]
        };
        for (size_t index = 0; index < sizeof expected / sizeof expected[0]; ++index) {
            if (!replace_instruction(0x11c880 + static_cast<uint32_t>(index * 4), expected[index], replacement[index])) return false;
        }
        log("E32_EDGE_RECIPROCAL range=extended original_table=1 original_below_pixels=512");
        return true;
    }

    uintptr_t world_span_start(const void *object) const {
        const auto first = reinterpret_cast<uintptr_t>(object) + world_span_offset;
        return (first + kWorldSpanAlignment - 1) & ~static_cast<uintptr_t>(kWorldSpanAlignment - 1);
    }

    static void world_rasterizer_constructed(void *object) {
        State *state = active;
        if (!state) {
            port_log("E32_GAME_ERROR 地图光栅器构造桥缺少活动运行态");
            abort();
        }
        using Clear = void *(*)(void *, int, uint32_t);
        reinterpret_cast<Clear>(state->image.address(0xbd680))(static_cast<uint8_t *>(object) + 0x35858, 0, 0x800);
        if (read_word(object, 0x40) != state->configuration.width ||
            read_word(object, 0x44) != state->configuration.height) {
            state->fail("原地图光栅器构造结果或画布尺寸不匹配");
            return;
        }
        auto *bytes = static_cast<uint8_t *>(object);
        auto *span_base = reinterpret_cast<uint8_t *>(state->world_span_start(object));
        memset(span_base - kGuardBytes, kGuardValue, kGuardBytes);
        memset(span_base + state->world_span_bytes, kGuardValue, kGuardBytes);
        write_word(object, kWorldSpanBase, reinterpret_cast<uintptr_t>(span_base));
        write_word(object, kWorldSpanLimit, reinterpret_cast<uintptr_t>(
                span_base + state->world_span_bytes - state->configuration.width * kWorldSpanBytes));
        write_word(object, kWorldSpanCursor, reinterpret_cast<uintptr_t>(span_base));
        if (!state->edge_table_capacity) return;
        const size_t table_bytes = state->edge_table_capacity * sizeof(uint32_t);
        for (size_t offset : {kEdgeTableFirstOffset, state->edge_table_second_offset}) {
            memset(bytes + offset - kGuardBytes, kGuardValue, kGuardBytes);
            memset(bytes + offset + table_bytes, kGuardValue, kGuardBytes);
        }
        const uint32_t generation = ++state->edge_table_generation;
        write_word(object, kEdgeTableMetadataOffset, kEdgeTableMetadataMagic);
        write_word(object, kEdgeTableMetadataOffset + 4, state->edge_table_capacity);
        write_word(object, kEdgeTableMetadataOffset + 8, generation);
        state->log("E32_EDGE_TABLES_GUARD armed=1 object=%08x generation=%u rows=%u guards=4 bytes_each=%u",
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(object)), generation,
            static_cast<unsigned>(state->edge_table_capacity), static_cast<unsigned>(kGuardBytes));
    }

    bool world_rasterizer_guard_intact() {
        if (!world_span_bytes || !engine) return true;
        const auto *world = reinterpret_cast<const void *>(static_cast<uintptr_t>(read_word(engine, 180)));
        const auto *object = world ? reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(read_word(world, 0x44))) : nullptr;
        if (!object) return fail("高分辨率地图光栅器未建立或意外消失");
        const uintptr_t start = world_span_start(object);
        const auto *span_base = reinterpret_cast<const uint8_t *>(start);
        const uintptr_t cursor = read_word(object, kWorldSpanCursor);
        const uintptr_t expected_limit = start + world_span_bytes - configuration.width * kWorldSpanBytes;
        if (read_word(object, kWorldSpanBase) != start || read_word(object, kWorldSpanLimit) != expected_limit ||
            cursor < start || cursor > expected_limit) {
            return fail("原地图光栅器跨度池状态无效");
        }
        const auto *leading_guard = span_base - kGuardBytes;
        for (size_t index = 0; index < kGuardBytes; ++index) {
            if (leading_guard[index] != kGuardValue ||
                span_base[world_span_bytes + index] != kGuardValue) {
                return fail("原地图光栅器写出跨度池范围");
            }
        }
        if (!edge_table_capacity) return true;
        if (read_word(object, kEdgeTableMetadataOffset) != kEdgeTableMetadataMagic ||
            read_word(object, kEdgeTableMetadataOffset + 4) != edge_table_capacity) {
            return fail("高分辨率边缘桶对象未经构造桥初始化");
        }
        const size_t table_bytes = edge_table_capacity * sizeof(uint32_t);
        for (size_t table_offset : {kEdgeTableFirstOffset, edge_table_second_offset}) {
            for (size_t index = 0; index < kGuardBytes; ++index) {
                if (object[table_offset - kGuardBytes + index] != kGuardValue ||
                    object[table_offset + table_bytes + index] != kGuardValue) {
                    return fail("原光栅器边缘桶写出高分辨率暂存范围 " + std::to_string(table_offset));
                }
            }
        }
        ++edge_table_guard_checks;
        const uint32_t generation = read_word(object, kEdgeTableMetadataOffset + 8);
        if (generation != edge_table_logged_generation || edge_table_guard_checks % 512 == 0) {
            log("E32_EDGE_TABLES_GUARD status=ok object=%08x generation=%u checks=%llu frame=%llu",
                static_cast<unsigned>(reinterpret_cast<uintptr_t>(object)), generation,
                static_cast<unsigned long long>(edge_table_guard_checks),
                static_cast<unsigned long long>(framebuffer.frame_number));
            edge_table_logged_generation = generation;
        }
        return true;
    }

    void *rasterizer() const {
        uintptr_t outer = engine ? read_word(engine, 148) : 0;
        return outer ? reinterpret_cast<void *>(static_cast<uintptr_t>(read_word(reinterpret_cast<const void *>(outer), 107380))) : nullptr;
    }

    bool initialize_rasterizer_guard() {
        if (!rasterizer_scanline_capacity) return true;
        void *object = rasterizer();
        if (!object) return fail("高分辨率光栅器对象未建立");
        auto *guard = static_cast<uint8_t *>(object) + kRasterizerScanlineOffset +
                rasterizer_scanline_capacity * kRasterizerScanlineBytes;
        memset(guard, kGuardValue, kGuardBytes);
        rasterizer_guard_ready = true;
        log("E32_RASTERIZER_GUARD armed=1 bytes=%u rows=%u",
            static_cast<unsigned>(kGuardBytes), static_cast<unsigned>(rasterizer_scanline_capacity));
        return world_rasterizer_guard_intact();
    }

    static void *canvas_create(void *wrapper, const void *, const void *) {
        State *state = active;
        if (!state || state->canvas) {
            port_log("E32_GAME_ERROR 原程序请求了重复或无活动运行态的画布");
            abort();
        }
        state->canvas = calloc(1, kCanvasBytes);
        if (!state->canvas) {
            state->fail("分配平台画布失败");
            return nullptr;
        }
        state->display_wrapper = wrapper;
        write_word(wrapper, 8, reinterpret_cast<uintptr_t>(state->canvas));
        write_word(state->canvas, 48, reinterpret_cast<uintptr_t>(state->pixels.data()));
        write_word(state->canvas, 120, reinterpret_cast<uintptr_t>(state->pixels.data()));
        write_word(state->canvas, 124, state->framebuffer.height * 4);
        state->log("E32_VIDEO_CREATE width=%u height=%u pitch=%u format=%u",
                   state->framebuffer.width, state->framebuffer.height,
                   static_cast<unsigned>(state->framebuffer.pitch), static_cast<unsigned>(state->framebuffer.pixel_format));
        return state->canvas;
    }

    static bool matches_canvas(void *wrapper) {
        return active && active->canvas && wrapper == active->display_wrapper &&
               read_word(wrapper, 8) == reinterpret_cast<uintptr_t>(active->canvas);
    }

    static int canvas_start(void *wrapper) {
        if (!matches_canvas(wrapper)) return -1;
        active->canvas_started = true;
        write_word(active->canvas, 36, 1);
        return 0;
    }

    static void *canvas_buffer(void *wrapper) {
        if (!matches_canvas(wrapper) || !active->canvas_started) {
            if (active) active->fail("原程序在画布启动前请求帧缓冲");
            return nullptr;
        }
        return active->pixels.data();
    }

    bool guard_intact() {
        size_t size = framebuffer.pitch * framebuffer.height;
        for (size_t offset = size; offset < pixels.size(); ++offset) {
            if (pixels[offset] != kGuardValue) return fail("原软件渲染器写出了已验证帧缓冲范围");
        }
        if (rasterizer_guard_ready) {
            const auto *object = static_cast<const uint8_t *>(rasterizer());
            if (!object) return fail("高分辨率光栅器对象意外消失");
            const auto *guard = object + kRasterizerScanlineOffset +
                    rasterizer_scanline_capacity * kRasterizerScanlineBytes;
            for (size_t offset = 0; offset < kGuardBytes; ++offset) {
                if (guard[offset] != kGuardValue) return fail("原光栅器扫描行写出高分辨率暂存范围");
            }
        }
        return world_rasterizer_guard_intact();
    }

    static int canvas_present(void *wrapper) {
        if (!matches_canvas(wrapper) || !active->canvas_started) return -1;
        State *state = active;
        if (!state->guard_intact()) return -1;
        uintptr_t outer = read_word(state->engine, 148);
        uintptr_t rasterizer = outer ? read_word(reinterpret_cast<const void *>(outer), 107380) : 0;
        uintptr_t blitter = rasterizer ? read_word(reinterpret_cast<const void *>(rasterizer), 6780) : 0;
        if (!blitter) {
            state->fail("原渲染器尚未建立输出转换对象");
            return -1;
        }
        uint32_t rotation = read_word(reinterpret_cast<const void *>(blitter), 16);
        if (rotation != 1 && rotation != 2) {
            state->fail("原输出转换器选择了未验证的旋转模式 " + std::to_string(rotation));
            return -1;
        }
        if (!state->framebuffer.frame_number || rotation != state->output_rotation) {
            state->log("E32_VIDEO_OUTPUT rotation=%u raw=%ux%u pitch=%u", rotation,
                       state->framebuffer.height, state->framebuffer.width, state->framebuffer.height * 4);
        }
        state->output_rotation = rotation;
        // 原输出面物理尺寸为 H×W。按实际 ARM 转换器索引公式还原逻辑 W×H。
        const auto *source = reinterpret_cast<const uint32_t *>(state->pixels.data());
        uint32_t width = state->framebuffer.width;
        uint32_t height = state->framebuffer.height;
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                size_t source_index = state->output_rotation == 1
                    ? static_cast<size_t>(width - 1 - x) * height + y
                    : static_cast<size_t>(x) * height + height - 1 - y;
                state->upright_pixels[static_cast<size_t>(y) * width + x] = source[source_index] | 0xff000000u;
            }
        }
        ++state->framebuffer.frame_number;
        if (state->configuration.present_callback &&
            !state->configuration.present_callback(state->configuration.callback_context, state->framebuffer)) {
            state->fail("宿主帧提交失败");
            return -1;
        }
        return 0;
    }

    static int canvas_stop(void *wrapper) {
        if (!matches_canvas(wrapper)) return -1;
        active->canvas_started = false;
        write_word(active->canvas, 36, 0);
        return 0;
    }

    static int canvas_destroy(void *wrapper) {
        if (!active || wrapper != active->display_wrapper) return -1;
        free(active->canvas);
        active->canvas = nullptr;
        active->canvas_started = false;
        active->display_wrapper = nullptr;
        write_word(wrapper, 8, 0);
        return 0;
    }

    static uint64_t monotonic_microseconds() {
        timespec time{};
        if (clock_gettime(CLOCK_MONOTONIC, &time)) {
            port_log("E32_GAME_ERROR 无法读取单调时钟");
            abort();
        }
        return static_cast<uint64_t>(time.tv_sec) * 1000000 + time.tv_nsec / 1000;
    }

    static uint32_t clock_microseconds(void *) { return static_cast<uint32_t>(monotonic_microseconds()); }

    static void sleep_microseconds(uint32_t microseconds) {
        timespec request{static_cast<time_t>(microseconds / 1000000), static_cast<long>(microseconds % 1000000) * 1000};
        while (nanosleep(&request, &request) && errno == EINTR) {}
    }

    void *keyboard() const {
        return engine ? reinterpret_cast<void *>(static_cast<uintptr_t>(read_word(engine, 140))) : nullptr;
    }
};

Runtime::State *Runtime::State::active = nullptr;

Runtime::Runtime() : state_(new State) {}

Runtime::~Runtime() { stop(); }

bool Runtime::initialize(const Configuration &configuration) {
    if (State::active && State::active != state_.get()) return state_->fail("同一进程当前只支持一个原游戏运行实例");
    stop();
    State &state = *state_;
    state.error.clear();
    state.configuration = configuration;
    if (State::active) return state.fail("同一进程当前只支持一个原游戏运行实例");
    if (!configuration.root || !configuration.image_path) return state.fail("游戏路径参数为空");
    if (!configuration.width || !configuration.height || configuration.width > 4096 || configuration.height > 4096) {
        return state.fail("原游戏画布尺寸无效");
    }
    if (configuration.pixel_format != PixelFormat::Argb8888) return state.fail("原输出转换器要求 32 位 ARGB 帧缓冲");
    size_t pitch = configuration.width * 4;
    if (configuration.pitch && configuration.pitch != pitch) return state.fail("当前原渲染器桥仅支持紧密排列的行跨度");
    char *resolved_root = realpath(configuration.root, nullptr);
    if (!resolved_root) return state.fail("游戏数据目录不存在或无法访问");
    state.root = resolved_root;
    free(resolved_root);
    state.image_path = configuration.image_path[0] == '/' ? configuration.image_path : state.root + "/" + configuration.image_path;
    if (!e32_set_file_root(state.root.c_str())) return state.fail("初始化原游戏文件服务失败");
    state.files_initialized = true;
    char *previous = getcwd(nullptr, 0);
    if (!previous) return state.fail("无法保存当前工作目录");
    state.previous_directory = previous;
    free(previous);
    if (chdir(state.root.c_str())) return state.fail("无法切换到游戏数据目录");
    state.framebuffer = {nullptr, configuration.width, configuration.height, pitch, configuration.pixel_format, 0};
    size_t buffer_bytes = pitch * configuration.height;
    state.pixels.assign(buffer_bytes + kGuardBytes, 0);
    state.upright_pixels.assign(static_cast<size_t>(configuration.width) * configuration.height, 0xff000000u);
    memset(state.pixels.data() + buffer_bytes, kGuardValue, kGuardBytes);
    state.framebuffer.pixels = state.upright_pixels.data();
    if (!state.image.load(state.image_path.c_str(), &State::resolve, &state, MissingImports::Trap)) {
        return state.fail(state.image.error());
    }
    if (!state.install_platform() || !state.install_scanline_capacity() || !state.install_world_rasterizer_capacity() ||
        !state.install_edge_reciprocal_range()) return false;
    if (!install_world_sampling(state.image, configuration.width, configuration.height, &state.error)) {
        return state.fail(state.error.empty() ? "原地图纹理采样桥安装失败" : state.error);
    }
    state.world_sampling_installed = true;
    AudioConfiguration audio;
    audio.write_callback = configuration.audio.write_callback ? State::audio_write : nullptr;
    audio.log_callback = State::audio_log;
    audio.context = &state;
    audio.allow_headless = configuration.audio.allow_headless;
    if (!install_audio(state.image, audio, &state.error)) return state.fail(state.error);
    state.audio_installed = true;
    if (configuration.width != 320 || configuration.height != 240) {
        if (!install_ui(state.image, configuration.width, configuration.height, &state.error)) {
            return state.fail(state.error);
        }
        state.ui_installed = true;
    }
    if (!state.image.seal()) {
        return state.fail(state.image.error().empty() ? state.error : state.image.error());
    }
    state.engine = calloc(1, kEngineBytes);
    if (!state.engine) return state.fail("分配原游戏对象失败");
    state.video_info[0] = static_cast<int32_t>(configuration.width);
    state.video_info[1] = static_cast<int32_t>(configuration.height);
    state.video_info[2] = static_cast<int32_t>((static_cast<uint64_t>(configuration.width) << 16) / configuration.height);
    State::active = &state;
    using Constructor = void *(*)(void *, int, int32_t *, void **);
    using Method = int (*)(void *);
    state.log("E32_GAME_CONSTRUCT object_bytes=%u video=%d,%d,%d",
              static_cast<unsigned>(kEngineBytes), state.video_info[0], state.video_info[1], state.video_info[2]);
    reinterpret_cast<Constructor>(state.image.address(0x7b550))(state.engine, 0, state.video_info, state.symbian_triple);
    state.constructed = true;
    if (!state.error.empty()) return false;
    if (state.ui_installed) {
        auto *screen = reinterpret_cast<void *>(static_cast<uintptr_t>(read_word(state.engine, 152)));
        if (!screen) return state.fail("原游戏未建立屏幕界面绘制上下文");
        bind_ui_screen(screen);
    }
    if (!state.initialize_rasterizer_guard()) return false;
    int initialized = reinterpret_cast<Method>(state.image.address(0x7bb38))(state.engine);
    state.log("E32_GAME_INIT result=%d", initialized);
    if (initialized) return state.fail("原游戏初始化返回错误 " + std::to_string(initialized));
    state.initialized = true;
    if (!configuration.defer_start && !start()) return false;
    return state.guard_intact();
}

bool Runtime::set_key_mode(uint32_t mode) {
    State &state = *state_;
    if (!state.initialized || state.started || !state.engine || !state.image.is_sealed()) {
        return state.fail("键位模式只能在原游戏初始化完成、Start 调用之前设置");
    }
    if (mode > 2) return state.fail("原游戏键位模式仅支持 0、1、2");

    static constexpr uint32_t kPrimaryModes[3][8] = {
        {15, 16, 13, 14, 11, 3, 2, 12},
        {13, 14, 16, 15, 8, 3, 2, 11},
        {14, 13, 15, 16, 8, 3, 2, 11},
    };
    void *world = reinterpret_cast<void *>(static_cast<uintptr_t>(read_word(state.engine, 180)));
    void *action_map = world ? reinterpret_cast<void *>(static_cast<uintptr_t>(read_word(world, 656))) : nullptr;
    if (!world || !action_map) return state.fail("原游戏初始化未建立可验证的键位映射");

    using SetKeyMode = int (*)(void *, int32_t);
    auto set_mode = reinterpret_cast<SetKeyMode>(state.image.address(0x7de04));
    if (!set_mode) return state.fail("原游戏键位模式函数地址无效");
    int result = set_mode(state.engine, static_cast<int32_t>(mode));
    if (static_cast<uintptr_t>(static_cast<uint32_t>(result)) != reinterpret_cast<uintptr_t>(action_map)) {
        return state.fail("原游戏键位模式函数返回了非映射对象地址");
    }
    if (read_word(state.engine, 36192) != mode) return state.fail("原游戏未保存请求的键位模式");
    for (size_t index = 0; index < 8; ++index) {
        if (read_word(action_map, 84 + index * sizeof(uint32_t)) != kPrimaryModes[mode][index] ||
            read_word(action_map, 48 + index * sizeof(uint32_t)) != 0) {
            return state.fail("原游戏键位模式映射与已验证表不符");
        }
    }
    state.log("E32_INPUT_MODE mode=%u action_map=%08x primary=%u,%u,%u,%u,%u,%u,%u,%u",
              mode, static_cast<unsigned>(result), kPrimaryModes[mode][0],
              kPrimaryModes[mode][1], kPrimaryModes[mode][2], kPrimaryModes[mode][3],
              kPrimaryModes[mode][4], kPrimaryModes[mode][5], kPrimaryModes[mode][6],
              kPrimaryModes[mode][7]);
    return true;
}

bool Runtime::start() {
    State &state = *state_;
    if (!state.initialized || !state.engine || !state.image.is_sealed()) {
        return state.fail("原游戏 Start 只能在成功初始化后调用");
    }
    if (state.started) return true;
    using Method = int (*)(void *);
    reinterpret_cast<Method>(state.image.address(0x1084e8))(state.engine);
    if (!state.error.empty()) return false;
    if (!read_word(state.engine, 8)) return state.fail("原游戏 Start 尚未进入运行状态");
    state.started = true;
    state.last_audio_microseconds = State::monotonic_microseconds();
    state.log("E32_GAME_STARTED");
    return state.guard_intact();
}

bool Runtime::frame() {
    State &state = *state_;
    if (!state.started || !state.error.empty()) return false;
    using Method = int (*)(void *);
    uint64_t previous = state.framebuffer.frame_number;
    reinterpret_cast<Method>(state.image.address(0x1086cc))(state.engine);
    if (!state.error.empty()) return false;
    uint64_t now = State::monotonic_microseconds();
    if (!pump_audio(now - state.last_audio_microseconds)) return state.fail(audio_error());
    state.last_audio_microseconds = now;
    if (state.framebuffer.frame_number == previous) return state.fail("原游戏本帧未提交软件画布");
    return state.guard_intact();
}

bool Runtime::set_key(uint32_t key, bool down) {
    State &state = *state_;
    if (!state.started || key < 1 || key > 23 || !state.keyboard()) return false;
    if (state.keys[key] == down) return true;
    using Key = int (*)(void *, uint32_t, int);
    uint32_t function = down ? 0x104778 : 0x1049e0;
    reinterpret_cast<Key>(state.image.address(function))(state.keyboard(), key, 1);
    state.keys[key] = down;
    return true;
}

bool Runtime::repeat_key(uint32_t key) {
    State &state = *state_;
    if (!state.started || key < 1 || key > 23 || !state.keys[key] || !state.keyboard()) return false;
    using Key = int (*)(void *, uint32_t, int);
    reinterpret_cast<Key>(state.image.address(0x104940))(state.keyboard(), key, 1);
    return true;
}

void Runtime::release_keys() {
    for (uint32_t key = 1; key <= 23; ++key) {
        if (state_->keys[key]) set_key(key, false);
    }
}

void Runtime::reset_timing() { state_->last_audio_microseconds = State::monotonic_microseconds(); }

void Runtime::stop() {
    State &state = *state_;
    if (State::active == &state) {
        release_keys();
        state.started = false;
        if (state.world_span_bytes && state.constructed) {
            const bool intact = state.world_rasterizer_guard_intact();
            state.log("E32_WORLD_RASTERIZER_GUARD final=%s generations=%u edge_checks=%llu frames=%llu",
                intact ? "ok" : "failed", state.edge_table_generation,
                static_cast<unsigned long long>(state.edge_table_guard_checks),
                static_cast<unsigned long long>(state.framebuffer.frame_number));
        }
        if (state.constructed && state.image.is_sealed()) {
            using Destructor = void (*)(void *);
            reinterpret_cast<Destructor>(state.image.address(0x7b968))(state.engine);
        }
        free(state.canvas);
        state.canvas = nullptr;
        State::active = nullptr;
    }
    if (state.world_sampling_installed) {
        stop_world_sampling();
        state.world_sampling_installed = false;
    }
    free(state.engine);
    state.engine = nullptr;
    state.constructed = false;
    state.initialized = false;
    state.started = false;
    state.canvas_started = false;
    state.display_wrapper = nullptr;
    state.rasterizer_scanline_capacity = 0;
    state.rasterizer_guard_ready = false;
    state.edge_table_capacity = 0;
    state.edge_table_second_offset = 0;
    state.world_span_offset = 0;
    state.world_span_bytes = 0;
    state.edge_table_generation = 0;
    state.edge_table_logged_generation = 0;
    state.edge_table_guard_checks = 0;
    state.keys.fill(false);
    if (state.audio_installed) {
        stop_audio();
        state.audio_installed = false;
    }
    if (state.ui_installed) {
        stop_ui();
        state.ui_installed = false;
    }
    state.image.unload();
    if (state.files_initialized) {
        e32_reset_files();
        state.files_initialized = false;
    }
    if (!state.previous_directory.empty()) {
        if (chdir(state.previous_directory.c_str())) state.log("E32_GAME_WARNING 无法恢复原工作目录");
        state.previous_directory.clear();
    }
    state.pixels.clear();
    state.upright_pixels.clear();
    state.framebuffer = {};
}

bool Runtime::running() const { return state_->started && state_->error.empty(); }
uint64_t Runtime::frames() const { return state_->framebuffer.frame_number; }
const Framebuffer &Runtime::framebuffer() const { return state_->framebuffer; }
const Image &Runtime::image() const { return state_->image; }
const std::string &Runtime::error() const { return state_->error; }

} // namespace tiandidao_e32
