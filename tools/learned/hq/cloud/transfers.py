"""Publish immutable 32 MiB pieces on Colab; verify and resume downloads locally."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

BLOCK = 32 << 20
FINAL = ("train.log", "log.json", "final.json", "ema.pt", "model.pt", "best.pt", "last.pt")
PAIR = ("last.pt", "best.pt")


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for b in iter(lambda: f.read(4 << 20), b""):
            h.update(b)
    return h.hexdigest()


def publish_text(path, text):
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(text)
    tmp.replace(path)


def pack(out, tag, source, names):
    parts = out / "pieces"
    parts.mkdir(exist_ok=True)
    info, whole = {}, {}
    for name in names:
        h = hashlib.sha256()
        entry = []
        with (source / name).open("rb") as f:
            for b in iter(lambda: f.read(BLOCK), b""):
                key = hashlib.sha256(b).hexdigest()
                part = parts / key
                if not part.is_file():
                    tmp = part.with_suffix(".new")
                    tmp.write_bytes(b)
                    tmp.replace(part)
                h.update(b)
                entry.append(key)
        whole[name] = {"size": (source / name).stat().st_size, "sha256": h.hexdigest()}
        info[name] = dict(whole[name], parts=entry)
    if tag == "final":
        publish_text(out / "manifest.json", json.dumps(whole))
    publish_text(out / (tag + ".bundle.json"), json.dumps(info))
    # Only delete unreferenced pieces after the new manifest is visible.
    keep = set()
    for idx in out.glob("*.bundle.json"):
        for item in json.loads(idx.read_text()).values():
            keep.update(item["parts"])
    for candidate in parts.iterdir():
        if candidate.name not in keep:
            candidate.unlink()


def download(session, src, dest):
    tmp = dest.with_name(dest.name + ".partial")
    try:
        subprocess.run(["colab", "download", "-s", session, src, str(tmp)], stdin=subprocess.DEVNULL,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        if not tmp.is_file() or tmp.stat().st_size == 0:
            raise ValueError(f"下載的檔案是空的：{dest.name}")
        tmp.replace(dest)
    finally:
        tmp.unlink(missing_ok=True)


def unpack(session, remote, tag, stage):
    stage.mkdir(parents=True, exist_ok=True)
    index = stage / (tag + ".bundle.json")
    download(session, remote + "/" + index.name, index)
    infos = json.loads(index.read_text())
    if set(infos) != set(FINAL if tag == "final" else PAIR):
        raise ValueError("不完整的分塊索引")
    cache = stage / "parts"
    cache.mkdir(exist_ok=True)
    for name, meta in infos.items():
        dest = stage / name
        if dest.exists() and dest.stat().st_size == meta["size"] and digest(dest) == meta["sha256"]:
            continue
        tmp = dest.with_suffix(".assembling")
        h = hashlib.sha256()
        try:
            with tmp.open("wb") as f:
                for i, key in enumerate(meta["parts"]):
                    if not re.fullmatch(r"[0-9a-f]{64}", key):
                        raise ValueError("不正確的 SHA256")
                    part = cache / key
                    if not part.is_file() or digest(part) != key:
                        download(session, remote + "/pieces/" + key, part)
                    b = part.read_bytes()
                    if hashlib.sha256(b).hexdigest() != key:
                        part.unlink()
                        raise ValueError(f"{name} 第 {i+1} 塊校驗失敗")
                    f.write(b)
                    h.update(b)
            if tmp.stat().st_size != meta["size"] or h.hexdigest() != meta["sha256"]:
                raise ValueError(f"{name} 整檔 SHA256 錯誤")
            tmp.replace(dest)
        finally:
            tmp.unlink(missing_ok=True)
    for p in cache.iterdir():
        p.unlink()
    cache.rmdir()


if __name__ == "__main__":
    unpack(sys.argv[1], sys.argv[2], sys.argv[3], Path(sys.argv[4]))
