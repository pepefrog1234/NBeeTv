#!/usr/bin/env python3
"""依計畫 v1 檢查一個模式、一份權重的開發集數值。只讀取 CSV，不執行模型。"""
import csv
import math
import sys

HEADER = ["模式", "階段", "樣本", "通道", "量測", "O", "Z", "K", "X"]
WEAK = ("awgn0", "mpp5")
HIGH = ("awgn20", "mpp20")


def rules(stage):
    """各列為樣本、條件、指標、方向、門檻函式。門檻只讀必要基準。"""
    if stage == "GK":
        for c in WEAK:
            yield "author", c, "Yssim", ">=", lambda r: r["Z"] - .005
            yield "author", c, "C8", "<=", lambda r: r["Z"] * 1.05
            yield "author", c, "strong", "<=", lambda r: r["Z"] * 1.05
        for c in HIGH:
            yield "author", c, "strong", "<=", lambda r: close(r, .50)
        yield "cards", "awgn20", "text_strong", "<=", lambda r: close(r, .30)
        yield "spot", "direct30", "E2", "<=", lambda r: close(r, .50)
        yield "spot", "direct30", "E4", "<=", lambda r: r["Z"] + 3
    elif stage == "GV":
        for c in WEAK:
            yield "author", c, "Yssim", ">=", lambda r: r["O"] + .005
            yield "author", c, "strong", "<=", lambda r: r["O"] * .98
            yield "author", c, "C8", "<=", lambda r: r["O"] * 1.03
            yield "photo", c, "Yssim", ">=", lambda r: r["O"]
            yield "photo", c, "strong", "<=", lambda r: r["O"]
            yield "photo", c, "C8", "<=", lambda r: r["O"] * 1.03
            yield "cards", c, "text_strong", "<=", lambda r: r["O"] * .97
        for c in HIGH:
            for sample in ("author", "photo"):
                for metric in ("strong", "C8"):
                    yield sample, c, metric, "<=", lambda r: r["O"] * 1.05
            yield "cards", c, "text_strong", "<=", lambda r: r["O"] * 1.05
        for metric in ("E2", "E4"):
            yield "spot", "direct30", metric, "<=", lambda r: min(r["O"] + 5, r["K"] + 3)
    else:
        raise ValueError("階段必須是 GK 或 GV")
    yield "spot", "direct30", "negative", "<=", lambda r: 0


def close(r, fraction):
    return r["Z"] - fraction * max(0, r["Z"] - r["O"])


def read_form(path):
    with open(path, encoding="utf-8-sig", newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != HEADER:
            raise ValueError("欄名或順序不符，請用原表另存為 UTF-8 CSV")
        rows = list(reader)
    if not rows:
        raise ValueError("無資料列")
    mode, stage = rows[0]["模式"], rows[0]["階段"]
    if mode not in ("8", "10"):
        raise ValueError("模式必須是 8 或 10")
    spec = {(s, c, m): (op, f) for s, c, m, op, f in rules(stage)}
    entries = {}
    for n, row in enumerate(rows, 2):
        if None in row or None in row.values() or (row["模式"], row["階段"]) != (mode, stage):
            raise ValueError(f"第 {n} 列欄位、模式或階段不符")
        key = (row["樣本"], row["通道"], row["量測"])
        if key not in spec or key in entries:
            raise ValueError(f"第 {n} 列非預期或重複 {key}")
        values = {}
        for name in ("O", "Z", "K", "X"):
            if not row[name].strip():
                continue
            v = float(row[name])
            ok = (-1 <= v <= 1) if key[2] == "Yssim" else v >= 0
            if key[2] == "negative":
                ok = ok and v.is_integer() and v <= 128
            if not (ok and math.isfinite(v)):
                raise ValueError(f"第 {n} 列 {name} 數值不合理")
            values[name] = v
        entries[key] = values
    if set(entries) != set(spec):
        raise ValueError(f"缺少列 {sorted(set(spec) - set(entries))}")
    return mode, stage, spec, entries


def main(path):
    mode, stage, spec, entries = read_form(path)
    print(f"Mode {mode} {stage} 開發集點估計。O、Z、K 需以同批配對結果核實。")
    failed = pending = 0
    for key, (op, f) in spec.items():
        values = entries[key]
        title = " ".join(key)
        try:
            limit = f(values)
        except KeyError as e:
            print(f"待填  {title}  缺基準 {e.args[0]}")
            pending += 1
            continue
        x = values.get("X")
        if x is None:
            pending += 1
            label = "待填"
        elif (x >= limit if op == ">=" else x <= limit):
            label = "符合"
        else:
            failed += 1
            label = "未達"
        print(f"{label}  {title}  X={x if x is not None else '空白'}  要求 {op} {limit:.8f}")
    print(f"共 {len(spec)} 列，未達 {failed}，待填 {pending}。僅核對數值，須另驗來源、配對、收訊、區間與人評。")
    return 1 if failed else (2 if pending else 0)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("用法  python3 scorecard.py 表單/10-GV.csv")
    try:
        sys.exit(main(sys.argv[1]))
    except (OSError, csv.Error, ValueError) as exc:
        print(f"檢查失敗  {exc}", file=sys.stderr)
        sys.exit(2)
