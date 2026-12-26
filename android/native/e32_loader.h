#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

namespace tiandidao_e32 {

struct ImportSite {
    std::string library;
    uint32_t code_offset = 0;
    uint16_t ordinal = 0;
    uint16_t addend = 0;
    uintptr_t target = 0;
    bool resolved = false;
    uintptr_t guard_begin = 0;
    uintptr_t guard_end = 0;
};

// 返回导出符号的起始地址。高 16 位的 E32 addend 由加载器单独相加。
using ImportResolver = uintptr_t (*)(const char *library, uint16_t ordinal, void *context);

// 只绑定已经核实 ABI 的堆、描述符、编译器数学及 RTTI 服务，未知 ordinal 返回零。
uintptr_t resolve_basic_import(const char *library, uint16_t ordinal, void *context);

enum class MissingImports {
    Reject,
    // 未实现函数进入带 DLL/ordinal 信息的中止桩，数据导入指向不可访问页。
    Trap,
};

class Image {
public:
    Image() = default;
    ~Image();
    Image(const Image &) = delete;
    Image &operator=(const Image &) = delete;

    bool load(const char *path, ImportResolver resolver, void *context,
              MissingImports missing = MissingImports::Reject);
    // 导入绑定和显式补丁完成后才允许执行。映射始终避免同时可写且可执行。
    bool seal();
    bool patch(uint32_t original_address, const void *bytes, size_t length);
    void unload();

    void *address(uint32_t original_address, size_t length = 1) const;
    uintptr_t entry_point() const;
    const ImportSite *import_for_fault(uintptr_t address) const;
    const std::vector<ImportSite> &imports() const { return imports_; }
    const std::string &error() const { return error_; }
    size_t relocation_count() const { return relocation_count_; }
    size_t resolved_import_count() const { return resolved_import_count_; }
    uint32_t original_code_base() const { return code_base_; }
    uintptr_t mapped_code_base() const { return reinterpret_cast<uintptr_t>(code_); }
    size_t code_size() const { return code_size_; }
    bool is_sealed() const { return sealed_; }

private:
    bool fail(const std::string &message);
    bool parse_imports(const std::vector<uint8_t> &file, uint32_t import_offset,
                       uint32_t dll_count, uint32_t code_file_offset);
    bool relocate(const std::vector<uint8_t> &file, uint32_t section_offset);
    bool bind_imports(ImportResolver resolver, void *context, MissingImports missing);

    uint8_t *code_ = nullptr;
    size_t code_mapping_size_ = 0;
    size_t code_size_ = 0;
    uint32_t code_base_ = 0;
    uint32_t entry_offset_ = 0;
    uint8_t *thunks_ = nullptr;
    size_t thunk_mapping_size_ = 0;
    uint8_t *guards_ = nullptr;
    size_t guard_mapping_size_ = 0;
    size_t page_size_ = 0;
    size_t relocation_count_ = 0;
    size_t resolved_import_count_ = 0;
    bool sealed_ = false;
    std::string error_;
    std::vector<ImportSite> imports_;
};

} // namespace tiandidao_e32

// 仅验证真实原程序的映射、重定位及导入保护，不执行游戏或声称游戏已启动。
bool e32_probe_mapping(const char *uncompressed_path);
