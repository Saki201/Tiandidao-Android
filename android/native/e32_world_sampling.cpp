#include "e32_world_sampling.h"

#if defined(TIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT) && TIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

void port_log(const char *format, ...);

namespace tiandidao_e32 {
namespace {

constexpr uint32_t kDrawTexturedSpans = 0x11aa80;
constexpr uint32_t kDrawPrologue[] = {0xe1a0c00d, 0xe92ddff0};
constexpr uint32_t kLoadProgramCounter = 0xe51ff004;
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_CHUNK_PIXELS)
constexpr int32_t kChunkPixels = TIANDIDAO_E32_WORLD_SAMPLING_CHUNK_PIXELS;
#else
constexpr int32_t kChunkPixels = 8;
#endif
static_assert(kChunkPixels == 4 || kChunkPixels == 8, "地图采样块仅支持四或八像素");
constexpr int32_t kMinimumInverseDepth = 5 << 7;
constexpr int32_t kMaximumInverseDepth = (65536 << 7) - 1;
constexpr int64_t kUvNumeratorScale = int64_t{1} << 24;

using DrawSpans = uintptr_t (*)(void *, const void *);

enum Fallback : size_t { Target, Cache, Spans, PlaneRange, ReferenceMemory, Coverage, Depth, FallbackCount };
constexpr const char *kFallbackNames[] = {"target", "cache", "spans", "plane_range", "reference_memory", "coverage", "depth"};

struct State {
    void *trampoline = nullptr;
    size_t trampoline_bytes = 0;
    DrawSpans original = nullptr;
    bool enabled = true;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t surfaces = 0;
    uint64_t pixels = 0;
    uint64_t fallback[FallbackCount]{};
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH
    uint32_t *reference = nullptr;
    uint8_t *coverage = nullptr;
    uint8_t coverage_generation = 0;
    uint64_t verified_pixels = 0;
#endif
};

struct Span {
    int32_t x;
    int32_t y;
    int32_t length;
    uint32_t next;
};
static_assert(sizeof(Span) == 16, "原地图跨度记录布局");

struct Texture {
    const uint16_t *pixels;
    uint32_t stride;
    uint32_t width;
    uint32_t height;
};

struct Plane {
    int32_t dx;
    int32_t dy;
    int32_t origin;
};

struct Projection {
    uint32_t center_x;
    uint32_t center_y;
    Plane u;
    Plane v;
    Plane depth;
    int32_t bias_u;
    int32_t bias_v;
};

struct Uv { int32_t u; int32_t v; };
struct SpanStart { int32_t u; int32_t v; int32_t depth; };

State state;

template <typename T>
T read_field(const void *object, size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const uint8_t *>(object) + offset, sizeof(value));
    return value;
}

template <typename T>
T *read_pointer(const void *object, size_t offset) {
    return reinterpret_cast<T *>(static_cast<uintptr_t>(read_field<uint32_t>(object, offset)));
}

int32_t signed_word(uint32_t word) {
    int32_t result;
    std::memcpy(&result, &word, sizeof(result));
    return result;
}

void *read_target_image(const void *world) {
    if (read_field<uint32_t>(world, 0x40) != state.width || read_field<uint32_t>(world, 0x44) != state.height) return nullptr;
    // 原 7DEE0、7DF10 依次从视频对象取光栅器，再取含深度的源图像。
    const auto *video = read_pointer<const void>(world, 8);
    const auto *rasterizer = video ? read_pointer<const void>(video, 107380) : nullptr;
    auto *image = rasterizer ? read_pointer<void>(rasterizer, 6760) : nullptr;
    if (!image || read_field<uint32_t>(image, 0x28) != state.width || read_field<uint32_t>(image, 0x2c) != state.height) return nullptr;
    return image;
}

