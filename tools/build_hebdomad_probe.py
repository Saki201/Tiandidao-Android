"""为 Hebdomad Linux 诊断运行生成独立字体补丁及资源兼容包。"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
from pathlib import Path


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def read_spk(data: bytes) -> dict[str, bytes]:
    if len(data) < 2:
        raise ValueError("SPK 头被截断")
    count, = struct.unpack_from("<h", data)
    table_end = 2 + count * 68
    if count <= 0 or table_end > len(data):
        raise ValueError("SPK 条目数量无效")
    rows = []
    names = set()
    for index in range(count):
        raw_name, offset = struct.unpack_from("<64sI", data, 2 + index * 68)
        name = raw_name.split(b"\0", 1)[0].decode("ascii").replace("\\", "/").lower()
        if name.startswith("./"):
            name = name[2:]
        if not name or name.startswith("/") or ":" in name or ".." in name.split("/"):
            raise ValueError(f"SPK 名称不安全，{name!r}")
        if name in names or offset < table_end or offset > len(data) or rows and offset < rows[-1][1]:
            raise ValueError(f"SPK 条目无效，{name!r}")
        names.add(name)
        rows.append((name, offset))
    return {name: data[offset : rows[index + 1][1] if index + 1 < count else len(data)]
            for index, (name, offset) in enumerate(rows)}


def write_spk(entries: dict[str, bytes]) -> bytes:
    if not 0 < len(entries) <= 32767:
        raise ValueError("SPK 条目数量超出原引擎可表示范围")
    result = bytearray(struct.pack("<h", len(entries)))
    payload = bytearray()
    table_end = 2 + len(entries) * 68
    for name in sorted(entries):
        encoded = (".\\" + name.replace("/", "\\")).encode("ascii")
        if len(encoded) > 64:
            raise ValueError(f"SPK 名称超长，{name}")
        offset = table_end + len(payload)
        if offset + len(entries[name]) > 0xFFFFFFFF:
            raise ValueError("SPK 数据超过 32 位偏移范围")
        result.extend(struct.pack("<64sI", encoded, offset))
        payload.extend(entries[name])
    result.extend(payload)
    return bytes(result)


def project_item_data(data: bytes) -> tuple[bytes, list[dict]]:
    if len(data) < 4:
        raise ValueError("物品表头被截断")
    count, = struct.unpack_from("<I", data)
    if count == 0 or len(data) != 4 + count * 212:
        raise ValueError("天地道物品表必须为 count + N×212 字节")
    result = bytearray(struct.pack("<I", count))
    preserved = []
    for index in range(count):
        offset = 4 + index * 212
        item_id, name_id, desc_id, category, numeric_slot = struct.unpack_from("<5I", data, offset)
        strings = []
        for relative in (20, 84, 148):
            block = data[offset + relative : offset + relative + 64]
            length = int.from_bytes(block[:2], "big")
            if length > 62:
                raise ValueError(f"物品 {item_id} 的字符串记录无效")
            strings.append(block[2 : 2 + length].decode("ascii"))
        numeric_text, model, weapon_binding = strings
        model_bytes = model.encode("ascii")
        if len(model_bytes) > 31:
            raise ValueError(f"物品 {item_id} 的模型名超出旧界面容量")
        # 七夜兼容界面只投影共有字段。其组合字段为无对应功能的零值，文档表为空。
        result.extend(struct.pack("<II32sIII", item_id, name_id, model_bytes, 0, 0, desc_id))
        preserved.append({"id": item_id, "name_string_id": name_id, "description_string_id": desc_id,
                          "model": model, "category": category, "numeric_slot": numeric_slot,
                          "numeric_text_slot": numeric_text, "weapon_binding": weapon_binding})
    result.extend(struct.pack("<I", 0))
    return bytes(result), preserved


def patch_font_check(data: bytes) -> bytes:
    if data[:4] != b"\x7fELF" or data[4:6] != b"\x01\x01":
        raise ValueError("需要 32 位小端 ARM ELF")
    machine, = struct.unpack_from("<H", data, 18)
    if machine != 40:
        raise ValueError("目标 ELF 架构应为 ARM")
    program_offset, = struct.unpack_from("<I", data, 28)
    entry_size, entry_count = struct.unpack_from("<HH", data, 42)
    result = bytearray(data)
    address = 0x4A624
    for index in range(entry_count):
        entry = struct.unpack_from("<8I", data, program_offset + index * entry_size)
        kind, offset, virtual, _, file_size, _, _, _ = entry
        if kind == 1 and virtual <= address and address + 4 <= virtual + file_size:
            file_offset = offset + address - virtual
            original, = struct.unpack_from("<I", data, file_offset)
            if original != 0xE3510040:
                raise ValueError(f"字体检查原指令不匹配，{original:08x}")
            struct.pack_into("<I", result, file_offset, 0xE3510041)
            return bytes(result)
    raise ValueError("ELF 没有覆盖字体检查地址的 PT_LOAD 段")


def build_probe(source_spk: Path, source_engine: Path, destination: Path) -> dict:
    original_pack = source_spk.read_bytes()
    original_engine = source_engine.read_bytes()
    source = read_spk(original_pack)
    entries = dict(source)
    aliases = {}
    direct_aliases = {
        "ui/basefont.sbn": "common/basefont.sbn",
        "ui/system.sbn": "common/system.sbn",
        "ui/str.sdt": "common/str.sdt",
        "ui/state.sdt": "common/state.sdt",
        "common/menu.sbp": "map1/mune.sbp",
        "common/menu.spl": "map1/mune.spl",
    }
    for day in range(1, 8):
        direct_aliases[f"ui/day{day}.sbn"] = "common/dialog.sbn"
        for name in source:
            if name.startswith("map1/"):
                direct_aliases[f"day{day}/" + name[5:]] = name
    for alias, target in direct_aliases.items():
        if alias not in entries:
            if target not in source:
                raise ValueError(f"映射目标不存在，{alias} → {target}")
            entries[alias] = source[target]
            aliases[alias] = target

    projected, item_metadata = project_item_data(source["common/itemdata.sdt"])
    entries["common/itemdata.sdt"] = projected
    entries["tiandidao/original-itemdata.sdt"] = source["common/itemdata.sdt"]
    probe_pack = write_spk(entries)
    # 重读新包，确认所有未转换的资源和全部脚本字节保持一致。
    verified = read_spk(probe_pack)
    for name, payload in source.items():
        if name != "common/itemdata.sdt" and verified[name] != payload:
            raise ValueError(f"资源回读不一致，{name}")
    if verified["tiandidao/original-itemdata.sdt"] != source["common/itemdata.sdt"]:
        raise ValueError("原版物品表保留失败")

    patched_engine = patch_font_check(original_engine)
    report = {
        "purpose": "真实资源与渲染兼容诊断，剧情原生指令语义仍需独立适配",
        "source_spk_sha256": sha256(original_pack), "source_engine_sha256": sha256(original_engine),
        "probe_spk_sha256": sha256(probe_pack), "probe_engine_sha256": sha256(patched_engine),
        "source_entries": len(source), "probe_entries": len(entries), "aliases": aliases,
        "font_patch": {"address": "0x4a624", "original": "0xe3510040", "patched": "0xe3510041"},
        "item_projection": {"source_record_bytes": 212, "legacy_record_bytes": 52,
                            "original_table": "tiandidao/original-itemdata.sdt", "items": item_metadata},
        "script_files_preserved": sum(name.endswith(".sst") for name in source),
        "unimplemented_gameplay": "原生 opcode 存在同号异义，探测包不改变或跳过这些指令",
    }
    destination.mkdir(parents=True, exist_ok=True)
    (destination / "res.spk").write_bytes(probe_pack)
    (destination / "engine.font65.arm").write_bytes(patched_engine)
    (destination / "probe-manifest.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    return report


def main() -> None:
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--spk", type=Path, default=root / "extracted/sis/system/apps/HellStrikerII/res.spk")
    parser.add_argument("--engine", type=Path, default=root.parent / "7Days-AN/Hebdomad-android/assets/engine.arm")
    parser.add_argument("--output", type=Path, default=root / "analysis/hebdomad/linux-probe")
    args = parser.parse_args()
    report = build_probe(args.spk, args.engine, args.output)
    print(json.dumps({"output": str(args.output.resolve()), "entries": report["probe_entries"],
                      "aliases": len(report["aliases"]), "scripts_preserved": report["script_files_preserved"],
                      "spk_sha256": report["probe_spk_sha256"]}, ensure_ascii=False))


if __name__ == "__main__":
    main()
