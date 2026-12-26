"""在便携 Xvfb 和真实 Mesa 软件 GLES2 上运行 ARM 引擎，保存日志和截图。"""

from __future__ import annotations

import argparse
import json
import queue
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path


PROJECT = Path(__file__).resolve().parents[1]
LINUX = PROJECT / "toolchain" / "linux"
GRAPHICS = LINUX / "graphics"
DEFAULT_ENGINE = PROJECT.parent / "7Days-AN" / "Hebdomad-android" / "assets" / "engine.arm"


def linux_path(path: Path, distro: str) -> str:
    result = subprocess.run(
        ["wsl.exe", "-d", distro, "--exec", "wslpath", "-a", str(path.resolve())],
        capture_output=True, text=True, encoding="utf-8", check=True, timeout=15,
    )
    return result.stdout.strip()


def main() -> int:
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, default=DEFAULT_ENGINE)
    parser.add_argument("--spk", type=Path, required=True)
    parser.add_argument("--name", required=True)
    parser.add_argument("--distro", default="Ubuntu-26.04")
    parser.add_argument("--display", type=int, default=177)
    parser.add_argument("--timeout", type=int, default=120)
    parser.add_argument("engine_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.timeout < 1 or Path(args.name).name != args.name or not 100 <= args.display <= 999:
        parser.error("运行名称须为单个目录名，timeout须大于零，display须介于100和999")
    qemu = LINUX / "root" / "usr" / "bin" / "qemu-arm"
    sysroot = LINUX / "root" / "usr" / "arm-linux-gnueabi"
    x86 = GRAPHICS / "x86-root"
    arm = GRAPHICS / "arm-root"
    for path in [args.engine, args.spk, qemu, x86 / "usr/bin/Xvfb", arm / "usr/lib/arm-linux-gnueabi/libEGL.so"]:
        if not path.is_file():
            parser.error("缺少运行文件 " + str(path))
    sandbox = GRAPHICS / "runs" / args.name
    sandbox.mkdir(parents=True, exist_ok=True)
    (sandbox / "shots").mkdir(exist_ok=True)
    shutil.copy2(args.engine, sandbox / "engine.arm")
    shutil.copy2(args.spk, sandbox / "res.spk")
    x86_linux = linux_path(x86, args.distro)
    arm_linux = linux_path(arm, args.distro)
    sandbox_linux = linux_path(sandbox, args.distro)
    native_environment = {
        "LD_LIBRARY_PATH": x86_linux + "/usr/lib/x86_64-linux-gnu:" + x86_linux + "/lib/x86_64-linux-gnu",
        "XKB_CONFIG_ROOT": x86_linux + "/usr/share/X11/xkb",
        "XKB_BINDIR": x86_linux + "/usr/bin",
    }
    launcher = (
        "import json,os,subprocess,sys; "
        "env=os.environ.copy(); env.update(json.loads(sys.argv[1])); "
        "p=subprocess.Popen(sys.argv[2:],env=env); "
        "print('SERVER_PID='+str(p.pid),flush=True); "
        "raise SystemExit(p.wait())"
    )
    server_args = [
        "wsl.exe", "-d", args.distro, "--exec", "python3", "-c", launcher,
        json.dumps(native_environment), x86_linux + "/usr/bin/Xvfb", ":" + str(args.display),
        "-screen", "0", "960x720x24", "-nolisten", "tcp", "-ac", "-noreset",
        "-extension", "GLX", "-fp", "built-ins", "-xkbdir", x86_linux + "/usr/share/X11/xkb",
        "-displayfd", "1",
    ]
    server = subprocess.Popen(
        server_args, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, encoding="utf-8", errors="replace",
    )
    server_lines = queue.Queue()
    server_output = []
    server_errors = []

    def read_lines(stream, collected, notify=False):
        for line in stream:
            collected.append(line)
            if notify:
                server_lines.put(line.strip())

    threading.Thread(target=read_lines, args=(server.stdout, server_output, True), daemon=True).start()
    threading.Thread(target=read_lines, args=(server.stderr, server_errors), daemon=True).start()
    server_pid = None
    result = None
    try:
        deadline = time.monotonic() + 20
        ready = False
        while time.monotonic() < deadline:
            try:
                line = server_lines.get(timeout=0.2)
            except queue.Empty:
                if server.poll() is not None:
                    break
                continue
            if line.startswith("SERVER_PID="):
                server_pid = int(line.partition("=")[2])
            if line == str(args.display):
                ready = True
                break
        if not ready:
            raise RuntimeError("便携Xvfb未就绪 " + "".join(server_errors)[-5000:])
        print(f"真实X server已就绪 :{args.display}，进程 {server_pid}", flush=True)
        environment = {
            "DISPLAY": ":" + str(args.display),
            "SDL_VIDEO_DRIVER": "x11", "SDL_VIDEODRIVER": "x11",
            "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
            "LIBGL_ALWAYS_SOFTWARE": "1", "GALLIUM_DRIVER": "softpipe", "EGL_PLATFORM": "x11",
            "LIBGL_DRIVERS_PATH": arm_linux + "/usr/lib/arm-linux-gnueabi/dri",
            "__EGL_VENDOR_LIBRARY_FILENAMES": arm_linux + "/usr/share/glvnd/egl_vendor.d/50_mesa.json",
            "XLOCALEDIR": arm_linux + "/usr/share/X11/locale",
            "XKB_CONFIG_ROOT": arm_linux + "/usr/share/X11/xkb",
            "XDG_DATA_HOME": sandbox_linux + "/xdg-data",
            "XDG_CONFIG_HOME": sandbox_linux + "/xdg-config",
            "XDG_CACHE_HOME": sandbox_linux + "/xdg-cache",
        }
        extra = args.engine_args
        if extra and extra[0] == "--":
            extra = extra[1:]
        command = ["wsl.exe", "-d", args.distro, "--cd", str(sandbox), "--exec", "env"]
        command += [key + "=" + value for key, value in environment.items()]
        command += [
            "timeout", "--signal=TERM", "--kill-after=3", str(args.timeout),
            linux_path(qemu, args.distro), "-L", linux_path(sysroot, args.distro),
            "-E", "LD_LIBRARY_PATH=" + arm_linux + "/usr/lib/arm-linux-gnueabi:" + arm_linux + "/lib/arm-linux-gnueabi",
            sandbox_linux + "/engine.arm", "--data", sandbox_linux,
            "--spk", sandbox_linux + "/res.spk", *extra,
        ]
        print("运行沙箱 " + str(sandbox), flush=True)
        (sandbox / "command.json").write_text(json.dumps(command, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        result = subprocess.run(
            command, capture_output=True, text=True, encoding="utf-8", errors="replace",
            timeout=args.timeout + 15,
        )
        (sandbox / "stdout.log").write_text(result.stdout, encoding="utf-8")
        (sandbox / "stderr.log").write_text(result.stderr, encoding="utf-8")
        print("引擎退出码 " + str(result.returncode))
        for content, stream in [(result.stdout, sys.stdout), (result.stderr, sys.stderr)]:
            lines = content.splitlines()
            visible = [line for line in lines if "unknown glyph #" not in line]
            suppressed = len(lines) - len(visible)
            if len(visible) > 100:
                visible = visible[:20] + ["其余日志见沙箱中的完整文件"] + visible[-80:]
            if suppressed:
                visible.append(f"重复字形诊断 {suppressed} 行已保存到完整日志")
            print("\n".join(visible), file=stream)
        return result.returncode
    finally:
        if server_pid is not None and server.poll() is None:
            subprocess.run(
                ["wsl.exe", "-d", args.distro, "--exec", "kill", "-TERM", str(server_pid)],
                capture_output=True, timeout=10,
            )
        try:
            server.wait(timeout=5)
        except subprocess.TimeoutExpired:
            server.terminate()
            server.wait(timeout=5)
        (sandbox / "xvfb.stdout.log").write_text("".join(server_output), encoding="utf-8")
        (sandbox / "xvfb.stderr.log").write_text("".join(server_errors), encoding="utf-8")


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as exc:
        print(str(exc), file=sys.stderr)
        raise SystemExit(1)
