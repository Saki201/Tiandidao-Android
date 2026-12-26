"""用 NDK 构建静态 ARM 探针，在真实安卓设备或便携 QEMU 中验证原游戏。"""

import argparse
import array
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]


def add_game_options(parser, *, resolution=False):
    if resolution:
        parser.add_argument("--width", type=int, help="原游戏内部画布宽度，默认 320。")
        parser.add_argument("--height", type=int, help="原游戏内部画布高度，默认 240。")
    parser.add_argument("--plan", type=Path, help="JSON 输入计划，包含 keys 和 capture_frames，帧从 0 开始。")
    parser.add_argument("--key", action="append", default=[], metavar="FRAME:KEY:down|up",
                        help="在该帧调用 Runtime.frame 前改变原游戏按键，可重复指定。")
    parser.add_argument("--capture-frame", action="append", type=int, default=[], metavar="FRAME",
                        help="额外保存指定帧的 PPM，最后一帧始终保存，可重复指定。")
    parser.add_argument("--world-sampling-start-frame", type=int, default=0, metavar="FRAME",
                        help="该帧之前使用原绘制快进，仅供已启用地图采样的探针。")


def game_plan(args):
    plan = {"tick_origin": 0, "input_phase": "before_Runtime.frame", "keys": [], "capture_frames": []}
    if not 0 <= args.world_sampling_start_frame < args.frames:
        raise ValueError("地图采样起始帧必须位于 0 至 frames-1 之间。")
    if args.world_sampling_start_frame:
        plan["world_sampling_start_frame"] = args.world_sampling_start_frame
    if args.plan:
        document = json.loads(args.plan.read_text(encoding="utf-8-sig"))
        if not isinstance(document, dict) or document.get("tick_origin", 0) != 0:
            raise ValueError("输入计划必须是对象，tick_origin 必须为 0。")
        for name in ("keys", "capture_frames"):
            if not isinstance(document.get(name, []), list):
                raise ValueError("输入计划的 " + name + " 必须为数组。")
            plan[name].extend(document.get(name, []))
    for value in args.key:
        parts = value.split(":")
        if len(parts) != 3 or not parts[0].isascii() or not parts[0].isdigit() or \
                not parts[1].isascii() or not parts[1].isdigit() or parts[2] not in ("down", "up"):
            raise ValueError("按键参数必须为 FRAME:KEY:down|up。")
        plan["keys"].append({"frame": int(parts[0]), "key": int(parts[1]), "down": parts[2] == "down"})
    for event in plan["keys"]:
        if not isinstance(event, dict) or type(event.get("frame")) is not int or \
                type(event.get("key")) is not int or type(event.get("down")) is not bool or \
                not 0 <= event["frame"] < args.frames or not 1 <= event["key"] <= 23:
            raise ValueError("每项按键必须有有效 frame、1 至 23 的 key 和布尔 down。")
    plan["capture_frames"].extend(args.capture_frame)
    if any(type(frame) is not int or not 0 <= frame < args.frames for frame in plan["capture_frames"]):
        raise ValueError("截图帧必须位于 0 至 frames-1 之间。")
    plan["keys"].sort(key=lambda event: event["frame"])
    plan["capture_frames"] = sorted(set(plan["capture_frames"]))
    return plan


def game_probe_arguments(plan, width=None, height=None):
    arguments = []
    for option, value in (("--width", width), ("--height", height)):
        if value is not None:
            arguments.extend([option, str(value)])
    for event in plan["keys"]:
        arguments.extend(["--key", f'{event["frame"]}:{event["key"]}:{"down" if event["down"] else "up"}'])
    for frame in plan["capture_frames"]:
        arguments.extend(["--capture-frame", str(frame)])
    if plan.get("world_sampling_start_frame", 0):
        arguments.extend(["--world-sampling-start-frame", str(plan["world_sampling_start_frame"])])
    return arguments


