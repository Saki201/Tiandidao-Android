"""按 Hebdomad 已恢复的实际 SST 读取器解析脚本并检查原生操作兼容性。"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import pathlib
import struct
import sys


ROOT = pathlib.Path(__file__).resolve().parents[1]
ORIGINAL = ROOT.parent / "7Days-AN" / "Hebdomad-android" / "assets"
TYPE_NAMES = ["char", "short", "int", "str", "bool", "fixed", "ref"]


class ParseError(ValueError):
    pass


class Reader:
    def __init__(self, data: bytes, operations: dict[int, dict]) -> None:
        self.data = data
        self.pos = 0
        self.operations = operations
        self.counts: collections.Counter[int] = collections.Counter()
        self.mismatches = []
        self.nodes = 0

    def take(self, length: int) -> bytes:
        if length < 0 or length > len(self.data) - self.pos:
            raise ParseError(f"偏移 0x{self.pos:x} 的 {length} 字节超出文件")
        result = self.data[self.pos : self.pos + length]
        self.pos += length
        return result

    def u16(self) -> int:
        return struct.unpack("<H", self.take(2))[0]

    def value(self) -> dict:
        start = self.pos
        kind = self.u16()
        length = self.u16()
        if length % 2:
            raise ParseError(f"偏移 0x{start:x} 的参数长度为奇数 {length}")
        raw = self.take(length)
        result = {"offset": start, "type": kind, "size": length, "raw": raw.hex()}
        if kind in {0, 1, 2, 4, 5} and length == 4:
            value = struct.unpack("<i", raw)[0]
            result["value"] = value / 65536 if kind == 5 else value
        elif kind == 6 and length == 4:
            index, scope = struct.unpack("<HH", raw)
            result.update(index=index, scope=scope)
        elif kind == 3:
            # 引擎按 Latin-1 单字节字串解码，避免把中文脚本中的任意字节误当 UTF-8。
            result["value"] = raw.split(b"\0", 1)[0].decode("latin-1")
        return result

    def statement(self, depth: int = 1) -> dict:
        if depth > 64:
            raise ParseError("语句嵌套超过实际读取器的 64 层限制")
        start = self.pos
        operation, continuation, count = self.u16(), self.u16(), self.u16()
        self.nodes += 1
        self.counts[operation] += 1
        definition = self.operations.get(operation)
        result = {
            "offset": start,
            "op": operation,
            "name": definition["name"] if definition else f"OP_{operation:X}",
            "continuation": continuation,
            "arguments": [self.value() for _ in range(count)],
        }
        if definition and definition["argc"] >= 0 and definition["argc"] != count:
            self.mismatches.append({
                "offset": start, "op": operation, "name": definition["name"],
                "expected": definition["argc"], "actual": count,
            })
        marker = self.u16()
        if marker == 6:
            size, index, scope = self.u16(), self.u16(), self.u16()
            if size != 4:
                raise ParseError(f"偏移 0x{self.pos-8:x} 的结果引用长度并非 4")
            result["result"] = {"index": index, "scope": scope}
        elif marker != 0x24:
            raise ParseError(f"偏移 0x{self.pos-2:x} 有未知结果标记 0x{marker:x}")
        children = [self.statement(depth + 1) for _ in range(self.u16())]
        prerequisites = [self.statement(depth + 1) for _ in range(self.u16())]
        if children:
            result["children"] = children
        if prerequisites:
            result["pre"] = prerequisites
        return result

    def function(self) -> dict:
        start = self.pos
        parameters = [self.u16() for _ in range(self.u16())]
        local_initializers = [self.statement() for _ in range(self.u16())]
        body = [self.statement() for _ in range(self.u16())]
        return {"offset": start, "parameters": parameters, "locals": local_initializers, "body": body}

    def script(self) -> dict:
        globals_ = [self.u16() for _ in range(self.u16())]
        has_main = self.u16()
        if has_main not in {0, 1}:
            raise ParseError(f"无效的 main 存在标记 {has_main}")
        main = self.function() if has_main else None
        functions = [self.function() for _ in range(self.u16())]
        if self.pos != len(self.data):
            raise ParseError(f"解析后还有 {len(self.data) - self.pos} 个未消费字节")
        return {"globals": globals_, "main": main, "functions": functions}


def operations_from_elf(path: pathlib.Path) -> dict[int, dict]:
    data = path.read_bytes()
    if data[:6] != b"\x7fELF\x01\x01":
        raise ParseError("操作表输入必须是已知的 32 位小端 ELF")
    expected = "2d4833b0203ad4b3285ae2757e3a1fee0981976051666539c1ef27155e10117d"
    if hashlib.sha256(data).hexdigest() != expected:
        raise ParseError("引擎摘要不匹配，不能套用固定操作表地址")
    phoff = struct.unpack_from("<I", data, 28)[0]
    phsize, phcount = struct.unpack_from("<HH", data, 42)
    segments = [struct.unpack_from("<8I", data, phoff + phsize * i) for i in range(phcount)]

    def read(address: int, length: int) -> bytes:
        for kind, offset, virtual, _, size, *_ in segments:
            if kind == 1 and virtual <= address and address + length <= virtual + size:
                return data[offset + address - virtual : offset + address - virtual + length]
        raise ParseError(f"操作表地址 0x{address:x} 超出 ELF 文件映射")

    result = {}
    # 起止地址来自 FUN_00067848 的二分查表，记录宽度为 12 字节，共 253 条。
    for address in range(0x3CB5EC, 0x3CC1C8, 12):
        operation, padding, name_address, argc = struct.unpack("<HHIi", read(address, 12))
        name = read(name_address, 128).split(b"\0", 1)[0].decode("ascii")
        if padding or operation in result:
            raise ParseError("操作表含重复操作或异常填充")
        result[operation] = {"name": name, "argc": argc}
    if len(result) != 253:
        raise ParseError("操作表数量异常")
    return result


def spk_scripts(path: pathlib.Path):
    data = path.read_bytes()
    count = struct.unpack_from("<h", data)[0]
    entries = []
    for index in range(count):
        name, offset = struct.unpack_from("<64sI", data, 2 + 68 * index)
        entries.append((name.split(b"\0", 1)[0].decode("ascii").replace("\\", "/"), offset))
    for index, (name, offset) in enumerate(entries):
        if name.lower().endswith(".sst"):
            end = entries[index + 1][1] if index + 1 < count else len(data)
            yield name, data[offset:end]


def analyze(name: str, data: bytes, operations: dict[int, dict], output: pathlib.Path | None) -> dict:
    reader = Reader(data, operations)
    summary = {"file": name, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
    try:
        ast = reader.script()
        summary.update(parsed=True, globals=len(ast["globals"]), functions=len(ast["functions"]), nodes=reader.nodes)
        if output:
            relative = pathlib.PurePosixPath(name.replace("\\", "/"))
            if relative.is_absolute() or ".." in relative.parts or any(":" in part for part in relative.parts):
                raise ParseError("脚本名称包含不安全的输出路径")
            target = output / relative.with_suffix(".json")
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(json.dumps(ast, ensure_ascii=True, indent=2) + "\n", encoding="utf-8")
    except (ParseError, struct.error) as error:
        summary.update(parsed=False, error=str(error), stopped_at=reader.pos)
    summary["operations"] = dict(sorted(reader.counts.items()))
    summary["unknown_operations"] = {str(op): count for op, count in sorted(reader.counts.items()) if op not in operations}
    summary["argument_mismatches"] = reader.mismatches
    return summary


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=pathlib.Path, default=ORIGINAL / "engine.arm")
    parser.add_argument("--data", type=pathlib.Path, default=ROOT / "extracted" / "res")
    parser.add_argument("--output", type=pathlib.Path, default=ROOT / "analysis" / "script_vm")
    parser.add_argument("--ast", action="store_true", help="保存每个完整解析脚本的 AST，保留原始参数字节。")
    args = parser.parse_args()
    operations = operations_from_elf(args.engine)
    args.output.mkdir(parents=True, exist_ok=True)
    sources = [("七夜", list(spk_scripts(ORIGINAL / "res.spk")))]
    sources.append(("天地道", [(p.relative_to(args.data).as_posix(), p.read_bytes()) for p in sorted(args.data.rglob("*.sst"))]))
    report = {"reader_functions": ["0x693b4", "0x68c94", "0x67848", "0x666b0", "0x66444"], "operations": operations, "games": {}}
    for title, files in sources:
        results = [analyze(name, data, operations, args.output / "ast" / title if args.ast else None) for name, data in files]
        counts = collections.Counter()
        for result in results:
            counts.update(result["operations"])
        report["games"][title] = {
            "files": len(results), "parsed": sum(row["parsed"] for row in results),
            "operations": dict(sorted(counts.items())),
            "unknown_operations": {op: count for op, count in sorted(counts.items()) if op not in operations},
            "argument_mismatches": sum(len(row["argument_mismatches"]) for row in results),
            "results": results,
        }
    target = args.output / "sst-compatibility.json"
    target.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"report": str(target), "summary": {name: {k: v for k, v in game.items() if k != "results" and k != "operations"} for name, game in report["games"].items()}}, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