bool read_texture(const void *world, const void *surface, Texture &texture) {
    const uintptr_t pool = read_field<uint32_t>(world, 0x337a4);
    const size_t pool_size = read_field<uint32_t>(world, 0x54);
    const uintptr_t pixels = read_field<uint32_t>(world, 0x35830);
    constexpr size_t header_size = 24;
    if (!pool || pool_size < header_size || pool_size > 0x200000 || pool_size > UINTPTR_MAX - pool ||
        pixels < pool || pixels - pool < header_size || pixels >= pool + pool_size) return false;

    const uintptr_t block = pixels - header_size;
    if (block % alignof(uint32_t) || read_field<uint32_t>(world, 0x337ac) != block) return false;
    const size_t block_size = read_field<uint32_t>(reinterpret_cast<const void *>(block), 16);
    if (block_size < header_size || block_size > pool_size - (block - pool)) return false;

    const uintptr_t face = read_field<uint32_t>(surface, 32);
    const uintptr_t faces = read_field<uint32_t>(world, 0x363dc);
    const size_t face_count = read_field<uint32_t>(world, 0x363d8);
    constexpr size_t face_size = 72;
    if (face != read_field<uint32_t>(world, 0x35834) || !faces || !face_count ||
        face_count > (UINTPTR_MAX - faces) / face_size || face < faces ||
        face - faces >= face_count * face_size || (face - faces) % face_size) return false;

    const auto *face_data = reinterpret_cast<const void *>(face);
    if (read_field<uint32_t>(face_data, 40) != block) return false;
    const int16_t width = read_field<int16_t>(face_data, 28);
    const int16_t height = read_field<int16_t>(face_data, 30);
    const uint32_t stride = read_field<uint32_t>(world, 0x3583c);
    const int32_t rows = read_field<int32_t>(world, 0x35840);
    const uint32_t stride_shift = read_field<uint32_t>(world, 0x35844);
    if (width <= 0 || height <= 0 || rows != height || stride < static_cast<uint32_t>(width) ||
        stride_shift >= 31 || stride != (1u << stride_shift) ||
        (block_size - header_size) / sizeof(uint16_t) / stride < static_cast<uint32_t>(height)) return false;

    // 11A77C 按材质面的可见范围设置边界，缓存行可能经对齐而更宽。
    if (read_field<uint32_t>(world, 0x35828) != (static_cast<uint32_t>(width) << 16) - 1 ||
        read_field<uint32_t>(world, 0x3582c) != (static_cast<uint32_t>(height) << 16) - 1) return false;
    texture = {reinterpret_cast<const uint16_t *>(pixels), stride, static_cast<uint32_t>(width), static_cast<uint32_t>(height)};
    return true;
}

Projection read_projection(const void *world, const void *surface) {
    return {read_field<uint32_t>(world, 0x357f8), read_field<uint32_t>(world, 0x357fc),
            {read_field<int32_t>(world, 0x35808), read_field<int32_t>(world, 0x3580c), read_field<int32_t>(world, 0x35818)},
            {read_field<int32_t>(world, 0x35810), read_field<int32_t>(world, 0x35814), read_field<int32_t>(world, 0x3581c)},
            {read_field<int32_t>(surface, 24), read_field<int32_t>(surface, 28), read_field<int32_t>(surface, 20)},
            read_field<int32_t>(world, 0x35820), read_field<int32_t>(world, 0x35824)};
}

int32_t evaluate_plane(const Plane &plane, int32_t x, int32_t y) {
    // SMULL/SMLAL 的64位累加取 [47:16]，末尾 ADD 同样按32位回绕。
    const uint64_t sum = static_cast<uint64_t>(static_cast<int64_t>(x) * plane.dx) +
                         static_cast<uint64_t>(static_cast<int64_t>(y) * plane.dy);
    return signed_word(static_cast<uint32_t>(sum >> 16) + static_cast<uint32_t>(plane.origin));
}

SpanStart evaluate_span(const Projection &p, const Span &span) {
    const int32_t x = signed_word((static_cast<uint32_t>(span.x) << 16) - p.center_x);
    const int32_t y = signed_word((static_cast<uint32_t>(span.y) << 16) - p.center_y);
    return {evaluate_plane(p.u, x, y), evaluate_plane(p.v, x, y), evaluate_plane(p.depth, x, y)};
}

