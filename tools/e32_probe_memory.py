"""只读观察本机原ARM分析探针的客体堆，不改变游戏或探针内存。"""

from __future__ import annotations

import argparse
import ctypes
import json
import struct
from pathlib import Path

import psutil


class MemoryRegion(ctypes.Structure):
    _fields_ = [
        ("base", ctypes.c_void_p),
        ("allocation", ctypes.c_void_p),
        ("allocation_protect", ctypes.c_ulong),
        ("partition", ctypes.c_ushort),
        ("size", ctypes.c_size_t),
        ("state", ctypes.c_ulong),
        ("protect", ctypes.c_ulong),
        ("kind", ctypes.c_ulong),
    ]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--pid", type=int, required=True)
    parser.add_argument("--directory", type=Path, required=True)
    parser.add_argument("--output", help="将只读快照另存到探针目录中的指定JSON文件")
    arguments = parser.parse_args()
    process = psutil.Process(arguments.pid)
    if not any(Path(argument).name == "e32_unicorn_probe.py" for argument in process.cmdline()):
        raise ValueError("只允许读取已确认的e32_unicorn_probe.py分析进程")
    report = json.loads((arguments.directory / "frame-probe.json").read_text(encoding="utf-8"))
    engine = report["engine_object"]
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = ctypes.c_void_p
    kernel.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong]
    kernel.ReadProcessMemory.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
    kernel.VirtualQueryEx.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.POINTER(MemoryRegion), ctypes.c_size_t]
    kernel.VirtualQueryEx.restype = ctypes.c_size_t
    kernel.CloseHandle.argtypes = [ctypes.c_void_p]
    handle = kernel.OpenProcess(0x410, False, arguments.pid)
    if not handle:
        raise ctypes.WinError(ctypes.get_last_error())

    def read_host(address: int, size: int) -> bytes:
        buffer = ctypes.create_string_buffer(size)
        read = ctypes.c_size_t()
        success = kernel.ReadProcessMemory(handle, address, buffer, size, ctypes.byref(read))
        if not success or read.value != size:
            raise ctypes.WinError(ctypes.get_last_error())
        return buffer.raw

    try:
        address = 0x10000
        ram = None
        while address < 0x7FFFFFFF0000:
            region = MemoryRegion()
            if not kernel.VirtualQueryEx(handle, address, ctypes.byref(region), ctypes.sizeof(region)):
                break
            base = region.base or 0
            if region.state == 0x1000 and region.protect & 0xFF in [4, 8, 64, 128] and region.size >= 0x1000000:
                data = read_host(base, min(region.size, 0x100000))
                offset = data.find(struct.pack("<I", 0x155F98))
                while offset >= 0:
                    candidate = base + offset - (engine - 0x10000000)
                    if candidate >= base:
                        dimensions = read_host(candidate + engine - 0x10000000 + 104, 8)
                        if dimensions == struct.pack("<II", 320, 240):
                            ram = candidate
                            break
                    offset = data.find(struct.pack("<I", 0x155F98), offset + 4)
            if ram is not None:
                break
            address = base + region.size
        if ram is None:
            raise ValueError("未找到通过引擎虚表与320×240尺寸双重核验的客体堆")

        def read_guest(address: int, size: int) -> bytes:
            if address < 0x10000000 or address + size > 0x18000000:
                raise ValueError("读取地址不在原ARM分析探针的客体堆中")
            return read_host(ram + address - 0x10000000, size)

        def word(address: int) -> int:
            return struct.unpack("<I", read_guest(address, 4))[0]

        def vector(address: int) -> list[int]:
            return list(struct.unpack("<iii", read_guest(address, 12)))

        def read_fsm_globals(executor: int) -> dict:
            # 原A3EFC和A2B10证实全局表含128个84字节槽，计数位于10752。
            table = word(executor + 364)
            count = word(table + 10752) if table else 0
            if count > 128:
                raise ValueError("原FSM全局变量计数超过128个槽")
            values = {}
            for index in range(count):
                variable = table + 84 * index
                name = read_guest(word(variable), 64).split(b"\0", 1)[0].decode("utf-8", errors="strict")
                raw = word(variable + 8)
                values[name] = {
                    "type": word(variable + 76),
                    "raw_int": struct.unpack("<i", struct.pack("<I", raw))[0],
                    "raw_fixed": struct.unpack("<i", read_guest(variable + 72, 4))[0],
                }
            return values

        def read_fsm_locals(state: int) -> dict:
            # 原A4E7C/A77B4从当前状态首字的变量表按84字节索引局部变量。
            table = word(state)
            count = word(table + 10752)
            if count > 128:
                raise ValueError("原FSM局部变量计数超过128个槽")
            return {
                str(index): {
                    "type": word(table + 84 * index + 76),
                    "raw_int": struct.unpack("<i", read_guest(table + 84 * index + 8, 4))[0],
                    "raw_fixed": struct.unpack("<i", read_guest(table + 84 * index + 72, 4))[0],
                }
                for index in range(count)
            }

        world = word(engine + 180)
        player = word(world + 632)
        action_map = word(world + 656)
        model = word(player + 84)
        root = word(model + 12) if model else 0
        menu = word(engine + 20284)
        snapshot = {
            "pid": arguments.pid,
            "read_only": True,
            "engine": engine,
            "map": word(world + 52),
            "room": word(world + 56),
            "player": player,
            "position": vector(player + 12),
            "model_position": vector(root + 24) if root else None,
            "model_forward": vector(root + 36) if root else None,
            "model_right": vector(root + 48) if root else None,
            "keymode": word(engine + 36192),
            "menu_stage": word(menu + 644),
            "menu_selection": word(menu + 652),
            "action_global_lock": word(action_map),
            "action_primary": [word(action_map + 84 + 4 * index) for index in range(8)],
            "action_locks": [word(action_map + 12 + 4 * index) for index in range(8)],
            "keyboard": list(read_guest(word(engine + 140), 56)),
            "player_fields": {str(offset): word(player + offset) for offset in [1732, 1744, 2200, 2204, 2208, 2212, 2216, 2220, 2224, 2228, 2232, 3304, 4232]},
            "decoded_hp": (~word(player + 2200)) & 0xFFFFFFFF,
            "decoded_max_hp": (~word(player + 2208)) & 0xFFFFFFFF,
            "decoded_qi": (~word(player + 2216)) & 0xFFFFFFFF,
            "decoded_max_qi": (~word(player + 2224)) & 0xFFFFFFFF,
            "actor_properties": {str(index): word(player + 1796 + 4 * index) for index in range(24)},
        }
        executor = word(player + 4220)
        state_count = word(executor + 344) if executor else 0
        if executor:
            snapshot["fsm_executor"] = executor
            snapshot["fsm_status"] = word(executor + 892)
            snapshot["fsm_state_count"] = state_count
            snapshot["fsm_next_state"] = read_guest(executor + 740, 64).split(b"\0", 1)[0].decode("utf-8", errors="replace")
            snapshot["fsm_globals"] = read_fsm_globals(executor)
            snapshot["fsm_comparison_handlers"] = {
                str(opcode): word(executor + 376 + 8 * opcode) for opcode in [0x0A, 0x11, 0x12]
            }
        if state_count:
            states = word(executor + 356)
            state = word(states + 4 * (state_count - 1))
            snapshot["fsm_state"] = read_guest(state + 4, 60).split(b"\0", 1)[0].decode("utf-8", errors="replace")
            snapshot["fsm_state_stack"] = state_count
            snapshot["fsm_locals"] = read_fsm_locals(state)
        if root:
            animation = word(root + 284)
            snapshot["animation_frame_raw"] = word(root + 292)
            snapshot["animation_step_raw"] = word(root + 304)
            if animation:
                snapshot["animation_range_raw"] = [word(animation + 356), word(animation + 360)]
        # 原10506C通过20D7C(manager,0)+4遍历NPC，节点的+72是next。
        actor = word(word(world + 672) + 60)
        actors = []
        visited = set()
        while actor:
            if actor in visited or len(visited) >= 128:
                raise ValueError("原NPC链表出现环或超过128项")
            visited.add(actor)
            item = {"address": actor, "id": word(actor + 8), "vtable": word(actor), "position": vector(actor + 12)}
            # 原78428按NPC编号设置变量时使用actor+3116的执行器。
            npc_executor = word(actor + 3116)
            if npc_executor:
                item["fsm_executor"] = npc_executor
                item["fsm_globals"] = read_fsm_globals(npc_executor)
                npc_state_count = word(npc_executor + 344)
                if npc_state_count:
                    npc_state = word(word(npc_executor + 356) + 4 * (npc_state_count - 1))
                    item["fsm_state"] = read_guest(npc_state + 4, 60).split(b"\0", 1)[0].decode("utf-8", errors="strict")
                    item["fsm_locals"] = read_fsm_locals(npc_state)
            actors.append(item)
            actor = word(actor + 72)
        snapshot["npc_actors"] = actors
        latest = arguments.directory / "interactive-probe.json"
        if latest.is_file():
            snapshot["last_completed_frame_count"] = json.loads(latest.read_text(encoding="utf-8"))["frame_count"]
        if arguments.output:
            output = arguments.directory.resolve() / arguments.output
            if output.parent != arguments.directory.resolve() or output.suffix != ".json":
                raise ValueError("快照必须是分析探针目录中的JSON文件")
            output.write_text(json.dumps(snapshot, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(snapshot, ensure_ascii=False, indent=2))
    finally:
        kernel.CloseHandle(handle)


if __name__ == "__main__":
    main()
