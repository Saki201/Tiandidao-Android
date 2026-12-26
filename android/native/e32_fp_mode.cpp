#include <stdint.h>

// 按 ARM FPSCR 定义，IXC 为累计异常位 4，IXE 为异常使能位 12。
// LLVM 12 compiler-rt/lib/builtins/arm/fp_mode.c 将 ARM_INEXACT 写成 0x1000，
// 上游现行实现已改为 0x10。项目通过链接包装修正同一语义，保留其他状态。
// 上游依据 https://github.com/llvm/llvm-project/blob/main/compiler-rt/lib/builtins/arm/fp_mode.c
#if defined(__arm__) && defined(__ARM_FP)
extern "C" __attribute__((visibility("hidden"))) int __wrap___fe_raise_inexact() {
    uint32_t status;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(status));
    status |= 0x10u;
    __asm__ volatile("vmsr fpscr, %0" : : "r"(status) : "memory");
    return 0;
}
#else
#error "此 compiler-rt 修正仅适用于已验证的 ARM 浮点后端"
#endif
