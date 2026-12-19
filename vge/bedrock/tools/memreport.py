import argparse
import os
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOST = Path("<gecko-objdir>/dist/bin/VgeBedrockTest.exe")
RESULTS = HERE.parent / "results"
SLOTS = Path.home() / ".claude/skills/browser-slots/browser-slots.mjs"


def slot(action, name, *extra):
    subprocess.run(["node", str(SLOTS), action, name, *extra], check=True, stdout=subprocess.DEVNULL)


def read_report(path):
    values = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if parts:
            values[parts[0]] = [int(p) for p in parts[1:]]
    return values


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("label")
    parser.add_argument("page")
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--timeout", type=int, default=90)
    args = parser.parse_args()
    RESULTS.mkdir(parents=True, exist_ok=True)
    url = Path(args.page).resolve().as_uri()
    reports = []
    for run in range(args.runs):
        report_path = RESULTS / f"{args.label}-{run}.report"
        if report_path.exists():
            report_path.unlink()
        env = dict(os.environ)
        env.setdefault("VGE_PREFS", "widget.windows.window_occlusion_tracking.enabled=false")
        env["VGE_SHIM_MEMORY_REPORT"] = str(report_path)
        name = f"memreport-{args.label}-{run}"
        slot("acquire", name)
        try:
            with open(RESULTS / f"{args.label}-{run}.log", "w", encoding="utf-8", errors="replace") as log:
                process = subprocess.Popen(
                    [str(HOST), "--window", url],
                    cwd=HOST.parent,
                    env=env,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                )
                try:
                    code = process.wait(timeout=args.timeout)
                except subprocess.TimeoutExpired:
                    subprocess.run(["taskkill", "/T", "/F", "/PID", str(process.pid)],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                    process.wait()
                    raise SystemExit(f"memreport {args.label} run {run}: process did not exit")
        finally:
            slot("release", name)
        if not report_path.exists():
            raise SystemExit(f"memreport {args.label} run {run}: no report (exit {code})")
        reports.append(read_report(report_path))
    keys = list(reports[0].keys())
    for key in keys:
        columns = list(zip(*[r[key] for r in reports]))
        medians = [sorted(c)[len(c) // 2] for c in columns]
        spread = [f"{min(c)}-{max(c)}" for c in columns]
        print(f"memreport {args.label} {key} median {' '.join(map(str, medians))} range {' '.join(spread)}")


if __name__ == "__main__":
    main()