def pcm_evidence(path):
    if not path.is_file():
        return {"exists": False, "nonzero_verified": False}
    data = path.read_bytes()
    result = {"exists": True, "bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(),
              "aligned_s16le": len(data) % 2 == 0, "nonzero_verified": False}
    if not result["aligned_s16le"]:
        return result
    samples = array.array("h")
    samples.frombytes(data)
    if sys.byteorder != "little":
        samples.byteswap()
    result.update(samples=len(samples), nonzero_samples=sum(sample != 0 for sample in samples),
                  peak=max((abs(sample) for sample in samples), default=0))
    result["nonzero_verified"] = result["nonzero_samples"] > 0
    return result


def wsl_path(path, distro):
    result = subprocess.run(
        ["wsl.exe", "-d", distro, "--exec", "wslpath", "-a", str(path.resolve())],
        capture_output=True, text=True, encoding="utf-8", check=True, timeout=20,
    )
    return result.stdout.strip()


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--distro", default="Ubuntu-26.04")
    parser.add_argument("--timeout", type=int, default=20)
    parser.add_argument("--image", type=Path, default=ROOT / "analysis/e32/HellStrikerII.uncompressed.exe")
    parser.add_argument("--game", action="store_true", help="使用与安卓相同的原版游戏核心初始化并逐帧执行。")
    parser.add_argument("--frames", type=int, default=1)
    parser.add_argument("--serial", help="指定时在该安卓设备执行，否则使用工作区 QEMU。")
    parser.add_argument("--adb", type=Path)
    parser.add_argument("--build-only", action="store_true", help="仅构建，交给其它已验证的沙箱执行。")
    parser.add_argument("--world-sampling-experiment", action="store_true",
                        help="测试高分辨率精细透视和双线性地图采样。")
    parser.add_argument("--verify-world-sampling-depth", action="store_true",
                        help="用原光栅器逐像素核对采样试验的深度和绘制范围。")
    add_game_options(parser, resolution=True)
    args = parser.parse_args()
    if not 1 <= args.timeout <= 300:
        parser.error("超时必须在 1 到 300 秒之间。")
    if not 1 <= args.frames <= 10000:
        parser.error("帧数必须在 1 到 10000 之间。")
    if not args.game and (args.plan or args.key or args.capture_frame or
                          args.width is not None or args.height is not None or args.world_sampling_start_frame):
        parser.error("内部画布尺寸、输入计划与关键帧截图仅适用于 --game。")
    if any(size is not None and not 1 <= size <= 4096 for size in (args.width, args.height)):
        parser.error("原游戏画布宽高必须在 1 到 4096 像素之间。")
    if args.world_sampling_start_frame and not args.world_sampling_experiment:
        parser.error("地图采样起始帧需要同时开启地图采样试验。")
    try:
        plan = game_plan(args)
    except (ValueError, OSError) as error:
        parser.error(str(error))
    game_options = game_probe_arguments(plan, args.width, args.height)
    settings = json.loads((ROOT / "toolchain/environment.json").read_text(encoding="utf-8"))
    compiler = Path(settings["android_ndk_home"]) / "toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe"
    qemu = ROOT / "toolchain/linux/root/usr/bin/qemu-arm"
    native = ROOT / "android/native"
    for path in [compiler, qemu, args.image]:
        if not path.is_file():
            raise SystemExit("缺少探针输入 " + str(path))
    output = ROOT / ("analysis/e32-game-probe" if args.game else "analysis/e32-native-probe")
    if args.serial:
        output = output / "android"
    output.mkdir(parents=True, exist_ok=True)
    temporary = output / "tmp"
    temporary.mkdir(exist_ok=True)
    environment = os.environ.copy()
    environment.update(TEMP=str(temporary), TMP=str(temporary))
    executable = output / ("e32_game_probe.arm" if args.game else "e32_native_probe.arm")
    sources = [native / "e32_loader.cpp", native / "e32_files.cpp", native / "e32_fp_mode.cpp"]
    if args.game:
        sources.append(native / "e32_game.cpp")
        sources.append(native / "e32_ui.cpp")
        sources.append(native / "e32_world_sampling.cpp")
        if (native / "e32_audio.cpp").is_file():
            sources.append(native / "e32_audio.cpp")
    compile_flags = [str(compiler), "--target=armv7a-linux-androideabi21", "-std=c++17", "-g", "-I", str(native)]
    if args.world_sampling_experiment:
        if not args.game or args.width is None or args.height is None or args.width < 320 or args.height < 240 or (args.width == 320 and args.height == 240):
            parser.error("地图纹理试验仅支持指定了高分辨率的 --game 探针。")
        compile_flags.append("-DTIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT=1")
    if args.verify_world_sampling_depth:
        if not args.world_sampling_experiment:
            parser.error("深度对照需要同时开启地图采样试验。")
        compile_flags.append("-DTIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH=1")
    print("构建原生 ARM 加载器探针", flush=True)
    if args.world_sampling_experiment:
        # 只优化采样热循环，沿用已验证的 E32 桥接编译配置。
        sampling_source = native / "e32_world_sampling.cpp"
        sampling_object = temporary / "e32_world_sampling.o"
        subprocess.run(
            [*compile_flags, "-O2", "-c", str(sampling_source), "-o", str(sampling_object)],
            check=True, cwd=ROOT, env=environment,
        )
        sources[sources.index(sampling_source)] = sampling_object
    compile_command = [
        *compile_flags, "-O1", "-static", "-static-libstdc++", "-Wl,-z,max-page-size=16384",
        "-Wl,--wrap=__fe_raise_inexact",
        str(ROOT / "tools" / ("e32_game_probe.cpp" if args.game else "e32_native_probe.cpp")),
        *map(str, sources),
        "-latomic", "-lm", "-o", str(executable),
    ]
    subprocess.run(compile_command, check=True, cwd=ROOT, env=environment)
    if args.build_only:
        print("已构建", executable, flush=True)
        return 0
    if args.game and not args.serial:
        # 静态 Bionic realpath 会截断 DrvFS inode，测试资源统一放入 tmpfs。
        return subprocess.run([
            sys.executable, str(ROOT / "tools/e32_loader_tmpfs_probe.py"),
            "--probe", str(executable), "--image", str(args.image), "--distro", args.distro,
            "--frames", str(args.frames), "--timeout", str(args.timeout), *game_options,
        ], check=False).returncode
    if args.serial:
        adb = args.adb or Path(settings["adb_path"])
        remote = "/data/local/tmp/tiandidao-native-probe"
        prefix = [str(adb), "-s", args.serial]

        def device(*arguments, check=True):
            return subprocess.run(
                [*prefix, *map(str, arguments)], capture_output=True, text=True,
                encoding="utf-8", errors="replace", check=check, timeout=90,
            )

        def push(source, destination):
            expected = hashlib.sha256(source.read_bytes()).hexdigest()
            current = device("shell", "sha256sum", destination, check=False)
            if current.returncode == 0 and current.stdout.split()[0] == expected:
                return
            print("同步安卓探针文件", source.name, flush=True)
            device("push", source, destination)

        device("shell", "mkdir", "-p", remote + "/root")
        push(executable, remote + "/probe")
        push(args.image, remote + "/engine.e32")
        device("shell", "chmod", "700", remote + "/probe")
        probe_arguments = [remote + "/engine.e32"]
        if args.game:
            original = ROOT / "extracted/sis/system/apps/HellStrikerII"
            for name in ("res.spk", "config.sdt", "HellStrikerII.bin"):
                # 配置在原游戏运行后可合法修改，只在测试沙箱初建时复制。
                existing = device("shell", "test", "-f", remote + "/root/" + name, check=False)
                if existing.returncode:
                    push(original / name, remote + "/root/" + name)
            probe_arguments.extend([remote + "/root", str(args.frames), remote + "/frame.ppm"])
            probe_arguments.extend(game_options)
            (output / "input-plan.json").write_text(
                json.dumps(plan, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
            )
        command = [*prefix, "shell", "timeout", "-k", "2", str(args.timeout), remote + "/probe", *probe_arguments]
    else:
        probe_arguments = [wsl_path(args.image, args.distro)]
        if args.game:
            sandbox = output / "root"
            sandbox.mkdir(exist_ok=True)
            original = ROOT / "extracted/sis/system/apps/HellStrikerII"
            for name in ("res.spk", "config.sdt", "HellStrikerII.bin"):
                destination = sandbox / name
                if not destination.exists():
                    shutil.copy2(original / name, destination)
            probe_arguments.extend([
                wsl_path(sandbox, args.distro), str(args.frames), wsl_path(output / "frame.ppm", args.distro),
            ])
        command = [
            "wsl.exe", "-d", args.distro, "--cd", str(output), "--exec", "timeout",
            "--signal=TERM", "--kill-after=2", str(args.timeout), wsl_path(qemu, args.distro),
            wsl_path(executable, args.distro), *probe_arguments,
        ]
    result = subprocess.run(
        command, capture_output=True, text=True, encoding="utf-8", errors="replace",
        timeout=args.timeout + 25,
    )
    (output / "stdout.log").write_text(result.stdout, encoding="utf-8")
    (output / "stderr.log").write_text(result.stderr, encoding="utf-8")
    if args.serial and args.game:
        device("pull", remote + "/frame.ppm", output / "frame.ppm", check=False)
        device("pull", remote + "/frame.ppm.s16le.pcm", output / "frame.ppm.s16le.pcm", check=False)
        device("pull", remote + "/frame.ppm.probe.json", output / "frame.ppm.probe.json", check=False)
        for frame in plan["capture_frames"]:
            name = f"frame.ppm.frame-{frame:06}.ppm"
            device("pull", remote + "/" + name, output / name, check=False)
    report = {
        "stage": "arm-e32-game" if args.game else "arm-e32-mapping",
        "device_serial": args.serial,
        "exit_code": result.returncode,
        "image_sha256": hashlib.sha256(args.image.read_bytes()).hexdigest(),
        "probe_sha256": hashlib.sha256(executable.read_bytes()).hexdigest(),
        "mapping_verified": "E32_ARM_MAPPING_OK" in result.stdout or "E32_GAME_INIT_OK" in result.stdout,
        "game_initialization_verified": "E32_GAME_INIT_OK" in result.stdout,
        "game_frames_verified": result.returncode == 0 and "E32_GAME_FRAMES_OK" in result.stdout,
    }
    if args.game:
        report["requested_width"] = args.width or 320
        report["requested_height"] = args.height or 240
        report["input_plan"] = plan
        report["pcm_evidence"] = pcm_evidence(output / "frame.ppm.s16le.pcm")
        report["pcm_nonzero_verified"] = report["pcm_evidence"]["nonzero_verified"]
        details_path = output / "frame.ppm.probe.json"
        if details_path.is_file():
            details = json.loads(details_path.read_text(encoding="utf-8"))
            report["probe_details"] = details
            pcm = output / "frame.ppm.s16le.pcm"
            report["pcm_bytes_verified"] = pcm.is_file() and pcm.stat().st_size == details["audio"]["samples"] * 2
            report["pcm_callback_statistics_verified"] = report["pcm_bytes_verified"] and all(
                report["pcm_evidence"].get(name) == details["audio"][name]
                for name in ("samples", "nonzero_samples", "peak")
            )
        report["probe_exit_code"] = result.returncode
        if result.returncode == 0 and not report["game_frames_verified"]:
            report["exit_code"] = 1
    (output / "result.json").write_text(
        json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    print(result.stdout, end="")
    if result.stderr:
        print(result.stderr, file=sys.stderr, end="")
    print(json.dumps(report, ensure_ascii=False, indent=2))
    return report["exit_code"]


if __name__ == "__main__":
    raise SystemExit(main())
