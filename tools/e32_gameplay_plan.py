"""生成原版教学跳过选项的复现计划，不修改游戏代码或状态。"""

from __future__ import annotations

import json
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
source = ROOT / "analysis/e32_loader/tmpfs-20261120-205222-019324/input-plan.json"
plan = json.loads(source.read_text(encoding="utf-8"))
plan["keys"] = [event for event in plan["keys"] if event["frame"] < 2180]
plan["keys"].extend([
    {"frame": 2180, "key": 14, "down": True},
    {"frame": 2181, "key": 14, "down": False},
    {"frame": 2200, "key": 23, "down": True},
    {"frame": 2201, "key": 23, "down": False},
])
plan["capture_frames"] = [2179, 2199, 2231, 2271, 2311]
destination = ROOT / "analysis/e32/native-skip-tutorial-plan.json"
destination.write_text(json.dumps(plan, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
print(str(destination))
