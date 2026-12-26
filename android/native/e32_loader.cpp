#include "e32_loader.h"
#include "e32_files.h"

#include <algorithm>
#include <errno.h>
#include <limits>
#include <malloc.h>
#include <new>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <typeinfo>
#include <unistd.h>

void port_log(const char *format, ...);

// 类型名和继承关系与官方 e32base.h 一致，只提供已核实的基础类 ABI。
class CBase {
public:
    virtual ~CBase();
protected:
    virtual int Extension_(unsigned, void *&, void *);
};

class CActive : public CBase {
public:
    ~CActive() override = default;
protected:
    virtual void DoCancel() = 0;
    virtual void RunL() = 0;
    virtual int RunError(int error) { return error; }
    int Extension_(unsigned, void *&, void *) override { return -47; }
};

CBase::~CBase() = default;
int CBase::Extension_(unsigned, void *&, void *) { return -47; }

extern "C" {
void e32_abi_fmul() asm("__aeabi_fmul");
void e32_abi_i2f() asm("__aeabi_i2f");
void e32_abi_f2iz() asm("__aeabi_f2iz");
void e32_abi_dmul() asm("__aeabi_dmul");
void e32_abi_fcmpeq() asm("__aeabi_fcmpeq");
void e32_abi_fdiv() asm("__aeabi_fdiv");
void e32_abi_dadd() asm("__aeabi_dadd");
void e32_abi_i2d() asm("__aeabi_i2d");
void e32_abi_d2iz() asm("__aeabi_d2iz");
void e32_abi_idivmod() asm("__aeabi_idivmod");
void e32_abi_uidivmod() asm("__aeabi_uidivmod");
void e32_abi_begin_catch() asm("__cxa_begin_catch");
void e32_abi_end_catch() asm("__cxa_end_catch");
void e32_abi_begin_cleanup() asm("__cxa_begin_cleanup");
void e32_abi_end_cleanup() asm("__cxa_end_cleanup");
void e32_abi_call_unexpected() asm("__cxa_call_unexpected");
void e32_abi_vrs_get() asm("_Unwind_VRS_Get");
void e32_abi_vrs_set() asm("_Unwind_VRS_Set");
void e32_abi_vrs_pop() asm("_Unwind_VRS_Pop");
void e32_cbase_destruct() asm("_ZN5CBaseD2Ev");
void e32_cbase_extension() asm("_ZN5CBase10Extension_EjRPvS0_");
extern const unsigned char e32_class_info_vtable[] asm("_ZTVN10__cxxabiv117__class_type_infoE");
extern const unsigned char e32_si_info_vtable[] asm("_ZTVN10__cxxabiv120__si_class_type_infoE");
extern const unsigned char e32_vmi_info_vtable[] asm("_ZTVN10__cxxabiv121__vmi_class_type_infoE");
extern const unsigned char e32_cbase_vtable[] asm("_ZTV5CBase");
}

