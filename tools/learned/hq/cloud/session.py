"""Resolve only the A100 assigned to this job via the official Colab CLI."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import time


def cli(*args):
    return subprocess.run(["colab", *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True,
                          env={**os.environ, "COLAB_CLI_ASSIGN_RETRIES": "0"})


def inventory():
    result = cli("sessions")
    if result.returncode:
        raise RuntimeError("colab sessions 失敗。請確認登入或連線。")
    rows = re.findall(r"^\[([^\]]+)\] (\S+) \| Hardware: ([^|]+) \|", result.stdout, re.M)
    if not rows and "No active sessions found on server." not in result.stdout:
        raise RuntimeError("無法確認工作階段清單。")
    return rows


def save(path, data):
    tmp = path.with_suffix(".tmp")
    tmp.write_text(data + "\n")
    tmp.replace(path)


def temporarily_unavailable(output):
    if "Allocation refused (precondition failed)" in output:
        return True
    # Rich wraps the request URL and HTTP reason across several lines on macOS.
    message = " ".join(output.rsplit("ColabRequestError:", 1)[-1].split())[-1200:]
    return bool(re.search(
        r"\bservice unavailable\b|\bbad gateway\b|\bgateway time.?out\b|"
        r"\btoo many requests\b|\bread timed out\b|"
        r"(?:out of|insufficient) (?:gpu )?capacity|no (?:a100|gpu) (?:runtimes? |resources? )?available",
        message, re.I))


def session(action, name, record):
    adopted = os.environ.get("HQ_ENDPOINT")
    while True:
        rows = inventory()
        ours = [r for r in rows if r[0] == name]
        expected = record.read_text().strip() if record.is_file() else None
        if ours:
            _, endpoint, hardware = ours[0]
            if len(ours) != 1 or "A100" not in hardware.upper() or endpoint not in (adopted, expected):
                raise RuntimeError("同名會話與本次配置的 A100 不符。若為本人剛建立的會話，請提供 HQ_ENDPOINT。")
            save(record, endpoint)
            if action == "stop":
                res = cli("stop", "-s", name)
                if res.returncode or any(r[1] == endpoint for r in inventory()):
                    raise RuntimeError("停機尚未確認；請以 colab sessions 核對。")
            print(endpoint, flush=True)
            return 0
        if action != "acquire":
            # 3 means confirmed absent. RPC failure and ambiguous ownership use code 1.
            return 3
        if rows:
            raise RuntimeError("帳戶已有其他或未具名的工作階段。保留現有配置，未請求另一台 A100。")
        if adopted and expected is None:
            raise RuntimeError("指定接手的 HQ_ENDPOINT 未出現在官方工作階段清單。")
        balance = cli("usage")
        credits = re.search(r"Current balance:\s*([\d.]+)", balance.stdout)
        assignments = re.search(r"Active assignments:\s*(\d+)", balance.stdout)
        if balance.returncode or not credits or float(credits[1]) <= 0 or not assignments or int(assignments[1]) != 0:
            raise RuntimeError("無法確認可用運算單位及空閒配額。")
        req = cli("new", "-s", name, "--gpu", "A100")
        rows = inventory()
        new = [r for r in rows if r[0] == name and "A100" in r[2].upper()]
        if len(new) == 1:
            save(record, new[0][1])
            print(new[0][1], flush=True)
            return 0
        if rows:
            raise RuntimeError("配置後發現未能確認歸屬的會話。請核對 colab sessions。")
        if req.returncode == 0:
            raise RuntimeError("配置指令成功但工作階段尚未確認。")
        if not temporarily_unavailable(req.stdout):
            # Do not log a traceback, which can include private connection URLs.
            raise RuntimeError("請求 A100 失敗，CLI 未回報暫時容量不足；請核對帳戶權限或連線。")
        print("A100 暫時無法配置，30 秒後查詢會話與額度再試。", file=sys.stderr, flush=True)
        time.sleep(30)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("action", choices=("acquire", "active", "stop"))
    parser.add_argument("name")
    parser.add_argument("record", type=Path)
    args = parser.parse_args()
    try:
        sys.exit(session(args.action, args.name, args.record))
    except (OSError, RuntimeError) as e:
        sys.exit(str(e))
