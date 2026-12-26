"""仅在专用 emulator-5572 上运行独立探测并保留完整日志。"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent
ADB = Path(r"C:\Program Files (x86)\Android\android-sdk\platform-tools\adb.exe")
PACKAGE = "org.tiandidao.bridgeprobe"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--apk", type=Path, default=ROOT / "build/arm-fp-probe.apk")
    parser.add_argument("--name", default=time.strftime("%Y%m%d-%H%M%S"))
    parser.add_argument("--modes", nargs="+", default=["baseline", "dadd"])
    options = parser.parse_args()
    output = ROOT / "runs" / options.name
    output.mkdir(parents=True, exist_ok=False)
    snapshot = output / "arm-fp-probe.apk"
    shutil.copy2(options.apk, snapshot)

    def run(arguments):
        return subprocess.run([str(ADB), "-s", "emulator-5572", *arguments],
            capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=60)

    installed = run(["install", "-r", str(options.apk)])
    (output / "install.log").write_text(installed.stdout + installed.stderr, encoding="utf-8")
    installed.check_returncode()
    results = []
    report = {"serial": "emulator-5572", "apk": str(options.apk.resolve()), "apk_snapshot": str(snapshot),
              "apk_sha256": hashlib.sha256(snapshot.read_bytes()).hexdigest(), "runs": results}
    for mode in options.modes:
        # 每个模式使用全新独立进程，保留模拟器及游戏的原有日志。
        run(["shell", "am", "force-stop", PACKAGE]).check_returncode()
        before = run(["logcat", "-d", "-v", "threadtime", "-s", "ARM_FP_PROBE:I"])
        pattern = r"ARM_FP_PROBE: BEGIN mode=" + re.escape(mode) + r" pid=(\d+)"
        previous_pids = set(re.findall(pattern, before.stdout))
        start = run(["shell", "am", "start", "-n", PACKAGE + "/.ProbeActivity", "--es", "mode", mode])
        time.sleep(2)
        logs = run(["logcat", "-d", "-v", "threadtime"])
        (output / (mode + "-logcat.log")).write_text(logs.stdout + logs.stderr, encoding="utf-8")
        candidates = [pid for pid in re.findall(pattern, logs.stdout) if pid not in previous_pids]
        pid = candidates[-1] if candidates else ""
        lines = [line for line in logs.stdout.splitlines()
                 if "ARM_FP_PROBE" in line and pid and re.search(r"\s" + pid + r"\s", line)]
        signals = [line for line in logs.stdout.splitlines()
                   if pid and (("pid " + pid in line and "Fatal signal" in line)
                              or "Process " + pid + " exited due to signal" in line)]
        live = run(["shell", "pidof", PACKAGE]).stdout.strip()
        completed = any("COMPLETE mode=" + mode in line for line in lines)
        counts = [int(match.group(1)) for line in lines
                  if (match := re.search(r"COMPLETE mode=.* failures=(\d+)", line))]
        result = {"mode": mode, "pid": pid, "pid_after": live,
                  "completed": completed, "failures": counts[-1] if counts else None,
                  "passed": completed and counts == [0] and not signals,
                  "signals": signals, "probe_lines": lines, "start": start.stdout + start.stderr}
        results.append(result)
        (output / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print("\n".join(lines + signals), flush=True)
    print("证据", output)


if __name__ == "__main__":
    main()