namespace {

constexpr uint32_t kHeaderBytes = 156;
constexpr uint32_t kCodeBytes = 1881784;
constexpr uint32_t kOriginalCodeBase = 0x8000;
constexpr uint32_t kEntryOffset = 0x148004;
constexpr uint32_t kImageUid = 0xea6aeee1;
constexpr size_t kMaximumImageBytes = 8 * 1024 * 1024;
constexpr size_t kGuardStride = 65536;
constexpr size_t kThunkBytes = 24;

bool within(size_t offset, size_t length, size_t size) {
    return offset <= size && length <= size - offset;
}

uint16_t read16(const uint8_t *bytes) {
    return static_cast<uint16_t>(bytes[0]) | static_cast<uint16_t>(bytes[1]) << 8;
}

uint32_t read32(const uint8_t *bytes) {
    return static_cast<uint32_t>(bytes[0]) | static_cast<uint32_t>(bytes[1]) << 8 |
           static_cast<uint32_t>(bytes[2]) << 16 | static_cast<uint32_t>(bytes[3]) << 24;
}

void write32(uint8_t *bytes, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(value >> (i * 8));
}

size_t round_pages(size_t length, size_t page_size) {
    return (length + page_size - 1) & ~(page_size - 1);
}

uint32_t header_crc(const std::vector<uint8_t> &file) {
    uint32_t crc = 0;
    for (size_t i = 0; i < kHeaderBytes; ++i) {
        // E32 在计算 CRC 时把本字段临时设为 KImageCrcInitialiser。
        uint8_t value = file[i];
        if (i >= 0x14 && i < 0x18) value = static_cast<uint8_t>(0xc90fdaa2u >> ((i - 0x14) * 8));
        crc ^= value;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
    }
    return crc;
}

[[noreturn]] void unresolved_import(const tiandidao_e32::ImportSite *site, uintptr_t caller) {
    port_log("E32 未实现函数实际被调用: %s ordinal=%u caller=%08x",
             site->library.c_str(), static_cast<unsigned>(site->ordinal),
             static_cast<unsigned>(caller));
    abort();
}

[[noreturn]] void runtime_failure(const char *operation) {
    port_log("E32 运行时约束失败: %s caller=%p", operation, __builtin_return_address(0));
    abort();
}

const uint8_t *descriptor_data(const void *descriptor) {
    if (!descriptor) runtime_failure("描述符指针为空");
    const auto *words = static_cast<const uint32_t *>(descriptor);
    switch (words[0] >> 28) {
    case 0: return reinterpret_cast<const uint8_t *>(words + 1);
    case 1: return reinterpret_cast<const uint8_t *>(words[1]);
    case 2: return reinterpret_cast<const uint8_t *>(words[2]);
    case 3: return reinterpret_cast<const uint8_t *>(words + 2);
    case 4: return reinterpret_cast<const uint8_t *>(words[2]) + 4;
    default: runtime_failure("描述符类型无效");
    }
}

uint32_t descriptor_length(const void *descriptor) {
    if (!descriptor) runtime_failure("描述符指针为空");
    return *static_cast<const uint32_t *>(descriptor) & 0x0fffffffu;
}

void descriptor_set_length(void *descriptor, int length) {
    if (!descriptor || length < 0) runtime_failure("描述符长度无效");
    auto *words = static_cast<uint32_t *>(descriptor);
    unsigned type = words[0] >> 28;
    if ((type != 2 && type != 3 && type != 4) || static_cast<uint32_t>(length) > words[1]) {
        runtime_failure("描述符写入超过容量或目标不可修改");
    }
    words[0] = (type << 28) | static_cast<uint32_t>(length);
    if (type == 4) *reinterpret_cast<uint32_t *>(words[2]) = static_cast<uint32_t>(length);
}

void *allocate(int bytes) {
    if (bytes < 0) runtime_failure("负数堆分配长度");
    return malloc(static_cast<size_t>(bytes));
}

void *allocate_zeroed(int bytes) {
    if (bytes < 0) runtime_failure("负数清零分配长度");
    return calloc(1, static_cast<size_t>(bytes));
}

void *allocate_leaving(int bytes) {
    void *result = allocate(bytes);
    if (!result) runtime_failure("AllocL 内存不足，尚未实现 Symbian Leave 异常");
    return result;
}

void *allocate_zeroed_leaving(int bytes) {
    void *result = allocate_zeroed(bytes);
    if (!result) runtime_failure("AllocZL 内存不足，尚未实现 Symbian Leave 异常");
    return result;
}

void *reallocate(void *original, int bytes, int mode) {
    if (bytes < 0 || (mode & ~3)) runtime_failure("ReAlloc 长度或模式无效");
    if (original && bytes && ((mode & 1) || !(mode & 2))) {
        size_t capacity = malloc_usable_size(original);
        if (static_cast<size_t>(bytes) <= capacity) return original;
        if (mode & 1) return nullptr;
    }
    return realloc(original, static_cast<size_t>(bytes));
}

void clear_memory(void *target, unsigned bytes) { memset(target, 0, bytes); }

void *move_words(void *target, const void *source, unsigned bytes) {
    if ((reinterpret_cast<uintptr_t>(target) | reinterpret_cast<uintptr_t>(source) | bytes) & 3) {
        runtime_failure("wordmove 地址或字节数未按四字节对齐");
    }
    return memmove(target, source, bytes);
}

int compare_memory(const void *left, int left_size, const void *right, int right_size) {
    if (left_size < 0 || right_size < 0) runtime_failure("memcompare 长度为负");
    int result = memcmp(left, right, static_cast<size_t>(std::min(left_size, right_size)));
    return result ? result : (left_size > right_size) - (left_size < right_size);
}

void leave_if_error(int error) {
    if (error < 0) {
        port_log("E32 User::LeaveIfError 触发: %d", error);
        runtime_failure("Symbian Leave 异常边界尚未实现");
    }
}

void sleep_microseconds(int microseconds) {
    if (microseconds < 0) runtime_failure("User::After 间隔为负");
    timespec interval{microseconds / 1000000, (microseconds % 1000000) * 1000L};
    while (nanosleep(&interval, &interval) && errno == EINTR) {}
}

constexpr int64_t kSymbianUnixEpochMicroseconds = 62168256000000000LL;
constexpr int64_t kMicrosecondsPerDay = 86400000000LL;

// 布局依据官方 e32std.h，月份和日期从零计数，ARM 以隐藏 r0 指针返回。
struct SymbianDateTime {
    int32_t year;
    int32_t month;
    int32_t day;
    int32_t hour;
    int32_t minute;
    int32_t second;
    int32_t microsecond;
};
static_assert(sizeof(SymbianDateTime) == 28, "TDateTime 必须保持七个 TInt 的 ABI");

int64_t symbian_year_start(int64_t year) {
    // 官方 us_time.cpp 的历法在 1600 年以前每四年置闰，包括零年。
    int64_t leap_days;
    if (year <= 0) leap_days = year / 4;
    else if (year <= 1600) leap_days = 1 + (year - 1) / 4;
    else {
        const int64_t completed = year - 1601;
        leap_days = 401 + completed / 4 - completed / 100 + completed / 400;
    }
    return year * 365 + leap_days;
}

void home_time(void *self) {
    if (!self) runtime_failure("TTime::HomeTime 目标为空");
    timespec now{};
    if (clock_gettime(CLOCK_REALTIME, &now)) runtime_failure("读取实时时钟失败");
    tm local{};
    if (!localtime_r(&now.tv_sec, &local)) runtime_failure("读取本地时区失败");
    // HomeTime 在 UTC 的 Symbian 微秒值上加当前偏移，包含夏令时。
    const int64_t value = kSymbianUnixEpochMicroseconds +
        (static_cast<int64_t>(now.tv_sec) + local.tm_gmtoff) * 1000000LL + now.tv_nsec / 1000;
    memcpy(self, &value, sizeof(value));
}

SymbianDateTime date_time(const void *self) {
    if (!self) runtime_failure("TTime::DateTime 源为空");
    int64_t value;
    memcpy(&value, self, sizeof(value));
    int64_t days = value / kMicrosecondsPerDay;
    int64_t remainder = value % kMicrosecondsPerDay;
    if (remainder < 0) {
        --days;
        remainder += kMicrosecondsPerDay;
    }
    int64_t year = days * 4 / 1461;
    while (days < symbian_year_start(year)) --year;
    while (days >= symbian_year_start(year + 1)) ++year;
    int64_t day = days - symbian_year_start(year);
    const bool leap = year % 4 == 0 && (year <= 1600 || year % 100 != 0 || year % 400 == 0);
    static const int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int month = 0;
    for (; month < 11; ++month) {
        const int length = month_days[month] + (month == 1 && leap);
        if (day < length) break;
        day -= length;
    }
    SymbianDateTime result{};
    result.year = static_cast<int32_t>(year);
    result.month = month;
    result.day = static_cast<int32_t>(day);
    result.hour = static_cast<int32_t>(remainder / 3600000000LL);
    remainder %= 3600000000LL;
    result.minute = static_cast<int32_t>(remainder / 60000000LL);
    remainder %= 60000000LL;
    result.second = static_cast<int32_t>(remainder / 1000000LL);
    result.microsecond = static_cast<int32_t>(remainder % 1000000LL);
    return result;
}

[[noreturn]] void thread_exit(int result) {
    pthread_exit(reinterpret_cast<void *>(static_cast<intptr_t>(result)));
}

[[noreturn]] void invariant() { runtime_failure("User::Invariant"); }
[[noreturn]] void pure_virtual() { runtime_failure("原程序调用了纯虚函数"); }

void *construct_pointer(void *self, void *buffer, int length, int maximum) {
    if (length < 0 || maximum < length) runtime_failure("TPtr8 构造参数无效");
    auto *words = static_cast<uint32_t *>(self);
    words[0] = 0x20000000u | static_cast<uint32_t>(length);
    words[1] = static_cast<uint32_t>(maximum);
    words[2] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(buffer));
    return self;
}

