"""只读解析和渲染原版 SBN 点阵字符串，保留字形索引，不推造 Unicode 文本。"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Glyph:
    width: int
    height: int
    bitmap: bytes


class Reader:
    def __init__(self, data: bytes):
        self.data = data
        self.offset = 0

    def integers(self, count: int) -> tuple[int, ...]:
        if count < 0 or count > (len(self.data) - self.offset) // 4:
            raise ValueError(f"SBN 整数区越界，偏移 {self.offset}，数量 {count}")
        values = struct.unpack_from("<" + "I" * count, self.data, self.offset)
        self.offset += count * 4
        return values

    def glyphs(self, count: int) -> list[Glyph]:
        if count > (len(self.data) - self.offset) // 12:
            raise ValueError("SBN 字形数量超过文件边界")
        result = []
        for _ in range(count):
            width, height, size = self.integers(3)
            if not 0 < width <= 512 or not 0 < height <= 512:
                raise ValueError("SBN 字形尺寸超出受支持范围")
            expected = ((width * height + 31) // 32) * 4
            if size != expected or size > len(self.data) - self.offset:
                raise ValueError("SBN 字形位图长度与尺寸不符或越界")
            result.append(Glyph(width, height, self.data[self.offset:self.offset + size]))
            self.offset += size
        return result

    def require_end(self) -> None:
        if self.offset != len(self.data):
            raise ValueError(f"SBN 存在未解析尾部，{self.offset}/{len(self.data)}")


def parse_basefont(data: bytes) -> tuple[int, list[Glyph]]:
    reader = Reader(data)
    line_height, count = reader.integers(2)
    glyphs = reader.glyphs(count)
    reader.require_end()
    return line_height, glyphs


def parse_sbn(data: bytes) -> tuple[list[Glyph], list[tuple[int, ...]]]:
    reader = Reader(data)
    count, = reader.integers(1)
    glyphs = reader.glyphs(count)
    string_count, = reader.integers(1)
    if string_count > (len(data) - reader.offset) // 4:
        raise ValueError("SBN 字符串数量超过文件边界")
    strings = []
    for _ in range(string_count):
        length, = reader.integers(1)
        strings.append(reader.integers(length))
    reader.require_end()
    return glyphs, strings


def parse_ids(text: str, count: int) -> list[int]:
    result = []
    for part in text.split(","):
        bounds = part.split("-")
        if len(bounds) == 1:
            values = [int(bounds[0])]
        elif len(bounds) == 2:
            first, last = map(int, bounds)
            if first > last:
                raise ValueError("字符串范围必须递增")
            values = range(first, last + 1)
        else:
            raise ValueError("字符串编号格式无效")
        for value in values:
            if not 1 <= value <= count:
                raise ValueError(f"字符串编号越界，{value}/{count}")
            if value not in result:
                result.append(value)
    return result


def render_strings(base: list[Glyph], custom: list[Glyph], strings: list[tuple[int, ...]],
                   ids: list[int], output: Path, width: int, scale: int) -> None:
    from PIL import Image, ImageDraw

    # 原格式保留 0 换行、1 改色及其后色值、2 还原色、3 空格。
    # 其余索引先引用 basefont，随后接当前 SBN 的独立字形。
    glyphs = base + custom
    line_height = max(glyph.height for glyph in glyphs) + 3
    canvas = Image.new("RGB", (width, max(100, sum(len(strings[i - 1]) + 2 for i in ids) * line_height)), "white")
    draw = ImageDraw.Draw(canvas)
    y = 0
    for string_id in ids:
        draw.text((0, y), f"ID {string_id}", fill="black")
        y += 14
        x = 0
        color = (0, 0, 0)
        values = strings[string_id - 1]
        index = 0
        while index < len(values):
            value = values[index]
            index += 1
            if value == 0:
                x = 0
                y += line_height
                continue
            if value == 1:
                if index == len(values):
                    raise ValueError(f"字符串 {string_id} 的颜色控制码被截断")
                packed = values[index]
                index += 1
                color = ((packed >> 16) & 255, (packed >> 8) & 255, packed & 255)
                continue
            if value == 2:
                color = (0, 0, 0)
                continue
            if value == 3:
                x += 6
                continue
            glyph_index = value - 4
            if not 0 <= glyph_index < len(glyphs):
                raise ValueError(f"字符串 {string_id} 引用了不存在的字形 {value}")
            glyph = glyphs[glyph_index]
            if x + glyph.width > width:
                x = 0
                y += line_height
            mask = Image.new("1", (glyph.width, glyph.height))
            pixels = mask.load()
            words = struct.unpack("<" + "I" * (len(glyph.bitmap) // 4), glyph.bitmap)
            for bit in range(glyph.width * glyph.height):
                if (words[bit // 32] >> (bit % 32)) & 1:
                    pixels[bit % glyph.width, bit // glyph.width] = 1
            canvas.paste(color, (x, y, x + glyph.width, y + glyph.height), mask)
            x += glyph.width
        y += line_height + 12
    output.parent.mkdir(parents=True, exist_ok=True)
    canvas.crop((0, 0, width, max(1, y))).resize((width * scale, max(1, y) * scale)).save(output)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--basefont", type=Path)
    parser.add_argument("--ids", default="1")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--json", type=Path)
    parser.add_argument("--width", type=int, default=600)
    parser.add_argument("--scale", type=int, default=2)
    args = parser.parse_args()
    if not 48 <= args.width <= 4000 or not 1 <= args.scale <= 8:
        parser.error("图片宽度应为 48..4000，放大倍数应为 1..8")
    data = args.source.read_bytes()
    custom, strings = parse_sbn(data)
    ids = parse_ids(args.ids, len(strings))
    base_path = args.basefont or args.source.with_name("basefont.sbn")
    line_height, base = parse_basefont(base_path.read_bytes())
    result = {
        "source": str(args.source.resolve()),
        "source_sha256": hashlib.sha256(data).hexdigest(),
        "base_glyph_count": len(base),
        "custom_glyph_count": len(custom),
        "custom_glyph_first_code": len(base) + 4,
        "base_line_height": line_height,
        "string_count": len(strings),
        "string_id_origin": 1,
        "strings": [{"id": value, "glyph_codes": strings[value - 1]} for value in ids],
    }
    if args.output:
        render_strings(base, custom, strings, ids, args.output, args.width, args.scale)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: value for key, value in result.items() if key != "strings"}, ensure_ascii=False))


if __name__ == "__main__":
    main()
