"""按 Hebdomad 实际读取器校验《天地道》的基础资源结构。

本工具仅做边界、引用和读取布局检查，不把结构兼容当作玩法兼容。
对应读取器为 STX 0x6abd0/0x6b438、SOJ 0x1e074、SAI 0x1ff90、
SBP 0x57114/0x279ac。SST 指令语义由独立脚本分析工具负责。
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import math
import struct
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
ALPHABET = "abcdefghijklmnopqrstuvwxyz_1234"
LUMP_STRIDES = (12, 4, 4, 20, 48, 24, 4, 4, 4, 4, 1, 88, 32, 12,
                16, 4, 4, 1, 4, 4, 4, 4, 16, 32, 24, 1, 1)


class FormatError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise FormatError(message)


def unpack(data, offset, layout):
    size = struct.calcsize(layout)
    require(0 <= offset <= len(data) - size, f"偏移 {offset} 超出 {layout} 数据边界")
    return struct.unpack_from(layout, data, offset)


def packed_name(data):
    """复现 0x548c4 的每个 DWORD 六个五位字符布局。"""
    require(len(data) % 4 == 0, "压缩名称长度不是 DWORD 倍数")
    result = []
    for offset in range(0, len(data), 4):
        word, = unpack(data, offset, "<I")
        for shift in range(0, 30, 5):
            code = (word >> shift) & 31
            if code == 31:
                return "".join(result)
            result.append(ALPHABET[code])
    return "".join(result)


def check_stx(data):
    colors, flags, key, width, height = unpack(data, 0, "<BBhII")
    require(1 <= width <= 4096 and 1 <= height <= 4096, "纹理尺寸超出原读取器范围")
    bytes_per_pixel = (flags >> 4) & 3 or 4
    palette_mode = flags & 0xC0
    palette_colors = (colors or 256) if palette_mode else 0
    palette_bytes = palette_colors * (64 if palette_mode == 0x40 else 2)
    pixels_offset = 12 + ((palette_bytes + 3) & ~3)
    required_size = pixels_offset + width * height * bytes_per_pixel
    require(required_size <= len(data), "纹理调色板或像素区被截断")
    return {
        "width": width, "height": height, "flags": flags,
        "bytes_per_pixel": bytes_per_pixel, "palette_mode": palette_mode,
        "palette_colors": palette_colors, "color_key": key,
        "pixels_offset": pixels_offset, "trailing_bytes": len(data) - required_size,
    }


def check_soj(data):
    materials, = unpack(data, 0, "<I")
    require(materials <= 4096, "材质数超过原读取器 4096 上限")
    offset = 4 + materials * 52
    require(offset <= len(data), "52 字节材质表被截断")
    textures = [packed_name(data[4 + i * 52 + 20:4 + i * 52 + 44])
                for i in range(materials)]
    stream_count, auxiliary_a, auxiliary_b = unpack(data, offset, "<III")
    require(stream_count <= 4096, "顶点流数超过原读取器 4096 上限")
    offset += 12
    vertices_total = indices_total = 0
    max_bone_index = -1
    masks = collections.Counter()
    for stream in range(stream_count):
        material, primitive, faces, mask, stride, vertices, byte_count = unpack(data, offset, "<7I")
        offset += 28
        require(stride > 0 and stride * vertices == byte_count,
                f"顶点流 {stream} 的 stride×count 不等于数据长度")
        require(offset + byte_count <= len(data), f"顶点流 {stream} 被截断")
        require(byte_count % 4 == 0, f"顶点流 {stream} 长度不是 DWORD 倍数")
        required_stride = sum(size for bit, size in [(1, 12), (2, 12), (4, 8), (8, 4), (16, 4)]
                              if mask & bit)
        require(stride >= required_stride, f"顶点流 {stream} 小于属性所需长度")
        require(material < materials, f"顶点流 {stream} 的材质索引 {material} 越界")
        if mask & 16:
            for vertex in range(vertices):
                bone, = unpack(data, offset + vertex * stride, "<H")
                max_bone_index = max(max_bone_index, bone)
        offset += byte_count
        index_count, index_bytes = unpack(data, offset, "<II")
        offset += 8
        require(index_bytes >= index_count * 2 and offset + index_bytes <= len(data),
                f"顶点流 {stream} 的索引块长度异常")
        require(index_bytes % 4 == 0, f"顶点流 {stream} 的索引存储未 DWORD 对齐")
        for index in range(index_count):
            value, = unpack(data, offset + index * 2, "<H")
            require(value < vertices or value == 65535,
                    f"顶点流 {stream} 的顶点索引 {value} 超过 {vertices}")
        offset += index_bytes
        masks[mask] += 1
        vertices_total += vertices
        indices_total += index_count
    require(offset + 24 <= len(data), "模型末尾六个定点边界值被截断")
    bounds = unpack(data, offset, "<6i")
    return {
        "materials": materials, "streams": stream_count,
        "vertices": vertices_total, "indices": indices_total,
        "vertex_masks": dict(masks), "max_bone_index": max_bone_index,
        "auxiliary_counts": [auxiliary_a, auxiliary_b], "bounds_fixed16": list(bounds),
        "textures": sorted(set(filter(None, textures))),
        "trailing_bytes": len(data) - offset - 24,
    }


def check_sai(data):
    start, duration, bounds_field = unpack(data, 0, "<iiI")
    bounds_count = bounds_field & 255
    offset = 12 + bounds_count * 24
    bones, = unpack(data, offset, "<h")
    require(0 <= bones <= 1024, "动画骨骼数超出原读取器范围")
    offset += 4
    keys_total = 0
    for bone in range(bones):
        keys, = unpack(data, offset, "<I")
        offset += 4
        require(keys <= 100000, f"骨骼 {bone} 的关键帧数超过原读取器范围")
        require(offset + keys * 36 <= len(data), f"骨骼 {bone} 的 36 字节关键帧表被截断")
        offset += keys * 36
        keys_total += keys
    # 0x1ff90 只读取姿态轨道。部分攻击动画附有原游戏使用的额外数据，
    # 原重实现读取器会保留未消费尾部，不能把它判为损坏或丢弃。
    return {"start": start, "duration": duration, "bounds_count": bounds_count,
            "bones": bones, "keys": keys_total, "trailing_bytes": len(data) - offset,
            "pose_bytes_consumed": offset}


def check_sbp(data):
    require(len(data) >= 248, "场景头小于 248 字节")
    require(data[:4] == b"S3D\0", "场景魔数不是 S3D")
    version, = unpack(data, 4, "<f")
    require(math.isfinite(version) and abs(version - 7.6) <= 0.0001,
            "场景版本未通过 0x57114 的 7.6±0.0001 检查")
    lumps = []
    for number, stride in enumerate(LUMP_STRIDES):
        offset, size = unpack(data, 32 + number * 8, "<II")
        require(not size or offset <= len(data) - size,
                f"场景 lump {number} 超出文件边界")
        require(size % stride == 0, f"场景 lump {number} 长度不是 {stride} 字节记录倍数")
        lumps.append({"index": number, "offset": offset, "size": size,
                      "stride": stride, "count": size // stride})
    planes = lumps[3]["count"]
    faces = lumps[5]["count"]
    for node in range(lumps[24]["count"]):
        offset = lumps[24]["offset"] + node * 24
        plane, = unpack(data, offset, "<i")
        first_face, face_count = unpack(data, offset + 20, "<HH")
        require(0 <= plane < planes and first_face + face_count <= faces,
                f"BSP 节点 {node} 的平面或面范围越界")
    for face in range(faces):
        offset = lumps[5]["offset"] + face * 24
        first_edge, = unpack(data, offset + 2, "<H")
        edge_count, = unpack(data, offset + 6, "<H")
        texture, = unpack(data, offset + 8, "<h")
        require(texture < lumps[4]["count"], f"面 {face} 的纹理信息索引越界")
        require(first_edge + edge_count <= lumps[2]["count"], f"面 {face} 的边范围越界")
    textures = sorted(set(packed_name(data[offset + 32:offset + 48])
                          for offset in range(lumps[4]["offset"],
                                              lumps[4]["offset"] + lumps[4]["size"], 48)))
    models = sorted(set(packed_name(data[offset:offset + 16])
                        for offset in range(lumps[11]["offset"],
                                            lumps[11]["offset"] + lumps[11]["size"], 88)))
    return {"version": version, "camera_origin": list(unpack(data, 8, "<3f")),
            "lumps": lumps, "textures": list(filter(None, textures)),
            "models": list(filter(None, models)), "props": lumps[11]["count"]}


def check_sbn(data, name):
    offset = 4 if Path(name).stem.lower() == "basefont" else 0
    glyphs, = unpack(data, offset, "<I")
    offset += 4
    require(glyphs <= 100000, "字形数异常")
    for glyph in range(glyphs):
        width, height, size = unpack(data, offset, "<III")
        offset += 12
        require(width <= 4096 and height <= 4096 and offset + size <= len(data),
                f"字形 {glyph} 的尺寸或位图范围异常")
        offset += size
    # system/dialog 在字形区后还带有字符串数据，由更高层读取。
    return {"glyphs": glyphs, "glyph_bytes_consumed": offset,
            "trailing_bytes": len(data) - offset}


def check_spl(data):
    points, dimensions, scalar_bytes = unpack(data, 0, "<III")
    required = 4 + points * 180
    require(dimensions == 3 and scalar_bytes == 4, "样条维度或标量宽度不同")
    require(required == len(data), "样条长度与原读取布局不符")
    return {"points": points, "dimensions": dimensions, "scalar_bytes": scalar_bytes,
            "record_bytes": 180}


def collect_resources(path):
    if path.is_dir():
        return {p.relative_to(path).as_posix().lower(): p.read_bytes()
                for p in path.rglob("*") if p.is_file()}
    data = path.read_bytes()
    count, = unpack(data, 0, "<h")
    require(count > 0 and 2 + count * 68 <= len(data), "SPK 索引头异常")
    entries = []
    for index in range(count):
        name, offset = unpack(data, 2 + index * 68, "<64sI")
        name = name.split(b"\0", 1)[0].decode("ascii").replace("\\", "/").lower().removeprefix("./")
        require(2 + count * 68 <= offset <= len(data), "SPK 资源偏移异常")
        require(not entries or offset >= entries[-1][1], "SPK 偏移顺序异常")
        entries.append((name, offset))
    return {name: data[offset:entries[i + 1][1] if i + 1 < count else len(data)]
            for i, (name, offset) in enumerate(entries)}


def analyze(resources):
    checks = {".stx": check_stx, ".soj": check_soj, ".sai": check_sai,
              ".sbp": check_sbp, ".sbn": check_sbn, ".spl": check_spl}
    records = {}
    totals = collections.defaultdict(collections.Counter)
    for name, data in sorted(resources.items()):
        extension = Path(name).suffix
        if extension not in checks:
            continue
        record = {"size": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        try:
            result = check_sbn(data, name) if extension == ".sbn" else checks[extension](data)
            record.update({"structural_valid": True, **result})
            totals[extension]["valid"] += 1
        except (FormatError, struct.error, UnicodeError) as error:
            record.update({"structural_valid": False, "error": str(error)})
            totals[extension]["invalid"] += 1
        records[name] = record
    pairs = []
    for name, record in records.items():
        if not name.endswith(".soj") or not record["structural_valid"]:
            continue
        animation = records.get(name[:-4] + ".sai")
        if animation and animation["structural_valid"] and record["max_bone_index"] >= 0:
            pairs.append({"model": name, "animation": name[:-4] + ".sai",
                          "model_max_bone": record["max_bone_index"],
                          "animation_bones": animation["bones"],
                          "within_bounds": record["max_bone_index"] < animation["bones"]})
    return {"summary": dict(totals), "model_animation_pairs": pairs, "resources": records}


def scene_dependencies(scene_name, records, resources):
    scene = records[scene_name]
    folder = str(Path(scene_name).parent).replace("\\", "/")
    found, missing = set(), set()

    def resolve(stem, suffix):
        candidates = [f"{folder}/{stem}{suffix}", f"common/{stem}{suffix}"]
        for candidate in candidates:
            if candidate in resources:
                found.add(candidate)
                return candidate
        missing.add(f"{stem}{suffix}")
        return None

    textures = set(scene["textures"])
    for stem in scene["models"]:
        model = resolve(stem, ".soj")
        if model and records[model]["structural_valid"]:
            textures.update(records[model]["textures"])
        # 静态场景道具允许没有默认动画，因此此处不计为缺失。
        for candidate in [f"{folder}/{stem}.sai", f"common/{stem}.sai"]:
            if candidate in resources:
                found.add(candidate)
                break
    for stem in textures:
        texture = resolve(stem, ".stx")
        if texture:
            alpha = texture[:-4] + "_alp.stx"
            if alpha in resources:
                found.add(alpha)
    return {"scene": scene_name, "size": scene["size"],
            "camera_origin": scene["camera_origin"], "props": scene["props"],
            "models": scene["models"], "textures": sorted(textures),
            "resolved_files": sorted(found), "missing_files": sorted(missing)}


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", nargs="?", type=Path, default=ROOT / "extracted/res")
    parser.add_argument("--report", type=Path, default=ROOT / "analysis/formats/compatibility.json")
    args = parser.parse_args()
    resources = collect_resources(args.resources)
    report = analyze(resources)
    report["source"] = str(args.resources.resolve())
    report["evidence"] = {
        "texture_header": "Hebdomad 0x6abd0，0x91 与 0x52 均为已实现标志",
        "scene_header": "Hebdomad 0x57114 ARM 指令与 0x39f770 的 27 项 stride 表",
        "scene_geometry": "Hebdomad 0x279ac 的节点平面、面和纹理索引检查",
        "scope": "结构读取与静态引用，不证明脚本指令语义和完整游戏可运行",
    }
    scenes = [name for name in ["map1/mune.sbp", "map1/1001.sbp", "map1/1002.sbp"]
              if name in report["resources"] and report["resources"][name]["structural_valid"]]
    report["initial_scenes"] = [scene_dependencies(name, report["resources"], resources)
                                 for name in scenes]
    args.report.parent.mkdir(parents=True, exist_ok=True)
    args.report.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report["summary"], ensure_ascii=False))
    for name, record in report["resources"].items():
        if not record["structural_valid"]:
            print(name, record["error"])
    print("报告", args.report)


if __name__ == "__main__":
    main()
