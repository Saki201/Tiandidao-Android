// 在 Android ARMv7 或 qemu-arm 中验证真实加载器和宿主 ABI，不执行游戏主循环。
#include "../android/native/e32_loader.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Bionic 静态启动需要 PT_TLS 满足 32 字节对齐，供 qemu-user 独立验证使用。
__asm__(".pushsection .tbss,\"awT\",%nobits\n.balign 32\n.space 32\n.popsection\n");

void port_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vprintf(format, arguments);
    va_end(arguments);
    putchar('\n');
    fflush(stdout);
}

namespace {

template <class Function>
Function service(const char *library, uint16_t ordinal) {
    uintptr_t address = tiandidao_e32::resolve_basic_import(library, ordinal, nullptr);
    if (!address) {
        fprintf(stderr, "缺少待验证服务 %s ordinal=%u\n", library, ordinal);
        exit(2);
    }
    return reinterpret_cast<Function>(address);
}

void require(bool passed, const char *operation) {
    if (!passed) {
        fprintf(stderr, "验证失败 %s\n", operation);
        exit(2);
    }
    printf("PASS %s\n", operation);
}

struct Pointer8 {
    uint32_t length_type;
    uint32_t maximum;
    void *buffer;
};

struct DateTime {
    int32_t year, month, day, hour, minute, second, microsecond;
};

uint32_t floating_status() {
    uint32_t value;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(value));
    return value;
}

void set_floating_status(uint32_t value) {
    __asm__ volatile("vmsr fpscr, %0" : : "r"(value) : "memory");
}

void verify_floating_state() {
    const uint32_t original = floating_status();
    auto add = service<double (*)(double, double)>("dfpaeabi.dll", 12);
    const uint64_t left_bits = UINT64_C(0x3ff0000000000000);
    const uint64_t right_bits = UINT64_C(0x3c90000000000000);
    double left, right;
    memcpy(&left, &left_bits, sizeof(left));
    memcpy(&right, &right_bits, sizeof(right));
    require((original & 0x9f00u) == 0, "浮点探针初始异常使能为零");
    for (uint32_t rounding = 0; rounding < 4; ++rounding) {
        // 在独立探针线程中切换四种舍入，预置 IOC/IDC，单独检验 IXC 和控制位。
        const uint32_t prepared = (original & ~(0xc00000u | 0x9fu)) | (rounding << 22) | 0x81u;
        set_floating_status(prepared);
        const uint32_t before = floating_status();
        const double answer = add(left, right);
        const uint32_t after = floating_status();
        uint64_t result;
        memcpy(&result, &answer, sizeof(result));
        const uint64_t expected = left_bits + (rounding == 1 ? 1 : 0);
        require(result == expected, "软浮点不精确加法保持实际舍入结果");
        require((after & ~0x9fu) == (before & ~0x9fu), "不精确加法保持全部控制位和舍入模式");
        require((after & 0x9fu) == ((before & 0x9fu) | 0x10u), "不精确加法累计 IXC 并保留已有异常状态");
        uint32_t quotient;
        const uint32_t numerator = 0x3f800000u;
        const uint32_t denominator = 0x40400000u;
        __asm__ volatile("vmov s0, %1\nvmov s2, %2\nvdiv.f32 s0, s0, s2\nvmov %0, s0"
                         : "=r"(quotient) : "r"(numerator), "r"(denominator) : "s0", "s2");
        require(quotient == (rounding < 2 ? 0x3eaaaaabu : 0x3eaaaaaau),
                "加法后真实 VDIV 保持四种舍入数值且正常返回");
        printf("FP_STATE rounding=%u before=%08x after=%08x quotient=%08x\n",
               rounding, before, after, quotient);
    }
    set_floating_status(original);
    require(floating_status() == original, "浮点探针恢复进入前完整状态");
}

void verify_time_services() {
    static_assert(sizeof(DateTime) == 28, "TDateTime 探针必须保持七个 TInt");
    constexpr int64_t day = 86400000000LL;
    constexpr int64_t epoch = 62168256000000000LL;
    struct DateCase {
        int64_t value;
        DateTime expected;
        const char *label;
    };
    const DateCase cases[] = {
        {0, {0, 0, 0, 0, 0, 0, 0}, "TTime 零年零基月份日期"},
        {-1, {-1, 11, 30, 23, 59, 59, 999999}, "TTime 负微秒跨年归一化"},
        {-1461 * day, {-4, 0, 0, 0, 0, 0, 0}, "TTime 负年份闰年"},
        {366 * day, {1, 0, 0, 0, 0, 0, 0}, "TTime 零年闰年"},
        {547934 * day, {1500, 1, 28, 0, 0, 0, 0}, "TTime 1500 年按每四年置闰"},
        {584459 * day, {1600, 1, 28, 0, 0, 0, 0}, "TTime 1600 年历法边界"},
        {620984 * day, {1700, 2, 0, 0, 0, 0, 0}, "TTime 1700 年不置闰"},
        {epoch, {1970, 0, 0, 0, 0, 0, 0}, "TTime Unix epoch 精确偏移"},
        {epoch + 1709164800000000LL + 123456, {2024, 1, 28, 0, 0, 0, 123456},
         "TTime 现代闰日和微秒"},
    };
    auto convert = service<void (*)(DateTime *, const int64_t *)>("euser.dll", 1679);
    for (const auto &test : cases) {
        struct {
            uint32_t before;
            DateTime value;
            uint32_t after;
        } output{0x12345678, {}, 0x87654321};
        // 显式 r0=结果、r1=TTime，独立验证原 ARM 调用点的隐藏返回指针。
        convert(&output.value, &test.value);
        require(output.before == 0x12345678 && output.after == 0x87654321 &&
                memcmp(&output.value, &test.expected, sizeof(DateTime)) == 0, test.label);
    }
    auto home = service<void (*)(int64_t *)>("euser.dll", 859);
    timespec before{}, after{};
    tm local_before{}, local_after{};
    require(clock_gettime(CLOCK_REALTIME, &before) == 0 &&
            localtime_r(&before.tv_sec, &local_before), "TTime HomeTime 宿主时钟可读");
    int64_t value = 0;
    home(&value);
    require(clock_gettime(CLOCK_REALTIME, &after) == 0 &&
            localtime_r(&after.tv_sec, &local_after), "TTime HomeTime 宿主时钟复核");
    const int64_t lower = epoch + (static_cast<int64_t>(before.tv_sec) + local_before.tm_gmtoff) * 1000000LL + before.tv_nsec / 1000;
    const int64_t upper = epoch + (static_cast<int64_t>(after.tv_sec) + local_after.tm_gmtoff) * 1000000LL + after.tv_nsec / 1000;
    require(value >= lower && value <= upper, "TTime HomeTime 实时时钟与本地时区微秒");
}

