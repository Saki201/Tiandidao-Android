"""在本机执行原 ARM 构造链并记录第一个未适配的平台调用。

此工具用于验证移植地址和 ABI，Android 交付仍运行原生 ARM 后端。
仅实现已确认语义的堆、内存和算术接口，未知调用立即中止。
"""

from __future__ import annotations

import argparse
import collections
import hashlib
import json
import math
import os
import struct
import time
from pathlib import Path

from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_INVALID
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3
from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC


class Probe:
    def __init__(self, directory: Path):
        self.directory = directory
        self.report = json.loads((directory / "image-report.json").read_text(encoding="utf-8"))
        self.imports = json.loads((directory / "resolved-imports-ida.json").read_text(encoding="utf-8"))
        self.machine = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        self.machine.mem_map(0x8000, 0x200000)
        raw = (directory / "HellStrikerII.raw-e32.bin").read_bytes()
        self.machine.mem_write(0x8000, raw[156:156 + self.report["header"]["code_size"]])
        self.machine.mem_map(0x02000000, 0x10000)
        self.machine.mem_map(0x02010000, 0x1000)
        # memcpy 的普通 ARM 实现避免逐像素跨 Python 回调，语义与目标 libc 相同。
        self.machine.mem_write(0x02010000, struct.pack("<9I", 0xE92D0009, 0xE3520000, 0x0A000003, 0xE4D13001, 0xE4C03001, 0xE2522001, 0x1AFFFFFB, 0xE8BD0009, 0xE12FFF1E))
        self.machine.mem_map(0x10000000, 0x08000000)
        self.machine.mem_map(0x30000000, 0x00800000)
        self.machine.mem_map(0x40000000, 0x1000)
        self.machine.mem_write(0x40000000, b"\x1e\xff\x2f\xe1")
        self.heap_next = 0x10000000
        self.allocations = {}
        self.calls = collections.Counter()
        self.trace = []
        self.error = None
        self.stub_names = {}
        self.handles = {}
        self.next_handle = 0xA000
        self.files = {}
        self.file_events = []
        self.game_directory = directory.parents[1] / "extracted" / "sis" / "system" / "apps" / "HellStrikerII"
        self.started = time.perf_counter()
        self.clock_microseconds = 0
        self.frames = []
        self.framebuffer = self.allocate(320 * 240 * 4)
        symbols = {}
        for block in self.imports["imports"]:
            for entry in block["entries"]:
                name = entry["symbol"]
                if name not in symbols:
                    target = 0x02010000 if name == "memcpy" else 0x02000000 + 16 * len(symbols)
                    symbols[name] = target
                    self.stub_names[target] = name
                    if name != "memcpy":
                        self.machine.mem_write(target, b"\x1e\xff\x2f\xe1" + bytes(12))
                target = symbols[name] + entry["addend"]
                self.write32(entry["virtual_address"], target)
        self.machine.hook_add(UC_HOOK_CODE, self.on_import, begin=0x02000000, end=0x0200FFFF)
        self.machine.hook_add(UC_HOOK_CODE, self.on_stop, begin=0x40000000, end=0x40000000)
        self.machine.hook_add(UC_HOOK_MEM_INVALID, self.on_bad_memory)
        self.platform = {
            0xBCD54: self.video_create,
            0xBCE04: lambda _: 0,
            0xBCEC8: lambda _: self.framebuffer,
            0xBCEF8: self.video_present,
            0xBCE34: lambda _: 0,
            0xBCE64: lambda _: 0,
            0xBD2AC: lambda _: self.clock_microseconds,
            0xBD3A8: self.sleep,
            0xBACE4: self.audio_create,
            0xC100C: lambda _: 1,
            0xBCF28: lambda _: 0,
        }
        for address in self.platform:
            self.machine.hook_add(UC_HOOK_CODE, self.on_platform, begin=address, end=address)
        for address in [0x7B550, 0x106D9C, 0x128B74, 0xC5AA4, 0x1123D0, 0x7BB38]:
            self.machine.hook_add(UC_HOOK_CODE, self.on_marker, begin=address, end=address)

    def allocate(self, size: int) -> int:
        size = max(16, (size + 15) & ~15)
        target = self.heap_next
        if target + size > 0x18000000:
            raise ValueError("探针堆空间不足")
        self.heap_next += size
        self.allocations[target] = size
        return target

    def write32(self, address: int, value: int) -> None:
        self.machine.mem_write(address, struct.pack("<I", value & 0xFFFFFFFF))

    def read32(self, address: int) -> int:
        return struct.unpack("<I", self.machine.mem_read(address, 4))[0]

    def descriptor(self, address: int) -> tuple[int, int, int]:
        header = self.read32(address)
        kind, length = header >> 28, header & 0x0FFFFFFF
        if kind == 0:
            return address + 4, length, self.allocations.get(address, length + 4) - 4
        if kind == 1:
            return self.read32(address + 4), length, length
        if kind in [2, 4]:
            pointer = self.read32(address + 8)
            return pointer + (4 if kind == 4 else 0), length, self.read32(address + 4)
        if kind == 3:
            return address + 8, length, self.read32(address + 4)
        raise ValueError("未知描述符类型 " + str(kind))

    def set_length(self, address: int, length: int) -> None:
        pointer, _, maximum = self.descriptor(address)
        if length > maximum:
            raise ValueError("描述符长度超出容量")
        header = self.read32(address)
        self.write32(address, (header & 0xF0000000) | length)
        if header >> 28 == 4:
            self.write32(pointer - 4, length)

    def wide_string(self, pointer: int) -> str:
        raw = bytearray()
        for index in range(2048):
            word = bytes(self.machine.mem_read(pointer + 2 * index, 2))
            if word == b"\0\0":
                return raw.decode("utf-16le")
            raw.extend(word)
        raise ValueError("宽字符串未终止")

    def file_path(self, descriptor: int, writing: bool = False) -> Path:
        pointer, length, _ = self.descriptor(descriptor)
        text = bytes(self.machine.mem_read(pointer, length * 2)).decode("utf-16le")
        normalized = text.replace("\\", "/")
        prefix = "/system/apps/hellstrikerii/"
        offset = normalized.lower().find(prefix)
        if offset >= 0:
            normalized = normalized[offset + len(prefix):]
        normalized = normalized.removeprefix("./").lstrip("/")
        parts = Path(normalized).parts
        if not parts or any(part in ["..", "."] or ":" in part for part in parts):
            raise ValueError("原程序请求了虚拟根目录之外的路径 " + text)
        target = self.game_directory
        for part in parts:
            matches = [p for p in target.iterdir() if p.name.lower() == part.lower()]
            target = matches[0] if matches else target / part
        overlay = self.directory / "probe-state" / Path(*parts)
        if writing:
            overlay.parent.mkdir(parents=True, exist_ok=True)
            if not overlay.exists() and target.exists():
                overlay.write_bytes(target.read_bytes())
            return overlay
        if overlay.exists():
            return overlay
        return target

    def arguments(self) -> list[int]:
        return [self.machine.reg_read(r) for r in [UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3]]

    def returned(self, value: int, second: int | None = None) -> None:
        self.machine.reg_write(UC_ARM_REG_R0, value & 0xFFFFFFFF)
        if second is not None:
            self.machine.reg_write(UC_ARM_REG_R1, second & 0xFFFFFFFF)
        self.machine.reg_write(UC_ARM_REG_PC, self.machine.reg_read(UC_ARM_REG_LR))

    def record(self, kind: str, name: str, address: int) -> None:
        self.trace.append({"kind": kind, "name": name, "address": address, "lr": self.machine.reg_read(UC_ARM_REG_LR), "arguments": self.arguments()})

    def on_marker(self, machine: Uc, address: int, size: int, _: object) -> None:
        self.record("core", hex(address), address)

    def on_stop(self, machine: Uc, address: int, size: int, _: object) -> None:
        machine.emu_stop()

    def on_bad_memory(self, machine: Uc, access: int, address: int, size: int, value: int, _: object) -> bool:
        self.error = {"kind": "memory", "access": access, "address": address, "size": size, "pc": machine.reg_read(UC_ARM_REG_PC), "lr": machine.reg_read(UC_ARM_REG_LR)}
        return False

    def video_create(self, arguments: list[int]) -> int:
        canvas = self.allocate(168)
        self.write32(arguments[0] + 8, canvas)
        self.write32(canvas + 48, self.framebuffer)
        return canvas

    def new_handle(self, kind: str, value: int) -> int:
        handle = self.next_handle
        self.next_handle += 1
        self.handles[handle] = {"kind": kind, "value": value}
        return handle

    def audio_create(self, arguments: list[int]) -> int:
        # 保留原八声道数据布局，仅替换 Symbian 线程、锁与音频流的创建。
        device = arguments[0]
        self.machine.mem_write(device, bytes(268))
        self.write32(device, 0x161D08)
        self.write32(device + 4, 7)
        for channel in range(8):
            self.write32(device + 180 + 4 * channel, 1)
        self.write32(device + 244, self.new_handle("semaphore", 1))
        self.write32(device + 248, self.new_handle("mutex", 0))
        self.write32(device + 264, 1)
        return device

    def sleep(self, arguments: list[int]) -> int:
        self.clock_microseconds += arguments[0]
        return 0

    def video_present(self, arguments: list[int]) -> int:
        data = bytes(self.machine.mem_read(self.framebuffer, 320 * 240 * 4))
        checksum = hashlib.sha256(data).hexdigest()
        changed = not self.frames or self.frames[-1]["sha256"] != checksum
        self.frames.append({"number": len(self.frames), "sha256": checksum, "nonzero_bytes": len(data) - data.count(0), "clock_microseconds": self.clock_microseconds})
        if len(self.frames) in [1, 5, 15, 30, 60, 90, 120] or changed and len(self.frames) <= 120:
            self.save_frame("frame-" + str(len(self.frames)).zfill(3) + "-portrait.png")
        return 0

    def save_frame(self, filename: str) -> str:
        from PIL import Image
        data = bytes(self.machine.mem_read(self.framebuffer, 320 * 240 * 4))
        image = Image.frombytes("RGB", (240, 320), data, "raw", "BGRX")
        path = self.directory / filename
        image.save(path)
        return str(path)

    def on_platform(self, machine: Uc, address: int, size: int, _: object) -> None:
        self.record("platform", hex(address), address)
        self.returned(self.platform[address](self.arguments()))

    def on_import(self, machine: Uc, address: int, size: int, _: object) -> None:
        name = self.stub_names.get(address)
        if not name:
            self.error = {"kind": "data_import_executed", "address": address}
            machine.emu_stop()
            return
        self.calls[name] += 1
        arguments = self.arguments()
        a, b, c, d = arguments
        if name in ["_Znwj", "_Znaj", "_ZN4User5AllocEi", "_ZN4User6AllocLEi", "_ZN4User6AllocZEi", "_ZN4User7AllocZLEi"]:
            self.returned(self.allocate(a))
        elif name in ["_ZdlPv", "_ZdaPv", "_ZN4User4FreeEPv"]:
            self.returned(0)
        elif name in ["memcpy", "memmove", "wordmove"]:
            machine.mem_write(a, bytes(machine.mem_read(b, c)))
            self.returned(a)
        elif name == "memset":
            machine.mem_write(a, bytes([b & 255]) * c)
            self.returned(a)
        elif name == "memclr":
            machine.mem_write(a, bytes(b))
            self.returned(a)
        elif name == "memcompare":
            left, right = bytes(machine.mem_read(a, b)), bytes(machine.mem_read(c, d))
            value = next((x - y for x, y in zip(left, right) if x != y), len(left) - len(right))
            self.returned(value)
        elif name == "_ZN4User7ReAllocEPvii":
            target = self.allocate(b)
            if a:
                machine.mem_write(target, bytes(machine.mem_read(a, min(b, self.allocations[a]))))
            self.returned(target)
        elif name in ["_ZN7TPtrC16C1EPKt", "_ZN7TPtrC16C1EPKti"]:
            length = len(self.wide_string(b)) if name.endswith("EPKt") else c
            self.write32(a, 0x10000000 | length)
            self.write32(a + 4, b)
            self.returned(a)
        elif name in ["_ZN5TPtr8C1EPhii", "_ZN5TPtr8C2EPhii"]:
            self.write32(a, 0x20000000 | c)
            self.write32(a + 4, d)
            self.write32(a + 8, b)
            self.returned(a)
        elif name in ["_ZNK7TDesC163PtrEv", "_ZNK6TDesC83PtrEv"]:
            self.returned(self.descriptor(a)[0])
        elif name == "_ZN10TBufBase16C2Ei" or name == "_ZN9TBufBase8C2Ei":
            self.write32(a, 0x30000000)
            self.write32(a + 4, b)
            self.returned(a)
        elif name == "_ZN6HBufC84NewLEi":
            target = self.allocate(a + 4)
            self.write32(target, 0)
            self.returned(target)
        elif name == "_ZN6HBufC83DesEv":
            self.write32(a, 0x40000000 | self.read32(b))
            self.write32(a + 4, self.allocations[b] - 4)
            self.write32(a + 8, b)
            self.returned(a)
        elif name == "_ZN5TDes84CopyEPKhi":
            pointer, _, maximum = self.descriptor(a)
            if c > maximum:
                raise ValueError("描述符复制溢出")
            machine.mem_write(pointer, bytes(machine.mem_read(b, c)))
            self.set_length(a, c)
            self.returned(a)
        elif name == "_ZN5TDes84ZeroEv":
            self.set_length(a, 0)
            self.returned(a)
        elif name == "_ZN3RFs7ConnectEi":
            self.write32(a, self.new_handle("filesystem", 1))
            self.returned(0)
        elif name == "_ZN11RHandleBase5CloseEv":
            self.handles.pop(self.read32(a), None)
            self.write32(a, 0)
            self.returned(0)
        elif name in ["_ZN5RFile4OpenER3RFsRK7TDesC16j", "_ZN5RFile6CreateER3RFsRK7TDesC16j", "_ZN5RFile7ReplaceER3RFsRK7TDesC16j"]:
            target = self.file_path(c, bool(d & 0x200))
            mode = "rb"
            if name.startswith("_ZN5RFile6Create"):
                mode = "x+b"
            elif name.startswith("_ZN5RFile7Replace"):
                mode = "w+b"
            elif d & 0x200:
                mode = "r+b"
            self.file_events.append({"operation": "open", "path": str(target), "mode": mode})
            try:
                stream = target.open(mode)
            except FileNotFoundError:
                self.returned(-1)
            else:
                handle = self.new_handle("file", 1)
                self.files[handle] = stream
                self.write32(a, self.read32(b))
                self.write32(a + 4, handle)
                self.returned(0)
        elif name == "_ZNK5RFile4SizeERi":
            stream = self.files[self.read32(a + 4)]
            self.write32(b, os.fstat(stream.fileno()).st_size)
            self.returned(0)
        elif name == "_ZNK5RFile4SeekE5TSeekRi":
            stream = self.files[self.read32(a + 4)]
            result = stream.seek(signed(self.read32(c)), b - 1)
            self.write32(c, result)
            self.returned(0)
        elif name == "_ZNK5RFile4ReadER5TDes8i":
            stream = self.files[self.read32(a + 4)]
            pointer, _, maximum = self.descriptor(b)
            if c > maximum:
                raise ValueError("RFile::Read 长度超过描述符容量")
            data = stream.read(c)
            machine.mem_write(pointer, data)
            self.set_length(b, len(data))
            self.returned(0)
        elif name == "_ZN5RFile5CloseEv":
            handle = self.read32(a + 4)
            stream = self.files.pop(handle, None)
            if stream:
                stream.close()
            self.write32(a, 0)
            self.write32(a + 4, 0)
            self.returned(0)
        elif name in ["_ZN6RMutex4WaitEv", "_ZN6RMutex6SignalEv"]:
            handle = struct.unpack("<I", machine.mem_read(a, 4))[0]
            item = self.handles[handle]
            if item["kind"] != "mutex":
                raise ValueError("互斥锁句柄类型错误")
            if name.endswith("4WaitEv"):
                if item["value"]:
                    raise ValueError("单线程探针遇到阻塞互斥锁")
                item["value"] = 1
            else:
                if not item["value"]:
                    raise ValueError("互斥锁尚未持有")
                item["value"] = 0
            self.returned(0)
        elif name in ["__aeabi_idivmod", "__aeabi_uidivmod"]:
            if not b:
                raise ValueError("除零")
            if name == "__aeabi_idivmod":
                a, b = signed(a), signed(b)
            quotient = abs(a) // abs(b)
            if (a < 0) != (b < 0):
                quotient = -quotient
            self.returned(quotient, a - quotient * b)
        elif name.startswith("__aeabi_") and name in FLOAT_FUNCTIONS:
            values = FLOAT_FUNCTIONS[name](arguments)
            self.returned(*values)
        else:
            self.record("unimplemented", name, address)
            self.error = {"kind": "unimplemented_import", "symbol": name, "lr": machine.reg_read(UC_ARM_REG_LR), "arguments": arguments}
            machine.emu_stop()

    def invoke(self, address: int, *arguments: int) -> int:
        for register, value in zip([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3], arguments):
            self.machine.reg_write(register, value)
        self.machine.reg_write(UC_ARM_REG_LR, 0x40000000)
        try:
            self.machine.emu_start(address, 0x40000000, timeout=120_000_000, count=200_000_000)
        except (UcError, ValueError) as error:
            if self.error is None:
                self.error = {"kind": "execution_error", "message": str(error)}
        pc = self.machine.reg_read(UC_ARM_REG_PC)
        if self.error is None and pc != 0x40000000:
            self.error = {"kind": "execution_limit", "entry": address, "pc": pc}
        return self.machine.reg_read(UC_ARM_REG_R0)

    def game_state(self, engine: int) -> dict:
        world = self.read32(engine + 180)
        state = {
            "world_active": self.read32(engine + 20288),
            "world_background": self.read32(engine + 20292),
            "fps": self.read32(engine + 20),
            "world": world,
            "keymode": self.read32(engine + 36192),
        }
        menu = self.read32(engine + 20284)
        if menu:
            state["menu_stage"] = self.read32(menu + 644)
            state["menu_selection"] = self.read32(menu + 652)
        if world:
            player = self.read32(world + 632)
            action_map = self.read32(world + 656)
            state.update({
                "map_id": self.read32(world + 52),
                "room_id": self.read32(world + 56),
                "load_stage": self.read32(world + 1272),
                "load_frames": self.read32(world + 1276),
                "bsp_progress": signed(self.read32(world + 1312)),
                "player": player,
            })
            if action_map:
                state["action_primary"] = [self.read32(action_map + 84 + 4 * index) for index in range(8)]
            if player:
                state["player_vtable"] = self.read32(player)
                state["player_position_raw"] = [signed(self.read32(player + 12 + 4 * axis)) for axis in range(3)]
                state["player_field24_raw"] = [signed(self.read32(player + 24 + 4 * axis)) for axis in range(3)]
                state["player_movement_lock"] = self.read32(player + 1744)
                model = self.read32(player + 84)
                root = self.read32(model + 12) if model else 0
                if root:
                    state["model_position_raw"] = [signed(self.read32(root + 24 + 4 * axis)) for axis in range(3)]
                    state["model_direction_raw"] = [signed(self.read32(root + 36 + 4 * axis)) for axis in range(3)]
                    state["model_right_raw"] = [signed(self.read32(root + 48 + 4 * axis)) for axis in range(3)]
                    state["model_up_raw"] = [signed(self.read32(root + 60 + 4 * axis)) for axis in range(3)]
        return state

    def run(self, phase: str = "constructor", frame_count: int = 1, press_frames: list[int] | None = None) -> dict:
        engine = self.allocate(36212)
        video = self.allocate(12)
        triple = self.allocate(12)
        self.machine.mem_write(video, struct.pack("<III", 320, 240, 87381))
        for register, value in zip([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3], [engine, 0, video, triple]):
            self.machine.reg_write(register, value)
        self.machine.reg_write(UC_ARM_REG_SP, 0x307FF000)
        self.machine.reg_write(UC_ARM_REG_LR, 0x40000000)
        try:
            self.machine.emu_start(0x7B550, 0x40000000, timeout=60_000_000, count=50_000_000)
        except (UcError, ValueError) as error:
            if self.error is None:
                self.error = {"kind": "execution_error", "message": str(error)}
        pc = self.machine.reg_read(UC_ARM_REG_PC)
        constructor_completed = self.error is None and pc == 0x40000000
        init_completed = False
        init_return = None
        if phase in ["init", "frame"] and constructor_completed:
            self.invoke(0x7BB38, engine)
            pc = self.machine.reg_read(UC_ARM_REG_PC)
            init_return = self.machine.reg_read(UC_ARM_REG_R0)
            init_completed = self.error is None and pc == 0x40000000 and init_return == 0
        if phase == "frame" and init_completed:
            self.invoke(0x1084E8, engine)
            for frame in range(frame_count):
                if self.error:
                    break
                keyboard = self.read32(engine + 140)
                if press_frames and frame in press_frames:
                    self.invoke(0x104778, keyboard, 19, 1)
                if press_frames and frame - 1 in press_frames:
                    self.invoke(0x1049E0, keyboard, 19, 1)
                self.invoke(0x1086CC, engine)
            pc = self.machine.reg_read(UC_ARM_REG_PC)
        result = {
            "phase": "original_GameEngine_" + phase,
            "constructor_va": 0x7B550,
            "engine_object": engine,
            "engine_bytes": 36212,
            "constructor_completed": constructor_completed,
            "init_completed": init_completed,
            "init_return": init_return,
            "stopped_pc": pc,
            "error": self.error,
            "elapsed_seconds": time.perf_counter() - self.started,
            "heap_used": self.heap_next - 0x10000000,
            "import_calls": dict(self.calls),
            "trace": self.trace,
            "file_events": self.file_events,
            "frames": self.frames,
            "press_frames": press_frames,
            "accelerated_imports": ["memcpy"],
            "state": self.game_state(engine),
        }
        if self.frames:
            result["last_frame_image"] = self.save_frame("frame-last-portrait.png")
        (self.directory / (phase + "-probe.json")).write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        return result


