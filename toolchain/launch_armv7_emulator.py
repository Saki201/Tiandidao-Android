"""启动独立 API 24 ARMv7 软件模拟器，所有虚拟设备数据存放在工作区。"""

import argparse
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import time


ROOT = pathlib.Path(__file__).resolve().parent / "avd"
AVD_NAME = "Tiandidao_API24_ARMv7"
EXISTING_ADB = pathlib.Path(
    r"C:\Program Files (x86)\Android\android-sdk\platform-tools"
)


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=5570)
    parser.add_argument("--memory", type=int, default=1024)
    parser.add_argument("--gpu", default="swiftshader")
    parser.add_argument("--setup-only", action="store_true")
    args = parser.parse_args()
    if args.port % 2 or not 5554 <= args.port <= 5682:
        parser.error("控制台端口必须为 5554 至 5682 之间的偶数")

    sdk = ROOT / "sdk"
    emulator = sdk / "tools" / "emulator.exe"
    image = sdk / "system-images" / "android-24" / "default" / "armeabi-v7a"
    if not emulator.is_file() or not (image / "system.img").is_file():
        parser.error("先运行 prepare_legacy_avd.py 准备官方组件")
    avd_home = ROOT / "homes"
    avd = avd_home / (AVD_NAME + ".avd")
    run = ROOT / "run"
    android_home = ROOT / "android-home"
    for directory in [avd, run, run / "tmp", android_home, sdk / "platform-tools"]:
        directory.mkdir(parents=True, exist_ok=True)
    # 复用同版本客户端文件，避免替换已有 ADB 服务器。
    for name in ["adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll"]:
        shutil.copy2(EXISTING_ADB / name, sdk / "platform-tools" / name)
    (avd_home / (AVD_NAME + ".ini")).write_text(
        "avd.ini.encoding=UTF-8\npath=" + str(avd) + "\ntarget=android-24\n",
        encoding="utf-8",
    )
    config = {
        "AvdId": AVD_NAME,
        "avd.ini.displayname": "Tiandidao API24 ARMv7",
        "avd.ini.encoding": "UTF-8",
        "abi.type": "armeabi-v7a",
        "hw.cpu.arch": "arm",
        "hw.cpu.model": "cortex-a8",
        "hw.ramSize": str(args.memory),
        "hw.lcd.width": "960",
        "hw.lcd.height": "540",
        "hw.lcd.density": "240",
        "hw.keyboard": "yes",
        "hw.mainKeys": "yes",
        "hw.audioInput": "no",
        "hw.audioOutput": "yes",
        "hw.gpu.enabled": "yes",
        "hw.gpu.mode": args.gpu,
        "image.sysdir.1": "system-images/android-24/default/armeabi-v7a/",
        "tag.id": "default",
        "tag.display": "Default",
        "target": "android-24",
        "disk.dataPartition.size": "1024M",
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
        "TEMP": str(run / "tmp"),
        "TMP": str(run / "tmp"),
    })
    if args.setup_only:
        result = subprocess.run(
            [str(emulator), "-list-avds"], env=env, capture_output=True,
            text=True, encoding="utf-8", errors="replace", timeout=20,
        )
        print(result.stdout)
        print(result.stderr)
        return result.returncode
    with socket.socket() as probe:
        try:
            probe.bind(("127.0.0.1", args.port))
        except OSError:
            parser.error("控制台端口已被占用，先核对已有模拟器进程")
    history = run / "history"
    stamp = time.strftime("%Y%m%d-%H%M%S")
    for name in ["emulator.stdout.log", "emulator.stderr.log", "emulator.json"]:
        previous = run / name
        if previous.is_file():
            history.mkdir(parents=True, exist_ok=True)
            shutil.copy2(previous, history / (stamp + "-" + name))
    command = [
        str(emulator), "-engine", "classic", "-avd", AVD_NAME,
        "-port", str(args.port), "-no-window", "-no-boot-anim",
        "-no-snapshot", "-memory", str(args.memory), "-gpu", args.gpu,
        "-verbose",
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
