#include "e32_files.h"

#include <algorithm>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <map>
#include <mutex>
#include <new>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

void port_log(const char *format, ...);

namespace {

constexpr int kNone = 0;
constexpr int kNotFound = -1;
constexpr int kGeneral = -2;
constexpr int kNoMemory = -4;
constexpr int kNotSupported = -5;
constexpr int kArgument = -6;
constexpr int kBadHandle = -8;
constexpr int kOverflow = -9;
constexpr int kAlreadyExists = -11;
constexpr int kPathNotFound = -12;
constexpr int kInUse = -14;
constexpr int kAccessDenied = -21;
constexpr int kDiskFull = -26;
constexpr int kBadName = -28;
constexpr int kBadDescriptor = -38;
constexpr int kTooBig = -40;
constexpr uint32_t kLengthMask = 0x0fffffffu;
constexpr uint32_t kFileWrite = 0x200;
constexpr int64_t kUnixEpochInSymbianMicroseconds =
    (1970LL * 365 + 490) * 86400000000LL;

struct OwnedFd {
    explicit OwnedFd(int value = -1) : value(value) {}
    ~OwnedFd() { if (value >= 0) close(value); }
    OwnedFd(const OwnedFd &) = delete;
    OwnedFd &operator=(const OwnedFd &) = delete;
    int release() { int result = value; value = -1; return result; }
    void reset(int replacement) {
        if (value >= 0) close(value);
        value = replacement;
    }
    int value;
};

struct OwnedDirectory {
    explicit OwnedDirectory(DIR *value) : value(value) {}
    ~OwnedDirectory() { closedir(value); }
    DIR *value;
};

struct Session {
    void *object;
};

struct HostFile {
    int descriptor;
    uint32_t session;
    uint32_t share;
    bool writable;
    uint64_t device;
    uint64_t inode;
    std::string path;
};

std::mutex files_mutex;
std::map<uint32_t, Session> sessions;
std::map<uint32_t, HostFile> files;
uint32_t next_session = 0x65000001;
uint32_t next_file = 0x66000001;
int root_descriptor = -1;

uint32_t word(const void *object, size_t offset = 0) {
    uint32_t result;
    memcpy(&result, static_cast<const uint8_t *>(object) + offset, sizeof(result));
    return result;
}

void set_word(void *object, size_t offset, uint32_t value) {
    memcpy(static_cast<uint8_t *>(object) + offset, &value, sizeof(value));
}

int host_error(int error, bool parent = false) {
    switch (error) {
        case ENOENT: return parent ? kPathNotFound : kNotFound;
        case ENOTDIR: return kPathNotFound;
        case EEXIST: return kAlreadyExists;
        case EBADF: return kBadHandle;
        case EACCES:
        case EPERM:
        case EROFS:
        case ELOOP: return kAccessDenied;
        case ENOMEM: return kNoMemory;
        case EMFILE:
        case ENFILE: return kInUse;
        case ENOSPC:
        case EDQUOT: return kDiskFull;
        case EFBIG:
        case EOVERFLOW: return kTooBig;
        case ENAMETOOLONG: return kBadName;
        case EINVAL: return kArgument;
        default: return kGeneral;
    }
}

template <typename Operation>
int protected_call(Operation operation) noexcept {
    try {
        std::lock_guard<std::mutex> lock(files_mutex);
        return operation();
    } catch (const std::bad_alloc &) {
        return kNoMemory;
    } catch (...) {
        port_log("E32 文件兼容层捕获到未预期的宿主异常");
        return kGeneral;
    }
}

// 官方 des8.cpp/des16.cpp 的 TDesC::Ptr 分支。所有对象内指针均是 ARM32 地址。
const uint8_t *descriptor_data(const void *descriptor, uint32_t &length,
                               uint32_t &type) {
    if (!descriptor) return nullptr;
    uint32_t header = word(descriptor);
    length = header & kLengthMask;
    type = header >> 28;
    switch (type) {
        case 0: return static_cast<const uint8_t *>(descriptor) + 4;
        case 1: return reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(word(descriptor, 4)));
        case 2: return reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(word(descriptor, 8)));
        case 3: return static_cast<const uint8_t *>(descriptor) + 8;
        case 4: {
            uintptr_t buffer = word(descriptor, 8);
            return buffer ? reinterpret_cast<const uint8_t *>(buffer) + 4 : nullptr;
        }
        default: return nullptr;
    }
}

