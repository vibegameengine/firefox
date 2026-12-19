import json
import os
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
BENCH = HERE.parent / "tools" / "bench.py"
RESULTS = Path("<bench-logs>")
PORT = 5192
LABEL = "script-lifetime"
INSERTED = 10000
LEFT_AT_MOST = 50


def wait_for_server():
    deadline = time.time() + 10
    while True:
        try:
            with urllib.request.urlopen("http://127.0.0.1:%d/script-lifetime.html" % PORT, timeout=1):
                return
        except OSError:
            if time.time() > deadline:
                raise
            time.sleep(0.1)


def main():
    server = subprocess.Popen(
        [sys.executable, "-m", "http.server", str(PORT), "--bind", "127.0.0.1"],
        cwd=HERE,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        wait_for_server()
        env = dict(os.environ, VGE_GC_LOG="1",
                   VGE_V8_FLAGS="--expose-gc --stress-flush-code --no-compilation-cache")
        subprocess.run(
            [sys.executable, "-I", str(BENCH), LABEL, "--url",
             "http://127.0.0.1:%d/script-lifetime.html" % PORT, "--seconds", "40"],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            check=True,
        )
    finally:
        server.kill()
        server.wait()
    text = (RESULTS / f"{LABEL}.log").read_text(encoding="utf-8", errors="replace")
    result = json.loads((RESULTS / f"{LABEL}.json").read_text(encoding="utf-8"))
    failures = []
    if result["crashed"]:
        failures.append("host exited with %s" % result["exit_code"])
    if "scriptlifetime collected" not in text:
        failures.append("page did not finish")
    workers = len(re.findall(r"scriptlifetime worker \d+ 50", text))
    if workers != 8:
        failures.append("workers finished %d of 8" % workers)
    if "scriptlifetime frames 50" not in text:
        failures.append("module frames did not all run")
    by_runtime = {}
    for runtime, count in re.findall(r"VGESCRIPTS rt (\d+) process \d+ cells \d+ thread (\d+)", text):
        by_runtime.setdefault(runtime, []).append(int(count))
    page = max(by_runtime.values(), key=max, default=[])
    peak = max(page, default=0)
    last = page[-1] if page else None
    if peak < INSERTED:
        failures.append("peak %d below %d inserted scripts" % (peak, INSERTED))
    if last is None or last > LEFT_AT_MOST:
        failures.append("%s script data left after collection, at most %d expected" % (last, LEFT_AT_MOST))
    for line in failures:
        print("FAIL %s" % line)
    if not failures:
        print("PASS script-lifetime peak %d left %d" % (peak, last))
    sys.exit(0 if not failures else 1)


if __name__ == "__main__":
    main()
