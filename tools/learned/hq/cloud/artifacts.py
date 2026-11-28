"""Validate staged Colab artifacts before they replace a local checkpoint."""
import hashlib
import json
from pathlib import Path
import sys
import zipfile

import torch

FILES = ("train.log", "log.json", "final.json", "ema.pt", "model.pt", "best.pt", "last.pt")


def checkpoint(path):
    with zipfile.ZipFile(path) as archive:
        if archive.testzip() is not None:
            raise ValueError(f"CRC 錯誤：{path.name}")
    obj = torch.load(path, map_location="cpu", weights_only=True)
    if not obj.get("model") or not isinstance(obj.get("step"), int):
        raise ValueError(f"檢查點缺少模型或步數：{path.name}")
    return obj


def verify(stage, expected, complete):
    if complete:
        manifest = json.loads((stage / "manifest.json").read_text())
        if set(manifest) != set(FILES):
            raise ValueError("遠端檔案清單不完整")
        for name in FILES:
            p = stage / name
            h = hashlib.sha256()
            with p.open("rb") as f:
                for chunk in iter(lambda: f.read(8 << 20), b""):
                    h.update(chunk)
            if p.stat().st_size <= 0 or manifest[name] != {"size": p.stat().st_size, "sha256": h.hexdigest()}:
                raise ValueError(f"遠端與本機的檔案不同：{name}")
        final = json.loads((stage / "final.json").read_text())
        history = json.loads((stage / "log.json").read_text())
        if final.get("early_stop"):
            early = final["early_stop"]
            if not (early.get("reason") == "awgn_decline" and early.get("step") == 10000
                    and final.get("completed_steps") == 10000 and final.get("planned_steps") == expected and expected > 10000):
                raise ValueError("不認識或步數不符的早停紀錄")
            expected = 10000
        if not history or history[-1]["step"] != expected or not final.get("selected"):
            raise ValueError("最後的驗證紀錄或選定模型資料不完整")
        for name in ("ema.pt", "model.pt"):
            if checkpoint(stage / name)["step"] != expected:
                raise ValueError(f"{name} 的步數不是 {expected}")
    last = checkpoint(stage / "last.pt")
    step = last["step"]
    if not (last.get("opt") and last.get("config") and 0 < step <= expected) or complete and step != expected:
        raise ValueError(f"無法接續第 {step} 步")
    best_step = last["best_step"]
    del last
    if checkpoint(stage / "best.pt")["step"] != best_step or complete and final["best_step"] != best_step:
        raise ValueError("最佳模型步數不同，此次快照不一致")
    print(step)


if __name__ == "__main__":
    verify(Path(sys.argv[2]), int(sys.argv[3]), sys.argv[1] == "final")