int64_t advance_plane(int32_t start, int32_t step, int32_t distance) {
    return static_cast<int64_t>(start) + static_cast<int64_t>(step) * distance;
}

bool uv_fits_word(int64_t numerator, int32_t depth, int32_t bias) {
    const int64_t scaled = numerator * kUvNumeratorScale;
    const int64_t lower = (static_cast<int64_t>(INT32_MIN) - bias) * depth;
    const int64_t upper = (static_cast<int64_t>(INT32_MAX) + 1 - bias) * depth;
    return lower <= scaled && scaled < upper;
}

Fallback validate_spans(const void *world, uintptr_t head, const Projection &p, size_t &count) {
    const uintptr_t base = read_field<uint32_t>(world, 0x2f6a8);
    const uintptr_t cursor = read_field<uint32_t>(world, 0x2f6b0);
    const size_t max_pixels = static_cast<size_t>(state.width) * state.height;
    if (!head || !base || base % alignof(Span) || cursor <= base ||
        (cursor - base) % sizeof(Span) || (cursor - base) / sizeof(Span) > max_pixels) return Spans;

    for (uintptr_t address = head; address;) {
        if (address < base || address >= cursor || (address - base) % sizeof(Span)) return Spans;
        const Span span = read_field<Span>(reinterpret_cast<const void *>(address), 0);
        if (span.x < 0 || span.y < 0 || span.length <= 0 || static_cast<uint32_t>(span.y) >= state.height ||
            static_cast<uint32_t>(span.x) >= state.width || static_cast<uint32_t>(span.length) > state.width - span.x ||
            span.next >= address || static_cast<size_t>(span.length) > max_pixels - count) return Spans;

        // 原扫描器由前向后分配记录并把新记录推到链表头，严格降序也排除了循环。
        const SpanStart start = evaluate_span(p, span);
        const int32_t last = span.length - 1;
        const int64_t last_depth = advance_plane(start.depth, p.depth.dx, last);
        const int64_t last_u = advance_plane(start.u, p.u.dx, last);
        const int64_t last_v = advance_plane(start.v, p.v.dx, last);
        if (start.depth < kMinimumInverseDepth || start.depth > kMaximumInverseDepth ||
            last_depth < kMinimumInverseDepth || last_depth > kMaximumInverseDepth ||
            last_u < INT32_MIN || last_u > INT32_MAX || last_v < INT32_MIN || last_v > INT32_MAX) return PlaneRange;
        // 分母为正时，两个线性平面的比值在跨度内单调。首末点都能转为有符号字，
        // 中间端点也可安全使用 VFP 的 32 位整数转换，并复用原来精确的插值结果。
        const auto end_depth = static_cast<int32_t>(last_depth);
        if (!uv_fits_word(start.u, start.depth, p.bias_u) || !uv_fits_word(last_u, end_depth, p.bias_u) ||
            !uv_fits_word(start.v, start.depth, p.bias_v) || !uv_fits_word(last_v, end_depth, p.bias_v)) return PlaneRange;
        count += static_cast<size_t>(span.length);
        address = span.next;
    }
    return FallbackCount;
}

[[gnu::always_inline]] inline int32_t project_axis(int32_t numerator, int32_t depth, int32_t bias, double reciprocal) {
    const double approximate = static_cast<double>(numerator) * reciprocal + bias;
    const int64_t candidate = static_cast<int32_t>(std::clamp(approximate,
            static_cast<double>(INT32_MIN), static_cast<double>(INT32_MAX)));
    // 本域内 double 误差远小于一个定点单位。硬件向零截断遇到负近整数，
    // 若舍入跨过整数边界，候选相对向下取整最多偏二。用乘减余量恢复精确值。
    const int64_t remainder = static_cast<int64_t>(numerator) * kUvNumeratorScale -
                              (candidate - bias) * depth;
    return static_cast<int32_t>(candidate + (remainder >= depth) - (remainder < 0) - (remainder < -depth));
}

