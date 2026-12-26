"""启动独立 WHPX Android 11 x86_64 设备，保留系统自带 ARM 翻译配置。"""

import argparse
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import time


ROOT = pathlib.Path(__file__).resolve().parent / "fast-avd"
AVD_NAME = "Tiandidao_API30_x86_64_Bridge"
EXISTING_ADB = pathlib.Path(r"C:\Program Files (x86)\Android\android-sdk\platform-tools")
EXISTING_ADB_PUBLIC_KEY = pathlib.Path.home() / ".android" / "adbkey.pub"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=5572)
    parser.add_argument("--memory", type=int, default=1024)
    parser.add_argument("--cores", type=int, default=2)
    parser.add_argument("--gpu", default="host")
    args = parser.parse_args()
    if args.port % 2 or not 5554 <= args.port <= 5682 or args.port == 5570:
        parser.error("端口必须为 5554 至 5682 之间的偶数，并避开原 ARM 设备端口 5570")

    sdk = ROOT / "sdk"
    emulator = sdk / "emulator" / "emulator.exe"
    image = sdk / "system-images" / "android-30" / "google_apis" / "x86_64"
    if not emulator.is_file() or not (image / "system.img").is_file():
        parser.error("先运行 prepare_fast_avd.py 准备官方组件")
    for port in [args.port, args.port + 1]:
        with socket.socket() as probe:
            try:
                probe.bind(("127.0.0.1", port))
            except OSError:
                parser.error("新设备所需端口已被占用 " + str(port))

    avd_home = ROOT / "homes"
    avd = avd_home / (AVD_NAME + ".avd")
    run = ROOT / "run"
    android_home = ROOT / "android-home"
    for directory in [avd, run, run / "tmp", android_home, sdk / "platform-tools"]:
        directory.mkdir(parents=True, exist_ok=True)
    # 使用正在运行的 ADB 服务器对应客户端版本，只复制设备认证的公钥。
    for name in ["adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll"]:
        shutil.copy2(EXISTING_ADB / name, sdk / "platform-tools" / name)
    if EXISTING_ADB_PUBLIC_KEY.is_file():
        shutil.copy2(EXISTING_ADB_PUBLIC_KEY, android_home / "adbkey.pub")
    (avd_home / (AVD_NAME + ".ini")).write_text(
        "avd.ini.encoding=UTF-8\npath=" + str(avd) + "\ntarget=android-30\n",
        encoding="utf-8",
    )
    config = {
        "AvdId": AVD_NAME,
        "avd.ini.displayname": "Tiandidao Android11 WHPX ARM Bridge",
        "avd.ini.encoding": "UTF-8",
        "abi.type": "x86_64",
        "hw.cpu.arch": "x86_64",
        "hw.cpu.ncore": str(args.cores),
        "hw.ramSize": str(args.memory),
        "hw.lcd.width": "960",
        "hw.lcd.height": "540",
        "hw.lcd.density": "160",
        "hw.initialOrientation": "landscape",
        "hw.keyboard": "yes",
        "hw.mainKeys": "yes",
        "hw.audioInput": "no",
        "hw.audioOutput": "yes",
        "hw.camera.back": "none",
        "hw.camera.front": "none",
        "hw.gpu.enabled": "yes",
        "hw.gpu.mode": args.gpu,
        "image.sysdir.1": "system-images/android-30/google_apis/x86_64/",
        "tag.id": "google_apis",
        "tag.display": "Google APIs",
        "target": "android-30",
        "disk.dataPartition.size": "2G",
        "disk.cachePartition": "yes",
        "disk.cachePartition.size": "66M",
        "skin.name": "960x540",
        "showDeviceFrame": "no",
    }
    (avd / "config.ini").write_text(
        "\n".join(key + "=" + value for key, value in config.items()) + "\n",
        encoding="utf-8",
    )
    env = os.environ.copy()
    env.update({
        "ANDROID_SDK_ROOT": str(sdk),
        "ANDROID_HOME": str(sdk),
        "ANDROID_AVD_HOME": str(avd_home),
        "ANDROID_SDK_HOME": str(android_home),
        "ANDROID_USER_HOME": str(android_home),
        "ANDROID_EMULATOR_HOME": str(android_home),
        "TEMP": str(run / "tmp"),
        "TMP": str(run / "tmp"),
    })
    check = subprocess.run(
        [str(emulator), "-accel-check"], env=env, capture_output=True,
        text=True, encoding="utf-8", errors="replace", timeout=30,
    )
    (run / "accel-check.log").write_text(check.stdout + "\n" + check.stderr, encoding="utf-8")
    if check.returncode or "WHPX" not in check.stdout or "usable" not in check.stdout:
        raise RuntimeError("WHPX 硬件加速未通过检查 " + check.stdout + check.stderr)

    history = run / "history"
    stamp = time.strftime("%Y%m%d-%H%M%S")
    for name in ["emulator.stdout.log", "emulator.stderr.log", "emulator.json"]:
        previous = run / name
        if previous.is_file():
            history.mkdir(parents=True, exist_ok=True)
            shutil.copy2(previous, history / (stamp + "-" + name))
    command = [
        str(emulator), "-avd", AVD_NAME, "-port", str(args.port),
        "-sysdir", str(image), "-no-window", "-no-boot-anim", "-no-snapshot",
        # 仅禁用快照读写仍会分配 ram.img，冷启动不需要这份磁盘内存映射。
        "-feature", "-QuickbootFileBacked",
        "-memory", str(args.memory), "-cores", str(args.cores),
        "-gpu", args.gpu, "-accel", "on", "-verbose",
    ]
    startup = subprocess.STARTUPINFO()
    startup.dwFlags |= subprocess.STARTF_USESHOWWINDOW
    startup.wShowWindow = 0
    with (run / "emulator.stdout.log").open("wb") as stdout:
        with (run / "emulator.stderr.log").open("wb") as stderr:
            process = subprocess.Popen(
                command, cwd=ROOT, env=env, stdout=stdout, stderr=stderr,
                startupinfo=startup,
                creationflags=subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.DETACHED_PROCESS,
            )
    state = {
        "launcher_pid": process.pid,
        "serial": "emulator-" + str(args.port),
        "console_port": args.port,
        "avd_name": AVD_NAME,
        "command": command,
        "run_directory": str(run),
    }
    (run / "emulator.json").write_text(
        json.dumps(state, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    time.sleep(3)
    print(json.dumps({**state, "launcher_exit": process.poll()}, ensure_ascii=False, indent=2))
    return process.returncode or 0


if __name__ == "__main__":
    raise SystemExit(main())
