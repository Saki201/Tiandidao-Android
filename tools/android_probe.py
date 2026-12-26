"""在安卓设备上启动真实移植程序，并收集同一次运行的日志与截图。"""

from __future__ import annotations

import argparse
import datetime
import json
import pathlib
import shutil
import subprocess
import sys
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
PACKAGE = "org.tiandidao.android"
LOG_FILES = ("port-log.txt", "engine-output.txt", "engine-errors.txt")


def find_adb(explicit: str | None) -> pathlib.Path:
    candidates = [
        explicit,
        shutil.which("adb"),
        r"C:\Program Files (x86)\Android\android-sdk\platform-tools\adb.exe",
        r"H:\android-sdk\platform-tools\adb.exe",
    ]
    for candidate in candidates:
        if candidate and pathlib.Path(candidate).is_file():
            return pathlib.Path(candidate)
    raise FileNotFoundError("找不到 adb，请通过 --adb 指定实际路径。")


class Device:
    def __init__(self, executable: pathlib.Path, serial: str | None) -> None:
        self.prefix = [str(executable)]
        if serial:
            self.prefix.extend(["-s", serial])

    def run(self, *args: str, check: bool = True, timeout: int = 45) -> subprocess.CompletedProcess:
        result = subprocess.run(
            [*self.prefix, *args], capture_output=True, timeout=timeout
        )
        if check and result.returncode:
            message = (result.stderr or result.stdout).decode("utf-8", errors="replace")
            raise RuntimeError(f"ADB 命令失败 {args[0]}\n{message}")
        return result

    def text(self, *args: str, check: bool = True) -> str:
        result = self.run(*args, check=check)
        return result.stdout.decode("utf-8", errors="replace").strip()


def capture(device: Device, destination: pathlib.Path) -> dict:
    result = {"files": {}, "pid": device.text("shell", "pidof", PACKAGE, check=False)}
    for name in LOG_FILES:
        reply = device.run("exec-out", "run-as", PACKAGE, "cat", f"files/{name}", check=False)
        if reply.returncode == 0:
            (destination / name).write_bytes(reply.stdout)
            result["files"][name] = len(reply.stdout)
        else:
            result["files"][name] = None
    screenshot = device.run("exec-out", "screencap", "-p", check=False)
    if screenshot.returncode == 0 and screenshot.stdout.startswith(b"\x89PNG\r\n\x1a\n"):
        (destination / "screen.png").write_bytes(screenshot.stdout)
        result["files"]["screen.png"] = len(screenshot.stdout)
    logcat = device.run(
        "logcat", "-d", "-t", "1500", "-v", "threadtime", "Hebdomad:I",
        "Tiandidao:I", "AndroidRuntime:E", "DEBUG:E", "libc:F", "SDL:I", "*:S",
        check=False,
    )
    (destination / "logcat.txt").write_bytes(logcat.stdout)
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb")
    parser.add_argument("--serial")
    parser.add_argument("--apk", type=pathlib.Path)
    parser.add_argument("--engine-arg", action="append", default=[])
    parser.add_argument("--actions", type=pathlib.Path, help="按秒调度的真实设备输入 JSON 数组。")
    parser.add_argument("--wait", type=float, default=20)
    parser.add_argument("--output", type=pathlib.Path)
    args = parser.parse_args()
    if args.wait < 0 or args.wait > 300:
        parser.error("--wait 必须在 0 到 300 秒之间。")
    for argument in args.engine_arg:
        if "\n" in argument or "\r" in argument or "\x00" in argument:
            parser.error("每个引擎参数必须是独立的一行。")

    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    destination = (args.output or ROOT / "analysis" / "runtime" / stamp).resolve()
    destination.mkdir(parents=True, exist_ok=False)
    device = Device(find_adb(args.adb), args.serial)
    state = {"package": PACKAGE, "engine_args": args.engine_arg, "wait_seconds": args.wait}
    failure = None
    try:
        state["device"] = {
            "serial": device.text("get-serialno"),
            "abis": device.text("shell", "getprop", "ro.product.cpu.abilist"),
            "android": device.text("shell", "getprop", "ro.build.version.release"),
        }
        if args.apk:
            apk = args.apk.resolve(strict=True)
            state["apk"] = str(apk)
            print(device.text("install", "-r", str(apk)), flush=True)
        device.run("shell", "am", "force-stop", PACKAGE)
        device.run("shell", "run-as", PACKAGE, "mkdir", "-p", "files")
        launch_file = destination / "launch.args"
        launch_file.write_text("".join(argument + "\n" for argument in args.engine_arg), encoding="utf-8")
        remote = "/data/local/tmp/tiandidao-launch.args"
        device.run("push", str(launch_file), remote)
        device.run("shell", "run-as", PACKAGE, "cp", remote, "files/launch.args")
        device.run("shell", "rm", "-f", remote)
        # 清理的范围仅限本应用上一次运行的三个诊断文件。
        for name in LOG_FILES:
            device.run("shell", "run-as", PACKAGE, "rm", "-f", f"files/{name}")
        state["launch"] = device.text("shell", "am", "start", "-W", "-n", f"{PACKAGE}/.LauncherActivity")
        events = json.loads(args.actions.read_text(encoding="utf-8")) if args.actions else []
        for event in events:
            if event.get("kind") not in {"tap", "swipe", "keyevent"}:
                raise ValueError("输入动作仅支持 tap、swipe 和 keyevent。")
            if not isinstance(event.get("at"), (int, float)) or event["at"] < 0:
                raise ValueError("动作 at 必须是非负秒数。")
        events.sort(key=lambda event: event["at"])
        started = time.monotonic()
        for event in events:
            delay = event["at"] - (time.monotonic() - started)
            if delay > 0:
                time.sleep(delay)
            values = event.get("args", [])
            expected_counts = {"tap": {2}, "swipe": {4, 5}, "keyevent": {1}}
            if len(values) not in expected_counts[event["kind"]] or any(
                not isinstance(value, int) or value < 0 for value in values
            ):
                raise ValueError("输入动作的参数数量或非负整数格式有误。")
            device.run("shell", "input", event["kind"], *map(str, values))
        remaining = args.wait - (time.monotonic() - started)
        if remaining > 0:
            time.sleep(remaining)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        failure = str(error)
        state["error"] = failure
    finally:
        try:
            state["capture"] = capture(device, destination)
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            state["capture_error"] = str(error)
        (destination / "result.json").write_text(
            json.dumps(state, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
        )
    print(json.dumps({"output": str(destination), **state}, ensure_ascii=False, indent=2))
    return 1 if failure else 0


if __name__ == "__main__":
    sys.exit(main())
