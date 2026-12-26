#include <jni.h>
#include <android/log.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>

extern "C" uint32_t probe_arm(uint32_t, uint32_t);
extern "C" uint32_t probe_thumb(uint32_t, uint32_t);
extern "C" const unsigned char probe_arm_end[];
extern "C" const unsigned char probe_thumb_end[];
extern "C" double __aeabi_dadd(double, double);

static int failures = 0;

static uint32_t fpscr() {
    uint32_t value;
    __asm__ volatile("vmrs %0, fpscr" : "=r"(value));
    return value;
}

static void write_fpscr(uint32_t value) {
    __asm__ volatile("vmsr fpscr, %0" : : "r"(value) : "memory");
}

static void record(const char* stage, uint32_t a, uint32_t b, uint32_t result) {
    const uint32_t status = fpscr();
    __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE",
        "%s fpscr=%08x enables=%08x sticky=%08x a=%08x b=%08x result=%08x",
        stage, status, status & 0x00009f00u, status & 0x0000009fu, a, b, result);
}

static void record_double(const char* stage, uint64_t a, uint64_t b, uint64_t result) {
    const uint32_t status = fpscr();
    __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE",
        "%s fpscr=%08x enables=%08x sticky=%08x a=%08x%08x b=%08x%08x result=%08x%08x",
        stage, status, status & 0x00009f00u, status & 0x0000009fu,
        static_cast<uint32_t>(a >> 32), static_cast<uint32_t>(a),
        static_cast<uint32_t>(b >> 32), static_cast<uint32_t>(b),
        static_cast<uint32_t>(result >> 32), static_cast<uint32_t>(result));
}

// 输入输出采用整数位模式，避免日志格式化额外进行浮点运算。
__attribute__((noinline)) static uint32_t compiled_divide(uint32_t a, uint32_t b) {
    float left, right;
    memcpy(&left, &a, sizeof(left));
    memcpy(&right, &b, sizeof(right));
    volatile float numerator = left;
    volatile float denominator = right;
    float quotient = numerator / denominator;
    uint32_t result;
    memcpy(&result, &quotient, sizeof(result));
    return result;
}

using DivideFunction = uint32_t (*)(uint32_t, uint32_t);

static void test_divide(const char* before, const char* after, DivideFunction function,
                        uint32_t expected = 0x3eaaaaabu) {
    record(before, 0x3f800000u, 0x40400000u, 0);
    const uint32_t result = function(0x3f800000u, 0x40400000u);
    record(after, 0x3f800000u, 0x40400000u, result);
    if (result != expected) {
        ++failures;
        __android_log_print(ANDROID_LOG_ERROR, "ARM_FP_PROBE",
            "CHECK divide=FAIL stage=%s expected=%08x actual=%08x", after, expected, result);
    }
}

static void test_dynamic(const char* name, DivideFunction function,
                         const unsigned char* end, bool thumb, uint32_t expected) {
    const uintptr_t start = reinterpret_cast<uintptr_t>(function) & ~uintptr_t(1);
    const size_t length = reinterpret_cast<uintptr_t>(end) - start;
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void* memory = mmap(nullptr, page, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED || length > page) {
        ++failures;
        __android_log_print(ANDROID_LOG_ERROR, "ARM_FP_PROBE",
            "DYNAMIC_ERROR name=%s mmap=%p length=%u errno=%d", name, memory,
            static_cast<unsigned>(length), errno);
        return;
    }
    memcpy(memory, reinterpret_cast<const void*>(start), length);
    __builtin___clear_cache(static_cast<char*>(memory), static_cast<char*>(memory) + length);
    if (mprotect(memory, page, PROT_READ | PROT_EXEC) != 0) {
        ++failures;
        __android_log_print(ANDROID_LOG_ERROR, "ARM_FP_PROBE", "MPROTECT_ERROR errno=%d", errno);
        munmap(memory, page);
        return;
    }
    __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE",
        "DYNAMIC_READY name=%s bytes=%u address=%p thumb=%d", name,
        static_cast<unsigned>(length), memory, thumb);
    const auto call = reinterpret_cast<DivideFunction>(reinterpret_cast<uintptr_t>(memory) | (thumb ? 1u : 0u));
    test_divide(name, "dynamic_after", call, expected);
    munmap(memory, page);
}

