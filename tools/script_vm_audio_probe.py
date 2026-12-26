"""在原 ARM 混音器上验证宿主桥的 92 字节流布局和 PCM 边界。"""

from __future__ import annotations

import hashlib
import json
import pathlib
import struct
import sys

from unicorn import UC_ARCH_ARM, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn.arm_const import UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_SP


ROOT = pathlib.Path(__file__).resolve().parents[1]
CODE_BASE = 0x8000
DEVICE = 0x20000100
STREAM = 0x20001000
PCM = 0x20002000
ACCUMULATOR = 0x20003000
SOURCES = 0x20004000
OUTPUT_OBJECT = 0x20008000
OUTPUT_VTABLE = 0x20008100
RETURN = 0x40000000
WRITE = 0x60000000


def probe(image: bytes, channels: list[dict], expected: list[int]) -> dict:
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    code_size = struct.unpack_from("<I", image, 48)[0]
    uc.mem_map(CODE_BASE, (code_size + 4095) & ~4095)
    uc.mem_write(CODE_BASE, image[0x9C : 0x9C + code_size])
    for address, size in [(0x20000000, 0x10000), (0x30000000, 0x10000), (RETURN, 0x1000), (WRITE, 0x1000)]:
        uc.mem_map(address, size)

    def word(address: int, value: int) -> None:
        uc.mem_write(address, struct.pack("<I", value & 0xFFFFFFFF))

    word(DEVICE + 4, 8)
    for channel in range(8):
        word(DEVICE + 180 + channel * 4, 1)
    for index, channel in enumerate(channels):
        samples = channel["samples"]
        source = SOURCES + 0x400 * index
        uc.mem_write(source, struct.pack("<" + "h" * len(samples), *samples))
        for offset, value in [
            (20, source), (52, len(samples)), (84, 0), (116, channel.get("gain", 8)),
            (148, int(channel.get("loop", False))), (180, 0), (212, int(channel.get("linear", False))),
        ]:
            word(DEVICE + offset + 4 * index, value)
    for offset, value in [
        (16, OUTPUT_OBJECT), (64, DEVICE + 4), (68, PCM), (72, ACCUMULATOR),
        (76, 0x10000320), (80, PCM),
    ]:
        word(STREAM + offset, value)
    word(OUTPUT_OBJECT, OUTPUT_VTABLE)
    word(OUTPUT_VTABLE + 36, WRITE)
    uc.reg_write(UC_ARM_REG_R0, STREAM)
    uc.reg_write(UC_ARM_REG_SP, 0x3000FFF0)
    uc.reg_write(UC_ARM_REG_LR, RETURN)
    captures = []
    counts = {"lock": 0, "unlock": 0, "zero": 0, "write": 0}

    def finish_call(emulator: Uc) -> None:
        emulator.reg_write(UC_ARM_REG_R0, 0)
        emulator.reg_write(UC_ARM_REG_PC, emulator.reg_read(UC_ARM_REG_LR))

    def intercept(emulator: Uc, address: int, size: int, _: object) -> None:
        if 0xBA140 <= address < 0xBA730:
            return
        if address in {0x150454, 0x15053C}:
            counts["lock" if address == 0x150454 else "unlock"] += 1
            if emulator.reg_read(UC_ARM_REG_R0) != DEVICE + 248:
                raise ValueError("混音器访问了与宿主布局不同的互斥锁字段")
        elif address == 0xBB6F8:
            counts["zero"] += 1
            target, length = emulator.reg_read(UC_ARM_REG_R0), emulator.reg_read(UC_ARM_REG_R1)
            if target != ACCUMULATOR or length != 1600:
                raise ValueError("混音器零填充范围与宿主布局不一致")
            emulator.mem_write(target, b"\0" * length)
        elif address == WRITE:
            counts["write"] += 1
            if emulator.reg_read(UC_ARM_REG_R0) != OUTPUT_OBJECT or emulator.reg_read(UC_ARM_REG_R1) != STREAM + 76:
                raise ValueError("原虚拟输出调用参数不匹配")
            length, pointer = struct.unpack("<II", bytes(emulator.mem_read(STREAM + 76, 8)))
            if length & 0x0FFFFFFF != 800 or pointer != PCM:
                raise ValueError("原虚拟输出提交了其他格式或长度")
            captures.append(bytes(emulator.mem_read(pointer, 800)))
        else:
            raise ValueError(f"原混音器意外调用未核验入口 0x{address:x}")
        finish_call(emulator)

    uc.hook_add(UC_HOOK_CODE, intercept)
    uc.emu_start(0xBA140, RETURN, count=1000000)
    if uc.reg_read(UC_ARM_REG_PC) != RETURN or len(captures) != 1:
        raise ValueError("原混音器未正常返回或输出次数错误")
    actual = list(struct.unpack("<400h", captures[0]))
    if actual != expected:
        position = next(index for index, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1])
        raise ValueError(f"原混音输出在样本 {position} 与基准不一致 {actual[position]} != {expected[position]}")
    if counts != {"lock": 1, "unlock": 1, "zero": 1, "write": 1}:
        raise ValueError("原混音器对宿主服务的调用次数异常")
    return {
        "frames": 400, "bytes": len(captures[0]), "sha256": hashlib.sha256(captures[0]).hexdigest(),
        "nonzero_samples": sum(value != 0 for value in actual), "peak": max(abs(value) for value in actual),
        "host_calls": counts,
        "cursors": [struct.unpack("<I", bytes(uc.mem_read(DEVICE + 84 + index * 4, 4)))[0] for index in range(len(channels))],
    }


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    image = (ROOT / "analysis" / "e32" / "HellStrikerII.raw-e32.bin").read_bytes()
    expected_hash = "9ef480e32b2efff091e3b9db09b12e13bc1bb76d0f4e9a1a85090943440b077c"
    if hashlib.sha256(image).hexdigest() != expected_hash:
        raise ValueError("原程序摘要不匹配")
    waveform = [-32768, -20000, -1, 0, 1, 20000, 32767, 12345] * 50
    fixtures = {
        "inactive_channels": ([], [0] * 400),
        "single_channel_identity": ([{"samples": waveform}], waveform),
        "positive_clipping": ([{"samples": [30000] * 400}] * 2, [32767] * 400),
        "negative_clipping": ([{"samples": [-30000] * 400}] * 2, [-32768] * 400),
        "linear_gain_255": ([{"samples": waveform, "linear": True, "gain": 255}], [value * 255 // 256 for value in waveform]),
        "looping_source": ([{"samples": [123, -456, 789], "loop": True}], ([123, -456, 789] * 134)[:400]),
    }
    result = {"original_mixer": "0xBA140", "e32_sha256": expected_hash, "fixture_results": {}}
    for name, (channels, expected) in fixtures.items():
        result["fixture_results"][name] = probe(image, channels, expected)
    target = ROOT / "analysis" / "script_vm" / "audio-probe.json"
    target.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"output": str(target), "passed": list(result["fixture_results"])}, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
