"""按实际文件边界解析《天地道》的角色、武器、攻击表和 FSM 变量及状态。"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
from pathlib import Path


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def bounded(data: bytes, offset: int, size: int) -> bytes:
    require(0 <= offset <= len(data) and 0 <= size <= len(data) - offset, f"数据越界 offset={offset} size={size}")
    return data[offset:offset + size]


def u32(data: bytes, offset: int) -> int:
    return struct.unpack("<I", bounded(data, offset, 4))[0]


def c_string(data: bytes) -> str:
    return data.split(b"\0", 1)[0].decode("ascii", errors="replace")


def fixed_string(data: bytes, offset: int) -> str:
    value = bounded(data, offset, 64)
    length = struct.unpack_from(">H", value)[0]
    require(length <= 62, f"定长字符串的长度越界 offset={offset} length={length}")
    return value[2:2 + length].decode("ascii")


def parse_actors(data: bytes) -> dict:
    count = u32(data, 0)
    require(len(data) == 4 + count * 80, "actor.sdt 的 80 字节记录边界不匹配")
    entries = []
    for index in range(count):
        offset = 4 + index * 80
        slot_data = data[offset + 32:offset + 80]
        entries.append({
            "index": index,
            "offset": offset,
            "name": c_string(data[offset:offset + 32]),
            "slots_u32": list(struct.unpack("<12I", slot_data)),
            "slots_f32": list(struct.unpack("<12f", slot_data)),
        })
    return {"count": count, "record_bytes": 80, "entries": entries}


def parse_items(data: bytes) -> dict:
    count = u32(data, 0)
    require(len(data) == 4 + count * 212, "itemdata.sdt 的 212 字节记录边界不匹配")
    entries = []
    for index in range(count):
        offset = 4 + index * 212
        item_id, name_id, description_id, category, numeric_slot = struct.unpack_from("<5I", data, offset)
        entries.append({
            "index": index,
            "offset": offset,
            "id": item_id,
            "name_string_id": name_id,
            "description_string_id": description_id,
            "category": category,
            "numeric_slot": numeric_slot,
            "numeric_text_slot": fixed_string(data, offset + 20),
            "model_name": fixed_string(data, offset + 84),
            "weapon_binding": fixed_string(data, offset + 148),
        })
    require(len({item["id"] for item in entries}) == count, "itemdata.sdt 物品编号重复")
    return {"count": count, "record_bytes": 212, "entries": entries}


def parse_attacks(data: bytes) -> dict:
    count = u32(data, 0)
    offset = 4
    groups = []
    for index in range(count):
        start = offset
        key_a, key_b, entry_count = struct.unpack("<III", bounded(data, offset, 12))
        offset += 12
        entries = []
        for _ in range(entry_count):
            record = bounded(data, offset, 204)
            entries.append({
                "offset": offset,
                "id": u32(record, 0),
                "state_name": c_string(record[4:68]),
                "slot_u32": u32(record, 68),
                "secondary_name": c_string(record[72:136]),
                "slot_f32": struct.unpack_from("<f", record, 136)[0],
                "sound_name": c_string(record[140:204]),
            })
            offset += 204
        groups.append({"index": index, "offset": start, "key_a": key_a, "key_b": key_b, "entry_count": entry_count, "entries": entries})
    require(offset == len(data), "attacktable.sdt 解析后存在未消费数据")
    return {"group_count": count, "record_bytes": 204, "entry_count": sum(group["entry_count"] for group in groups), "groups": groups}


def parse_weapons(data: bytes) -> dict:
    count = u32(data, 0)
    offset = 4
    entries = []
    for index in range(count):
        bounded(data, offset, 288)
        state_count = u32(data, offset + 284)
        states = []
        for state_index in range(state_count):
            state_offset = offset + 288 + state_index * 192
            bounded(data, state_offset, 192)
            states.append({
                "offset": state_offset,
                "state_name": fixed_string(data, state_offset),
                "weapon_animation": fixed_string(data, state_offset + 64),
                "actor_animation": fixed_string(data, state_offset + 128),
            })
        entries.append({
            "index": index,
            "offset": offset,
            "name": fixed_string(data, offset),
            "model_name": fixed_string(data, offset + 64),
            "slots_u32": list(struct.unpack("<7I", data[offset + 128:offset + 156])),
            "string_slot_a": fixed_string(data, offset + 156),
            "string_slot_b": fixed_string(data, offset + 220),
            "state_count": state_count,
            "states": states,
        })
        offset += 288 + state_count * 192
    require(offset == len(data), "weapon.sdt 解析后存在未消费数据")
    return {"count": count, "header_bytes": 288, "state_record_bytes": 192, "state_count": sum(entry["state_count"] for entry in entries), "entries": entries}


def parse_stores(data: bytes) -> dict:
    count = u32(data, 0)
    require(len(data) == 4 + count * 148, "storedata.sdt 的 148 字节记录边界不匹配")
    entries = []
    for index in range(count):
        offset = 4 + index * 148
        entries.append({
            "index": index,
            "offset": offset,
            "slots_u32": list(struct.unpack_from("<3I", data, offset)),
            "string_slot_a": fixed_string(data, offset + 12),
            "string_slot_b": fixed_string(data, offset + 76),
            "tail_slots_u32": list(struct.unpack_from("<2I", data, offset + 140)),
        })
    return {"count": count, "record_bytes": 148, "entries": entries}


def parse_variable_block(data: bytes, offset: int, compact: bool, global_scope: bool) -> tuple[dict, int]:
    start = offset
    size = u32(data, offset)
    end = offset + 4 + size
    bounded(data, offset + 4, size)
    count = u32(data, offset + 4)
    offset += 8
    named = True
    if compact:
        name_flag = u32(data, offset)
        require(name_flag in (0, 1), "FSM 变量名字标志无效")
        named = bool(name_flag)
        require(named == global_scope, "FSM 全局或局部名字标志与已观察格式不一致")
        offset += 4
    entries = []
    for index in range(count):
        entry_start = offset
        name = None
        if named:
            name = c_string(bounded(data, offset, 64))
            require(name.isidentifier(), f"FSM 变量名无效 {name!r}")
            offset += 64
        flag, source_offset, kind = struct.unpack("<III", bounded(data, offset, 12))
        offset += 12
        require(kind in (1, 2, 3), f"FSM 变量类型未知 {kind}")
        raw_value = u32(data, offset)
        offset += 4
        entry = {"index": index, "offset": entry_start, "name": name, "flag": flag, "source_offset": source_offset, "type": kind}
        if kind == 1:
            entry["value"] = struct.unpack("<i", struct.pack("<I", raw_value))[0]
        elif kind == 2:
            value = struct.unpack("<f", struct.pack("<I", raw_value))[0]
            require(math.isfinite(value), "FSM 浮点初值不是有限数")
            entry["value"] = value
            entry["value_bits"] = raw_value
        else:
            raw = bounded(data, offset, raw_value)
            offset += raw_value
            entry["value"] = c_string(raw)
            entry["value_storage_bytes"] = raw_value
            entry["value_raw_hex"] = raw.hex()
        entries.append(entry)
    require(offset == end, f"FSM 变量块边界不匹配 {offset} != {end}")
    return {"offset": start, "serialized_bytes": size + 4, "count": count, "names_stored": named, "entries": entries}, end


def parse_fsm(data: bytes) -> dict:
    require(len(data) >= 12, "FSM 文件头被截断")
    compact = u32(data, 8) == 1
    globals_block, offset = parse_variable_block(data, 0, compact, True)
    state_count = u32(data, offset)
    offset += 4
    states = []
    for index in range(state_count):
        name = c_string(bounded(data, offset, 64))
        require(name.isidentifier(), f"FSM 状态名无效 {name!r}")
        offset += 64
        locals_block, offset = parse_variable_block(data, offset, compact, False)
        code_size = u32(data, offset)
        offset += 4
        require(code_size % 4 == 0, "FSM 字节码段不是 4 字节对齐")
        code = bounded(data, offset, code_size)
        states.append({
            "index": index,
            "name": name,
            "locals": locals_block,
            "code_offset": offset,
            "code_bytes": code_size,
            "code_sha256": hashlib.sha256(code).hexdigest(),
            "code_head_hex": code[:32].hex(),
        })
        offset += code_size
    require(offset == len(data), "FSM 解析后存在未消费数据")
    return {"format": "compact" if compact else "legacy_named", "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(), "globals": globals_block, "state_count": state_count, "states": states}


def save_json(path: Path, value: object) -> None:
    payload = (json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False) + "\n").encode("utf-8")
    if path.exists() and path.read_bytes() == payload:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)


def main() -> None:
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--resources", type=Path, default=root / "extracted" / "res")
    parser.add_argument("--output", type=Path, default=root / "analysis" / "resources")
    args = parser.parse_args()
    parsed_tables = {}
    for name, decoder in [("actor", parse_actors), ("itemdata", parse_items), ("attacktable", parse_attacks), ("weapon", parse_weapons), ("storedata", parse_stores)]:
        parsed = decoder((args.resources / "common" / (name + ".sdt")).read_bytes())
        save_json(args.output / (name + ".json"), parsed)
        parsed_tables[name] = {key: value for key, value in parsed.items() if key not in {"entries", "groups"}}
    fsm_summary = []
    for path in sorted(args.resources.rglob("*.fsm")):
        parsed = parse_fsm(path.read_bytes())
        relative = path.relative_to(args.resources)
        save_json(args.output / "fsm" / relative.with_suffix(".json"), parsed)
        fsm_summary.append({"path": relative.as_posix(), "format": parsed["format"], "global_count": parsed["globals"]["count"], "state_count": parsed["state_count"], "code_bytes": sum(state["code_bytes"] for state in parsed["states"])})
    save_json(args.output / "fsm-index.json", fsm_summary)
    summary = {"tables": parsed_tables, "fsm_files": len(fsm_summary), "fsm_states": sum(item["state_count"] for item in fsm_summary), "fsm_code_bytes": sum(item["code_bytes"] for item in fsm_summary), "validation": "所有表和 FSM 完整消费文件，字段语义未确认处保留原始槽位名称"}
    save_json(args.output / "schema-summary.json", summary)
    print(json.dumps(summary, ensure_ascii=False))


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    main()