void *construct_const_pointer(void *self, const void *buffer, int length) {
    if (length < 0) runtime_failure("TPtrC 长度为负");
    auto *words = static_cast<uint32_t *>(self);
    words[0] = 0x10000000u | static_cast<uint32_t>(length);
    words[1] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(buffer));
    return self;
}

void *construct_empty_const_pointer(void *self) { return construct_const_pointer(self, nullptr, 0); }

void *construct_const_pointer16z(void *self, const uint16_t *buffer) {
    if (!buffer) runtime_failure("TPtrC16 零结尾字符串为空");
    size_t length = 0;
    while (buffer[length]) {
        if (++length > 0xfffff) runtime_failure("TPtrC16 字符串缺少终止符");
    }
    return construct_const_pointer(self, buffer, static_cast<int>(length));
}

void *construct_buffer(void *self, int length, int maximum) {
    if (length < 0 || maximum < length) runtime_failure("TBufBase 长度或容量无效");
    auto *words = static_cast<uint32_t *>(self);
    words[0] = 0x30000000u | static_cast<uint32_t>(length);
    words[1] = static_cast<uint32_t>(maximum);
    return self;
}

void *construct_empty_buffer(void *self, int maximum) { return construct_buffer(self, 0, maximum); }

void *construct_buffer16(void *self, const uint16_t *source, int maximum) {
    if (!source || maximum < 0) runtime_failure("TBufBase16 构造参数无效");
    int length = 0;
    while (source[length]) {
        if (length >= maximum) runtime_failure("TBufBase16 字符串超过容量");
        ++length;
    }
    construct_buffer(self, length, maximum);
    memcpy(static_cast<uint32_t *>(self) + 2, source, static_cast<size_t>(length) * 2);
    return self;
}

