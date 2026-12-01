"""Offline release-shaped packages, a read-only old install and real child-process handoff."""
import hashlib
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile

driver = Path(sys.argv[1]).resolve()
windows = os.name == "nt" or os.environ.get("NBTV_TEST_WINDOWS_ZIP") == "1"
target = ("windows-" if windows else "linux-") + ("arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x86_64")
version = "9.8.7"
suffix = ".exe" if windows else ""
package = f"NBeeTv-{version}-{target}"
filename = package + (".zip" if windows else ".tar.gz")


def run(*args, ok=True):
    command = [str(driver), *(str(a) for a in args)]
    res = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=75)
    if (res.returncode == 0) != ok:
        raise RuntimeError(f"{args[0]} returned {res.returncode}: {res.stderr}")
    return res.stdout


def pack(base, extra=None):
    path = base / filename
    directory = base / package
    files = sorted(p for p in directory.rglob("*") if p.is_file())
    if windows:
        with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as archive:
            for file in files:
                archive.write(file, package + "/" + file.relative_to(directory).as_posix())
            if extra:
                archive.writestr(extra, b"x")
    else:
        with tarfile.open(path, "w:gz") as archive:
            archive.add(directory, arcname=package)
            if extra:
                info = tarfile.TarInfo(extra)
                archive.addfile(info)
    return path, hashlib.sha256(path.read_bytes()).hexdigest()


with tempfile.TemporaryDirectory(prefix="nbtv updater ") as temp:
    work = Path(temp)
    os.environ["XDG_DATA_HOME"] = str(work / "personal")
    staging = work / "source" / package
    staging.mkdir(parents=True)
    # This name deliberately differs from every currently bundled weight.
    model = staging / "models" / "future-model.bin"
    model.parent.mkdir()
    model.write_bytes(b"new weights")
    for name in ("nbtv-rx", "nbtv-tx", "nbtv-sim", "nbtv-chan", "nbtv-learned", "nbtv-voice", "nbtv-duplex"):
        (staging / (name + suffix)).write_bytes(b"companion")
    for name in ("LICENSE", "README.md", "THIRD-PARTY-LICENSES.txt"):
        (staging / name).write_text("license", encoding="ascii")
    if windows:
        (staging / "ffmpeg.exe").write_bytes(b"ffmpeg")
        (staging / "FFMPEG-LICENSE.txt").write_text("license", encoding="ascii")
    shutil.copy2(driver, staging / ("nbtv-gui" + suffix))
    archive, digest = pack(staging.parent)
    native_store = sys.platform.startswith("linux")
    root = Path(run("store")) if native_store else work / "versions"
    if native_store:
        assert (work / "personal") in root.parents, root
    root.mkdir(parents=True)
    settings = work / "my settings.txt"
    settings.write_bytes(b"callsign=my station")
    old = root / "0.1.0"
    old.mkdir()
    (old / "original").write_bytes(b"old release")
    old.chmod(stat.S_IREAD | stat.S_IEXEC)
    try:
        for candidate in ("9.8.7-beta.1", "09.8.7", "9.8.7", "9.8.6"):
            run("version", candidate, version, ok=False)
        run("version", "10.0.0", version)
        official = "https://github.com/pepefrog1234/NBeeTv/releases/download/v9.8.7/"
        run("source", official + filename)
        run("source", "https://release-assets.githubusercontent.com/github-production-release-asset")
        for source in ("http://github.com/", official.replace("NBeeTv", "OtherRepo") + filename,
                       "https://release-assets.githubusercontent.com.other.test/file", "https://other.test/file"):
            run("source", source, ok=False)
        manifest = work / "SHA256SUMS.txt"
        row = f"{digest}  {filename}\n"
        manifest.write_text(row)
        assert run("manifest", manifest, filename) == digest
        manifest.write_text(row + row)
        run("manifest", manifest, filename, ok=False)
        run("manifest", manifest, "other.zip", ok=False)
        run("install", root, target, version, archive, "0" * 64, ok=False)
        assert not (root / version).exists()
        for condition in ("missing-model", "wrong-version", "traversal"):
            if condition == "missing-model":
                model.unlink()
            elif condition == "wrong-version":
                (staging / "wrong-version.txt").write_text("wrong")
            archive, bad_sha = pack(staging.parent, package + "/../escape" if condition == "traversal" else None)
            run("install", root, target, version, archive, bad_sha, ok=False)
            assert not (root / version).exists()
            assert not (work / "escape").exists()
            model.write_bytes(b"new weights")
            (staging / "wrong-version.txt").unlink(missing_ok=True)
        archive, digest = pack(staging.parent)
        run("install", root, target, version, archive, digest)
        candidate = root / version
        assert (candidate / ".archive-sha256").read_text() == digest and not (candidate / ".active").exists()
        run("install", root, target, version, archive, digest)  # Previously verified, identical package.
        (candidate / "models/future-model.bin").write_bytes(b"corrupt!!!!")
        run("install", root, target, version, archive, digest, ok=False)
        (candidate / "models/future-model.bin").write_bytes(b"new weights")
        forward = ["--settings", str(settings), "--lang", "ja"]
        if native_store:
            run("activate", version, "no-handoff", ok=False)
            assert not (candidate / ".active").exists()
            # The ready child owns the session even when publishing the activation marker fails.
            (candidate / ".active").mkdir()
            run("activate", version, *forward)
            (candidate / ".active").rmdir()
            run("activate", version, *forward)
            assert (candidate / ".active").read_text() == version
        else:
            run("handoff", root, target, version, "no-handoff", ok=False)
            run("handoff", root, target, version, *forward)
        assert (root / "arguments.txt").read_text().splitlines()[:-2] == forward
        if native_store and len(sys.argv) > 2:
            # Launch the real old GUI via its original path. The fake new GUI acknowledges
            # without opening devices. Its captured arguments must exactly match the old shortcut.
            (root / "arguments.txt").unlink()
            subprocess.run([sys.argv[2], *forward], check=True, timeout=15, stdout=subprocess.DEVNULL)
            assert (root / "arguments.txt").read_text().splitlines()[:-2] == forward
        assert settings.read_bytes() == b"callsign=my station"
        assert (old / "original").read_bytes() == b"old release"
        assert not list(root.glob(".tmp-*"))
    finally:
        old.chmod(stat.S_IREAD | stat.S_IWRITE | stat.S_IEXEC)
        if os.name == "nt":
            # Windows keeps a detached child executable locked until ExitProcess completes.
            for attempt in range(50):
                try:
                    if root.exists():
                        shutil.rmtree(root)
                    break
                except OSError:
                    if attempt == 49:
                        raise
                    time.sleep(0.1)
    print(f"PASS {target}: version, HTTPS origin, manifest, rollback, integrity, future weights, handoff and arguments")
