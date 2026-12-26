"""在工作区内用便携 QEMU 运行 ARM Linux 引擎，保留诊断日志。"""

import argparse
import pathlib
import shutil
import subprocess
import sys


PROJECT = pathlib.Path(__file__).resolve().parents[1]
LINUX = PROJECT / "toolchain" / "linux"
DEFAULT_ENGINE = PROJECT.parent / "7Days-AN" / "Hebdomad-android" / "assets" / "engine.arm"


def linux_path(path, distro):
    result = subprocess.run(
        ["wsl.exe", "-d", distro, "--exec", "wslpath", "-a", str(path.resolve())],
        check=True,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    return result.stdout.strip()


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=pathlib.Path, default=DEFAULT_ENGINE)
    parser.add_argument("--spk", type=pathlib.Path, required=True)
    parser.add_argument("--distro", default="Ubuntu-26.04")
    parser.add_argument("--name", default="startup-probe")
    parser.add_argument("--timeout", type=int, default=15)
    parser.add_argument("--video-driver", default="dummy")
    parser.add_argument("--audio-driver", default="dummy")
    parser.add_argument("engine_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.timeout < 1 or pathlib.PurePath(args.name).name != args.name:
        parser.error("超时必须为正数，诊断名称必须是单个目录名")

    qemu = LINUX / "root" / "usr" / "bin" / "qemu-arm"
    sysroot = LINUX / "root" / "usr" / "arm-linux-gnueabi"
    for path in [args.engine, args.spk, qemu, sysroot / "lib" / "ld-linux.so.3"]:
        if not path.is_file():
            parser.error("缺少运行文件 " + str(path))

    # 引擎及资源复制到独立沙箱，运行期配置和存档写入均落在该目录。
    sandbox = LINUX / "runs" / args.name
    sandbox.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.engine, sandbox / "engine.arm")
    shutil.copy2(args.spk, sandbox / "res.spk")
    sandbox_linux = linux_path(sandbox, args.distro)
    extra = args.engine_args
    if extra and extra[0] == "--":
        extra = extra[1:]
    command = [
        "wsl.exe", "-d", args.distro, "--cd", str(sandbox), "--exec", "env",
        "SDL_VIDEO_DRIVER=" + args.video_driver,
        "SDL_VIDEODRIVER=" + args.video_driver,
        "SDL_AUDIO_DRIVER=" + args.audio_driver,
        "SDL_AUDIODRIVER=" + args.audio_driver,
        "XDG_DATA_HOME=" + sandbox_linux + "/xdg-data",
        "XDG_CONFIG_HOME=" + sandbox_linux + "/xdg-config",
        "XDG_CACHE_HOME=" + sandbox_linux + "/xdg-cache",
        "timeout", "--signal=TERM", "--kill-after=2", str(args.timeout),
        linux_path(qemu, args.distro), "-L", linux_path(sysroot, args.distro),
        sandbox_linux + "/engine.arm", "--data", sandbox_linux,
        "--spk", sandbox_linux + "/res.spk", *extra,
    ]
    result = subprocess.run(
        command, capture_output=True, text=True, encoding="utf-8", errors="replace",
        timeout=args.timeout + 20,
    )
    (sandbox / "stdout.log").write_text(result.stdout, encoding="utf-8")
    (sandbox / "stderr.log").write_text(result.stderr, encoding="utf-8")
    print("退出码", result.returncode)
    print("诊断目录", sandbox)
    print(result.stdout)
    print(result.stderr, file=sys.stderr)
    return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