void copy_descriptor8(void *self, const uint8_t *source, int length) {
    descriptor_set_length(self, length);
    if (length) memmove(const_cast<uint8_t *>(descriptor_data(self)), source, static_cast<size_t>(length));
}

void zero_descriptor8(void *self) { descriptor_set_length(self, 0); }

int find_descriptor16(const void *self, const void *needle) {
    uint32_t length = descriptor_length(self);
    uint32_t wanted = descriptor_length(needle);
    if (!wanted) return 0;
    if (wanted > length) return -1;
    const auto *haystack = reinterpret_cast<const uint16_t *>(descriptor_data(self));
    const auto *pattern = reinterpret_cast<const uint16_t *>(descriptor_data(needle));
    for (uint32_t index = 0; index <= length - wanted; ++index) {
        if (!memcmp(haystack + index, pattern, wanted * 2u)) return static_cast<int>(index);
    }
    return -1;
}

void *new_heap_descriptor(int maximum) {
    if (maximum < 0 || maximum > 0x0ffffffb) runtime_failure("HBufC8 容量超出描述符范围");
    void *buffer = allocate_leaving(maximum + 4);
    *static_cast<uint32_t *>(buffer) = 0;
    return buffer;
}

struct ModifiablePointer8 {
    uint32_t length_type;
    uint32_t maximum;
    void *buffer;
};

ModifiablePointer8 heap_descriptor_view(void *self) {
    if (!self || (*static_cast<uint32_t *>(self) >> 28) != 0) runtime_failure("HBufC8 头无效");
    size_t capacity = malloc_usable_size(self);
    uint32_t length = descriptor_length(self);
    if (capacity < 4 || capacity - 4 < length || capacity - 4 > 0x0fffffff) {
        runtime_failure("HBufC8 堆容量与长度不符");
    }
    return {0x40000000u | length, static_cast<uint32_t>(capacity - 4), self};
}

void *allocate_descriptor_copy(const void *self) {
    uint32_t length = descriptor_length(self);
    void *buffer = malloc(static_cast<size_t>(length) + 4);
    if (!buffer) return nullptr;
    *static_cast<uint32_t *>(buffer) = length;
    if (length) memcpy(static_cast<uint8_t *>(buffer) + 4, descriptor_data(self), length);
    return buffer;
}

int active_run_error(void *, int error) { return error; }

void close_handle(void *object) {
    if (!e32_close_file_handle(object)) runtime_failure("RHandleBase::Close 尚不认识该句柄类别");
}

struct OrdinalBinding {
    uint16_t ordinal;
    uintptr_t target;
};

uintptr_t find_binding(const OrdinalBinding *bindings, size_t count, uint16_t ordinal) {
    for (size_t i = 0; i < count; ++i) {
        if (bindings[i].ordinal == ordinal) return bindings[i].target;
    }
    return 0;
}

} // namespace

