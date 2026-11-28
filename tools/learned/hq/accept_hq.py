"""依規格第八節核對選定權重的數字。對照圖另由人眼檢查。"""
import argparse
import json
import math
from pathlib import Path


def check(final, evaluation):
    scores = evaluation["checks"]
    groups = final["config"]["groups"]
    failures = []
    if final.get("early_stop"):
        failures.append(f"第 {final['completed_steps']} 步觸發提早停止，原定 {final['planned_steps']} 步")
    if final["rollbacks"] > 2:
        failures.append(f"訓練退回 {final['rollbacks']} 次，超過 2 次")
    for name, minimum in (("ov15", 28.3), ("awgn10", 31.7), ("fade5", 27.6)):
        value = scores[name]
        if not math.isfinite(value) or value < minimum:
            failures.append(f"{name} 為 {value:.3f} dB，須達 {minimum} dB")
    loss = scores["ov15"] - scores["ov15!0"]
    if not math.isfinite(loss) or loss > 3:
        failures.append(f"缺少第 0 組時降低 {loss:.3f} dB，容許 3 dB")
    for name in ("ov15", "awgn10"):
        row = evaluation["prefix"][name]
        if len(row) != groups or not all(math.isfinite(v) for v in row):
            failures.append(f"{name} 的漸進驗證需要 {groups} 組有限數值")
            continue
        for k, (previous, current) in enumerate(zip(row, row[1:]), start=2):
            if previous - current > 0.05 + 1e-9:
                failures.append(f"{name} 從 {k - 1} 到 {k} 組降低 {previous - current:.3f} dB，容許 0.05 dB")
    return failures


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("final", type=Path)
    parser.add_argument("evaluation", type=Path)
    args = parser.parse_args()
    try:
        failures = check(json.loads(args.final.read_text()), json.loads(args.evaluation.read_text()))
    except (OSError, ValueError, KeyError, TypeError) as exc:
        parser.exit(2, f"驗收紀錄不完整：{exc}\n")
    if failures:
        parser.exit(1, "\n".join(failures) + "\n")
    print("第八節的數值驗收通過。請另檢查 sheet.png 的逐張重建畫質。")