void verify_services() {
    static_assert(sizeof(Pointer8) == 12, "描述符探针必须为 ARM 32 位布局");
    const char *euser = "euser{000a0000}[100039e5].dll";
    auto allocate = service<void *(*)(int)>(euser, 652);
    auto release = service<void (*)(void *)>(euser, 644);
    auto *memory = static_cast<uint8_t *>(allocate(37));
    require(memory != nullptr, "User::AllocZ 分配");
    bool all_zero = true;
    for (int i = 0; i < 37; ++i) all_zero = all_zero && memory[i] == 0;
    require(all_zero, "User::AllocZ 字节清零");
    release(memory);

    auto integer_float = service<float (*)(int)>("dfpaeabi.dll", 42);
    auto multiply = service<float (*)(float, float)>("dfpaeabi.dll", 37);
    auto float_integer = service<int (*)(float)>("dfpaeabi.dll", 25);
    require(integer_float(7) == 7.0f && multiply(1.5f, 2.0f) == 3.0f && float_integer(-2.9f) == -2,
            "dfpaeabi soft-float 寄存器 ABI");

    auto new_buffer = service<void *(*)(int)>(euser, 893);
    auto buffer_view = service<Pointer8 (*)(void *)>(euser, 891);
    auto copy = service<void (*)(void *, const uint8_t *, int)>(euser, 743);
    auto data = service<const char *(*)(const void *)>(euser, 1719);
    void *heap_buffer = new_buffer(32);
    Pointer8 view = buffer_view(heap_buffer);
    require(view.length_type == 0x40000000u && view.maximum >= 32 && view.buffer == heap_buffer,
            "HBufC8::Des 大结构体返回 ABI");
    copy(&view, reinterpret_cast<const uint8_t *>("ARM"), 3);
    require(view.length_type == 0x40000003u && *static_cast<uint32_t *>(heap_buffer) == 3 &&
            !memcmp(data(heap_buffer), "ARM", 3), "EBufCPtr 写入同步堆描述符长度");
    release(heap_buffer);

    uint16_t text[] = {'a', 'b', 'c', 'd'};
    uint16_t needle[] = {'b', 'c'};
    uint32_t left[2];
    uint32_t right[2];
    auto constant = service<void *(*)(void *, const void *, int)>(euser, 1170);
    auto find = service<int (*)(const void *, const void *)>(euser, 1809);
    constant(left, text, 4);
    constant(right, needle, 2);
    require(find(left, right) == 1, "UTF16 描述符位置单位");
    verify_floating_state();
    verify_time_services();
}

} // namespace

int main(int argc, char **argv) {
    if (argc > 2) {
        fprintf(stderr, "用法 e32_loader_probe [解压后的HellStrikerII.exe]\n");
        return 2;
    }
    verify_services();
    if (argc == 1) return 0;
    tiandidao_e32::Image image;
    require(image.load(argv[1], tiandidao_e32::resolve_basic_import, nullptr,
                       tiandidao_e32::MissingImports::Trap), "真实 E32 映射与导入绑定");
    require(image.relocation_count() == 5723 && image.imports().size() == 597,
            "全部目标重定位与导入数量");
    require(!image.entry_point(), "代码封存前禁止获取可执行入口");
    require(image.seal() && image.entry_point(), "只读可执行保护与入口地址");
    size_t guarded = 0;
    for (const auto &site : image.imports()) {
        if (site.guard_begin) {
            require(image.import_for_fault(site.target) == &site, "未知数据导入故障归属");
            ++guarded;
        }
    }
    printf("SUMMARY reloc=%zu imports=%zu resolved=%zu guarded_data=%zu code=%08x\n",
           image.relocation_count(), image.imports().size(), image.resolved_import_count(), guarded,
           static_cast<unsigned>(image.mapped_code_base()));
    image.unload();
    require(!image.entry_point() && !image.address(0x8000), "卸载后地址失效");
    return 0;
}
