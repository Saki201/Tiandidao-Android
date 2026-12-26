"""解压并检查 Symbian E32Image，输出原游戏逻辑分析所需的布局与导入信息。

Symbian Huffman/Deflate 格式参考 EKA2L1 的 common/flate.cpp 和 loader/e32img.cpp。
此文件中的解码逻辑根据上述 GPL-3.0-or-later 实现改写，以相同许可发布。
上游 https://github.com/EKA2L1/EKA2L1，版权 EKA2L1 Team，2018。
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import re
import struct
import zlib
from pathlib import Path


# Symbian 编码长度表使用的固定元 Huffman 树。
META_TREE = [
    0x0004006C, 0x00040064, 0x0004005C, 0x00040050, 0x00040044,
    0x0004003C, 0x00040034, 0x00040021, 0x00040023, 0x00040025,
    0x00040027, 0x00040029, 0x00040014, 0x0004000C, 0x00040035,
    0x00390037, 0x00330031, 0x0004002B, 0x002F002D, 0x001F001D,
    0x001B0019, 0x00040013, 0x00170015, 0x0004000D, 0x0011000F,
    0x000B0009, 0x00070003, 0x00050001,
]


class BitReader:
    def __init__(self, data: bytes):
        self.data = data
        self.position = 0

    def read(self, count: int = 1) -> int:
        if count < 0 or self.position + count > len(self.data) * 8:
            raise ValueError("压缩位流越界")
        value = 0
        for _ in range(count):
            value = (value << 1) | (
                (self.data[self.position // 8] >> (7 - self.position % 8)) & 1
            )
            self.position += 1
        return value

    def meta_symbol(self) -> int:
        node = 0
        value = 0
        for _ in range(28):
            node += (value >> 16) // 4
            if not 0 <= node < len(META_TREE):
                raise ValueError("元 Huffman 树索引无效")
            value = META_TREE[node]
            if self.read() == 0:
                value = (value << 16) & 0xFFFFFFFF
            if value & 0x10000:
                return value >> 17
        raise ValueError("元 Huffman 编码过长")


class CanonicalHuffman:
    def __init__(self, lengths: list[int]):
        counts = collections.Counter(lengths)
        counts.pop(0, None)
        if not counts or max(counts) > 27:
            raise ValueError("Huffman 长度表无效")
        self.maximum = max(counts)
        self.table: dict[tuple[int, int], int] = {}
        code = 0
        next_codes = {}
        for width in range(1, self.maximum + 1):
            code = (code + counts.get(width - 1, 0)) << 1
            if code + counts.get(width, 0) > 1 << width:
                raise ValueError("Huffman 编码空间溢出")
            next_codes[width] = code
        for symbol, width in enumerate(lengths):
            if width:
                self.table[(width, next_codes[width])] = symbol
                next_codes[width] += 1

    def decode(self, reader: BitReader) -> int:
        code = 0
        for width in range(1, self.maximum + 1):
            code = (code << 1) | reader.read()
            symbol = self.table.get((width, code))
            if symbol is not None:
                return symbol
        raise ValueError("Huffman 编码不存在")


def read_lengths(reader: BitReader, count: int) -> list[int]:
    move_to_front = list(range(28))
    lengths = []
    last = 0
    run = 0
    while len(lengths) + run < count:
        symbol = reader.meta_symbol()
        if symbol < 2:
            run = 2 * run + symbol + 1
            if len(lengths) + run > count:
                raise ValueError("Huffman 重复长度超过表界限")
            continue
        lengths.extend([last] * run)
        run = 0
        slot = symbol - 1
        if not 0 <= slot < 28:
            raise ValueError("Huffman MTF 索引无效")
        move_to_front[0] = last
        last = move_to_front[slot]
        move_to_front[1:slot + 1] = move_to_front[:slot]
        lengths.append(last)
    lengths.extend([last] * run)
    if len(lengths) != count:
        raise ValueError("Huffman 长度表未完整读取")
    return lengths


def expand_code(code: int, reader: BitReader) -> int:
    if code < 8:
        return code
    extra = (code >> 2) - 1
    return ((code - (extra << 2)) << extra) | reader.read(extra)


def inflate_e32(data: bytes, expected_size: int) -> tuple[bytes, dict]:
    reader = BitReader(data)
    lengths = read_lengths(reader, 285 + 44)
    literal_tree = CanonicalHuffman(lengths[:285])
    distance_tree = CanonicalHuffman(lengths[285:])
    output = bytearray()
    literals = 0
    matches = 0
    while True:
        symbol = literal_tree.decode(reader)
        if symbol < 256:
            output.append(symbol)
            literals += 1
        elif symbol == 284:
            break
        else:
            length = expand_code(symbol - 256, reader) + 3
            distance = expand_code(distance_tree.decode(reader), reader) + 1
            if distance > len(output) or distance > 4096:
                raise ValueError("Deflate 回溯距离无效")
            if len(output) + length > expected_size:
                raise ValueError("Deflate 输出超过声明长度")
            for _ in range(length):
                output.append(output[-distance])
            matches += 1
        if len(output) > expected_size:
            raise ValueError("Deflate 字面输出超过声明长度")
    if len(output) != expected_size:
        raise ValueError(f"解压长度不匹配，预期 {expected_size}，实际 {len(output)}")
    return bytes(output), {
        "consumed_bits": reader.position,
        "stream_bits": len(data) * 8,
        "literal_count": literals,
        "match_count": matches,
        "eos_verified": True,
    }


def u32(data: bytes, offset: int) -> int:
    if offset < 0 or offset + 4 > len(data):
        raise ValueError(f"32 位字段越界 {offset:#x}")
    return struct.unpack_from("<I", data, offset)[0]


def read_header(data: bytes) -> dict:
    if len(data) < 156 or data[16:20] != b"EPOC":
        raise ValueError("输入不是受支持的 EKA2 E32Image")
    positions = {
        "uid1": 0x00, "uid2": 0x04, "uid3": 0x08, "uid_checksum": 0x0C,
        "header_crc": 0x14, "module_version": 0x18, "compression_uid": 0x1C,
        "flags": 0x2C, "code_size": 0x30, "data_size": 0x34,
        "heap_min": 0x38, "heap_max": 0x3C, "stack_size": 0x40,
        "bss_size": 0x44, "entry_offset": 0x48, "code_base": 0x4C,
        "data_base": 0x50, "dll_count": 0x54, "export_offset": 0x58,
        "export_count": 0x5C, "text_size": 0x60, "code_offset": 0x64,
        "data_offset": 0x68, "import_offset": 0x6C,
        "code_reloc_offset": 0x70, "data_reloc_offset": 0x74,
        "uncompressed_size": 0x7C, "secure_id": 0x80,
        "vendor_id": 0x84, "capabilities_low": 0x88, "capabilities_high": 0x8C,
    }
    result = {name: u32(data, pos) for name, pos in positions.items()}
    result["priority"], result["cpu"] = struct.unpack_from("<HH", data, 0x78)
    result["entry_address"] = result["code_base"] + result["entry_offset"]
    result["header_format"] = (result["flags"] >> 24) & 0xF
    result["import_format"] = (result["flags"] >> 28) & 0xF
    return result


def parse_imports(image: bytes, header: dict) -> list[dict]:
    base = header["import_offset"]
    position = base + 4
    imports = []
    section_size = u32(image, base)
    if base + section_size > len(image):
        raise ValueError("导入节超过文件界限")
    for _ in range(header["dll_count"]):
        name_offset = u32(image, position)
        count = u32(image, position + 4)
        position += 8
        name_start = base + name_offset
        name_end = image.find(b"\0", name_start)
        if name_end < name_start or name_end > base + section_size:
            raise ValueError("DLL 名称越界")
        name = image[name_start:name_end].decode("ascii")
        sites = [u32(image, position + i * 4) for i in range(count)]
        position += count * 4
        entries = []
        for site in sites:
            value = u32(image, header["code_offset"] + site)
            entries.append({
                "code_offset": site,
                "virtual_address": header["code_base"] + site,
                "ordinal": value & 0xFFFF,
                "addend": value >> 16,
                "original_word": value,
            })
        imports.append({"dll": name, "count": count, "entries": entries})
    return imports


def parse_relocations(image: bytes, offset: int) -> dict:
    if not offset:
        return {"count": 0, "entries": []}
    size = u32(image, offset)
    count = u32(image, offset + 4)
    position = offset + 8
    end = position + size
    if end > len(image):
        raise ValueError("重定位节越界")
    entries = []
    while position < end and len(entries) < count:
        page = u32(image, position)
        block_size = u32(image, position + 4)
        if block_size < 8 or block_size % 4 or position + block_size > end:
            raise ValueError("重定位块长度无效")
        for at in range(position + 8, position + block_size, 2):
            value = struct.unpack_from("<H", image, at)[0]
            if value:
                entries.append({"offset": page + (value & 0xFFF), "type": value >> 12})
        position += block_size
    if len(entries) != count:
        raise ValueError(f"重定位数量不符，预期 {count}，实际 {len(entries)}")
    return {"count": count, "size": size, "entries": entries}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    arguments = parser.parse_args()
    source = arguments.input.read_bytes()
    header = read_header(source)
    if header["compression_uid"] != 0x101F7AFC:
        raise ValueError("当前工具只接受 Symbian Deflate 压缩")
    code_offset = header["code_offset"]
    payload, decode_report = inflate_e32(source[code_offset:], header["uncompressed_size"])
    image = source[:code_offset] + payload
    if code_offset + header["code_size"] > len(image):
        raise ValueError("代码节超出解压镜像")
    imports = parse_imports(image, header)
    relocations = {
        "code": parse_relocations(image, header["code_reloc_offset"]),
        "data": parse_relocations(image, header["data_reloc_offset"]),
    }
    output = arguments.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    (output / "HellStrikerII.raw-e32.bin").write_bytes(image)
    executable = bytearray(image)
    struct.pack_into("<I", executable, 0x1C, 0)
    struct.pack_into("<I", executable, 0x14, 0xC90FDAA2)
    # Symbian CRC32 的初值和结尾补码规则与 zlib 默认不同。
    checksum = zlib.crc32(executable[:code_offset], 0xFFFFFFFF) ^ 0xFFFFFFFF
    struct.pack_into("<I", executable, 0x14, checksum)
    (output / "HellStrikerII.uncompressed.exe").write_bytes(executable)
    strings = []
    for match in re.finditer(rb"[\x20-\x7e]{5,}", payload):
        file_offset = code_offset + match.start()
        strings.append({
            "file_offset": file_offset,
            "address": header["code_base"] + match.start(),
            "text": match.group().decode("ascii"),
        })
    report = {
        "input": str(arguments.input.resolve()),
        "input_sha256": hashlib.sha256(source).hexdigest(),
        "uncompressed_sha256": hashlib.sha256(image).hexdigest(),
        "uncompressed_bytes": len(image),
        "header": header, "decode": decode_report, "imports": imports,
        "relocations": relocations,
        "sources": [
            "https://github.com/EKA2L1/EKA2L1/blob/master/src/emu/common/src/flate.cpp",
            "https://github.com/EKA2L1/EKA2L1/blob/master/src/emu/loader/src/e32img.cpp",
        ],
    }
    for name, data in [("image-report.json", report), ("strings.json", strings)]:
        (output / name).write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({
        "output": str(output), "image_bytes": len(image),
        "dll_count": len(imports), "imports": sum(i["count"] for i in imports),
        "relocations": relocations["code"]["count"],
        "strings": len(strings), "decode": decode_report,
    }, ensure_ascii=True))


if __name__ == "__main__":
    main()
