"""下载并校验独立 Android 11 x86_64 Google APIs 镜像和官方模拟器。"""

import concurrent.futures
import functools
import json
import pathlib
import sys

from prepare_legacy_avd import prepare


ROOT = pathlib.Path(__file__).resolve().parent / "fast-avd"
PACKAGES = [
    {
        "name": "emulator-windows_x64-16970787.zip",
        "url": "https://dl.google.com/android/repository/emulator-windows_x64-16970787.zip",
        "size": 456613348,
        "sha1": "7599293267e61ce67423f87848ff8219da09258b",
        "destination": "sdk",
        "required": ["emulator/emulator.exe", "emulator/emulator-check.exe"],
    },
    {
        "name": "x86_64-30_r16.zip",
        "url": "https://dl.google.com/android/repository/sys-img/google_apis/x86_64-30_r16.zip",
        "size": 1438186618,
        "sha1": "6ae21030eaadc041078444d3798e4b399f3e787d",
        "destination": "sdk/system-images/android-30/google_apis",
        "required": ["x86_64/system.img", "x86_64/kernel-ranchu"],
    },
]


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ROOT.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        packages = list(pool.map(functools.partial(prepare, root=ROOT), PACKAGES))
    (ROOT / "packages.json").write_text(
        json.dumps(packages, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    print("快速模拟器组件准备完成", ROOT, flush=True)


if __name__ == "__main__":
    main()
