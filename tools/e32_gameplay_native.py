"""使用已冻结的原生探针验证原版输入流程，输出限定在 analysis/e32。"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
from pathlib import Path
import subprocess

from e32_loader_tmpfs_probe import WSL_PROGRAM, linux_path
from run_e32_probe import add_game_options, game_plan, game_probe_arguments


ROOT = Path(__file__).resolve().parents[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--frames", type=int, required=True)
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--distro", default="Ubuntu-26.04")
    add_game_options(parser)
    arguments = parser.parse_args()
    if not 1 <= arguments.frames <= 10000 or not 1 <= arguments.timeout <= 300:
        parser.error("帧数或超时超出允许范围")
    plan = game_plan(arguments)
    executable = arguments.probe.read_bytes()
    stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S-%f")
    output = ROOT / "analysis/e32" / ("native-gameplay-" + stamp)
    output.mkdir(parents=True, exist_ok=False)
    snapshot = output / "probe.arm"
    snapshot.write_bytes(executable)
    (output / "probe.sha256").write_text(hashlib.sha256(executable).hexdigest() + "\n", encoding="ascii")
    (output / "input-plan.json").write_text(
        json.dumps(plan, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    paths = [
        ROOT / "toolchain/linux/root/usr/bin/qemu-arm",
        snapshot,
        ROOT / "analysis/e32/HellStrikerII.uncompressed.exe",
        ROOT / "extracted/sis/system/apps/HellStrikerII",
        output,
    ]
    command = [
        "wsl.exe", "-d", arguments.distro, "-e", "python3", "-c", WSL_PROGRAM,
        *(linux_path(path, arguments.distro) for path in paths),
        str(arguments.frames), str(arguments.timeout), *game_probe_arguments(plan),
    ]
    result = subprocess.run(
        command, capture_output=True, text=True, encoding="utf-8", errors="replace",
        timeout=arguments.timeout + 25,
    )
    print(result.stdout, end="")
    print(result.stderr, end="")
    print("原版玩法探针输出 " + str(output))
    return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
