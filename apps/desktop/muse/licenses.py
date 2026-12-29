"""Collect notices from the exact locked dependencies already fetched by Cargo."""
import json
from pathlib import Path
import subprocess
import sys

cargo, target, destination = sys.argv[1:]
metadata = json.loads(subprocess.check_output(
    [cargo, "metadata", "--offline", "--locked", "--format-version=1", "--filter-platform", target]))
notices = Path("../../macos/MuseNotices")
header = """NBeeTV Muse notifications for Windows and Linux

The desktop app adapts the Muse Gadget protocol in Rust and C++, using
Windows GATT / BlueZ and per-user storage. It contains no shared SDK token.
The following macOS protocol references and notices apply to this port.
"""
blocks = {}
for package in sorted(metadata["packages"], key=lambda p: (p["name"], p["version"])):
    if not package["source"]:
        continue
    source = Path(package["manifest_path"]).parent
    label = f'{package["name"]} {package["version"]} ({package["license"]})'
    files = sorted(path for path in source.iterdir() if path.is_file() and
                   path.name.lower().startswith(("license", "licence", "copying", "notice")))
    if not files:
        raise RuntimeError("Missing license for " + label)
    text = "\n\n".join(path.read_text(encoding="utf-8", errors="replace").strip() for path in files)
    blocks.setdefault(text, []).append(label)

with Path(destination).open("w", encoding="utf-8", newline="\n") as out:
    out.write(header)
    for name in ("Muse-NOTICE.txt", "Apache-2.0.txt"):
        out.write("\n" + (notices / name).read_text(encoding="utf-8"))
    for text, packages in blocks.items():
        out.write("\n" + "=" * 72 + "\n" + "\n".join(packages) + "\n\n" + text + "\n")