Uv project_uv(const Projection &p, const SpanStart &start, int32_t offset) {
    const int32_t depth = static_cast<int32_t>(advance_plane(start.depth, p.depth.dx, offset));
    const int32_t u = static_cast<int32_t>(advance_plane(start.u, p.u.dx, offset));
    const int32_t v = static_cast<int32_t>(advance_plane(start.v, p.v.dx, offset));
    // 静态表 T[i]=floor(2^30/i)，原 R=8*T[(D>>7)&0xffff]；原乘积再右移16位。
    // 去掉表量化后，U/V 两轴共享一次硬件倒数 2^24/D。
    const double reciprocal = static_cast<double>(kUvNumeratorScale) / depth;
    return {project_axis(u, depth, p.bias_u, reciprocal), project_axis(v, depth, p.bias_v, reciprocal)};
}

template <uint32_t Divisor>
[[gnu::always_inline]] inline int64_t divide_uv_delta(int64_t delta) {
    // 两端均为 int32，因此绝对差可装入 uint32。常数除法生成乘高位指令。
    const auto magnitude = static_cast<uint32_t>(delta < 0 ? -delta : delta);
    const int64_t quotient = magnitude / Divisor;
    return delta < 0 ? -quotient - (magnitude % Divisor != 0) : quotient;
}

[[gnu::always_inline]] inline int64_t chunk_step(int64_t delta, int32_t interval) {
    switch (interval) {
        case 1: return delta;
        case 2: return delta >> 1;
        case 3: return divide_uv_delta<3>(delta);
        case 4: return delta >> 2;
        case 5: return divide_uv_delta<5>(delta);
        case 6: return divide_uv_delta<3>(delta) >> 1;
        case 7: return divide_uv_delta<7>(delta);
        case 8: return delta >> 3;
        default: return 0;
    }
}

[[gnu::always_inline]] inline int32_t uv_step(int32_t first, int32_t last, int32_t interval) {
    // 只有间距至少为二时才会读取中间坐标，此时有符号字足够存放步进。
    return interval > 1 ? static_cast<int32_t>(chunk_step(static_cast<int64_t>(last) - first, interval)) : 0;
}

[[gnu::always_inline]] inline int32_t add_uv(int32_t coordinate, int32_t step) {
#if defined(__arm__) && defined(__ARM_FEATURE_DSP)
    return __builtin_arm_qadd(coordinate, step);
#else
    return static_cast<int32_t>(std::clamp<int64_t>(static_cast<int64_t>(coordinate) + step, INT32_MIN, INT32_MAX));
#endif
}

[[gnu::always_inline]] inline uint32_t center_coordinate(int32_t uv, uint32_t extent) {
    // 原 floor(U) 覆盖 [i,i+1)，因此双线性核以 i+0.5 为纹素中心。
    // 先裁切后减去半纹素，极小的有符号 UV 也不会在减法中回绕。
    const int32_t upper = static_cast<int32_t>(((extent - 1) << 16) + 32768u);
    return static_cast<uint32_t>(std::clamp(uv, 32768, upper) - 32768);
}

[[gnu::always_inline]] inline uint32_t expand_rgb565(uint32_t texel) {
    return (texel | (texel << 16)) & 0x07e0f81fu;
}

[[gnu::always_inline]] inline uint32_t mix_q5(uint32_t first, uint32_t last, uint32_t weight) {
    // 无符号差的回绕在乘加中抵消。各通道的加权最大值小于它们的位域间隔。
    return (first << 5) + (last - first) * weight;
}

[[gnu::always_inline]] inline uint32_t spread_red_blue(uint32_t mixed) {
    return ((mixed & 0x001ff800u) << 5) | (mixed & 0x3ffu);
}