int mutable_descriptor(void *descriptor, uint8_t *&data, uint32_t &maximum) {
    uint32_t length = 0, type = 0;
    const uint8_t *view = descriptor_data(descriptor, length, type);
    if (!descriptor || type < 2 || type > 4) return kBadDescriptor;
    maximum = word(descriptor, 4);
    if (maximum > kLengthMask || length > maximum || (!view && (maximum || type == 4))) return kBadDescriptor;
    data = const_cast<uint8_t *>(view);
    return kNone;
}

void descriptor_length(void *descriptor, uint32_t length) {
    uint32_t header = word(descriptor);
    set_word(descriptor, 0, (header & ~kLengthMask) | length);
    if ((header >> 28) == 4) {
        // EBufCPtr 的指针指向 TBufC/HBufC 头，SetLength 同时更新原头部。
        void *buffer = reinterpret_cast<void *>(static_cast<uintptr_t>(word(descriptor, 8)));
        set_word(buffer, 0, length);
    }
}

void append_utf8(std::string &result, uint32_t codepoint) {
    if (codepoint < 0x80) result.push_back(static_cast<char>(codepoint));
    else if (codepoint < 0x800) {
        result.push_back(static_cast<char>(0xc0 | (codepoint >> 6)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 63)));
    } else if (codepoint < 0x10000) {
        result.push_back(static_cast<char>(0xe0 | (codepoint >> 12)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 63)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 63)));
    } else {
        result.push_back(static_cast<char>(0xf0 | (codepoint >> 18)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 63)));
        result.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 63)));
        result.push_back(static_cast<char>(0x80 | (codepoint & 63)));
    }
}

std::string ascii_lower(std::string value) {
    for (char &letter : value) {
        if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
    }
    return value;
}

int normalized_path(const void *descriptor, std::string &result) {
    uint32_t length = 0, type = 0;
    const uint8_t *data = descriptor_data(descriptor, length, type);
    if (!data || !length || length > 256 || type > 4) return kBadName;
    std::string text;
    for (uint32_t index = 0; index < length; ++index) {
        uint16_t unit;
        memcpy(&unit, data + index * 2, 2);
        uint32_t codepoint = unit;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (++index >= length) return kBadName;
            uint16_t low;
            memcpy(&low, data + index * 2, 2);
            if (low < 0xdc00 || low > 0xdfff) return kBadName;
            codepoint = 0x10000 + ((unit - 0xd800) << 10) + low - 0xdc00;
        } else if (unit >= 0xdc00 && unit <= 0xdfff) return kBadName;
        if (codepoint < 32 || codepoint == '*' || codepoint == '?' || codepoint == '<' ||
            codepoint == '>' || codepoint == '"' || codepoint == '|') return kBadName;
        append_utf8(text, codepoint == '\\' ? '/' : codepoint);
    }
    if (text.size() >= 2 && text[1] == ':') {
        unsigned char drive = static_cast<unsigned char>(text[0]);
        if (!isalpha(drive)) return kBadName;
        text.erase(0, 2);
    }
    if (text.find(':') != std::string::npos) return kBadName;
    while (!text.empty() && text.front() == '/') text.erase(0, 1);
    const std::string app_prefix = "system/apps/hellstrikerii/";
    if (ascii_lower(text).compare(0, app_prefix.size(), app_prefix) == 0) text.erase(0, app_prefix.size());
    std::vector<std::string> components;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('/', start);
        if (end == std::string::npos) end = text.size();
        std::string part = text.substr(start, end - start);
        if (part == "..") {
            if (components.empty()) return kAccessDenied;
            components.pop_back();
        } else if (!part.empty() && part != ".") {
            if (part.back() == ' ' || part.back() == '.') return kBadName;
            components.push_back(std::move(part));
        }
        if (end == text.size()) break;
        start = end + 1;
    }
    if (components.empty()) return kBadName;
    result.clear();
    for (const auto &part : components) {
        if (!result.empty()) result.push_back('/');
        result += part;
    }
    return kNone;
}