static void test_all_divides(uint32_t expected = 0x3eaaaaabu) {
    test_divide("compiled_before", "compiled_after", compiled_divide, expected);
    test_divide("static_arm_before", "static_arm_after", probe_arm, expected);
    test_divide("static_thumb_before", "static_thumb_after", probe_thumb, expected);
    test_dynamic("dynamic_arm_before", probe_arm, probe_arm_end, false, expected);
    test_dynamic("dynamic_thumb_before", probe_thumb, probe_thumb_end, true, expected);
}

extern "C" JNIEXPORT jstring JNICALL
Java_org_tiandidao_bridgeprobe_ProbeActivity_runProbe(JNIEnv* env, jclass, jstring value) {
    failures = 0;
    const char* mode = env->GetStringUTFChars(value, nullptr);
    __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE", "BEGIN mode=%s pid=%d", mode, getpid());
    record("entry", 0, 0, 0);
    if (strncmp(mode, "dadd", 4) == 0) {
        const uint32_t original = fpscr();
        const bool cleared = strcmp(mode, "dadd-cleared") == 0;
        const bool controls = strcmp(mode, "dadd-controls") == 0;
        if (cleared) {
            // 只清累计异常标志，保留原来的 enable 和全部控制位。
            write_fpscr(original & ~0x0000009fu);
            record("flags_cleared", 0, 0, 0);
        }
        if (controls) {
            // 单独对照 toward-zero、FZ、DN、IOE 和已有 DZC 的保持行为。
            const uint32_t seeded = (original & ~(0x0000009fu | 0x00c00000u))
                | 0x03c00000u | 0x00000100u | 0x00000002u;
            write_fpscr(seeded);
            record("controls_seeded", original, seeded, fpscr());
        }
        // 1 + 2^-54 无法用 double 精确表达，强制经过同版本 compiler-rt 的软浮点加法。
        const uint64_t left_bits = UINT64_C(0x3ff0000000000000);
        const uint64_t right_bits = UINT64_C(0x3c90000000000000);
        double left, right;
        memcpy(&left, &left_bits, sizeof(left));
        memcpy(&right, &right_bits, sizeof(right));
        record_double("dadd_before", left_bits, right_bits, 0);
        const uint32_t before = fpscr();
        const double answer = __aeabi_dadd(left, right);
        const uint32_t after = fpscr();
        uint64_t result;
        memcpy(&result, &answer, sizeof(result));
        record_double("dadd_after", left_bits, right_bits, result);
        const bool result_ok = result == left_bits;
        const bool status_ok = after == (before | 0x00000010u);
        const bool controls_ok = (after & ~0x0000009fu) == (before & ~0x0000009fu);
        if (!result_ok || !status_ok || !controls_ok) {
            ++failures;
        }
        __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE",
            "CHECK dadd_result=%d status_exact=%d controls_preserved=%d before=%08x after=%08x expected=%08x",
            result_ok, status_ok, controls_ok, before, after, before | 0x00000010u);
        test_all_divides(controls ? 0x3eaaaaaau : 0x3eaaaaabu);
        if (cleared || controls) {
            write_fpscr(original);
            record("original_restored", original, 0, 0);
        }
    } else {
        test_all_divides();
    }
    record("complete", 0, 0, 0);
    __android_log_print(ANDROID_LOG_INFO, "ARM_FP_PROBE", "COMPLETE mode=%s failures=%d", mode, failures);
    env->ReleaseStringUTFChars(value, mode);
    return env->NewStringUTF("ARM 浮点探测完成，请检查 ARM_FP_PROBE 日志。");
}
