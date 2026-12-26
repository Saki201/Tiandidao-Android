"""准备工作区内的官方 API 24 ARMv7 经典模拟器组件。"""

import concurrent.futures
import hashlib
import json
import pathlib
import sys
import urllib.request
import zipfile


ROOT = pathlib.Path(__file__).resolve().parent / "avd"
PACKAGES = [
    {
        "name": "tools_r25.2.5-windows.zip",
        "url": "https://dl.google.com/android/repository/tools_r25.2.5-windows.zip",
        "size": 306785944,
        "sha1": "a7f7ebeae1c8d8f62d3a8466e9c81baee7cc31ca",
        "destination": "sdk",
    },
    {
        "name": "armeabi-v7a-24_r07.zip",
        "url": "https://dl.google.com/android/repository/sys-img/android/armeabi-v7a-24_r07.zip",
        "size": 283677512,
        "sha1": "3454546b4eed2d6c3dd06d47757d6da9f4176033",
        "destination": "sdk/system-images/android-24/default",
    },
]


def digest(path, algorithm):
    value = hashlib.new(algorithm)
    with path.open("rb") as source:
        for block in iter(lambda: source.read(4 * 1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def prepare(package, root=ROOT):
    destination = (root / package["destination"]).resolve()
    manifest = root / "packages.json"
    previous = json.loads(manifest.read_text(encoding="utf-8")) if manifest.is_file() else []
    required_names = package.get("required") or (
        ["tools/emulator.exe", "tools/emulator-arm.exe"]
        if package["name"].startswith("tools_")
        else ["armeabi-v7a/system.img", "armeabi-v7a/kernel-qemu"]
    )
    required = [destination / name for name in required_names]
    prepared = next((entry for entry in previous
                     if entry["name"] == package["name"]
                     and entry.get("size") == package["size"]
                     and entry.get("url") == package["url"]
                     and entry.get("actual_sha1") == package["sha1"]
                     and entry.get("actual_sha256")), None)
    # 已核验并解压的组件直接复用，允许删除下载缓存后保持离线可用。
    if prepared and all(path.is_file() for path in required):
        print("组件已准备", package["name"], flush=True)
        return {**package, "actual_sha1": prepared["actual_sha1"],
                "actual_sha256": prepared["actual_sha256"]}
    archive = root / "downloads" / package["name"]
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.is_file() or archive.stat().st_size != package["size"]:
        temporary = archive.with_suffix(archive.suffix + ".part")
        print("下载", package["name"], flush=True)
        with urllib.request.urlopen(package["url"], timeout=60) as response:
            with temporary.open("wb") as target:
                total = 0
                report_at = 32 * 1024 * 1024
                while True:
                    block = response.read(4 * 1024 * 1024)
                    if not block:
                        break
                    target.write(block)
                    total += len(block)
                    if total >= report_at:
                        print(package["name"], total, "/", package["size"], flush=True)
                        report_at += 32 * 1024 * 1024
        if temporary.stat().st_size != package["size"]:
            raise RuntimeError("下载长度不匹配 " + package["name"])
        temporary.replace(archive)
    actual_sha1 = digest(archive, "sha1")
    if package["sha1"] and actual_sha1 != package["sha1"]:
        raise RuntimeError("官方 SHA-1 校验失败 " + package["name"])
    destination.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(archive) as source:
        for member in source.infolist():
            relative = pathlib.PurePosixPath(member.filename)
            if relative.is_absolute() or ".." in relative.parts or ":" in member.filename:
                raise RuntimeError("ZIP 含不安全路径 " + member.filename)
        print("解压", package["name"], flush=True)
        source.extractall(destination)
    return {
        **package,
        "actual_sha1": actual_sha1,
        "actual_sha256": digest(archive, "sha256"),
    }


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ROOT.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        packages = list(pool.map(prepare, PACKAGES))
    (ROOT / "packages.json").write_text(
        json.dumps(packages, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    print("准备完成", ROOT, flush=True)


if __name__ == "__main__":
    main()