int ensure_root() {
    if (root_descriptor >= 0) return kNone;
    root_descriptor = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    return root_descriptor >= 0 ? kNone : host_error(errno, true);
}

int existing_name(int directory, const std::string &requested, bool allow_missing,
                  std::string &actual) {
    // dup 会共享目录读取偏移，反复查询将读到 EOF，因此重新打开独立目录描述符。
    int duplicate = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (duplicate < 0) return host_error(errno);
    DIR *raw_stream = fdopendir(duplicate);
    if (!raw_stream) { int error = errno; close(duplicate); return host_error(error); }
    OwnedDirectory stream(raw_stream);
    const std::string folded = ascii_lower(requested);
    bool found = false;
    bool ambiguous = false;
    int error = 0;
    while (true) {
        // 字符串分配可能改变 errno，仅检查紧邻 readdir 返回值的 errno。
        errno = 0;
        dirent *entry = readdir(stream.value);
        if (!entry) { error = errno; break; }
        if (ascii_lower(entry->d_name) == folded) {
            if (found && actual != entry->d_name) ambiguous = true;
            actual = entry->d_name;
            found = true;
        }
    }
    if (error) return host_error(error);
    if (ambiguous) return kBadName;
    if (!found && !allow_missing) return kNotFound;
    if (!found) actual = requested;
    return kNone;
}

