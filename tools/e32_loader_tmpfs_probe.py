"""在同一次 WSL 进程中创建 tmpfs 沙箱并执行真实 E32 游戏探针。"""

import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess
import sys

from run_e32_probe import add_game_options, game_plan, game_probe_arguments


ROOT = Path(__file__).resolve().parents[1]

# tmpfs 会随 WSL 虚拟机闲置关闭而消失，准备和执行必须在同一次调用中完成。
WSL_PROGRAM = r'''
import array,hashlib,json,pathlib,shutil,subprocess,sys,tempfile,time
qemu,probe,image,source,out,frames,timeout,*probe_options=sys.argv[1:]
source=pathlib.Path(source)
out=pathlib.Path(out)
sandbox=pathlib.Path(tempfile.mkdtemp(prefix="tiandidao-e32-probe-",dir="/dev/shm"))
root=sandbox/"root"
root.mkdir()
report={"root":str(root),"root_inode":root.stat().st_ino,"filesystem":"tmpfs",
    "probe_sha256":hashlib.sha256(pathlib.Path(probe).read_bytes()).hexdigest(),
    "image_sha256":hashlib.sha256(pathlib.Path(image).read_bytes()).hexdigest(),
    "input_plan":json.loads((out/"input-plan.json").read_text(encoding="utf-8"))}
try:
    report["files"]={}
    for name in ("res.spk","config.sdt","HellStrikerII.bin"):
        destination=root/name
        shutil.copyfile(source/name,destination)
        report["files"][name]={"bytes":destination.stat().st_size,"sha256":hashlib.sha256(destination.read_bytes()).hexdigest()}
    command=["timeout","--signal=TERM","--kill-after=2",timeout,qemu,probe,image,str(root),frames,str(out/"frame.ppm"),*probe_options]
    started=time.monotonic()
    result=subprocess.run(command,capture_output=True,text=True,encoding="utf-8",errors="replace",timeout=int(timeout)+10)
    probe_seconds=time.monotonic()-started
    (out/"stdout.log").write_text(result.stdout,encoding="utf-8")
    (out/"stderr.log").write_text(result.stderr,encoding="utf-8")
    report.update(exit_code=result.returncode,command=command,probe_seconds=probe_seconds,
        passed_root_check="游戏数据目录不存在或无法访问" not in result.stderr,
        game_initialization_verified="E32_GAME_INIT_OK" in result.stdout,
        game_frames_verified=result.returncode==0 and "E32_GAME_FRAMES_OK" in result.stdout)
    report["probe_exit_code"] = result.returncode
    if result.returncode == 0 and not report["game_frames_verified"]:
        report["exit_code"] = 1
    pcm = out / "frame.ppm.s16le.pcm"
    report["pcm_evidence"] = {"exists": pcm.is_file(), "nonzero_verified": False}
    if pcm.is_file():
        data = pcm.read_bytes()
        evidence = report["pcm_evidence"]
        evidence.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest(), aligned_s16le=len(data)%2==0)
        if evidence["aligned_s16le"]:
            samples = array.array("h")
            samples.frombytes(data)
            if sys.byteorder != "little":
                samples.byteswap()
            evidence.update(samples=len(samples), nonzero_samples=sum(sample!=0 for sample in samples),
                peak=max((abs(sample) for sample in samples), default=0))
            evidence["nonzero_verified"] = evidence["nonzero_samples"] > 0
    report["pcm_nonzero_verified"] = report["pcm_evidence"]["nonzero_verified"]
    details_path=out/"frame.ppm.probe.json"
    if details_path.is_file():
        details=json.loads(details_path.read_text(encoding="utf-8"))
        report["probe_details"]=details
        report["probe_presents_per_second"]=details["presented_frames"]/probe_seconds
        pcm=out/"frame.ppm.s16le.pcm"
        report["pcm_bytes_verified"]=pcm.is_file() and pcm.stat().st_size==details["audio"]["samples"]*2
        report["pcm_callback_statistics_verified"] = report["pcm_bytes_verified"] and all(
            report["pcm_evidence"].get(name) == details["audio"][name]
            for name in ("samples", "nonzero_samples", "peak"))
    report["captures"]={path.name:{"bytes":path.stat().st_size,"sha256":hashlib.sha256(path.read_bytes()).hexdigest()}
        for path in sorted(out.glob("*.ppm"))}
    print(result.stdout,end="")
    print(result.stderr,file=sys.stderr,end="")
    print(json.dumps(report,ensure_ascii=False,indent=2))
    (out/"result.json").write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n",encoding="utf-8")
finally:
    resolved=sandbox.resolve()
    if resolved.parent!=pathlib.Path("/dev/shm") or not resolved.name.startswith("tiandidao-e32-probe-"):
        raise RuntimeError("拒绝清理越界沙箱")
    shutil.rmtree(resolved)
sys.exit(report["exit_code"])
'''


def linux_path(path, distro):
    result = subprocess.run(
        ["wsl.exe", "-d", distro, "-e", "wslpath", "-a", str(path.resolve())],
        capture_output=True, text=True, encoding="utf-8", check=True, timeout=20,
    )
    return result.stdout.strip()


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    sys.stderr.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, default=ROOT / "analysis/e32-game-probe/e32_game_probe.arm")
    parser.add_argument("--image", type=Path, default=ROOT / "analysis/e32/HellStrikerII.uncompressed.exe")
    parser.add_argument("--distro", default="Ubuntu-26.04")
    parser.add_argument("--frames", type=int, default=1)
    parser.add_argument("--timeout", type=int, default=30)
    add_game_options(parser, resolution=True)
    args = parser.parse_args()
    if not 1 <= args.frames <= 10000 or not 1 <= args.timeout <= 300:
        parser.error("帧数或超时超出允许范围。")
    if any(size is not None and not 1 <= size <= 4096 for size in (args.width, args.height)):
        parser.error("原游戏画布宽高必须在 1 到 4096 像素之间。")
    try:
        plan = game_plan(args)
    except (ValueError, OSError) as error:
        parser.error(str(error))
    before = args.probe.stat()
    executable = args.probe.read_bytes()
    after = args.probe.stat()
    if before.st_mtime_ns != after.st_mtime_ns or before.st_size != len(executable):
        raise RuntimeError("探针正在被重建，当前调用未执行，请重新运行。")
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    output = ROOT / "analysis/e32_loader" / ("tmpfs-" + stamp)
    output.mkdir(parents=True, exist_ok=False)
    snapshot = output / "probe.arm"
    snapshot.write_bytes(executable)
    (output / "probe.sha256").write_text(hashlib.sha256(executable).hexdigest()+"\n", encoding="ascii")
    (output / "input-plan.json").write_text(
        json.dumps(plan, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    paths = [
        ROOT / "toolchain/linux/root/usr/bin/qemu-arm", snapshot, args.image,
        ROOT / "extracted/sis/system/apps/HellStrikerII", output,
    ]
    command = [
        "wsl.exe", "-d", args.distro, "-e", "python3", "-c", WSL_PROGRAM,
        *(linux_path(path, args.distro) for path in paths), str(args.frames), str(args.timeout),
        *game_probe_arguments(plan, args.width, args.height),
    ]
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8", errors="replace",
                            timeout=args.timeout + 25)
    print(result.stdout, end="")
    print(result.stderr, file=sys.stderr, end="")
    print("探针输出 " + str(output))
    return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
