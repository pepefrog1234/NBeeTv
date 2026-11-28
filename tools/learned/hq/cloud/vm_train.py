"""Run one training process. The final dataset of outputs survives packing failures."""
import fcntl
import json
import os
from pathlib import Path
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time


def publish(path, value):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(value)
    tmp.replace(path)


def checkpoint_bundle(out, transfers, previous):
    import torch
    if not (out / "last.pt").exists():
        return previous
    with tempfile.TemporaryDirectory(dir=out, prefix=".pin-") as d:
        pins = Path(d)
        for name in transfers.PAIR:
            os.link(out / name, pins / name)
        last = torch.load(pins / "last.pt", map_location="meta", weights_only=True, mmap=True)
        step = last["step"]
        if step < 1000 or (previous >= 1000 and step // 5000 <= previous // 5000):
            return previous
        best = torch.load(pins / "best.pt", map_location="meta", weights_only=True, mmap=True)
        if last["best_step"] != best["step"]:
            return previous
        transfers.pack(out, "snapshot", pins, transfers.PAIR)
    return step


def run(out, root, transfers):
    smoke = os.environ.get("NBTV_WAIT") == "0"
    repair = os.environ.get("NBTV_REPAIR") == "1"
    with (out / ".worker.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print("[vm] 已有訓練進行中", flush=True)
            return
        exit_file = out / "exit_code"
        status = exit_file.read_text().strip() if exit_file.is_file() else None
        if status == "0" or status is not None and not repair:
            if smoke and (out / "train.log").is_file():
                print((out / "train.log").read_text(), flush=True)
            print(f"[vm] 訓練程式結束，代碼 {status}", flush=True)
            return
        try:
            if repair:
                # A completed child's files are sufficient even if the wrapper died before publishing its receipt.
                receipt = out / "trainer.exit"
                if receipt.exists() and receipt.read_text().strip() != "0":
                    return
                if not all((out / name).is_file() for name in transfers.FINAL):
                    raise RuntimeError("缺少已完成訓練的原始檔")
                transfers.pack(out, "final", out, transfers.FINAL)
                publish(exit_file, "0\n")
                print("[vm] 已從原始檔重新打包", flush=True)
                return
            if (out / "started").is_file() and not (out / "last.pt").is_file():
                raise RuntimeError("先前已開跑，但未找到可接續的檢查點")
            publish(out / "started", "1\n")
            args = shlex.split(os.environ["NBTV_ARGS"])
            proc = subprocess.Popen([sys.executable, "-u", os.environ["NBTV_SCRIPT"], *args], cwd=root,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, pass_fds=(lock.fileno(),))
            # If the official CLI kernel is interrupted, offer the trainer a chance to save last.pt.
            def interrupt_child(signum, _frame):
                if proc.poll() is None:
                    proc.send_signal(signal.SIGTERM)
            can_handle = threading.current_thread() is threading.main_thread()
            previous_handler = signal.signal(signal.SIGTERM, interrupt_child) if can_handle else None
            def drain():
                for line in proc.stdout:
                    print(line, end="", flush=True)
            stream = threading.Thread(target=drain, daemon=True)
            stream.start()
            last_step, last_version = 0, None
            try:
                while proc.poll() is None:
                    publish(out / "worker.json", json.dumps({"pid": proc.pid, "updated": time.time(), "step": last_step}))
                    try:
                        proc.wait(timeout=15)
                    except subprocess.TimeoutExpired:
                        current = out / "last.pt"
                        if not smoke and current.is_file():
                            version = current.stat().st_mtime_ns
                            if version != last_version:
                                try:
                                    last_step = checkpoint_bundle(out, transfers, last_step)
                                    last_version = version
                                except (OSError, ValueError, RuntimeError) as exc:
                                    print(f"[vm] 暫時無法打包續跑狀態：{type(exc).__name__}", flush=True)
                stream.join()
            finally:
                if can_handle:
                    signal.signal(signal.SIGTERM, previous_handler)
            code = proc.returncode
            publish(out / "trainer.exit", f"{code}\n")
            if code == 0 and not smoke:
                transfers.pack(out, "final", out, transfers.FINAL)
            publish(exit_file, f"{code}\n")
            print(f"[vm] 訓練程式結束，代碼 {code}", flush=True)
        except BaseException as exc:
            # Wrapper failure is distinct from child failure. Keep originals available for a repair call.
            publish(out / "worker.error", f"{type(exc).__name__}: {exc}\n")
            publish(exit_file, "74\n")
            print(f"[vm] 封存或工作程序失敗：{type(exc).__name__}，保留原始檔", flush=True)
            raise


if __name__ == "__main__":
    out = Path(os.environ["NBTV_OUT"])
    out.mkdir(parents=True, exist_ok=True)
    root = os.environ.get("NBTV_ROOT", "/content/hq")
    if root not in sys.path:
        sys.path.insert(0, root)
    import transfers

    run(out, root, transfers)
