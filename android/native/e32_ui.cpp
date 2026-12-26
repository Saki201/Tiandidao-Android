#include "e32_ui.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

void port_log(const char *format, ...);

namespace tiandidao_e32 {
namespace {

struct Rectangle {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

using Bitmap = uintptr_t (*)(void *, int32_t, int32_t, const Rectangle *);
using ScaledBitmap = uintptr_t (*)(void *, Rectangle *, const Rectangle *);
using PalettedBitmap = uintptr_t (*)(void *);
// 原函数从颜色对象复制两个字节，第二参数必须保留为指针。
using Fill = uintptr_t (*)(void *, const void *, uint32_t, const Rectangle *, uint32_t);
using Glyph = uintptr_t (*)(void *, uint32_t, uint32_t, const int32_t *);
using GlyphMetric = uint32_t (*)(const void *, uint32_t);
using ImageMetric = uint32_t (*)(const void *);

struct State {
    uint32_t width = 320;
    uint32_t height = 240;
    void *screen = nullptr;
    void *trampolines = nullptr;
    size_t mapping_bytes = 0;
    Bitmap bitmap = nullptr;
    ScaledBitmap scaled_bitmap = nullptr;
    Fill fill = nullptr;
    Glyph glyph = nullptr;
    PalettedBitmap paletted_bitmap = nullptr;
    GlyphMetric glyph_width = nullptr;
    GlyphMetric glyph_height = nullptr;
    GlyphMetric glyph_mask = nullptr;
    ImageMetric image_width = nullptr;
    ImageMetric image_height = nullptr;
    uint32_t bitmap_calls = 0;
    uint32_t glyph_calls = 0;
    uint32_t fill_calls = 0;
};

State state;

uint32_t word(const void *object, size_t offset) {
    uint32_t value = 0;
    std::memcpy(&value, static_cast<const uint8_t *>(object) + offset, sizeof value);
    return value;
}

void write_word(void *object, size_t offset, uintptr_t value) {
    const uint32_t word_value = static_cast<uint32_t>(value);
    std::memcpy(static_cast<uint8_t *>(object) + offset, &word_value, sizeof(word_value));
}

void *pointer(const void *object, size_t offset) {
    return reinterpret_cast<void *>(static_cast<uintptr_t>(word(object, offset)));
}

int32_t scaled(int32_t value, uint32_t physical, uint32_t logical) {
    // 向负无穷取整，避免左/上边为负时出现和相邻矩形不同的舍入方向。
    const int64_t product = static_cast<int64_t>(value) * physical;
    const int64_t result = product >= 0 ? product / logical : -((-product + logical - 1) / logical);
    return static_cast<int32_t>(std::clamp<int64_t>(result, INT32_MIN, INT32_MAX));
}

Rectangle scale_rectangle(const Rectangle &rectangle) {
    return {scaled(rectangle.left, state.width, 320), scaled(rectangle.top, state.height, 240),
            scaled(rectangle.right, state.width, 320), scaled(rectangle.bottom, state.height, 240)};
}

bool is_screen(const void *context) {
    return context && context == state.screen && word(context, 0) == state.width &&
            word(context, 4) == state.height && word(context, 8);
}

bool is_screen_text(const void *manager) {
    return is_screen(state.screen) && manager &&
            word(manager, 32) == word(state.screen, 8) &&
            word(manager, 36) == state.width && word(manager, 40) == state.height;
}

uintptr_t draw_bitmap(void *context, int32_t x, int32_t y, const Rectangle *source) {
    if (!is_screen(context)) return state.bitmap(context, x, y, source);
    const void *image = pointer(context, 16);
    if (!image) return state.bitmap(context, x, y, source);
    const Rectangle full_source = source ? *source : Rectangle{0, 0,
            static_cast<int32_t>(state.image_width(image)), static_cast<int32_t>(state.image_height(image))};
    Rectangle target = scale_rectangle({x, y, x + full_source.right - full_source.left,
                                        y + full_source.bottom - full_source.top});
    if (++state.bitmap_calls <= 3) port_log("E32_UI_BITMAP target=%d,%d,%d,%d source=%d,%d,%d,%d",
            target.left, target.top, target.right, target.bottom,
            full_source.left, full_source.top, full_source.right, full_source.bottom);
    return state.scaled_bitmap(context, &target, &full_source);
}

uintptr_t draw_scaled_bitmap(void *context, Rectangle *target, const Rectangle *source) {
    if (!is_screen(context) || !target) return state.scaled_bitmap(context, target, source);
    Rectangle physical_target = scale_rectangle(*target);
    const Rectangle requested_target = physical_target;
    const uintptr_t result = state.scaled_bitmap(context, &physical_target, source);
    // 原函数会原地裁切目标矩形。只把实际发生的屏幕边缘裁切写回原逻辑单位。
    if (physical_target.left != requested_target.left) target->left = 0;
    if (physical_target.top != requested_target.top) target->top = 0;
    if (physical_target.right != requested_target.right) target->right = 320;
    if (physical_target.bottom != requested_target.bottom) target->bottom = 240;
    ++state.bitmap_calls;
    return result;
}

uintptr_t draw_paletted_bitmap(void *context) {
    if (!context || !state.image_width || !state.paletted_bitmap) return 0;

    const int32_t width = static_cast<int32_t>(word(context, 0x44)) -
            static_cast<int32_t>(word(context, 0x3c));
    const int32_t height = static_cast<int32_t>(word(context, 0x48)) -
            static_cast<int32_t>(word(context, 0x40));
    if (width <= 0 || height <= 0) return reinterpret_cast<uintptr_t>(context);

    void *image = pointer(context, 0x10);
    auto *destination = static_cast<uint32_t *>(pointer(context, 0x20));
    if (!image || !destination) return state.paletted_bitmap(context);

    const uint32_t destination_stride = word(context, 0x00);
    const uint32_t source_x = word(context, 0x2c);
    int32_t source_y_fraction = static_cast<int32_t>(word(context, 0x30) << 16);
    const int32_t source_x_step = static_cast<int32_t>(word(context, 0x4c));
    const int32_t source_y_step = static_cast<int32_t>(word(context, 0x50));
    const uint32_t depth = word(context, 0x58);
    const uint32_t source_width = state.image_width(image);
    const auto *source_pixels = static_cast<const uint8_t *>(pointer(image, 0x4c));
    const auto *palette = static_cast<const uint8_t *>(pointer(image, 0x54));
    if (!destination_stride || !source_width || !source_pixels || !palette) {
        return state.paletted_bitmap(context);
    }

    const uint32_t destination_width = static_cast<uint32_t>(width);
    const uint32_t destination_height = static_cast<uint32_t>(height);
    for (uint32_t y = 0; y < destination_height; ++y) {
        const auto *source_row = source_pixels +
                static_cast<ptrdiff_t>(source_width) * (source_y_fraction >> 16) + source_x;
        int32_t source_x_fraction = 0;
        for (uint32_t x = 0; x < destination_width; ++x) {
            const uint8_t index = source_row[source_x_fraction >> 16];
            uint16_t color;
            memcpy(&color, palette + static_cast<size_t>(index) * sizeof(color), sizeof(color));
            destination[x] = depth | color;
            source_x_fraction += source_x_step;
        }

        destination += destination_stride;
        source_y_fraction += source_y_step;
    }

    write_word(context, 0x20, reinterpret_cast<uintptr_t>(destination));
    const auto *next_source_row = source_pixels +
            static_cast<ptrdiff_t>(source_width) * (source_y_fraction >> 16) + source_x;
    write_word(context, 0x28, reinterpret_cast<uintptr_t>(next_source_row));
    return reinterpret_cast<uintptr_t>(context);
}

uintptr_t fill_rectangle(void *context, const void *color, uint32_t mode,
                         const Rectangle *rectangle, uint32_t depth) {
    if (!is_screen(context) || !rectangle) return state.fill(context, color, mode, rectangle, depth);
    const Rectangle target = scale_rectangle(*rectangle);
    ++state.fill_calls;
    return state.fill(context, color, mode, &target, depth);
}

uintptr_t draw_glyph(void *manager, uint32_t character, uint32_t color, const int32_t *position) {
    if (!is_screen_text(manager) || !position || character <= 3) {
        return state.glyph(manager, character, color, position);
    }
    const void *font = pointer(manager, 28);
    const uint32_t width = state.glyph_width(font, character);
    const uint32_t height = state.glyph_height(font, character);
    const auto *mask = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(state.glyph_mask(font, character)));
    if (!mask || !width || !height) return reinterpret_cast<uintptr_t>(mask);
    const int64_t x = position[0];
    const int64_t y = position[1];
    const int64_t first_x = std::max<int64_t>(0, -x);
    const int64_t first_y = std::max<int64_t>(0, -y);
    const int64_t last_x = std::min<int64_t>(width, 320 - x);
    const int64_t last_y = std::min<int64_t>(height, 240 - y);
    auto *pixels = static_cast<uint32_t *>(pointer(manager, 32));
    const uint32_t pixel = 0x7fff0000u | (color & 0xffffu);
    for (int64_t source_y = first_y; source_y < last_y; ++source_y) {
        const int32_t top = scaled(static_cast<int32_t>(y + source_y), state.height, 240);
        const int32_t bottom = scaled(static_cast<int32_t>(y + source_y + 1), state.height, 240);
        for (int64_t source_x = first_x; source_x < last_x; ++source_x) {
            const uint64_t bit = static_cast<uint64_t>(source_y) * width + source_x;
            if (!((mask[bit >> 3] >> (bit & 7)) & 1)) continue;
            const int32_t left = scaled(static_cast<int32_t>(x + source_x), state.width, 320);
            const int32_t right = scaled(static_cast<int32_t>(x + source_x + 1), state.width, 320);
            for (int32_t target_y = top; target_y < bottom; ++target_y) {
                std::fill(pixels + static_cast<size_t>(target_y) * state.width + left,
                          pixels + static_cast<size_t>(target_y) * state.width + right, pixel);
            }
        }
    }
    if (++state.glyph_calls <= 3) port_log("E32_UI_GLYPH character=%u at=%d,%d source=%ux%u",
            character, position[0], position[1], width, height);
    return reinterpret_cast<uintptr_t>(mask);
}

bool fail(std::string *error, const char *message) {
    if (error) *error = message;
    return false;
}

} // namespace

bool install_ui(Image &image, uint32_t width, uint32_t height, std::string *error) {
    stop_ui();
    if (width == 320 && height == 240) return true;
    if (image.is_sealed() || !width || !height || width > 4096 || height > 4096) {
        return fail(error, "高分辨率界面适配参数或安装时机无效");
    }
    struct Hook { uint32_t address; uint32_t push; uintptr_t replacement; };
    const Hook hooks[] = {
        {0xe831c, 0xe92dd810, reinterpret_cast<uintptr_t>(&draw_bitmap)},
        {0xe8604, 0xe92dd830, reinterpret_cast<uintptr_t>(&draw_scaled_bitmap)},
        {0xe8b2c, 0xe92dd800, reinterpret_cast<uintptr_t>(&fill_rectangle)},
        {0xf3f18, 0xe92dd800, reinterpret_cast<uintptr_t>(&draw_glyph)},
        {0xe5044, 0xe92dd870, reinterpret_cast<uintptr_t>(&draw_paletted_bitmap)},
    };
    for (const Hook &hook : hooks) {
        const auto *original = static_cast<const uint32_t *>(image.address(hook.address, 8));
        if (!original || original[0] != 0xe1a0c00d || original[1] != hook.push) {
            return fail(error, "高分辨率界面函数原指令与已核验版本不一致");
        }
    }
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return fail(error, "无法取得界面跳板页面大小");
    void *mapping = mmap(nullptr, static_cast<size_t>(page), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) return fail(error, "无法分配界面原函数跳板");
    auto *code = static_cast<uint32_t *>(mapping);
    for (size_t index = 0; index < std::size(hooks); ++index) {
        const Hook &hook = hooks[index];
        code[4 * index] = 0xe1a0c00d;
        code[4 * index + 1] = hook.push;
        code[4 * index + 2] = 0xe51ff004;
        code[4 * index + 3] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(image.address(hook.address + 8)));
    }
    __builtin___clear_cache(static_cast<char *>(mapping), static_cast<char *>(mapping) + 16 * std::size(hooks));
    if (mprotect(mapping, static_cast<size_t>(page), PROT_READ | PROT_EXEC)) {
        munmap(mapping, static_cast<size_t>(page));
        return fail(error, "无法封存界面原函数跳板");
    }
    state.width = width;
    state.height = height;
    state.trampolines = mapping;
    state.mapping_bytes = static_cast<size_t>(page);
    state.bitmap = reinterpret_cast<Bitmap>(code);
    state.scaled_bitmap = reinterpret_cast<ScaledBitmap>(code + 4);
    state.fill = reinterpret_cast<Fill>(code + 8);
    state.glyph = reinterpret_cast<Glyph>(code + 12);
    state.paletted_bitmap = reinterpret_cast<PalettedBitmap>(code + 16);
    state.image_width = reinterpret_cast<ImageMetric>(image.address(0x29908));
    state.image_height = reinterpret_cast<ImageMetric>(image.address(0x298e0));
    state.glyph_width = reinterpret_cast<GlyphMetric>(image.address(0xf45ec));
    state.glyph_height = reinterpret_cast<GlyphMetric>(image.address(0xf4824));
    state.glyph_mask = reinterpret_cast<GlyphMetric>(image.address(0xf4768));
    for (const Hook &hook : hooks) {
        const uint32_t replacement[] = {0xe51ff004, static_cast<uint32_t>(hook.replacement)};
        if (!image.patch(hook.address, replacement, sizeof replacement)) {
            stop_ui();
            return fail(error, "无法安装屏幕空间界面绘制桥");
        }
    }
    port_log("E32_UI_SCALE logical=320x240 target=%ux%u hooks=%u palette_fast_path=1",
             width, height, static_cast<unsigned>(std::size(hooks)));
    return true;
}

void bind_ui_screen(void *screen) { state.screen = screen; }

void stop_ui() {
    if (state.trampolines) munmap(state.trampolines, state.mapping_bytes);
    state = State{};
}

} // namespace tiandidao_e32