namespace tiandidao_e32 {

uintptr_t resolve_basic_import(const char *library, uint16_t ordinal, void *) {
    if (!library) return 0;
    std::string name(library);
    name.resize(name.find_first_of("{.") == std::string::npos ? name.size() : name.find_first_of("{."));
    for (char &letter : name) if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
#define BIND(number, function) {number, reinterpret_cast<uintptr_t>(function)}
    if (name == "dfpaeabi") {
        static const OrdinalBinding bindings[] = {
            BIND(37, e32_abi_fmul), BIND(42, e32_abi_i2f), BIND(25, e32_abi_f2iz),
            BIND(20, e32_abi_dmul), BIND(30, e32_abi_fcmpeq), BIND(36, e32_abi_fdiv),
            BIND(12, e32_abi_dadd), BIND(41, e32_abi_i2d), BIND(8, e32_abi_d2iz),
        };
        return find_binding(bindings, sizeof(bindings) / sizeof(bindings[0]), ordinal);
    }
    if (name == "drtaeabi") {
        static const OrdinalBinding bindings[] = {
            BIND(127, e32_si_info_vtable), BIND(123, e32_class_info_vtable), BIND(128, e32_vmi_info_vtable),
            BIND(189, pure_virtual), BIND(221, abort), BIND(135, e32_abi_idivmod), BIND(155, e32_abi_uidivmod),
            BIND(180, e32_abi_begin_catch), BIND(183, e32_abi_end_catch),
            BIND(181, e32_abi_begin_cleanup), BIND(184, e32_abi_end_cleanup),
            BIND(182, e32_abi_call_unexpected), BIND(218, e32_abi_vrs_get),
            BIND(220, e32_abi_vrs_set), BIND(219, e32_abi_vrs_pop),
        };
        return find_binding(bindings, sizeof(bindings) / sizeof(bindings[0]), ordinal);
    }
    if (name == "scppnwdl") {
        switch (ordinal) {
        case 5: return reinterpret_cast<uintptr_t>(static_cast<void *(*)(size_t)>(::operator new[]));
        case 1: return reinterpret_cast<uintptr_t>(static_cast<void (*)(void *)>(::operator delete[]));
        case 3: return reinterpret_cast<uintptr_t>(static_cast<void (*)(void *)>(::operator delete));
        case 7: return reinterpret_cast<uintptr_t>(static_cast<void *(*)(size_t)>(::operator new));
        default: return 0;
        }
    }
    if (name == "euser") {
        static const OrdinalBinding bindings[] = {
            BIND(1951, clear_memory), BIND(1952, compare_memory), BIND(1953, memcpy),
            BIND(1954, memmove), BIND(1955, memset), BIND(1956, move_words),
            BIND(646, allocate), BIND(644, free), BIND(656, reallocate),
            BIND(651, allocate_leaving), BIND(652, allocate_zeroed), BIND(654, allocate_zeroed_leaving),
            BIND(593, leave_if_error), BIND(645, sleep_microseconds), BIND(641, thread_exit), BIND(669, invariant),
            BIND(120, close_handle),
            BIND(859, home_time), BIND(1679, date_time),
            BIND(819, construct_pointer), BIND(816, construct_pointer),
            BIND(1033, construct_const_pointer), BIND(1170, construct_const_pointer),
            BIND(1035, construct_empty_const_pointer), BIND(1169, construct_const_pointer16z),
            BIND(1472, construct_empty_buffer), BIND(85, construct_empty_buffer),
            BIND(1473, construct_buffer), BIND(83, construct_buffer16),
            BIND(1719, descriptor_data), BIND(1807, descriptor_data),
            BIND(743, copy_descriptor8), BIND(752, zero_descriptor8), BIND(1809, find_descriptor16),
            BIND(893, new_heap_descriptor), BIND(891, heap_descriptor_view), BIND(1722, allocate_descriptor_copy),
            BIND(1359, e32_cbase_vtable), BIND(2126, e32_cbase_destruct),
            BIND(2123, e32_cbase_extension), BIND(2128, e32_cbase_extension), BIND(1089, active_run_error),
            BIND(2132, &typeid(CBase)), BIND(1901, &typeid(CActive)),
        };
        return find_binding(bindings, sizeof(bindings) / sizeof(bindings[0]), ordinal);
    }
#undef BIND
    return 0;
}

Image::~Image() { unload(); }

bool Image::fail(const std::string &message) {
    error_ = message;
    port_log("E32 加载失败: %s", error_.c_str());
    unload();
    return false;
}

void Image::unload() {
    if (code_) munmap(code_, code_mapping_size_);
    if (thunks_) munmap(thunks_, thunk_mapping_size_);
    if (guards_) munmap(guards_, guard_mapping_size_);
    code_ = nullptr;
    thunks_ = nullptr;
    guards_ = nullptr;
    code_mapping_size_ = 0;
    thunk_mapping_size_ = 0;
    guard_mapping_size_ = 0;
    code_size_ = 0;
    code_base_ = 0;
    entry_offset_ = 0;
    relocation_count_ = 0;
    resolved_import_count_ = 0;
    sealed_ = false;
    imports_.clear();
}

bool Image::load(const char *path, ImportResolver resolver, void *context, MissingImports missing) {
    static_assert(sizeof(void *) == 4, "原 E32 机器码后端需要 32 位 ARM 进程");
    unload();
    error_.clear();
    FILE *stream = fopen(path, "rb");
    if (!stream) return fail("无法读取原程序文件");
    if (fseek(stream, 0, SEEK_END) != 0) {
        fclose(stream);
        return fail("无法确定原程序长度");
    }
    long length = ftell(stream);
    if (length < static_cast<long>(kHeaderBytes) || static_cast<size_t>(length) > kMaximumImageBytes ||
        fseek(stream, 0, SEEK_SET) != 0) {
        fclose(stream);
        return fail("原程序长度无效");
    }
    std::vector<uint8_t> file;
    try {
        file.resize(static_cast<size_t>(length));
    } catch (const std::bad_alloc &) {
        fclose(stream);
        return fail("分配原程序读取缓冲失败");
    }
    size_t obtained = fread(file.data(), 1, file.size(), stream);
    fclose(stream);
    if (obtained != file.size()) return fail("原程序读取不完整");
    if (memcmp(file.data() + 16, "EPOC", 4) || read32(file.data()) != 0x1000007a ||
        read32(file.data() + 8) != kImageUid || read32(file.data() + 0x1c) != 0) {
        return fail("仅支持已验证解压并重算头校验的天地道 E32 镜像");
    }
    if (read32(file.data() + 0x14) != header_crc(file)) return fail("原程序头 CRC32 不匹配");
    uint32_t flags = read32(file.data() + 0x2c);
    uint32_t code_file_offset = read32(file.data() + 0x64);
    code_size_ = read32(file.data() + 0x30);
    code_base_ = read32(file.data() + 0x4c);
    entry_offset_ = read32(file.data() + 0x48);
    if (((flags >> 24) & 15) != 2 || ((flags >> 28) & 15) != 1 ||
        read16(file.data() + 0x7a) != 0x2001 || code_file_offset != kHeaderBytes ||
        code_size_ != kCodeBytes || code_base_ != kOriginalCodeBase || entry_offset_ != kEntryOffset ||
        !within(code_file_offset, code_size_, file.size())) {
        return fail("原程序架构、布局或版本与分析目标不符");
    }
    if (read32(file.data() + 0x34) || read32(file.data() + 0x44) || read32(file.data() + 0x74)) {
        return fail("当前已验证的天地道版本应无独立 DATA/BSS/数据重定位节");
    }
    long page = sysconf(_SC_PAGESIZE);
    if (page < 4096 || (page & (page - 1)) || page > static_cast<long>(kGuardStride)) {
        return fail("设备页大小不受支持");
    }
    page_size_ = static_cast<size_t>(page);
    code_mapping_size_ = round_pages(code_size_, page_size_);
    void *mapping = mmap(nullptr, code_mapping_size_, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) return fail(std::string("映射代码失败: ") + strerror(errno));
    code_ = static_cast<uint8_t *>(mapping);
    memcpy(code_, file.data() + code_file_offset, code_size_);
    try {
        if (!parse_imports(file, read32(file.data() + 0x6c), read32(file.data() + 0x54), code_file_offset) ||
            !relocate(file, read32(file.data() + 0x70)) ||
            !bind_imports(resolver, context, missing)) {
            return false;
        }
    } catch (const std::bad_alloc &) {
        return fail("分配原程序元数据失败");
    }
    port_log("E32 已映射: 原址=%08x 实址=%08x bytes=%u reloc=%u imports=%u resolved=%u",
             code_base_, static_cast<unsigned>(reinterpret_cast<uintptr_t>(code_)),
             static_cast<unsigned>(code_size_), static_cast<unsigned>(relocation_count_),
             static_cast<unsigned>(imports_.size()), static_cast<unsigned>(resolved_import_count_));
    return true;
}

bool Image::parse_imports(const std::vector<uint8_t> &file, uint32_t section,
                          uint32_t dll_count, uint32_t code_file_offset) {
    if (dll_count != 21 || !within(section, 4, file.size())) return fail("导入节头无效");
    uint32_t section_size = read32(file.data() + section);
    if (section_size < 4 || !within(section, section_size, file.size())) return fail("导入节越界");
    size_t cursor = static_cast<size_t>(section) + 4;
    size_t end = static_cast<size_t>(section) + section_size;
    imports_.reserve(597);
    for (uint32_t library = 0; library < dll_count; ++library) {
        if (!within(cursor, 8, end)) return fail("DLL 导入头越界");
        uint32_t name_offset = read32(file.data() + cursor);
        uint32_t count = read32(file.data() + cursor + 4);
        cursor += 8;
        if (name_offset >= section_size || count > 597 || !within(cursor, count * 4u, end)) {
            return fail("DLL 名称或导入数量越界");
        }
        const char *name = reinterpret_cast<const char *>(file.data() + section + name_offset);
        const char *terminator = static_cast<const char *>(memchr(name, 0, section_size - name_offset));
        if (!terminator || terminator - name > 128 || terminator == name) return fail("DLL 名称无效");
        for (const char *letter = name; letter != terminator; ++letter) {
            if (static_cast<unsigned char>(*letter) < 32 || static_cast<unsigned char>(*letter) > 126) {
                return fail("DLL 名称含非法字符");
            }
        }
        for (uint32_t index = 0; index < count; ++index) {
            uint32_t site = read32(file.data() + cursor);
            cursor += 4;
            if ((site & 3) || !within(site, 4, code_size_)) return fail("导入修补地址越界或未对齐");
            uint32_t value = read32(file.data() + code_file_offset + site);
            ImportSite entry;
            entry.library.assign(name, terminator);
            entry.code_offset = site;
            entry.ordinal = static_cast<uint16_t>(value);
            entry.addend = static_cast<uint16_t>(value >> 16);
            if (!entry.ordinal) return fail("导入 ordinal 为零");
            imports_.push_back(std::move(entry));
        }
    }
    if (imports_.size() != 597) return fail("导入引用总数与目标版本不符");
    std::vector<uint32_t> sites;
    sites.reserve(imports_.size());
    for (const auto &entry : imports_) sites.push_back(entry.code_offset);
    std::sort(sites.begin(), sites.end());
    if (std::adjacent_find(sites.begin(), sites.end()) != sites.end()) return fail("同一导入地址被重复声明");
    return true;
}

bool Image::relocate(const std::vector<uint8_t> &file, uint32_t section) {
    if (!within(section, 8, file.size())) return fail("代码重定位节头越界");
    uint32_t bytes = read32(file.data() + section);
    uint32_t expected = read32(file.data() + section + 4);
    size_t cursor = static_cast<size_t>(section) + 8;
    if (expected != 5723 || !within(cursor, bytes, file.size())) return fail("代码重定位节长度或数量无效");
    size_t end = cursor + bytes;
    std::vector<uint32_t> sites;
    sites.reserve(expected);
    uint32_t delta = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(code_)) - code_base_;
    while (cursor < end) {
        if (!within(cursor, 8, end)) return fail("代码重定位块头越界");
        uint32_t page = read32(file.data() + cursor);
        uint32_t block = read32(file.data() + cursor + 4);
        if ((page & 4095) || block < 8 || (block & 3) || !within(cursor, block, end)) {
            return fail("代码重定位块布局无效");
        }
        for (size_t at = cursor + 8; at < cursor + block; at += 2) {
            uint16_t entry = read16(file.data() + at);
            if (!entry) continue;
            uint32_t site = page + (entry & 4095);
            if ((entry >> 12) != 1 || (site & 3) || !within(site, 4, code_size_)) {
                return fail("代码重定位类型、对齐或目标地址无效");
            }
            uint32_t original = read32(code_ + site);
            // 原镜像包含一处合法的代码末尾指针，因此允许等于 code_end。
            if (original < code_base_ || original > code_base_ + code_size_) {
                return fail("代码重定位原始指针超出已验证代码范围");
            }
            for (const auto &import : imports_) {
                if (site == import.code_offset) return fail("导入与重定位修补地址重叠");
            }
            sites.push_back(site);
            if (sites.size() > expected) return fail("代码重定位数量超过声明");
            write32(code_ + site, original + delta);
        }
        cursor += block;
    }
    if (sites.size() != expected) return fail("代码重定位数量不足");
    std::sort(sites.begin(), sites.end());
    if (std::adjacent_find(sites.begin(), sites.end()) != sites.end()) return fail("代码重定位地址重复");
    relocation_count_ = sites.size();
    return true;
}