[[gnu::always_inline]] inline uint16_t sample_rgb565(const Texture &texture, Uv uv) {
    const uint32_t u = center_coordinate(uv.u, texture.width);
    const uint32_t v = center_coordinate(uv.v, texture.height);
    const uint32_t x = u >> 16;
    const uint32_t y = v >> 16;
    const uint32_t next_x = std::min(x + 1, texture.width - 1);
    const uint32_t next_y = std::min(y + 1, texture.height - 1);
    const auto *top = texture.pixels + static_cast<size_t>(y) * texture.stride;
    const auto *bottom = texture.pixels + static_cast<size_t>(next_y) * texture.stride;
    const uint32_t c00 = top[x];
    const uint32_t c10 = top[next_x];
    const uint32_t c01 = bottom[x];
    const uint32_t c11 = bottom[next_x];
    if (c00 == c10 && c00 == c01 && c00 == c11) return static_cast<uint16_t>(c00);

    // 把原 8 位小数舍入到 0..32，每轴最大 1/64 纹素量化误差。
    const uint32_t fx = ((u & 0xff00u) + 1024u) >> 11;
    const uint32_t fy = ((v & 0xff00u) + 1024u) >> 11;
    const uint32_t upper = mix_q5(expand_rgb565(c00), expand_rgb565(c10), fx);
    const uint32_t lower = mix_q5(expand_rgb565(c01), expand_rgb565(c11), fx);
    // 横向结果保留五位小数。扩大红蓝位域间隔后，纵向再乘五位权重，只在末尾舍入。
    const uint32_t red_blue = (mix_q5(spread_red_blue(upper), spread_red_blue(lower), fy) + 0x02000200u) >> 10;
    const uint32_t green = (mix_q5(upper >> 21, lower >> 21, fy) + 512u) >> 10;
    return static_cast<uint16_t>(((red_blue >> 5) & 0xf800u) | (green << 5) | (red_blue & 31u));
}

uint32_t packed_depth(uint32_t inverse_depth) { return (inverse_depth >> 8) << 16; }

void draw_span(uint32_t *output, const Span &span, const Projection &p, const Texture &texture) {
    const SpanStart start = evaluate_span(p, span);
    uint32_t depth = static_cast<uint32_t>(start.depth);
    const uint32_t depth_step = static_cast<uint32_t>(p.depth.dx);
    Uv first = project_uv(p, start, 0);
    const int32_t last_pixel = span.length - 1;
    for (int32_t offset = 0; offset < last_pixel;) {
        const int32_t grid_remaining = kChunkPixels - ((span.x + offset) & (kChunkPixels - 1));
        const int32_t interval = std::min(grid_remaining, last_pixel - offset);
        const Uv last = project_uv(p, start, offset + interval);
        const Uv step = {uv_step(first.u, last.u, interval), uv_step(first.v, last.v, interval)};
        Uv current = first;
        for (int32_t index = 0; index < interval; ++index) {
            *output++ = packed_depth(depth) | sample_rgb565(texture, current);
            current = {add_uv(current.u, step.u), add_uv(current.v, step.v)};
            depth += depth_step;
        }
        first = last;
        offset += interval;
    }
    *output = packed_depth(depth) | sample_rgb565(texture, first);
}

size_t pixel_offset(const Span &span) { return static_cast<size_t>(span.y) * state.width + span.x; }

#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH

constexpr uint32_t kUntouched = 0xffff73a5;