def signed(value: int) -> int:
    return value if value < 0x80000000 else value - 0x100000000


def float_value(word: int) -> float:
    return struct.unpack("<f", struct.pack("<I", word))[0]


def float_word(value: float) -> tuple[int]:
    return (struct.unpack("<I", struct.pack("<f", value))[0],)


def double_value(low: int, high: int) -> float:
    return struct.unpack("<d", struct.pack("<II", low, high))[0]


def double_words(value: float) -> tuple[int, int]:
    return struct.unpack("<II", struct.pack("<d", value))


FLOAT_FUNCTIONS = {
    "__aeabi_fmul": lambda a: float_word(float_value(a[0]) * float_value(a[1])),
    "__aeabi_fdiv": lambda a: float_word(float_value(a[0]) / float_value(a[1])),
    "__aeabi_fcmpeq": lambda a: (int(float_value(a[0]) == float_value(a[1])),),
    "__aeabi_i2f": lambda a: float_word(signed(a[0])),
    "__aeabi_f2iz": lambda a: (math.trunc(float_value(a[0])),),
    "__aeabi_i2d": lambda a: double_words(signed(a[0])),
    "__aeabi_d2iz": lambda a: (math.trunc(double_value(a[0], a[1])),),
    "__aeabi_dmul": lambda a: double_words(double_value(a[0], a[1]) * double_value(a[2], a[3])),
    "__aeabi_dadd": lambda a: double_words(double_value(a[0], a[1]) + double_value(a[2], a[3])),
}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, required=True)
    parser.add_argument("--phase", choices=["constructor", "init", "frame"], default="constructor")
    parser.add_argument("--frames", type=int, default=1)
    parser.add_argument("--press-frames", default="")
    parser.add_argument("--interactive", action="store_true")
    parser.add_argument("--output-directory", type=Path)
    arguments = parser.parse_args()
    probe = Probe(arguments.directory.resolve())
    if arguments.output_directory:
        probe.directory = arguments.output_directory.resolve()
        probe.directory.mkdir(parents=True, exist_ok=True)
    press_frames = [int(value) for value in arguments.press_frames.split(",") if value]
    result = probe.run(arguments.phase, arguments.frames, press_frames)
    print(json.dumps({key: value for key, value in result.items() if key not in ["trace", "frames"]}, ensure_ascii=True), flush=True)
    history = []
    while arguments.interactive and not probe.error:
        try:
            command = json.loads(input())
        except EOFError:
            break
        if command.get("quit"):
            break
        engine = result["engine_object"]
        keyboard = probe.read32(engine + 140)
        key = int(command.get("key", 19))
        if command.get("press") or command.get("hold"):
            probe.invoke(0x104778, keyboard, key, 1)
        if command.get("release"):
            probe.invoke(0x1049E0, keyboard, key, 1)
        for frame in range(int(command.get("frames", 1))):
            if frame == 1 and command.get("press"):
                probe.invoke(0x1049E0, keyboard, key, 1)
            probe.invoke(0x1086CC, engine)
            if probe.error:
                break
        image = probe.save_frame("frame-last-portrait.png")
        snapshot = {"command": command, "frame_count": len(probe.frames), "error": probe.error, "image": image, "heap_used": probe.heap_next - 0x10000000, "clock_microseconds": probe.clock_microseconds, **probe.game_state(engine), "last_frame": probe.frames[-1] if probe.frames else None}
        history.append(snapshot)
        (probe.directory / "interactive-probe.json").write_text(json.dumps(snapshot, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        (probe.directory / "interactive-history.json").write_text(json.dumps(history, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(snapshot, ensure_ascii=True), flush=True)
