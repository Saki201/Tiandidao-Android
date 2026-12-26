"""在专用 5572 上验证指定 SHA256 的正式游戏包并记录连续帧证据。"""

import argparse
import hashlib
import io
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tarfile
import time

ROOT = Path(__file__).resolve().parent
ADB = Path(r"C:\Program Files (x86)\Android\android-sdk\platform-tools\adb.exe")
PACKAGE = "org.tiandidao.android"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apk", type=Path, required=True)
    parser.add_argument("--sha256", required=True)
    parser.add_argument("--name", default=time.strftime("%Y%m%d-%H%M%S"))
    parser.add_argument("--seconds", type=float, default=30)
    options = parser.parse_args()
    output = ROOT / "game-verification" / options.name
    output.mkdir(parents=True, exist_ok=False)
    snapshot = output / "game.apk"
    shutil.copy2(options.apk, snapshot)
    actual_hash = hashlib.sha256(snapshot.read_bytes()).hexdigest()
    if actual_hash.lower() != options.sha256.lower():
        raise SystemExit("APK 快照 SHA256 不匹配，已停止安装")

    def run(arguments, binary=False):
        return subprocess.run([str(ADB), "-s", "emulator-5572", *arguments],
            capture_output=True, text=not binary, encoding=None if binary else "utf-8",
            errors=None if binary else "replace", timeout=60)

    def save_text(name, arguments):
        result = run(arguments)
        (output / name).write_text(result.stdout + result.stderr, encoding="utf-8")
        return result

    def private_file(name):
        exists = run(["shell", "run-as", PACKAGE, "test", "-f", "files/" + name])
        if exists.returncode:
            if exists.stdout.strip() or exists.stderr.strip():
                raise RuntimeError(exists.stdout + exists.stderr)
            return b""
        result = run(["exec-out", "run-as", PACKAGE, "tar", "-cf", "-", "files/" + name], binary=True)
        result.check_returncode()
        with tarfile.open(fileobj=io.BytesIO(result.stdout), mode="r:") as archive:
            return archive.extractfile("files/" + name).read()

    installed = save_text("install.log", ["install", "-r", str(snapshot)])
    installed.check_returncode()
    arguments = private_file("launch.args")
    (output / "launch.args").write_bytes(arguments)
    if arguments.strip():
        raise SystemExit("现有 launch.args 包含参数，请先检查后端选择")
    run(["shell", "am", "force-stop", PACKAGE]).check_returncode()
    save_text("start.log", ["shell", "am", "start", "-n", PACKAGE + "/.LauncherActivity"]).check_returncode()
    begin = time.monotonic()
    timestamps = set()
    samples = []
    surface = ""
    capture_times = [0, 10, 20, 30]
    while True:
        elapsed = time.monotonic() - begin
        if not surface:
            listing = save_text("surfaces.log", ["shell", "dumpsys", "SurfaceFlinger", "--list"])
            candidates = [line.strip() for line in listing.stdout.splitlines()
                          if PACKAGE in line and "SurfaceView" in line]
            if candidates:
                surface = candidates[-1]
        if surface:
            stats = save_text("surface-" + str(len(samples)).zfill(3) + ".log",
                ["shell", "dumpsys", "SurfaceFlinger", "--latency", shlex.quote(surface)])
            for line in stats.stdout.splitlines():
                values = line.split()
                if len(values) == 3 and all(value.isdigit() for value in values):
                    presented = int(values[1])
                    if 0 < presented < (1 << 63) - 1:
                        timestamps.add(presented)
        port = private_file("port-log.txt")
        (output / "port-log.txt").write_bytes(port)
        frame_lines = [line for line in port.decode("utf-8", "replace").splitlines() if "E32_FRAME" in line]
        pid = run(["shell", "pidof", PACKAGE]).stdout.strip()
        samples.append({"elapsed": elapsed, "pid": pid, "frame_lines": frame_lines[-2:]})
        if capture_times and elapsed >= capture_times[0]:
            number = capture_times.pop(0)
            picture = run(["exec-out", "screencap", "-p"], binary=True)
            (output / ("screen-" + str(number).zfill(2) + ".png")).write_bytes(picture.stdout)
        print(json.dumps(samples[-1], ensure_ascii=False), flush=True)
        if elapsed >= options.seconds or (elapsed > 8 and not pid):
            break
        time.sleep(2)
    save_text("logcat.log", ["logcat", "-d", "-v", "threadtime"])
    save_text("audioflinger.log", ["shell", "dumpsys", "media.audio_flinger"])
    times = sorted(timestamps)
    interval = (times[-1] - times[0]) / 1e9 if len(times) > 1 else 0
    report = {"serial": "emulator-5572", "apk_sha256": actual_hash, "surface": surface,
              "elapsed": time.monotonic() - begin, "samples": samples,
              "surface_frames": len(times), "surface_seconds": interval,
              "surface_fps": (len(times) - 1) / interval if interval else None,
              "surface_present_timestamps_ns": times}
    (output / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print("证据", output)
    print("SurfaceFlinger FPS", report["surface_fps"])


if __name__ == "__main__":
    main()
