import argparse
import os
import subprocess
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOST = Path("<gecko-objdir>/dist/bin/VgeBedrockTest.exe")
RESULTS = HERE.parent / "results"
SLOTS = Path.home() / ".claude/skills/browser-slots/browser-slots.mjs"


def slot(action, name, *extra):
    subprocess.run(["node", str(SLOTS), action, name, *extra], check=True, stdout=subprocess.DEVNULL)


def sample(pid):
    script = (
        f"$p = Get-Process -Id {pid} -ErrorAction Stop; "
        "\"$($p.PrivateMemorySize64) $($p.WorkingSet64)\""
    )
    out = subprocess.run(
        ["powershell", "-NoProfile", "-Command", script],
        capture_output=True,
        text=True,
    ).stdout.strip()
    private, working = out.split()
    return int(private), int(working)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("label")
    parser.add_argument("page")
    parser.add_argument("--seconds", type=int, default=12)
    parser.add_argument("--runs", type=int, default=3)
    args = parser.parse_args()
    RESULTS.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ)
    env.setdefault("VGE_PREFS", "widget.windows.window_occlusion_tracking.enabled=false")
    url = Path(args.page).resolve().as_uri()
    rows = []
    name = f"memsample-{args.label}"
    slot("acquire-perf", name, "--yes-timing", f"process memory of {args.page}")
    try:
        for run in range(args.runs):
            log_path = RESULTS / f"{args.label}-{run}.log"
            with open(log_path, "w", encoding="utf-8", errors="replace") as log:
                process = subprocess.Popen(
                    [str(HOST), "--window", url],
                    cwd=HOST.parent,
                    env=env,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                )
                time.sleep(args.seconds)
                private, working = sample(process.pid)
                subprocess.run(
                    ["taskkill", "/T", "/F", "/PID", str(process.pid)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                process.wait()
            rows.append((private, working))
            print(f"memsample {args.label} run {run} private_mb {private / 1048576:.1f} working_mb {working / 1048576:.1f}")
    finally:
        slot("release", name)
    private = sorted(r[0] for r in rows)[len(rows) // 2]
    working = sorted(r[1] for r in rows)[len(rows) // 2]
    print(f"memsample {args.label} median private_mb {private / 1048576:.1f} working_mb {working / 1048576:.1f}")


if __name__ == "__main__":
    main()
