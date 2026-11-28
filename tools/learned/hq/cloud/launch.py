"""Start the Colab driver in its own process group and report lock/start failures."""
import argparse
from pathlib import Path
import subprocess
import sys

parser = argparse.ArgumentParser()
parser.add_argument("phase", nargs="?", default="all", choices=("prepare", "run", "all"))
args = parser.parse_args()
cloud = Path(__file__).resolve().parent
with (cloud / "detached.log").open("ab") as log:
    proc = subprocess.Popen([str(cloud / "driver.sh"), args.phase], stdin=subprocess.DEVNULL,
                            stdout=log, stderr=subprocess.STDOUT, start_new_session=True, cwd=cloud)
try:
    code = proc.wait(timeout=0.6)
except subprocess.TimeoutExpired:
    print(proc.pid)
else:
    if code:
        print(f"驅動程式未能啟動，請查看 {cloud / 'detached.log'}", file=sys.stderr)
    sys.exit(code)