int path_parent(const std::string &path, bool allow_missing, OwnedFd &parent,
                std::string &leaf) {
    int error = ensure_root();
    if (error) return error;
    parent.reset(dup(root_descriptor));
    if (parent.value < 0) return host_error(errno);
    size_t start = 0;
    while (true) {
        size_t slash = path.find('/', start);
        std::string part = path.substr(start, slash == std::string::npos ? slash : slash - start);
        std::string actual;
        error = existing_name(parent.value, part, slash == std::string::npos && allow_missing, actual);
        if (error) return slash == std::string::npos ? error : (error == kNotFound ? kPathNotFound : error);
        if (slash == std::string::npos) { leaf = std::move(actual); return kNone; }
        int next = openat(parent.value, actual.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (next < 0) return host_error(errno, true);
        parent.reset(next);
        start = slash + 1;
    }
}

bool immutable_resource(const std::string &path) {
    size_t slash = path.find_last_of('/');
    return ascii_lower(path.substr(slash == std::string::npos ? 0 : slash + 1)) == "res.spk";
}

bool shares_conflict(uint32_t share_a, bool write_a, uint32_t share_b, bool write_b) {
    if (share_a == 0 || share_b == 0) return true;
    if (share_a == 1 && (write_b || share_b == 2)) return true;
    if (share_b == 1 && (write_a || share_a == 2)) return true;
    return false;
}

HostFile *find_file(const void *object) {
    if (!object) return nullptr;
    auto found = files.find(word(object, 4));
    if (found == files.end() || found->second.session != word(object)) return nullptr;
    if (!sessions.count(found->second.session)) return nullptr;
    return &found->second;
}

int file_open(void *object, void *fs, const void *name, uint32_t mode, int operation) {
    if (!object || !fs) return kBadHandle;
    uint32_t session = word(fs);
    if (!sessions.count(session)) return kBadHandle;
    if (find_file(object)) return kInUse;
    if (mode & ~(kFileWrite | 3u)) {
        port_log("E32 文件打开模式暂不支持 mode=%08x", mode);
        return kNotSupported;
    }
    uint32_t share = mode & 3;
    bool writable = operation != 0 || (mode & kFileWrite);
    if (share == 1 && writable) return kArgument;
    std::string path;
    int error = normalized_path(name, path);
    if (error) return error;
    if (writable && immutable_resource(path)) return kAccessDenied;
    OwnedFd parent;
    std::string leaf;
    error = path_parent(path, operation != 0, parent, leaf);
    if (error) return error;
    int flags = (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW;
    if (operation == 1) flags |= O_CREAT | O_EXCL;
    if (operation == 2) flags |= O_CREAT;
    OwnedFd descriptor(openat(parent.value, leaf.c_str(), flags, 0600));
    if (descriptor.value < 0) return host_error(errno);
    struct stat status;
    if (fstat(descriptor.value, &status)) return host_error(errno);
    if (!S_ISREG(status.st_mode)) return kNotSupported;
    if (status.st_size > INT32_MAX) return kTooBig;
    for (const auto &entry : files) {
        const HostFile &other = entry.second;
        if (other.device == status.st_dev && other.inode == status.st_ino &&
            shares_conflict(other.share, other.writable, share, writable)) return kInUse;
    }
    if (next_file >= 0x67000000) return kTooBig;
    uint32_t handle = next_file++;
    files.emplace(handle, HostFile{descriptor.value, session, share, writable, status.st_dev, status.st_ino, path});
    if (operation == 2 && ftruncate(descriptor.value, 0)) {
        int result = host_error(errno);
        files.erase(handle);
        return result;
    }
    descriptor.release();
    // 官方 RSubSessionBase 正好由 4 字节 iSession 和 4 字节 iSubSessionHandle 构成。
    set_word(object, 0, session);
    set_word(object, 4, handle);
    port_log("E32 RFile 打开 path=%s operation=%d mode=%08x", path.c_str(), operation, mode);
    return kNone;
}

int fs_connect(void *object, int slots) noexcept {
    return protected_call([&] {
        if (!object || slots < -1) return kArgument;
        if (sessions.count(word(object))) return kAlreadyExists;
        int error = ensure_root();
        if (error) return error;
        if (next_session >= 0x66000000) return kTooBig;
        uint32_t handle = next_session++;
        sessions.emplace(handle, Session{object});
        set_word(object, 0, handle);
        return kNone;
    });
}

int file_open_existing(void *object, void *fs, const void *name, uint32_t mode) noexcept {
    return protected_call([&] { return file_open(object, fs, name, mode, 0); });
}

int file_create(void *object, void *fs, const void *name, uint32_t mode) noexcept {
    return protected_call([&] { return file_open(object, fs, name, mode, 1); });
}

int file_replace(void *object, void *fs, const void *name, uint32_t mode) noexcept {
    return protected_call([&] { return file_open(object, fs, name, mode, 2); });
}

int complete_with_app_path(void *descriptor) noexcept {
    return protected_call([&] {
        // 官方 AVKON ordinal14 通过 TParse::Set 从应用完整文件名继承 drive/path。
        // SIS 将本程序安装到 sys/bin，Android 宿主将该安装位置挂载到虚拟 C 盘。
        if (root_descriptor < 0) return kNotSupported;
        uint8_t *target = nullptr;
        uint32_t maximum = 0;
        int error = mutable_descriptor(descriptor, target, maximum);
        if (error) return error;
        uint32_t length = word(descriptor) & kLengthMask;
        if (length > 256) return kBadName;
        std::u16string input;
        input.resize(length);
        if (length) memcpy(&input[0], target, length * 2);
        for (char16_t letter : input) {
            if (letter < 32 || letter == u'/' || letter == u'<' || letter == u'>' ||
                letter == u'"' || letter == u'|') return kBadName;
        }
        std::u16string drive = u"C:";
        size_t start = 0;
        if (input.size() >= 2 && input[1] == u':') {
            char16_t letter = input[0];
            if (letter >= u'a' && letter <= u'z') letter -= u'a' - u'A';
            if (letter < u'A' || letter > u'Z') return kBadName;
            drive[0] = letter;
            start = 2;
        }
        if (input.find(u':', start) != std::u16string::npos) return kBadName;
        std::u16string tail = input.substr(start);
        // 当前原程序传入裸文件名。另支持官方示例中的根路径及已完成绝对路径。
        if (!tail.empty() && tail.front() != u'\\' && tail.find(u'\\') != std::u16string::npos) return kNotSupported;
        std::u16string completed = drive;
        if (tail.empty() || tail.front() != u'\\') completed += u"\\sys\\bin\\";
        completed += tail;
        if (completed.size() > 256) return kBadName;
        if (completed.size() > maximum) return kOverflow;
        if (!completed.empty()) memcpy(target, completed.data(), completed.size() * 2);
        descriptor_length(descriptor, completed.size());
        return kNone;
    });
}

void file_close(void *object) noexcept {
    protected_call([&] {
        if (!object) return kBadHandle;
        uint32_t handle = word(object, 4);
        auto found = files.find(handle);
        if (found != files.end() && found->second.session == word(object)) {
            if (close(found->second.descriptor)) port_log("E32 RFile::Close 宿主错误 errno=%d", errno);
            files.erase(found);
        } else if (handle) port_log("E32 RFile::Close 无效句柄 %08x", handle);
        set_word(object, 4, 0);
        return kNone;
    });
}

int file_read(const void *object, void *descriptor, int requested) noexcept {
    return protected_call([&] {
        uint8_t *target = nullptr;
        uint32_t maximum = 0;
        int error = mutable_descriptor(descriptor, target, maximum);
        if (error) return error;
        if (requested < 0) return kArgument;
        if (static_cast<uint32_t>(requested) > maximum) return kOverflow;
        // 官方同步 Read(0) 仅清空描述符，不向文件服务器发送请求。
        if (!requested) { descriptor_length(descriptor, 0); return kNone; }
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        size_t obtained = 0;
        while (obtained < static_cast<size_t>(requested)) {
            ssize_t count = read(file->descriptor, target + obtained, requested - obtained);
            if (count < 0) {
                if (errno == EINTR) continue;
                descriptor_length(descriptor, obtained);
                return host_error(errno);
            }
            if (!count) break;
            obtained += count;
        }
        descriptor_length(descriptor, obtained);
        return kNone;
    });
}

int file_write(void *object, const void *descriptor, int requested) noexcept {
    return protected_call([&] {
        if (requested < 0) return kArgument;
        uint32_t length = 0, type = 0;
        const uint8_t *source = descriptor_data(descriptor, length, type);
        if (!descriptor || type > 4 || (!source && requested)) return kBadDescriptor;
        if (static_cast<uint32_t>(requested) > length) return kArgument;
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        if (!file->writable) return kAccessDenied;
        off_t position = lseek(file->descriptor, 0, SEEK_CUR);
        if (position < 0) return host_error(errno);
        if (position > INT32_MAX - static_cast<int64_t>(requested)) return kTooBig;
        size_t written = 0;
        while (written < static_cast<size_t>(requested)) {
            ssize_t count = write(file->descriptor, source + written, requested - written);
            if (count < 0) {
                if (errno == EINTR) continue;
                return host_error(errno);
            }
            if (!count) return kGeneral;
            written += count;
        }
        return kNone;
    });
}

int file_size(const void *object, int32_t *size) noexcept {
    return protected_call([&] {
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        if (!size) return kArgument;
        struct stat status;
        if (fstat(file->descriptor, &status)) return host_error(errno);
        if (status.st_size < 0 || status.st_size > INT32_MAX) return kTooBig;
        *size = static_cast<int32_t>(status.st_size);
        return kNone;
    });
}

int file_seek(const void *object, int mode, int32_t *position) noexcept {
    return protected_call([&] {
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        if (!position) return kArgument;
        // ESeekAddress 仅适用于 XIP ROM，本后端的普通文件显式拒绝。
        if (!mode) return kNotSupported;
        if (mode < 1 || mode > 3) return kArgument;
        int64_t result = *position;
        if (mode == 1 && result < 0) return kArgument;
        if (mode != 1) {
            struct stat status;
            if (fstat(file->descriptor, &status)) return host_error(errno);
            if (status.st_size > INT32_MAX) return kTooBig;
            off_t current = lseek(file->descriptor, 0, SEEK_CUR);
            if (current < 0) return host_error(errno);
            result += mode == 2 ? current : status.st_size;
            result = std::max<int64_t>(0, std::min<int64_t>(result, status.st_size));
        }
        if (result > INT32_MAX) return kTooBig;
        if (lseek(file->descriptor, static_cast<off_t>(result), SEEK_SET) < 0) return host_error(errno);
        *position = static_cast<int32_t>(result);
        return kNone;
    });
}

int file_flush(void *object) noexcept {
    return protected_call([&] {
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        if (!file->writable) return kNone;
        int result;
        do { result = fsync(file->descriptor); } while (result && errno == EINTR);
        return result ? host_error(errno) : kNone;
    });
}

int file_modified(const void *object, void *time) noexcept {
    return protected_call([&] {
        HostFile *file = find_file(object);
        if (!file) return kBadHandle;
        if (!time) return kArgument;
        struct stat status;
        if (fstat(file->descriptor, &status)) return host_error(errno);
        int64_t seconds = status.st_mtim.tv_sec;
        if (seconds > (INT64_MAX - kUnixEpochInSymbianMicroseconds) / 1000000 ||
            seconds < (INT64_MIN + kUnixEpochInSymbianMicroseconds) / 1000000) return kOverflow;
        int64_t value = kUnixEpochInSymbianMicroseconds + seconds * 1000000 + status.st_mtim.tv_nsec / 1000;
        memcpy(time, &value, sizeof(value));
        return kNone;
    });
}

bool inode_open(const struct stat &status) {
    for (const auto &entry : files) {
        if (entry.second.device == status.st_dev && entry.second.inode == status.st_ino) return true;
    }
    return false;
}

int fs_delete(void *object, const void *name) noexcept {
    return protected_call([&] {
        if (!object || !sessions.count(word(object))) return kBadHandle;
        std::string path;
        int error = normalized_path(name, path);
        if (error) return error;
        if (immutable_resource(path)) return kAccessDenied;
        OwnedFd parent;
        std::string leaf;
        error = path_parent(path, false, parent, leaf);
        if (error) return error;
        struct stat status;
        if (fstatat(parent.value, leaf.c_str(), &status, AT_SYMLINK_NOFOLLOW)) return host_error(errno);
        if (!S_ISREG(status.st_mode)) return kNotSupported;
        if (inode_open(status)) return kInUse;
        return unlinkat(parent.value, leaf.c_str(), 0) ? host_error(errno) : kNone;
    });
}

int fs_rename(void *object, const void *old_name, const void *new_name) noexcept {
    return protected_call([&] {
        if (!object || !sessions.count(word(object))) return kBadHandle;
        std::string old_path, new_path;
        int error = normalized_path(old_name, old_path);
        if (error) return error;
        error = normalized_path(new_name, new_path);
        if (error) return error;
        if (immutable_resource(old_path) || immutable_resource(new_path)) return kAccessDenied;
        OwnedFd old_parent, new_parent;
        std::string old_leaf, new_leaf;
        error = path_parent(old_path, false, old_parent, old_leaf);
        if (error) return error;
        error = path_parent(new_path, true, new_parent, new_leaf);
        if (error) return error;
        struct stat status;
        if (fstatat(old_parent.value, old_leaf.c_str(), &status, AT_SYMLINK_NOFOLLOW)) return host_error(errno);
        if (!S_ISREG(status.st_mode)) return kNotSupported;
        if (inode_open(status)) return kInUse;
        if (ascii_lower(old_path) == ascii_lower(new_path)) return kNone;
        // 新内核直接使用原子的禁止覆盖重命名，避免 Android 对硬链接的安全限制。
#if defined(__NR_renameat2)
        if (syscall(__NR_renameat2, old_parent.value, old_leaf.c_str(),
                    new_parent.value, new_leaf.c_str(), 1u) == 0) return kNone;
        if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) return host_error(errno);
#endif
        // 旧内核在本模块锁与应用私有根目录内执行，同层并发无法插入目标文件。
        struct stat target_status;
        if (fstatat(new_parent.value, new_leaf.c_str(), &target_status, AT_SYMLINK_NOFOLLOW) == 0) return kAlreadyExists;
        if (errno != ENOENT) return host_error(errno);
        return renameat(old_parent.value, old_leaf.c_str(), new_parent.value, new_leaf.c_str()) ? host_error(errno) : kNone;
    });
}

bool close_session(void *object) {
    if (!object) return false;
    uint32_t handle = word(object);
    auto found = sessions.find(handle);
    if (found == sessions.end() || found->second.object != object) return false;
    for (auto file = files.begin(); file != files.end();) {
        if (file->second.session == handle) {
            close(file->second.descriptor);
            file = files.erase(file);
        } else ++file;
    }
    sessions.erase(found);
    set_word(object, 0, 0);
    return true;
}

void fs_close(void *object) noexcept {
    protected_call([&] { close_session(object); return kNone; });
}

void reset_locked() {
    for (const auto &entry : files) close(entry.second.descriptor);
    files.clear();
    sessions.clear();
    if (root_descriptor >= 0) close(root_descriptor);
    root_descriptor = -1;
}

} // namespace

