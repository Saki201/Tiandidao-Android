#!/usr/bin/env python3
"""只读采样本轮已核验 APK 的原 E32 世界与人物状态，不暂停游戏。"""

import argparse
import datetime
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import time


SERIAL = "emulator-5572"
PACKAGE = "org.tiandidao.android"
PID = 7692
LIB_SHA256 = "7eb4600b03b439ce708289a87e6dd763c88917c7e0e2d1ab561de139c9feca57"
ACTIVE_VA = 0x89C84
STATE_ENGINE_OFFSET = 0x108
STATE_FRAME_OFFSET = 0x88 + 0x18
WORLD_GLOBALS_OFFSET = 1332
WORLD_GLOBALS_SIZE = 10000
DEFAULT_ADB = Path(r"C:\Program Files (x86)\Android\android-sdk\platform-tools\adb.exe")
ROOT = Path(__file__).resolve().parents[1]


class ReadError(RuntimeError):
    pass


def fnv1a64(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{value:016x}"


class Reader:
    def __init__(self, adb, library, pid=PID):
        self.adb = str(adb)
        self.library = library
        self.pid = pid
        self.maps = []
        self.remote_library = ""
        self.load_bias = 0

    def command(self, *arguments):
        # 全部命令只读取目标进程或已安装库，二进制 stdout 原样保留。
        command = [self.adb, "-s", SERIAL, "exec-out", "run-as", PACKAGE, *arguments]
        result = subprocess.run(command, capture_output=True, timeout=15)
        if result.returncode:
            detail = (result.stdout + result.stderr).decode("utf-8", errors="replace")
            raise ReadError(f"只读命令失败 {arguments[0]}，exit={result.returncode}，{detail.strip()}")
        return result.stdout

    def identity(self):
        value = self.command("cat", f"/proc/{self.pid}/cmdline").split(b"\0", 1)[0]
        if value != PACKAGE.encode("ascii"):
            raise ReadError(f"目标 PID 已更换身份，cmdline={value!r}")
        # starttime 区分同一包名重新启动后的 PID 重用。
        stat = self.command("cat", f"/proc/{self.pid}/stat").decode("ascii")
        return stat[stat.rfind(")") + 2:].split()[19]

    def initialize(self):
        self.starttime = self.identity()
        local_hash = hashlib.sha256(self.library.read_bytes()).hexdigest()
        if local_hash != LIB_SHA256:
            raise ReadError("本地 libmain.so 与已核验 DWARF 布局不符，必须先重新核验布局")
        text = self.command("cat", f"/proc/{self.pid}/maps").decode("utf-8")
        for line in text.splitlines():
            fields = line.split(maxsplit=5)
            start, end = (int(part, 16) for part in fields[0].split("-"))
            self.maps.append({
                "start": start,
                "end": end,
                "permissions": fields[1],
                "offset": int(fields[2], 16),
                "path": fields[5] if len(fields) > 5 else "",
            })
        libraries = [item for item in self.maps if item["path"].endswith("/lib/arm/libmain.so")]
        paths = {item["path"] for item in libraries}
        if len(paths) != 1:
            raise ReadError("未找到唯一的目标 ARM libmain.so 映射")
        self.remote_library = paths.pop()
        remote_hash = self.command("sha256sum", self.remote_library).decode("ascii").split()[0]
        if remote_hash != local_hash:
            raise ReadError("运行中的库与本地已核验库不匹配")
        zero = [item for item in libraries if item["offset"] == 0]
        if len(zero) != 1:
            raise ReadError("目标库的文件偏移零映射不唯一")
        # 此已核验 ELF 的首个 PT_LOAD 为 offset=0/vaddr=0。
        self.load_bias = zero[0]["start"]
        expected_header = self.library.read_bytes()[:52]
        if self.read(self.load_bias, len(expected_header)) != expected_header:
            raise ReadError("内存 ELF 头与本地库不符，拒绝推断加载基址")
        return text

    def read(self, address, size):
        if size <= 0 or size > 32768:
            raise ReadError(f"读取长度超出单次边界 {size}")
        if not any(item["start"] <= address and address + size <= item["end"] and
                   "r" in item["permissions"] for item in self.maps):
            raise ReadError(f"读取地址没有完整可读映射 {address:#x}+{size}")
        data = self.command("dd", f"if=/proc/{self.pid}/mem", "bs=1", f"skip={address}",
                            f"count={size}", "status=none")
        if len(data) != size:
            raise ReadError(f"内存短读 {address:#x}，期望{size}，实际{len(data)}")
        return data

    def word(self, address):
        return struct.unpack("<I", self.read(address, 4))[0]

    def capture_fsm(self, world, player, world_data, player_data):
        # 此分支仅在 --fsm 时执行，不枚举输出全部 FSM 变量。
        action_map = struct.unpack_from("<I", world_data, 656)[0]
        executor = struct.unpack_from("<I", player_data, 4220)[0]
        guards = [(world + 656, struct.pack("<I", action_map)),
                  (player + 4220, struct.pack("<I", executor))]
        result = {"executor": hex(executor), "state_name": None, "state_count": 0,
                  "action_map": hex(action_map), "bintown": {"found": False}}
        if action_map:
            action_data = self.read(action_map, 116)
            guards.append((action_map, action_data))
            global_lock = struct.unpack_from("<I", action_data, 0)[0]
            locks = struct.unpack_from("<8I", action_data, 12)
            secondary = struct.unpack_from("<8I", action_data, 48)
            primary = struct.unpack_from("<8I", action_data, 84)
            result["global_lock_raw"] = global_lock
            result["actions"] = [
                {"action": index + 1, "primary_key": primary[index],
                 "secondary_key": secondary[index], "lock_raw": locks[index],
                 "input_query_unlocked": global_lock == 0 and locks[index] == 0}
                for index in range(8)
            ]
        if not executor:
            result["status"] = "no_executor"
            return result, guards
        executor_data = self.read(executor + 344, 24)
        guards.append((executor + 344, executor_data))
        count = struct.unpack_from("<I", executor_data, 0)[0]
        states = struct.unpack_from("<I", executor_data, 12)[0]
        table = struct.unpack_from("<I", executor_data, 20)[0]
        if count > 4096:
            raise ReadError(f"FSM 状态栈数量超出诊断上限 {count}")
        result["state_count"] = count
        result["status"] = "state_present" if count else "state_transition"
        if count:
            top_address = states + 4 * (count - 1)
            state_pointer = self.read(top_address, 4)
            guards.append((top_address, state_pointer))
            current = struct.unpack("<I", state_pointer)[0]
            name_data = self.read(current + 4, 60)
            guards.append((current + 4, name_data))
            result["state_address"] = hex(current)
            result["state_name"] = name_data.split(b"\0", 1)[0].decode("ascii")
        if not table:
            return result, guards
        # 原全局表固定 128 个 84 字节槽，随后为 count。只查 bintown。
        table_data = self.read(table, 10756)
        variable_count = struct.unpack_from("<I", table_data, 10752)[0]
        if variable_count > 128:
            raise ReadError(f"FSM 全局表数量超过 128 个槽 {variable_count}")
        guards.append((table + 10752, table_data[10752:10756]))
        result["global_variable_count"] = variable_count
        for index in range(variable_count):
            offset = 84 * index
            name_pointer = struct.unpack_from("<I", table_data, offset)[0]
            if not name_pointer or self.read(name_pointer, 8) != b"bintown\0":
                continue
            entry = table_data[offset:offset + 84]
            guards.extend([(table + offset, entry), (name_pointer, b"bintown\0")])
            # FSM 的 int32 直接存储，只有人物 vitals 使用按位取反封装。
            result["bintown"] = {
                "found": True, "index": index, "entry_address": hex(table + offset),
                "type": struct.unpack_from("<I", entry, 76)[0],
                "value_int32": struct.unpack_from("<i", entry, 8)[0],
            }
            break
        return result, guards

    def capture(self, include_fsm=False):
        begun = datetime.datetime.now(datetime.timezone.utc).isoformat()
        active_address = self.load_bias + ACTIVE_VA
        state = self.word(active_address)
        state_data = self.read(state, 0x148)
        engine = struct.unpack_from("<I", state_data, STATE_ENGINE_OFFSET)[0]
        frame_before = struct.unpack_from("<Q", state_data, STATE_FRAME_OFFSET)[0]
        engine_data = self.read(engine, 184)
        world = struct.unpack_from("<I", engine_data, 180)[0]
        # 原 Save 0x3e948 / Load 0x3e090 直接序列化 world+1332 的 10000 字节。
        world_data = self.read(world, WORLD_GLOBALS_OFFSET + WORLD_GLOBALS_SIZE)
        map_id, room, episode, location = struct.unpack_from("<4I", world_data, 52)
        globals_data = world_data[WORLD_GLOBALS_OFFSET:]
        player = struct.unpack_from("<I", world_data, 632)[0]
        player_data = self.read(player, 4236)
        player_position = struct.unpack_from("<3i", player_data, 12)
        model = struct.unpack_from("<I", player_data, 84)[0]
        root = self.word(model + 12)
        root_data = self.read(root + 24, 24)
        position = struct.unpack_from("<3i", root_data, 0)
        orientation = struct.unpack_from("<3i", root_data, 12)
        fsm_result, fsm_guards = self.capture_fsm(world, player, world_data, player_data) \
            if include_fsm else (None, [])

        # 多次系统调用无法形成原子快照。读取后核对对象链和选定字段，
        # 任何切图、移动或加载造成的变化都明确标记，调用方可重试。
        root_after = self.read(root + 24, 24)
        player_after = self.read(player, 4236)
        world_after = self.read(world, WORLD_GLOBALS_OFFSET + WORLD_GLOBALS_SIZE)
        globals_after = world_after[WORLD_GLOBALS_OFFSET:]
        engine_after = self.read(engine, 184)
        state_after = self.read(state, 0x148)
        active_after = self.word(active_address)
        fsm_stable = all(self.read(address, len(data)) == data for address, data in fsm_guards)
        fields = [(12, 12), (84, 4), (1732, 4), (1744, 4), (2200, 4),
                  (2208, 4), (2216, 4), (2224, 4), (3304, 4)]
        stable_player = all(player_data[offset:offset + size] == player_after[offset:offset + size]
                            for offset, size in fields)
        stable = (
            active_after == state and
            struct.unpack_from("<I", state_after, STATE_ENGINE_OFFSET)[0] == engine and
            engine_data[180:184] == engine_after[180:184] and
            world_data[52:68] == world_after[52:68] and
            world_data[632:636] == world_after[632:636] and
            world_data[1224:1228] == world_after[1224:1228] and
            world_data[1272:1276] == world_after[1272:1276] and
            globals_data == globals_after and
            self.word(model + 12) == root and root_after == root_data and stable_player and fsm_stable
        )
        if self.identity() != self.starttime:
            raise ReadError("采样过程中进程身份发生变化")
        frame_after = struct.unpack_from("<Q", state_after, STATE_FRAME_OFFSET)[0]
        report = {
            "started_utc": begun,
            "finished_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "serial": SERIAL,
            "package": PACKAGE,
            "pid": self.pid,
            "process_starttime_ticks": self.starttime,
            "library_sha256": LIB_SHA256,
            "library_path": self.remote_library,
            "load_bias": hex(self.load_bias),
            "stable_selected_fields": stable,
            "atomic_snapshot": False,
            "frame_before": frame_before,
            "frame_after": frame_after,
            "pointers": {name: hex(value) for name, value in {
                "active_global": active_address, "state": state, "engine": engine,
                "world": world, "player": player, "model": model, "root": root,
            }.items()},
            "map": map_id,
            "room": room,
            "episode": episode,
            "location": location,
            "transition": struct.unpack_from("<I", world_data, 1272)[0],
            "pending_load": struct.unpack_from("<I", world_data, 1224)[0],
            "world_globals_address": hex(world + WORLD_GLOBALS_OFFSET),
            "world_globals_bytes": WORLD_GLOBALS_SIZE,
            "world_globals_stable": globals_data == globals_after,
            "world_globals_sha256": hashlib.sha256(globals_data).hexdigest(),
            "world_globals_sha256_after": hashlib.sha256(globals_after).hexdigest(),
            "world_globals_fnv1a64": fnv1a64(globals_data),
            "world_globals_fnv1a64_after": fnv1a64(globals_after),
            "player_position_raw": player_position,
            "player_position_fixed16": [value / 65536 for value in player_position],
            "position_semantics": "player+12 是原游戏空间和序列化权威坐标，root+24 是模型同步坐标",
            "model_position_raw": position,
            "model_position_fixed16": [value / 65536 for value in position],
            "model_forward_raw": orientation,
            "player_pause_raw": struct.unpack_from("<I", player_data, 1732)[0],
            "player_movement_disabled_raw": struct.unpack_from("<I", player_data, 1744)[0],
            "player_input_enable_raw": struct.unpack_from("<I", player_data, 3304)[0],
            # 原 getter 0x1078c 对存储的 int32 按位取反。
            "hp_current": ~struct.unpack_from("<i", player_data, 2200)[0],
            "hp_max": ~struct.unpack_from("<i", player_data, 2208)[0],
            "sp_current": ~struct.unpack_from("<i", player_data, 2216)[0],
            "sp_max": ~struct.unpack_from("<i", player_data, 2224)[0],
            "gameplay_seconds": struct.unpack_from("<I", player_data, 4232)[0],
            "gameplay_seconds_after": struct.unpack_from("<I", player_after, 4232)[0],
        }
        if fsm_result is not None:
            fsm_result["stable_selected_fields"] = fsm_stable
            report["fsm"] = fsm_result
        return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", type=Path, default=DEFAULT_ADB)
    parser.add_argument("--pid", type=int, default=PID, help="本应用的显式进程 PID，默认 7692")
    parser.add_argument("--library", type=Path, default=ROOT / "android/libs/armeabi-v7a/libmain.so")
    parser.add_argument("--output", type=Path, help="仅写本机 JSON 证据文件")
    parser.add_argument("--attempts", type=int, choices=range(1, 6), default=3)
    parser.add_argument("--fsm", action="store_true", help="额外读取当前 FSM、动作锁与 bintown")
    args = parser.parse_args()
    if args.pid <= 0:
        parser.error("--pid 必须为正整数")
    try:
        reader = Reader(args.adb, args.library, args.pid)
        reader.initialize()
        for attempt in range(args.attempts):
            report = reader.capture(args.fsm)
            report["attempt"] = attempt + 1
            if report["stable_selected_fields"]:
                break
            time.sleep(0.1)
        text = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(text, encoding="utf-8")
        print(text, end="")
        return 0 if report["stable_selected_fields"] else 2
    except (OSError, ValueError, ReadError, subprocess.TimeoutExpired) as error:
        print(f"只读状态采样失败，{error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
