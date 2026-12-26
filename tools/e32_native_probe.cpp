// 以真实 ARM 进程验证 E32 加载器，后续与安卓共用同一游戏核心适配代码。
#include "e32_loader.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>

// Android 21 的 C++ thread_local 使用 emutls，无法调整 ELF TLS 段对齐。
// 因此为静态 Bionic 的原生 TLS 模板显式提供至少 32 字节的对齐块。
__asm__(".pushsection .tbss,\"awT\",%nobits\n.balign 32\n.space 32\n.popsection\n");

void port_log(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(stdout, format, arguments);
    va_end(arguments);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int main(int argc, char **argv) {
    if (argc != 2) {
        std::fprintf(stderr, "用法 e32_native_probe 原版解压镜像\n");
        return 2;
    }
    tiandidao_e32::Image image;
    if (!image.load(argv[1], nullptr, nullptr, tiandidao_e32::MissingImports::Trap)) {
        std::fprintf(stderr, "E32 加载失败 %s\n", image.error().c_str());
        return 1;
    }
    if (image.imports().size() != 597 || image.relocation_count() != 5723) {
        std::fprintf(stderr, "原程序导入或重定位数量与已验证镜像不符\n");
        return 1;
    }
    if (image.address(image.original_code_base() + image.code_size()) != nullptr) {
        std::fprintf(stderr, "E32 地址边界检查失败\n");
        return 1;
    }
    if (!image.seal()) {
        std::fprintf(stderr, "E32 内存保护失败 %s\n", image.error().c_str());
        return 1;
    }
    const unsigned char unchanged = 0;
    if (image.patch(image.original_code_base(), &unchanged, 1)) {
        std::fprintf(stderr, "E32 密封后仍允许写入\n");
        return 1;
    }
    port_log("E32_ARM_MAPPING_OK code=%08x bytes=%u reloc=%u imports=%u entry=%08x",
             static_cast<unsigned>(image.mapped_code_base()),
             static_cast<unsigned>(image.code_size()),
             static_cast<unsigned>(image.relocation_count()),
             static_cast<unsigned>(image.imports().size()),
             static_cast<unsigned>(image.entry_point()));
    return 0;
}
