"""向 Hebdomad 原生文件控制通道发送批次，并等待同序号应答。"""

from __future__ import annotations

import argparse
import re
import shlex
import subprocess
import sys
import time
from pathlib import Path, PurePosixPath


def remote_directory(value: str) -> str:
    """控制目录相对于应用私有工作目录，禁止穿越到其他目录。"""
    path = PurePosixPath(value)
    if path.is_absolute() or ".." in path.parts or not path.parts:
        raise argparse.ArgumentTypeError("控制目录须为应用私有目录中的相对路径")
    return str(path)


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    transport = parser.add_mutually_exclusive_group(required=True)
    transport.add_argument("--local-dir", type=Path, help="本地控制目录，用于原生运行或WSL目录映射")
    transport.add_argument("--adb", type=Path, help="通过adb访问可调试Android应用")
    parser.add_argument("--serial", help="adb设备序号")
    parser.add_argument("--package", help="Android应用包名，与--adb配合")
    parser.add_argument("--directory", type=remote_directory, default="files/ctl")
    parser.add_argument("--commands", type=Path, required=True, help="不含#seq头的UTF-8命令文件")
    parser.add_argument("--seq", type=int, required=True, help="严格递增且大于零的批次序号")
    parser.add_argument("--timeout", type=float, default=60.0)
    parser.add_argument("--save-output", type=Path, help="保存引擎的原始控制应答")
    args = parser.parse_args()
    if args.seq < 1 or args.timeout <= 0:
        parser.error("seq与timeout必须大于零")
    if args.adb and not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+", args.package or ""):
        parser.error("--adb需要有效的--package应用包名")
    commands = args.commands.read_text(encoding="utf-8-sig").replace("\r\n", "\n").strip()
    if not commands or re.search(r"^\s*#seq\b", commands, re.MULTILINE):
        parser.error("命令文件须非空，#seq头由客户端生成")
    payload = f"#seq {args.seq}\n{commands}\n".encode("utf-8")
    deadline = time.monotonic() + args.timeout

    adb_base = [str(args.adb)]
    if args.serial:
        adb_base += ["-s", args.serial]

    def adb_shell(script: str, data: bytes | None = None) -> subprocess.CompletedProcess:
        remote = f"run-as {shlex.quote(args.package)} sh -c {shlex.quote(script)}"
        return subprocess.run(
            adb_base + ["shell", remote],
            input=data,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=max(0.1, min(10.0, deadline - time.monotonic())),
            check=False,
        )

    def read_file(name: str) -> bytes | None:
        if args.local_dir:
            try:
                return (args.local_dir / name).read_bytes()
            except FileNotFoundError:
                return None
        result = adb_shell("cat " + shlex.quote(args.directory + "/" + name))
        return result.stdout if result.returncode == 0 else None

    while read_file("ready") is None:
        if time.monotonic() >= deadline:
            raise TimeoutError("等待ready超时，请检查引擎是否完成初始化及--ctl路径")
        time.sleep(0.1)

    previous = read_file("out.txt")
    if previous:
        done = re.search(rb"(?m)^#done\s+(\d+)\s*$", previous)
        if done and int(done.group(1)) >= args.seq:
            raise ValueError("本批次seq须大于引擎已有应答序号")
    if args.local_dir:
        temporary = args.local_dir / f"cmd.host-{args.seq}.tmp"
        temporary.write_bytes(payload)
        temporary.replace(args.local_dir / "cmd.txt")
    else:
        temporary = args.directory + f"/cmd.host-{args.seq}.tmp"
        final = args.directory + "/cmd.txt"
        result = adb_shell(
            "cat > " + shlex.quote(temporary) + " && mv " + shlex.quote(temporary) + " " + shlex.quote(final),
            payload,
        )
        if result.returncode:
            raise RuntimeError("写入控制命令失败 " + result.stderr.decode("utf-8", errors="replace"))

    while time.monotonic() < deadline:
        output = read_file("out.txt")
        if output:
            done = re.search(rb"(?m)^#done\s+(\d+)\s*$", output)
            if done and int(done.group(1)) == args.seq:
                if args.save_output:
                    args.save_output.parent.mkdir(parents=True, exist_ok=True)
                    args.save_output.write_bytes(output)
                text = output.decode("utf-8", errors="replace")
                print(text, end="" if text.endswith("\n") else "\n")
                if re.search(r"(?m)^error:|\bTIMEOUT\b", text):
                    return 2
                return 0
            if done and int(done.group(1)) > args.seq:
                raise RuntimeError("控制通道出现更大序号应答，请只使用一个串行控制客户端")
        time.sleep(0.1)
    raise TimeoutError(f"等待#done {args.seq}超时，批次可能仍在执行，请先检查引擎状态")


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, RuntimeError, TimeoutError, subprocess.SubprocessError) as exc:
        print(str(exc), file=sys.stderr)
        raise SystemExit(1)
