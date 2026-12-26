"""离线执行两个 GameSI 初始化器，核对并提取原版 SST 原生函数表。"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import struct
import sys

from unicorn import UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_SP


ROOT = pathlib.Path(__file__).resolve().parents[1]
BASE = 0x8000
OBJECT = 0x20000000
STACK = 0x30000000
RETURN = 0x40000000


def extract(data: bytes, constructor: int) -> tuple[list[dict], list[dict]]:
    emulator = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    code_offset = struct.unpack_from("<I", data, 100)[0]
    code_size = struct.unpack_from("<I", data, 48)[0]
    if code_offset != 0x9C or struct.unpack_from("<I", data, 76)[0] != BASE:
        raise ValueError("原程序映射布局不匹配")
    emulator.mem_map(BASE, (code_size + 4095) & ~4095)
    emulator.mem_write(BASE, data[code_offset : code_offset + code_size])
    emulator.mem_map(OBJECT, 0x10000)
    emulator.mem_map(STACK, 0x10000)
    emulator.mem_map(RETURN, 0x1000)
    emulator.reg_write(UC_ARM_REG_SP, STACK + 0xFFF0)
    emulator.reg_write(UC_ARM_REG_LR, RETURN)
    emulator.reg_write(UC_ARM_REG_R0, OBJECT)
    skipped_calls = []

    def observe(uc: Uc, address: int, size: int, _: object) -> None:
        instruction = struct.unpack("<I", bytes(uc.mem_read(address, 4)))[0]
        if instruction & 0x0F000000 != 0x0B000000:
            return
        relative = instruction & 0xFFFFFF
        if relative & 0x800000:
            relative -= 0x1000000
        target = address + 8 + relative * 4
        # 仅为了抄录初始化器明确写入的函数表，跳过两个与该字段无关的基类初始化。
        # 这里绝不运行游戏；实际游戏后端必须执行原始完整初始化逻辑。
        if target not in {0x1469E0, 0x104D0}:
            raise ValueError(f"初始化路径包含未核验调用 0x{target:x}")
        skipped_calls.append({"site": address, "target": target})
        uc.reg_write(UC_ARM_REG_PC, address + 4)

    emulator.hook_add(UC_HOOK_CODE, observe)
    emulator.emu_start(constructor, RETURN, count=20000)
    if emulator.reg_read(UC_ARM_REG_PC) != RETURN:
        raise ValueError("初始化器没有在限定指令数内完整返回")
    if len(skipped_calls) != 2:
        raise ValueError("基类初始化调用次数发生变化")
    entries = []
    for opcode in range(0x2B, 0x132):
        offset = 0x7C + 8 * (opcode - 0x2B)
        target, adjustment = struct.unpack("<II", bytes(emulator.mem_read(OBJECT + offset, 8)))
        if not BASE <= target < BASE + code_size or adjustment:
            raise ValueError(f"操作 0x{opcode:x} 含无效回调或非零 this 调整")
        entries.append({"op": opcode, "op_hex": f"0x{opcode:X}", "function": target, "function_hex": f"0x{target:X}", "this_adjustment": adjustment})
    return entries, skipped_calls


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--e32", type=pathlib.Path, default=ROOT / "analysis" / "e32" / "HellStrikerII.raw-e32.bin")
    parser.add_argument("--output", type=pathlib.Path, default=ROOT / "analysis" / "script_vm" / "native-dispatch.json")
    args = parser.parse_args()
    data = args.e32.read_bytes()
    expected = "9ef480e32b2efff091e3b9db09b12e13bc1bb76d0f4e9a1a85090943440b077c"
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError("原程序摘要不匹配，不能套用固定初始化器地址")
    first, calls_a = extract(data, 0x6BAD4)
    second, calls_b = extract(data, 0x6DA68)
    if first != second:
        raise ValueError("两个原版初始化器产生不同的回调表")
    result = {
        "e32_sha256": hashlib.sha256(data).hexdigest(),
        "constructors": [0x6BAD4, 0x6DA68],
        "dispatch_function": "0x6FCB0",
        "dispatch_arguments": "callback(GameSI* this, ScriptValue** values, uint32 argc, ScriptValue* output)",
        "callback_return_type": "not inferred",
        "table_offset_in_object": "0x7C",
        "entry_bytes": 8,
        "entry_count": len(first),
        "constructor_tables_identical": True,
        "initializer_only_skipped_calls": [calls_a, calls_b],
        "entries": first,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"output": str(args.output), "entries": len(first), "first": first[:5], "last": first[-3:]}, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