Fallback verify_original(void *world, const void *surface, void *image, uintptr_t head,
                         const Projection &p, size_t count) {
    const size_t canvas_pixels = static_cast<size_t>(state.width) * state.height;
    if (!state.reference) state.reference = static_cast<uint32_t *>(std::malloc(canvas_pixels * sizeof(uint32_t)));
    if (!state.coverage) state.coverage = static_cast<uint8_t *>(std::calloc(canvas_pixels, sizeof(uint8_t)));
    if (!state.reference || !state.coverage) return ReferenceMemory;
    if (++state.coverage_generation == 0) {
        std::memset(state.coverage, 0, canvas_pixels);
        state.coverage_generation = 1;
    }
    for (uintptr_t address = head; address;) {
        const Span span = read_field<Span>(reinterpret_cast<const void *>(address), 0);
        const size_t offset = pixel_offset(span);
        std::fill_n(state.reference + offset, span.length, kUntouched);
        std::fill_n(state.coverage + offset, span.length, state.coverage_generation);
        if (span.x > 0) state.reference[offset - 1] = kUntouched;
        if (static_cast<uint32_t>(span.x + span.length) < state.width) state.reference[offset + span.length] = kUntouched;
        address = span.next;
    }

    // 原函数写独立的诊断画布。整面通过前不接触游戏的真实画布。
    auto *field = static_cast<uint8_t *>(image) + 0x4c;
    const uint32_t previous = read_field<uint32_t>(image, 0x4c);
    const uint32_t reference = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(state.reference));
    std::memcpy(field, &reference, sizeof(reference));
    state.original(world, surface);
    std::memcpy(field, &previous, sizeof(previous));

    for (uintptr_t address = head; address;) {
        const Span span = read_field<Span>(reinterpret_cast<const void *>(address), 0);
        const size_t offset = pixel_offset(span);
        const size_t end = offset + span.length;
        if ((span.x > 0 && state.coverage[offset - 1] != state.coverage_generation && state.reference[offset - 1] != kUntouched) ||
            (static_cast<uint32_t>(span.x + span.length) < state.width && state.coverage[end] != state.coverage_generation &&
             state.reference[end] != kUntouched)) return Coverage;
        uint32_t depth = static_cast<uint32_t>(evaluate_span(p, span).depth);
        for (size_t index = offset; index < end; ++index) {
            if (state.reference[index] == kUntouched) return Coverage;
            if ((state.reference[index] & 0xffff0000u) != packed_depth(depth)) {
                port_log("E32_WORLD_SAMPLING_DEPTH x=%u y=%d expected=%08x actual=%08x",
                         static_cast<unsigned>(span.x + index - offset), span.y, packed_depth(depth), state.reference[index] & 0xffff0000u);
                return Depth;
            }
            depth += static_cast<uint32_t>(p.depth.dx);
        }
        address = span.next;
    }
    state.verified_pixels += count;
    return FallbackCount;
}

#endif

uintptr_t fallback(Fallback reason, void *world, const void *surface) {
    if (++state.fallback[reason] == 1) port_log("E32_WORLD_SAMPLING_FALLBACK reason=%s", kFallbackNames[reason]);
    return state.original(world, surface);
}

uintptr_t draw_textured_spans(void *world, const void *surface) {
    if (!state.enabled) return state.original(world, surface);
    auto *image = read_target_image(world);
    auto *output = image ? read_pointer<uint32_t>(image, 0x4c) : nullptr;
    if (!output || reinterpret_cast<uintptr_t>(output) % alignof(uint32_t)) return fallback(Target, world, surface);
    Texture texture{};
    if (!read_texture(world, surface, texture)) return fallback(Cache, world, surface);
    const uintptr_t head = read_field<uint32_t>(surface, 36);
    const Projection projection = read_projection(world, surface);
    size_t count = 0;
    const Fallback invalid = validate_spans(world, head, projection, count);
    if (invalid != FallbackCount) return fallback(invalid, world, surface);
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH
    const Fallback verification = verify_original(world, surface, image, head, projection, count);
    if (verification != FallbackCount) return fallback(verification, world, surface);
#endif
    for (uintptr_t address = head; address;) {
        const Span span = read_field<Span>(reinterpret_cast<const void *>(address), 0);
        draw_span(output + pixel_offset(span), span, projection, texture);
        address = span.next;
    }
    if (!state.surfaces) port_log("E32_WORLD_SAMPLING_FIRST pixels=%u", static_cast<unsigned>(count));
    ++state.surfaces;
    state.pixels += count;
    // 原函数最后一个尾段把 RGB565 纹理地址保留在 R0。
    return reinterpret_cast<uintptr_t>(texture.pixels);
}

bool fail(std::string *error, const char *message) {
    if (error) *error = message;
    return false;
}

} // namespace