bool Image::bind_imports(ImportResolver resolver, void *context, MissingImports missing) {
    size_t missing_functions = 0;
    size_t missing_data = 0;
    for (auto &entry : imports_) {
        uintptr_t target = resolver ? resolver(entry.library.c_str(), entry.ordinal, context) : 0;
        if (target) {
            if (target > std::numeric_limits<uint32_t>::max() - entry.addend) {
                return fail("导入地址与 addend 相加溢出");
            }
            entry.target = target + entry.addend;
            entry.resolved = true;
            ++resolved_import_count_;
        } else {
            if (missing == MissingImports::Reject) {
                return fail("尚未实现导入 " + entry.library + " ordinal=" + std::to_string(entry.ordinal));
            }
            if (entry.addend) ++missing_data;
            else ++missing_functions;
        }
    }
    if (missing_functions) {
        thunk_mapping_size_ = round_pages(missing_functions * kThunkBytes, page_size_);
        void *mapping = mmap(nullptr, thunk_mapping_size_, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) return fail("分配未实现函数的中止桩失败");
        thunks_ = static_cast<uint8_t *>(mapping);
    }
    if (missing_data) {
        // E32 addend 为 16 位，每个数据导入独占 64 KiB 不可访问地址区间。
        guard_mapping_size_ = missing_data * kGuardStride;
        void *mapping = mmap(nullptr, guard_mapping_size_, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapping == MAP_FAILED) return fail("保留未实现数据导入的保护地址失败");
        guards_ = static_cast<uint8_t *>(mapping);
    }
    size_t function_index = 0;
    size_t data_index = 0;
    for (auto &entry : imports_) {
        if (!entry.resolved && entry.addend) {
            entry.guard_begin = reinterpret_cast<uintptr_t>(guards_ + data_index++ * kGuardStride);
            entry.guard_end = entry.guard_begin + kGuardStride;
            entry.target = entry.guard_begin + entry.addend;
        } else if (!entry.resolved) {
            uint8_t *stub = thunks_ + function_index++ * kThunkBytes;
            // ARM 桩只报告故障，绝不会伪造返回值。BX 保留目标函数的 ARM/Thumb 状态。
            write32(stub, 0xe59f0008);      // ldr r0, [pc, #8]
            write32(stub + 4, 0xe1a0100e);  // mov r1, lr
            write32(stub + 8, 0xe59fc004);  // ldr ip, [pc, #4]
            write32(stub + 12, 0xe12fff1c); // bx ip
            write32(stub + 16, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&entry)));
            write32(stub + 20, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(unresolved_import)));
            entry.target = reinterpret_cast<uintptr_t>(stub);
        }
        write32(code_ + entry.code_offset, static_cast<uint32_t>(entry.target));
    }
    if (missing_functions || missing_data) {
        port_log("E32 诊断保护: 未实现函数引用=%u 数据引用=%u，实际使用即中止",
                 static_cast<unsigned>(missing_functions), static_cast<unsigned>(missing_data));
    }
    return true;
}

