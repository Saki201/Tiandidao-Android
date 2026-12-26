"""下载并校验 Hebdomad 官方发布物，保留来源和解包清单。"""

from __future__ import annotations

import hashlib
import io
import json
import sys
import tarfile
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path, PurePosixPath


ROOT = Path(__file__).resolve().parents[1]
DOWNLOADS = ROOT / "third_party" / "upstream"
ANALYSIS = ROOT / "analysis" / "upstream"
API = "https://api.github.com/repos/0x4d696e68/Hebdomad"
EXPECTED = {
    "hebdomad_1.1.0_armel.deb": "3379ac6405d479f607bb061ef0cec4006121b725f2fa570bf715c4ff5b52ed60",
    "hebdomad.vpk": "6a75e7f6d988fb3e55eca764fa831f84ef621451807e960dccfb99e6722e0afb",
}


def fetch(url: str) -> bytes:
    request = urllib.request.Request(
        url,
        headers={"User-Agent": "Tiandidao-port-upstream-check"},
    )
    with urllib.request.urlopen(request, timeout=90) as response:
        return response.read()


def fetch_json(url: str):
    return json.loads(fetch(url))


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def destination(root: Path, archive_name: str) -> Path:
    """校验归档路径，拒绝绝对路径和目录穿越。"""
    relative = PurePosixPath(archive_name.replace("\\", "/"))
    if relative.is_absolute() or ".." in relative.parts or ":" in archive_name:
        raise ValueError(f"不安全的归档路径 {archive_name!r}")
    target = root.joinpath(*relative.parts).resolve()
    if not target.is_relative_to(root.resolve()):
        raise ValueError(f"归档路径越界 {archive_name!r}")
    return target


def ar_members(data: bytes):
    """读取 Debian 发布包的标准 ar 容器。"""
    if data[:8] != b"!<arch>\n":
        raise ValueError("发布包不是有效的 ar 容器")
    offset = 8
    while offset < len(data):
        if offset + 60 > len(data):
            raise ValueError("ar 成员头被截断")
        header = data[offset : offset + 60]
        if header[58:60] != b"`\n":
            raise ValueError("ar 成员头标记错误")
        name = header[:16].decode("ascii").strip().rstrip("/")
        size = int(header[48:58].decode("ascii").strip())
        start = offset + 60
        end = start + size
        if end > len(data):
            raise ValueError("ar 成员内容被截断")
        yield name, data[start:end]
        offset = end + (size & 1)


def extract_deb(data: bytes) -> list[dict]:
    extracted = []
    for name, payload in ar_members(data):
        if not name.startswith(("data.tar", "control.tar")):
            continue
        group = "deb-root" if name.startswith("data.tar") else "deb-control"
        root = DOWNLOADS / group
        with tarfile.open(fileobj=io.BytesIO(payload), mode="r:*") as archive:
            for member in archive.getmembers():
                target = destination(root, member.name)
                if member.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                    continue
                if member.issym() or member.islnk():
                    extracted.append(
                        {"path": str(target.relative_to(ROOT)), "link": member.linkname}
                    )
                    continue
                if not member.isfile():
                    raise ValueError(f"不支持的 tar 成员类型 {member.name!r}")
                stream = archive.extractfile(member)
                if stream is None:
                    raise ValueError(f"无法读取 tar 文件 {member.name!r}")
                content = stream.read()
                if len(content) != member.size:
                    raise ValueError(f"tar 文件长度不符 {member.name!r}")
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(content)
                extracted.append(
                    {
                        "path": str(target.relative_to(ROOT)),
                        "size": len(content),
                        "sha256": sha256(content),
                    }
                )
    return extracted


def extract_vpk(data: bytes) -> list[dict]:
    extracted = []
    root = DOWNLOADS / "vpk-root"
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        for member in archive.infolist():
            target = destination(root, member.filename)
            if member.is_dir():
                target.mkdir(parents=True, exist_ok=True)
                continue
            if member.file_size > 64 * 1024 * 1024:
                raise ValueError("VPK 单个文件超过预期大小")
            content = archive.read(member)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(content)
            extracted.append(
                {
                    "path": str(target.relative_to(ROOT)),
                    "size": len(content),
                    "sha256": sha256(content),
                    "magic": content[:16].hex(),
                }
            )
    return extracted


def main() -> None:
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    DOWNLOADS.mkdir(parents=True, exist_ok=True)
    ANALYSIS.mkdir(parents=True, exist_ok=True)
    release = fetch_json(API + "/releases/tags/v1.1.0")
    branches = fetch_json(API + "/branches")
    tags = fetch_json(API + "/tags")
    trees = {}
    for name, revision in [
        *(('branch/' + branch['name'], branch['commit']['sha']) for branch in branches),
        *(('tag/' + tag['name'], tag['commit']['sha']) for tag in tags),
    ]:
        tree = fetch_json(API + "/git/trees/" + revision + "?recursive=1")
        if tree.get("truncated"):
            raise ValueError("上游文件树被截断")
        trees[name] = {
            "commit": revision,
            "files": [item["path"] for item in tree["tree"] if item["type"] == "blob"],
        }
    manifest = {
        "checked_at_utc": datetime.now(timezone.utc).isoformat(),
        "repository": "https://github.com/0x4d696e68/Hebdomad",
        "release": release["html_url"],
        "release_published_at": release["published_at"],
        "source_trees": trees,
        "assets": [],
    }
    for asset in release["assets"]:
        name = asset["name"]
        if name not in EXPECTED:
            raise ValueError(f"上游出现需要检查的新发布物 {name!r}")
        target = DOWNLOADS / name
        content = target.read_bytes() if target.is_file() else fetch(asset["browser_download_url"])
        digest = sha256(content)
        if digest != EXPECTED[name] or len(content) != asset["size"]:
            raise ValueError(f"发布物的长度或 SHA256 不符 {name!r}")
        declared = asset.get("digest")
        if declared and declared != "sha256:" + digest:
            raise ValueError(f"GitHub 发布物摘要不符 {name!r}")
        if not target.exists():
            target.write_bytes(content)
        files = extract_deb(content) if name.endswith(".deb") else extract_vpk(content)
        manifest["assets"].append(
            {
                "name": name,
                "url": asset["browser_download_url"],
                "size": len(content),
                "sha256": digest,
                "extracted_files": files,
            }
        )
        print(f"已校验 {name}，解出 {len(files)} 个文件")
    path = ANALYSIS / "official-release-manifest.json"
    path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"来源及校验记录 {path}")


if __name__ == "__main__":
    main()