bool install_world_sampling(Image &image, uint32_t width, uint32_t height, std::string *error) {
    if (width < 320 || height < 240 || (width == 320 && height == 240)) return true;
    if (sizeof(uintptr_t) != sizeof(uint32_t) || state.trampoline || image.is_sealed() || width > 4096 || height > 4096) {
        return fail(error, "地图纹理采样的画布、架构或安装时机无效");
    }
    const auto *entry = static_cast<const uint8_t *>(image.address(kDrawTexturedSpans, sizeof(kDrawPrologue) + 4));
    if (!entry || std::memcmp(entry, kDrawPrologue, sizeof(kDrawPrologue)) != 0) {
        return fail(error, "原地图纹理跨度函数入口与已核验版本不一致");
    }

    const long page = sysconf(_SC_PAGESIZE);
    if (page < 16) return fail(error, "无法取得地图纹理采样跳板页面大小");
    const size_t page_bytes = static_cast<size_t>(page);
    void *mapping = mmap(nullptr, page_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) return fail(error, "无法分配地图纹理采样跳板");
    const uint32_t trampoline[] = {
        kDrawPrologue[0], kDrawPrologue[1], kLoadProgramCounter,
        static_cast<uint32_t>(reinterpret_cast<uintptr_t>(entry + sizeof(kDrawPrologue))),
    };
    std::memcpy(mapping, trampoline, sizeof(trampoline));
    auto *code = static_cast<char *>(mapping);
    __builtin___clear_cache(code, code + sizeof(trampoline));
    if (mprotect(mapping, page_bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(mapping, page_bytes);
        return fail(error, "无法封存地图纹理采样跳板");
    }
    const uint32_t replacement[] = {
        kLoadProgramCounter, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&draw_textured_spans)),
    };
    if (!image.patch(kDrawTexturedSpans, replacement, sizeof(replacement))) {
        munmap(mapping, page_bytes);
        return fail(error, "无法安装地图纹理跨度采样函数");
    }
    state.trampoline = mapping;
    state.trampoline_bytes = page_bytes;
    state.original = reinterpret_cast<DrawSpans>(mapping);
    state.width = width;
    state.height = height;
    port_log("E32_WORLD_SAMPLING enabled=1 chunk=%d uv=vfp_exact_endpoint rgb=bilinear_q5 canvas=%ux%u", kChunkPixels, width, height);
    return true;
}

void set_world_sampling_enabled(bool enabled) { state.enabled = enabled; }

bool world_sampling_verification_passed() {
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH
    return state.verified_pixels > 0 && !state.fallback[ReferenceMemory] &&
           !state.fallback[Coverage] && !state.fallback[Depth];
#else
    return false;
#endif
}

void stop_world_sampling() {
    if (!state.trampoline) {
        state.enabled = true;
        return;
    }
    port_log("E32_WORLD_SAMPLING_SUMMARY surfaces=%llu pixels=%llu",
             static_cast<unsigned long long>(state.surfaces), static_cast<unsigned long long>(state.pixels));
    for (size_t reason = 0; reason < FallbackCount; ++reason) {
        if (state.fallback[reason]) port_log("E32_WORLD_SAMPLING_FALLBACK_TOTAL reason=%s surfaces=%llu",
                 kFallbackNames[reason], static_cast<unsigned long long>(state.fallback[reason]));
    }
#if defined(TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH) && TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH
    port_log("E32_WORLD_SAMPLING_VERIFIED pixels=%llu", static_cast<unsigned long long>(state.verified_pixels));
    std::free(state.reference);
    std::free(state.coverage);
#endif
    munmap(state.trampoline, state.trampoline_bytes);
    state = State{};
}

} // namespace tiandidao_e32

#else

namespace tiandidao_e32 {

bool install_world_sampling(Image &, uint32_t, uint32_t, std::string *) { return true; }
void set_world_sampling_enabled(bool) {}
bool world_sampling_verification_passed() { return false; }
void stop_world_sampling() {}

} // namespace tiandidao_e32

#endif
