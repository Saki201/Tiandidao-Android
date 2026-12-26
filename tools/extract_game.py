"""校验并解出《天地道》SISX 及 SPK；重复运行只接受内容一致的已有文件。"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import struct
import sys
import zlib
from collections import Counter
from pathlib import Path, PurePosixPath


MAX_PAYLOAD = 256 * 1024 * 1024


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def read_length(data: bytes, position: int) -> tuple[int, int]:
    require(position + 4 <= len(data), "SIS 长度字段被截断")
    value = struct.unpack_from("<I", data, position)[0]
    if value & 0x80000000:
        require(position + 8 <= len(data), "SIS 扩展长度字段被截断")
        value = (value & 0x7FFFFFFF) | (
            struct.unpack_from("<I", data, position + 4)[0] << 31
        )
        return value, 8
    return value, 4


def fields(data: bytes) -> list[tuple[int, bytes]]:
    result = []
    position = 0
    while position < len(data):
        require(position + 8 <= len(data), "SIS 字段头被截断")
        kind = struct.unpack_from("<I", data, position)[0]
        require(1 <= kind <= 41, f"未知 SIS 字段类型 {kind}")
        length, length_size = read_length(data, position + 4)
        start = position + 4 + length_size
        end = start + length
        require(end <= len(data), f"SIS 类型 {kind} 的字段内容被截断")
        result.append((kind, data[start:end]))
        padded_end = min((end + 3) & ~3, len(data))
        require(not any(data[end:padded_end]), "SIS 字段对齐填充非零")
        position = padded_end
    return result


def only(items: list[tuple[int, bytes]], kind: int) -> bytes:
    found = [value for item_kind, value in items if item_kind == kind]
    require(len(found) == 1, f"需要唯一的 SIS 类型 {kind}，实际 {len(found)} 个")
    return found[0]


def array(data: bytes, expected_kind: int) -> list[bytes]:
    require(len(data) >= 4, "SIS 数组头被截断")
    actual_kind = struct.unpack_from("<I", data)[0]
    require(actual_kind == expected_kind, f"SIS 数组元素类型应为 {expected_kind}")
    result = []
    position = 4
    while position < len(data):
        length, length_size = read_length(data, position)
        start = position + length_size
        end = start + length
        require(end <= len(data), "SIS 数组元素被截断")
        result.append(data[start:end])
        padded_end = min((end + 3) & ~3, len(data))
        require(not any(data[end:padded_end]), "SIS 数组对齐填充非零")
        position = padded_end
    return result


def decompress(data: bytes) -> tuple[bytes, int]:
    require(len(data) >= 12, "SIS 压缩块头被截断")
    algorithm, expected_size = struct.unpack_from("<IQ", data)
    require(expected_size <= MAX_PAYLOAD, "SIS 声明的解压大小超过安全上限")
    packed = data[12:]
    if algorithm == 0:
        raw = packed
    elif algorithm == 1:
        decoder = zlib.decompressobj()
        raw = decoder.decompress(packed, expected_size + 1)
        require(len(raw) <= expected_size, "SIS 解压结果超过声明大小")
        require(decoder.eof, "SIS zlib 数据被截断或超过大小上限")
        require(not decoder.unused_data, "SIS zlib 流后有额外数据")
        require(not decoder.unconsumed_tail, "SIS zlib 流未完整消费")
    else:
        raise ValueError(f"不支持的 SIS 压缩算法 {algorithm}")
    require(len(raw) == expected_size, "SIS 解压结果大小与声明不一致")
    return raw, len(packed)


def safe_relative(name: str, sis_target: bool = False) -> PurePosixPath:
    normalized = name.replace("\\", "/")
    if sis_target:
        require(bool(re.match(r"^[!A-Za-z]:/", normalized)), "SIS 目标缺少驱动器前缀")
        normalized = normalized[3:]
    else:
        while normalized.startswith("./"):
            normalized = normalized[2:]
    relative = PurePosixPath(normalized)
    require(bool(normalized) and not relative.is_absolute(), "资源路径为空或为绝对路径")
    require(".." not in relative.parts, "资源路径包含父目录跳转")
    require(not any(ord(char) < 32 or char in ':<>"|?*' for char in normalized), "资源路径包含危险字符")
    require(all(part not in {"", "."} and not part.endswith((" ", ".")) for part in relative.parts), "资源路径组件无效")
    reserved = {"CON", "PRN", "AUX", "NUL"} | {
        f"{prefix}{index}" for prefix in ("COM", "LPT") for index in range(1, 10)
    }
    require(all(part.split(".")[0].upper() not in reserved for part in relative.parts), "资源路径使用 Windows 保留设备名")
    return relative


def write_verified(root: Path, relative: PurePosixPath, data: bytes) -> None:
    root = root.resolve()
    target = root.joinpath(*relative.parts).resolve()
    require(target.is_relative_to(root), "输出目标越过解包根目录")
    if target.exists():
        require(target.is_file() and target.read_bytes() == data, f"已有输出内容不同，保留原文件 {target}")
        return
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open("xb") as stream:
        stream.write(data)


def write_json(root: Path, name: str, value: object) -> None:
    payload = (json.dumps(value, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    write_verified(root, PurePosixPath(name), payload)


def file_description(data: bytes) -> dict:
    require(len(data) >= 28, "SIS 文件描述被截断")
    prefix = fields(data[:-28])
    names = [value.decode("utf-16le") for kind, value in prefix if kind == 1]
    require(len(names) == 2, "SIS 文件目标和 MIME 字段数量错误")
    operation, options, packed_size, size, file_index = struct.unpack_from("<IIQQI", data, len(data) - 28)
    hash_data = only(prefix, 25)
    require(len(hash_data) >= 4, "SIS 哈希头被截断")
    hash_algorithm = struct.unpack_from("<I", hash_data)[0]
    digest = only(fields(hash_data[4:]), 37)
    require(hash_algorithm == 1 and len(digest) == 20, "当前仅支持 SHA-1 SIS 文件哈希")
    require(operation == 1, f"暂不支持非安装文件操作 {operation}")
    return {
        "target": names[0],
        "relative_path": str(safe_relative(names[0], sis_target=True)),
        "mime": names[1],
        "operation": operation,
        "options": options,
        "packed_size": packed_size,
        "size": size,
        "file_index": file_index,
        "declared_sha1": digest.hex(),
    }


def unpack_sis(source: Path, output: Path) -> tuple[dict, bytes]:
    archive = source.read_bytes()
    require(len(archive) >= 24, "SISX 文件头被截断")
    require(struct.unpack_from("<I", archive)[0] == 0x10201A7A, "文件不是 SISX 安装包")
    contents = fields(only(fields(archive[16:]), 12))
    controller_raw, _ = decompress(only(contents, 3))
    controller = fields(only(fields(controller_raw), 13))
    data_index = only(controller, 40)
    require(len(data_index) == 4, "SIS DataIndex 长度错误")
    unit_index = struct.unpack_from("<I", data_index)[0]
    install = fields(only(controller, 28))
    arrays = [value for kind, value in install if kind == 2]
    by_kind = {}
    for value in arrays:
        require(len(value) >= 4, "安装块数组被截断")
        kind = struct.unpack_from("<I", value)[0]
        require(kind not in by_kind, "安装块数组类型重复")
        by_kind[kind] = array(value, kind)
    require(not by_kind.get(13), "暂不支持嵌入子安装包")
    require(not by_kind.get(26), "暂不支持条件安装块")
    descriptions = [file_description(value) for value in by_kind.get(24, [])]
    require(bool(descriptions), "SISX 没有待安装文件")
    units = array(only(fields(only(contents, 30)), 2), 31)
    require(unit_index < len(units), "SIS 数据单元索引越界")
    file_data = array(only(fields(units[unit_index]), 2), 32)
    require(len(descriptions) == len(file_data), "SIS 文件描述数量与数据数量不一致")
    seen_indices = set()
    seen_paths = set()
    decoded = []
    resource = None
    for description in descriptions:
        index = description["file_index"]
        require(index < len(file_data) and index not in seen_indices, "SIS 文件索引越界或重复")
        seen_indices.add(index)
        key = description["relative_path"].casefold()
        require(key not in seen_paths, "SIS 输出路径重复")
        seen_paths.add(key)
        raw, packed_size = decompress(only(fields(file_data[index]), 3))
        require(packed_size == description["packed_size"], "SIS 文件压缩长度与描述不一致")
        require(len(raw) == description["size"], "SIS 文件长度与描述不一致")
        require(hashlib.sha1(raw).hexdigest() == description["declared_sha1"], f"SIS SHA-1 校验失败 {description['target']}")
        description["sha256"] = hashlib.sha256(raw).hexdigest()
        decoded.append((description, raw))
        if PurePosixPath(description["relative_path"]).name.casefold() == "res.spk":
            require(resource is None, "SISX 中有多个 res.spk")
            resource = raw
    require(resource is not None, "SISX 中缺少 res.spk")
    for description, raw in decoded:
        write_verified(output, PurePosixPath(description["relative_path"]), raw)
    manifest = {
        "source": source.name,
        "source_bytes": len(archive),
        "source_sha256": hashlib.sha256(archive).hexdigest(),
        "signature_validation": "未校验发布签名，已逐文件验证安装包声明的 SHA-1",
        "data_unit": unit_index,
        "file_count": len(descriptions),
        "files": descriptions,
    }
    return manifest, resource


def spk_index(data: bytes) -> list[dict]:
    require(len(data) >= 2, "SPK 文件头被截断")
    count = struct.unpack_from("<h", data)[0]
    require(count > 0, "SPK 文件数量无效")
    table_end = 2 + count * 68
    require(table_end <= len(data), "SPK 索引被截断")
    entries = []
    seen = set()
    for index in range(count):
        name_bytes, offset = struct.unpack_from("<64sI", data, 2 + index * 68)
        name_bytes = name_bytes.split(b"\0", 1)[0]
        name = name_bytes.decode("utf-8")
        relative = safe_relative(name)
        key = str(relative).casefold()
        require(key not in seen, "SPK 文件名大小写冲突或重复")
        seen.add(key)
        require(table_end <= offset <= len(data), "SPK 数据偏移越界")
        require(not entries or entries[-1]["offset"] <= offset, "SPK 偏移未升序排列")
        entries.append({"name": name, "relative_path": str(relative), "offset": offset})
    for index, entry in enumerate(entries):
        end = entries[index + 1]["offset"] if index + 1 < count else len(data)
        payload = data[entry["offset"]:end]
        entry["size"] = len(payload)
        entry["sha256"] = hashlib.sha256(payload).hexdigest()
    return entries


def unpack_spk(data: bytes, output: Path) -> dict:
    entries = spk_index(data)
    for entry in entries:
        start = entry["offset"]
        write_verified(output, PurePosixPath(entry["relative_path"]), data[start:start + entry["size"]])
    return {
        "source_bytes": len(data),
        "source_sha256": hashlib.sha256(data).hexdigest(),
        "entry_count": len(entries),
        "extensions": dict(sorted(Counter(PurePosixPath(item["relative_path"]).suffix for item in entries).items())),
        "entries": entries,
    }


def main() -> None:
    default_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=default_root / "app.sisx")
    parser.add_argument("--output", type=Path, default=default_root / "extracted")
    parser.add_argument("--analysis", type=Path, default=default_root / "analysis" / "resources")
    args = parser.parse_args()
    sis_manifest, resource = unpack_sis(args.source, args.output / "sis")
    spk_manifest = unpack_spk(resource, args.output / "res")
    write_json(args.analysis, "sis-index.json", sis_manifest)
    write_json(args.analysis, "spk-index.json", spk_manifest)
    print(json.dumps({"sis_files": sis_manifest["file_count"], "spk_entries": spk_manifest["entry_count"], "output": str(args.output.resolve())}, ensure_ascii=False))


if __name__ == "__main__":
    if sys.stdout.encoding.lower() != "utf-8":
        sys.stdout.reconfigure(encoding="utf-8")
    main()
