"""在工作区解包真实的 ARM Mesa 和本机 Xvfb，供 QEMU 图形验证使用。"""

from __future__ import annotations

import concurrent.futures
import hashlib
import io
import json
import lzma
import re
import shutil
import sys
import tarfile
import urllib.request
from pathlib import Path

from upstream_fetch import ar_members, destination


PROJECT = Path(__file__).resolve().parents[1]
BASE = PROJECT / "toolchain" / "linux" / "graphics"
MIRROR = "https://deb.debian.org/debian/"
ROOTS = {
    "armel": [
        "libx11-6", "libxext6", "libxcursor1", "libxi6", "libxfixes3", "libxrandr2",
        "libxrender1", "libxss1", "libxtst6", "libxinerama1", "libxxf86vm1",
        "libxkbcommon0", "libxkbcommon-x11-0", "libegl1", "libgles2", "libgl1-mesa-dri",
    ],
    "amd64": ["xvfb", "xfonts-base"],
}
SKIP = {
    "libc6", "gcc-12-base", "debconf", "debconf-2.0", "dpkg", "perl", "perl-base",
    "lsb-base", "init-system-helpers", "ucf", "adduser",
}


def download(url: str) -> bytes:
    request = urllib.request.Request(url, headers={"User-Agent": "Tiandidao-real-Mesa-check"})
    with urllib.request.urlopen(request, timeout=120) as response:
        return response.read()


def package_index(architecture: str) -> dict[str, dict]:
    path = BASE / "indexes" / (architecture + "-Packages.xz")
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.is_file():
        path.write_bytes(download(MIRROR + f"dists/bookworm/main/binary-{architecture}/Packages.xz"))
    text = lzma.decompress(path.read_bytes()).decode("utf-8")
    packages = {}
    for block in text.split("\n\n"):
        fields = {}
        for line in block.splitlines():
            if ": " in line and not line.startswith(" "):
                key, value = line.split(": ", 1)
                fields[key] = value
        name = fields.get("Package")
        if name:
            packages[name] = fields
    return packages


def select_packages(architecture: str, index: dict[str, dict]) -> tuple[list[dict], list[str]]:
    queue = list(ROOTS[architecture])
    selected = {}
    unresolved = []
    while queue:
        name = queue.pop()
        if name in SKIP or name in selected:
            continue
        package = index.get(name)
        if package is None:
            unresolved.append(name)
            continue
        selected[name] = package
        for dependency in package.get("Depends", "").split(","):
            alternatives = []
            for choice in dependency.split("|"):
                match = re.match(r"\s*([A-Za-z0-9+.-]+)", choice)
                if match:
                    alternatives.append(match.group(1))
            if alternatives:
                queue.append(next((item for item in alternatives if item in index or item in SKIP), alternatives[0]))
    return list(selected.values()), sorted(set(unresolved))


def get_package(package: dict) -> tuple[dict, Path]:
    path = BASE / "packages" / Path(package["Filename"]).name
    path.parent.mkdir(parents=True, exist_ok=True)
    content = path.read_bytes() if path.is_file() else download(MIRROR + package["Filename"])
    if len(content) != int(package["Size"]) or hashlib.sha256(content).hexdigest() != package["SHA256"]:
        raise ValueError("包摘要不匹配 " + package["Package"])
    if not path.is_file():
        path.write_bytes(content)
    return package, path


def extract_package(package: dict, archive_path: Path, root: Path, symlinks: list) -> int:
    count = 0
    for name, payload in ar_members(archive_path.read_bytes()):
        if not name.startswith("data.tar"):
            continue
        with tarfile.open(fileobj=io.BytesIO(payload), mode="r:*") as archive:
            for member in archive.getmembers():
                target = destination(root, member.name)
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                    continue
                if "/share/doc/" in member.name or "/share/man/" in member.name:
                    continue
                # DRI 软件驱动与硬件驱动共享归档内容，只保留实际需要的软件入口。
                if package["Package"] == "libgl1-mesa-dri" and "/dri/" in member.name:
                    if not member.name.endswith("/swrast_dri.so"):
                        continue
                if member.issym():
                    symlinks.append((target, member.linkname))
                    continue
                if not (member.isfile() or member.islnk()):
                    continue
                stream = archive.extractfile(member)
                if stream is None:
                    raise ValueError("无法读取软件包成员 " + member.name)
                content = stream.read()
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(content)
                count += 1
    return count


def copy_library_aliases(root: Path, symlinks: list) -> list[str]:
    pending = symlinks
    while pending:
        remaining = []
        progress = False
        for target, link in pending:
            source = root / link.lstrip("/") if link.startswith("/") else target.parent / link
            source = source.resolve()
            if not source.is_relative_to(root.resolve()):
                raise ValueError("软件包符号链接越界 " + str(target))
            if source.is_file():
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source, target)
                progress = True
            else:
                remaining.append((target, link))
        if not progress:
            return [str(path.relative_to(root)) + " -> " + link for path, link in remaining]
        pending = remaining
    return []


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    BASE.mkdir(parents=True, exist_ok=True)
    manifest = {"mirror": MIRROR, "suite": "bookworm", "architectures": {}}
    for architecture in ROOTS:
        index = package_index(architecture)
        packages, unresolved = select_packages(architecture, index)
        root = BASE / ("arm-root" if architecture == "armel" else "x86-root")
        print(f"{architecture} 下载 {len(packages)} 个包，共 {sum(int(p['Size']) for p in packages) / 1048576:.1f} MiB", flush=True)
        symlinks = []
        files = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=6) as pool:
            for package, path in pool.map(get_package, packages):
                files += extract_package(package, path, root, symlinks)
                print("已解包 " + package["Package"], flush=True)
        missing_aliases = copy_library_aliases(root, symlinks)
        manifest["architectures"][architecture] = {
            "root": str(root.relative_to(PROJECT)),
            "package_count": len(packages),
            "extracted_regular_files": files,
            "unresolved_package_dependencies": unresolved,
            "unresolved_links": missing_aliases,
            "packages": [{key: p.get(key) for key in ["Package", "Version", "Architecture", "Size", "Filename", "SHA256"]} for p in packages],
        }
    arm = BASE / "arm-root" / "usr" / "lib" / "arm-linux-gnueabi"
    for unversioned, versioned in [("libEGL.so", "libEGL.so.1"), ("libGLESv2.so", "libGLESv2.so.2")]:
        shutil.copy2(arm / versioned, arm / unversioned)
    path = BASE / "packages-manifest.json"
    path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print("软件包来源校验记录 " + str(path), flush=True)


if __name__ == "__main__":
    main()