bool e32_set_file_root(const char *path) {
    return protected_call([&] {
        if (!path || !*path) return kArgument;
        OwnedFd replacement(open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (replacement.value < 0) return host_error(errno, true);
        reset_locked();
        root_descriptor = replacement.release();
        port_log("E32 文件根目录已设置 %s", path);
        return kNone;
    }) == kNone;
}

void e32_reset_files() {
    protected_call([] { reset_locked(); return kNone; });
}

bool e32_close_file_handle(void *object) {
    return protected_call([&] { return close_session(object) ? 1 : 0; }) == 1;
}

uintptr_t e32_file_symbol(const char *library, uint16_t ordinal, void *context) {
    (void)context;
    if (library && !strncasecmp(library, "avkon", 5) &&
        (!library[5] || library[5] == '{' || library[5] == '.')) {
        return ordinal == 14 ? reinterpret_cast<uintptr_t>(complete_with_app_path) : 0;
    }
    if (!library || strncasecmp(library, "efsrv", 5) ||
        (library[5] && library[5] != '{' && library[5] != '.')) return 0;
    switch (ordinal) {
        case 65: return reinterpret_cast<uintptr_t>(fs_delete);
        case 66: return reinterpret_cast<uintptr_t>(fs_rename);
        case 68: return reinterpret_cast<uintptr_t>(fs_connect);
        case 93: return reinterpret_cast<uintptr_t>(file_open_existing);
        case 96: return reinterpret_cast<uintptr_t>(file_flush);
        case 99: return reinterpret_cast<uintptr_t>(file_write);
        case 105: return reinterpret_cast<uintptr_t>(file_create);
        case 108: return reinterpret_cast<uintptr_t>(file_replace);
        case 257: return reinterpret_cast<uintptr_t>(file_read);
        case 263: return reinterpret_cast<uintptr_t>(file_seek);
        case 264: return reinterpret_cast<uintptr_t>(file_size);
        case 267: return reinterpret_cast<uintptr_t>(file_modified);
        case 300: return reinterpret_cast<uintptr_t>(file_close);
        case 390: return reinterpret_cast<uintptr_t>(fs_close);
        default: return 0;
    }
}