bool Image::seal() {
    if (!code_) return fail("尚未映射原程序");
    if (sealed_) return true;
    __builtin___clear_cache(reinterpret_cast<char *>(code_), reinterpret_cast<char *>(code_ + code_size_));
    if (thunks_) {
        __builtin___clear_cache(reinterpret_cast<char *>(thunks_), reinterpret_cast<char *>(thunks_ + thunk_mapping_size_));
        if (mprotect(thunks_, thunk_mapping_size_, PROT_READ | PROT_EXEC)) return fail("保护导入中止桩失败");
    }
    if (mprotect(code_, code_mapping_size_, PROT_READ | PROT_EXEC)) return fail("保护原程序代码失败");
    sealed_ = true;
    return true;
}

void *Image::address(uint32_t original, size_t length) const {
    if (!code_ || original < code_base_ || !within(original - code_base_, length, code_size_)) return nullptr;
    return code_ + (original - code_base_);
}

uintptr_t Image::entry_point() const {
    return sealed_ ? reinterpret_cast<uintptr_t>(code_) + entry_offset_ : 0;
}

bool Image::patch(uint32_t original, const void *bytes, size_t length) {
    void *target = address(original, length);
    if (sealed_ || !target || !bytes || !length) return false;
    memcpy(target, bytes, length);
    return true;
}

const ImportSite *Image::import_for_fault(uintptr_t fault) const {
    for (const auto &entry : imports_) {
        if (entry.guard_begin && fault >= entry.guard_begin && fault < entry.guard_end) return &entry;
    }
    return nullptr;
}

} // namespace tiandidao_e32

bool e32_probe_mapping(const char *path) {
    tiandidao_e32::Image image;
    if (!image.load(path, tiandidao_e32::resolve_basic_import, nullptr, tiandidao_e32::MissingImports::Trap) ||
        !image.seal()) return false;
    port_log("E32 映射验证通过: reloc=%u imports=%u entry=%08x，未执行游戏入口",
             static_cast<unsigned>(image.relocation_count()), static_cast<unsigned>(image.imports().size()),
             static_cast<unsigned>(image.entry_point()));
    return true;
}
