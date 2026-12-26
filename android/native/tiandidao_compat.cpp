#include "tiandidao_compat.h"
#include "port.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

namespace {

// Hebdomad 使用 32 位 libstdc++ 的字符串布局。这里只读取它，不跨运行库传递所有权。
struct EngineString {
    const char *data;
    uint32_t length;
    char local[16];
};

struct EngineByteVector {
    unsigned char *begin;
    unsigned char *end;
    unsigned char *capacity;
};

using OriginalPayloadReader = int (*)(const EngineString *, EngineByteVector *);
OriginalPayloadReader original_payload_reader = nullptr;

struct PackEntry {
    std::string name;
    uint32_t offset;
    uint32_t size;
    int index;
};

std::mutex resource_mutex;
std::vector<PackEntry> pack_entries;
std::map<std::string, int> pack_lookup;
std::set<std::string> logged_requests;
bool pack_loaded = false;
bool pack_failed = false;

uint32_t read_u32(const unsigned char *bytes) {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

void write_u32(unsigned char *bytes, uint32_t value) {
    bytes[0] = static_cast<unsigned char>(value);
    bytes[1] = static_cast<unsigned char>(value >> 8);
    bytes[2] = static_cast<unsigned char>(value >> 16);
    bytes[3] = static_cast<unsigned char>(value >> 24);
}

std::string canonical_path(std::string path) {
    for (char &character : path) {
        if (character == '\\') character = '/';
        if (character >= 'A' && character <= 'Z') character += 'a' - 'A';
    }
    while (path.compare(0, 2, "./") == 0) path.erase(0, 2);
    while (!path.empty() && path[0] == '/') path.erase(0, 1);
    if (path.compare(0, 4, "res/") == 0) path.erase(0, 4);
    return path;
}

bool is_day_component(const std::string &component) {
    if (component.size() < 4 || component.compare(0, 3, "day") != 0) return false;
    for (size_t index = 3; index < component.size(); ++index) {
        if (component[index] < '0' || component[index] > '9') return false;
    }
    return true;
}

std::string mapped_path(const std::string &path) {
    if (path == "ui/basefont.sbn") return "common/basefont.sbn";
    if (path == "ui/system.sbn") return "common/system.sbn";
    if (path == "ui/str.sdt") return "common/str.sdt";
    if (path == "ui/state.sdt") return "common/state.sdt";
    if (path == "common/menu.sbp") return "map1/mune.sbp";
    if (path == "common/menu.spl") return "map1/mune.spl";

    if (path.compare(0, 3, "ui/") == 0 && path.size() > 7 &&
        path.compare(path.size() - 4, 4, ".sbn") == 0 &&
        is_day_component(path.substr(3, path.size() - 7))) {
        return "common/dialog.sbn";
    }

    const size_t separator = path.find('/');
    if (separator != std::string::npos && is_day_component(path.substr(0, separator))) {
        return "map1" + path.substr(separator);
    }
    return path;
}

bool load_pack_index() {
    if (pack_loaded || pack_failed) return pack_loaded;

    // 安卓入口已将工作目录切到应用私有数据目录，并以 --spk res.spk 启动原引擎。
    FILE *file = std::fopen("res.spk", "rb");
    if (!file) {
        port_log("TD_RESOURCE_INDEX cannot open res.spk");
        pack_failed = true;
        return false;
    }
    unsigned char header[2];
    const bool header_read = std::fread(header, 1, sizeof(header), file) == sizeof(header);
    const bool seek_ok = std::fseek(file, 0, SEEK_END) == 0;
    const long file_size = seek_ok ? std::ftell(file) : -1;
    const unsigned int count = static_cast<unsigned int>(header_read ?
        (static_cast<unsigned int>(header[0]) | (static_cast<unsigned int>(header[1]) << 8)) : 0);
    const uint64_t table_end = 2ULL + static_cast<uint64_t>(count) * 68ULL;
    if (!header_read || count == 0 || count > 32767 || file_size < 0 ||
        table_end > static_cast<uint64_t>(file_size) || std::fseek(file, 2, SEEK_SET) != 0) {
        port_log("TD_RESOURCE_INDEX invalid header count=%u bytes=%ld", count, file_size);
        std::fclose(file);
        pack_failed = true;
        return false;
    }

    std::vector<unsigned char> table(static_cast<size_t>(count) * 68);
    const bool table_read = std::fread(table.data(), 1, table.size(), file) == table.size();
    std::fclose(file);
    if (!table_read) {
        port_log("TD_RESOURCE_INDEX truncated table");
        pack_failed = true;
        return false;
    }

    std::vector<PackEntry> entries;
    std::map<std::string, int> lookup;
    entries.reserve(count);
    for (unsigned int index = 0; index < count; ++index) {
        const unsigned char *entry = table.data() + index * 68;
        const char *name = reinterpret_cast<const char *>(entry);
        const size_t name_length = strnlen(name, 64);
        const std::string canonical = canonical_path(std::string(name, name_length));
        const uint32_t offset = read_u32(entry + 64);
        if (canonical.empty() || canonical.find('\0') != std::string::npos ||
            canonical.find(':') != std::string::npos || canonical == ".." ||
            canonical.compare(0, 3, "../") == 0 || canonical.find("/../") != std::string::npos ||
            (canonical.size() >= 3 && canonical.compare(canonical.size() - 3, 3, "/..") == 0) ||
            offset < table_end || offset > static_cast<uint64_t>(file_size) ||
            (!entries.empty() && offset < entries.back().offset) || lookup.count(canonical) != 0) {
            port_log("TD_RESOURCE_INDEX invalid entry=%u name=%s offset=%u", index, canonical.c_str(), offset);
            pack_failed = true;
            return false;
        }
        entries.push_back({canonical, offset, 0, static_cast<int>(index)});
        lookup.emplace(canonical, static_cast<int>(index));
    }
    for (size_t index = 0; index < entries.size(); ++index) {
        const uint64_t end = index + 1 < entries.size() ? entries[index + 1].offset :
            static_cast<uint64_t>(file_size);
        entries[index].size = static_cast<uint32_t>(end - entries[index].offset);
    }
    pack_entries.swap(entries);
    pack_lookup.swap(lookup);
    pack_loaded = true;
    port_log("TD_RESOURCE_INDEX ready entries=%u bytes=%ld", count, file_size);
    return true;
}

int lookup_resource(const EngineString *request) {
    std::lock_guard<std::mutex> lock(resource_mutex);
    if (!request || !request->data || request->length > 65536) {
        port_log("TD_RESOURCE invalid engine string");
        return -1;
    }

    // 原读取器以本函数返回值访问自己的索引，因此先保留其原有初始化和文件句柄。
    const auto initialize_original_pack = reinterpret_cast<int (*)()>(0x2ed90);
    if (initialize_original_pack() == 0 || !load_pack_index()) return -1;

    const std::string raw(request->data, request->length);
    const std::string canonical = canonical_path(raw);
    auto found = pack_lookup.find(canonical);
    std::string resolved = canonical;
    if (found == pack_lookup.end()) {
        resolved = mapped_path(canonical);
        found = pack_lookup.find(resolved);
    }

    if (found == pack_lookup.end()) {
        if (logged_requests.insert(canonical).second) {
            port_log("TD_RESOURCE_MISSING request=%s candidate=%s", raw.c_str(), resolved.c_str());
        }
        return -1;
    }
    const PackEntry &entry = pack_entries[found->second];
    if (logged_requests.insert(canonical).second) {
        port_log("TD_RESOURCE request=%s resolved=%s index=%d bytes=%u", raw.c_str(),
                 entry.name.c_str(), entry.index, entry.size);
    }
    return entry.index;
}

bool project_item_table(EngineByteVector *payload) {
    if (!payload || !payload->begin || payload->end < payload->begin) return false;
    const size_t source_size = static_cast<size_t>(payload->end - payload->begin);
    if (source_size < 4) return false;
    const uint32_t count = read_u32(payload->begin);
    if (count == 0 || count > 32767 || source_size != 4ULL + static_cast<uint64_t>(count) * 212ULL) {
        port_log("TD_ITEMDATA invalid RPG table bytes=%u count=%u", static_cast<unsigned int>(source_size), count);
        return false;
    }

    // 旧引擎物品界面只需要 id、名称、说明和模型。类别、数值和武器绑定
    // 仍完整保留在原 SPK 中，后续天地道玩法层应按原 212 字节格式读取。
    std::vector<unsigned char> projected(8 + static_cast<size_t>(count) * 52, 0);
    write_u32(projected.data(), count);
    for (uint32_t index = 0; index < count; ++index) {
        const unsigned char *source = payload->begin + 4 + index * 212;
        for (size_t offset : {20U, 84U, 148U}) {
            const unsigned int length = (static_cast<unsigned int>(source[offset]) << 8) | source[offset + 1];
            if (length > 62) {
                port_log("TD_ITEMDATA invalid string item=%u offset=%u length=%u", index,
                         static_cast<unsigned int>(offset), length);
                return false;
            }
        }
        const unsigned int model_length = (static_cast<unsigned int>(source[84]) << 8) | source[85];
        if (model_length > 31) {
            port_log("TD_ITEMDATA model name exceeds legacy display capacity item=%u", index);
            return false;
        }
        unsigned char *destination = projected.data() + 4 + index * 52;
        write_u32(destination, read_u32(source));
        write_u32(destination + 4, read_u32(source + 4));
        std::memcpy(destination + 8, source + 86, model_length);
        write_u32(destination + 48, read_u32(source + 8));
    }

    // 投影结果更短，复用原读取器已经分配的缓冲区，维持原 vector 的所有权和容量。
    std::memcpy(payload->begin, projected.data(), projected.size());
    payload->end = payload->begin + projected.size();
    port_log("TD_ITEMDATA projected %u source RPG records into legacy UI view (%u -> %u bytes)",
             count, static_cast<unsigned int>(source_size), static_cast<unsigned int>(projected.size()));
    return true;
}

int read_resource_payload(const EngineString *request, EngineByteVector *payload) {
    const int result = original_payload_reader(request, payload);
    if (result == 0 || !request || !request->data) return result;
    const std::string canonical = canonical_path(std::string(request->data, request->length));
    if (canonical == "common/itemdata.sdt" && !project_item_table(payload)) return 0;
    return result;
}

bool prepare_payload_trampoline() {
    if (original_payload_reader) return true;
    const uint32_t expected[2] = {0xe92d4ff0, 0xe24dd014};
    if (std::memcmp(reinterpret_cast<const void *>(0x2fccc), expected, sizeof(expected)) != 0) {
        port_log("TD_COMPAT unexpected payload reader prologue");
        return false;
    }
    const long system_page_size = sysconf(_SC_PAGESIZE);
    if (system_page_size <= 0) return false;
    const size_t page_size = static_cast<size_t>(system_page_size);
    void *memory = mmap(nullptr, page_size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) {
        port_log("TD_COMPAT cannot allocate payload reader trampoline");
        return false;
    }

    // Capstone 已核验原前两条指令只压栈并调整 sp，不含 PC 相对寻址。
    // 运行它们后绝对跳回原函数第三条指令，保持全部寄存器和栈布局。
    const uint32_t trampoline[4] = {expected[0], expected[1], 0xe51ff004, 0x2fcd4};
    std::memcpy(memory, trampoline, sizeof(trampoline));
    __builtin___clear_cache(reinterpret_cast<char *>(memory),
                            reinterpret_cast<char *>(memory) + sizeof(trampoline));
    if (mprotect(memory, page_size, PROT_READ | PROT_EXEC) != 0) {
        munmap(memory, page_size);
        port_log("TD_COMPAT cannot protect payload reader trampoline");
        return false;
    }
    original_payload_reader = reinterpret_cast<OriginalPayloadReader>(memory);
    return true;
}

}  // namespace

bool install_tiandidao_compat() {
    static_assert(sizeof(void *) == 4, "天地道兼容层需要 ARMv7 32 位地址空间");
    static_assert(sizeof(EngineString) == 24, "原引擎字符串布局必须为 24 字节");
    static_assert(sizeof(EngineByteVector) == 12, "原引擎字节向量布局必须为 12 字节");

    if (!prepare_payload_trampoline()) return false;

    // 天地道基础字库有 65 个字形。原解析器按文件中的 r1 个字形动态分配，
    // 仅入口的 cmp r1,#64 写死了七夜数量，因此保留解析器，只修正这个检查。
    auto *base_font_count_check = reinterpret_cast<uint32_t *>(0x4a624);
    if (*base_font_count_check != 0xe3510040 && *base_font_count_check != 0xe3510041) {
        port_log("TD_COMPAT unexpected base font instruction=%08x", *base_font_count_check);
        return false;
    }
    *base_font_count_check = 0xe3510041;
    __builtin___clear_cache(reinterpret_cast<char *>(base_font_count_check),
                            reinterpret_cast<char *>(base_font_count_check + 1));

    // 替换完整函数，不复制或移动可能含 PC 相对寻址的原 ARM 指令。
    port_patch(0x2f550, reinterpret_cast<void *>(lookup_resource));
    port_patch(0x2fccc, reinterpret_cast<void *>(read_resource_payload));
    port_log("TD_COMPAT installed SPK lookup bridge, RPG item metadata projection and 65-glyph base font check");
    return true;
}
