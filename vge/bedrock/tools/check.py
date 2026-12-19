import argparse
import os
import subprocess
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
HOST = Path(os.environ.get("VGE_HOST", "<gecko-objdir>/dist/bin/VgeBedrockTest.exe"))
RESULTS = HERE.parent / "results"
SLOTS = Path.home() / ".claude/skills/browser-slots/browser-slots.mjs"


def slot(action, name, *extra):
    subprocess.run(["node", str(SLOTS), action, name, *extra], check=True, stdout=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("label")
    parser.add_argument("page")
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--direct-off", action="store_true")
    parser.add_argument("--prefix", default="")
    parser.add_argument("--perf", default="")
    args = parser.parse_args()
    RESULTS.mkdir(parents=True, exist_ok=True)
    log_path = RESULTS / f"{args.label}.log"
    env = dict(os.environ)
    env.setdefault("VGE_PREFS", "widget.windows.window_occlusion_tracking.enabled=false")
    if "dom.allow_scripts_to_close_windows" not in env["VGE_PREFS"]:
        env["VGE_PREFS"] += ";dom.allow_scripts_to_close_windows=true"
    if args.direct_off:
        env["VGE_V8_DIRECT_OFF"] = "1"
    page, _, fragment = args.page.partition("#")
    if args.page.startswith(("http://", "https://")):
        url = args.page
    else:
        url = Path(page).resolve().as_uri() + (f"#{fragment}" if fragment else "")
    name = f"check-{args.label}"
    if args.perf:
        slot("acquire-perf", name, "--yes-timing", args.perf)
    else:
        slot("acquire", name)
    try:
        with open(log_path, "w", encoding="utf-8", errors="replace") as log:
            process = subprocess.Popen(
                [str(HOST), "--window", url],
                cwd=HOST.parent,
                env=env,
                stdout=log,
                stderr=subprocess.STDOUT,
            )
            try:
                process.wait(timeout=args.seconds)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
    finally:
        slot("release", name)
    lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()
    for line in lines:
        if not args.prefix or args.prefix in line:
            print(line)


if __name__ == "__main__":
    main()
