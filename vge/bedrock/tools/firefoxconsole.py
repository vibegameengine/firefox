import argparse
import shutil
import subprocess
from pathlib import Path

HERE = Path(__file__).resolve().parent
RESULTS = HERE.parent / "results"
SLOTS = Path.home() / ".claude/skills/browser-slots/browser-slots.mjs"
FIREFOX = Path("C:/Program Files/Mozilla Firefox/firefox.exe")
PREFS = [
    'user_pref("devtools.console.stdout.content", true);',
    'user_pref("browser.shell.checkDefaultBrowser", false);',
    'user_pref("datareporting.policy.dataSubmissionEnabled", false);',
    'user_pref("toolkit.telemetry.reportingpolicy.firstRun", false);',
    'user_pref("browser.aboutwelcome.enabled", false);',
]


def slot(action, name):
    subprocess.run(["node", str(SLOTS), action, name], check=True, stdout=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("label")
    parser.add_argument("page")
    parser.add_argument("profile")
    parser.add_argument("--seconds", type=int, default=20)
    parser.add_argument("--pref", action="append", default=[])
    args = parser.parse_args()
    profile = Path(args.profile) / args.label
    if profile.exists():
        shutil.rmtree(profile)
    profile.mkdir(parents=True)
    prefs = list(PREFS)
    for entry in args.pref:
        name, _, value = entry.partition("=")
        literal = value if value in ("true", "false") or value.lstrip("-").isdigit() else '"%s"' % value
        prefs.append('user_pref("%s", %s);' % (name, literal))
    (profile / "user.js").write_text("\n".join(prefs) + "\n", encoding="utf-8")
    RESULTS.mkdir(parents=True, exist_ok=True)
    log_path = RESULTS / f"{args.label}.log"
    if args.page.startswith(("http://", "https://")):
        url = args.page
    else:
        url = Path(args.page).resolve().as_uri()
    name = f"firefox-{args.label}"
    slot("acquire", name)
    try:
        with open(log_path, "w", encoding="utf-8", errors="replace") as log:
            process = subprocess.Popen(
                [str(FIREFOX), "-headless", "-no-remote", "-profile", str(profile), url],
                stdout=log,
                stderr=subprocess.STDOUT,
            )
            try:
                process.wait(timeout=args.seconds)
            except subprocess.TimeoutExpired:
                subprocess.run(
                    ["taskkill", "/T", "/F", "/PID", str(process.pid)],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                )
                process.wait()
    finally:
        slot("release", name)


if __name__ == "__main__":
    main()
