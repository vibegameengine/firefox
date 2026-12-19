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
PORT = 5191

CASES = {
    "nw-csp": {
        "url": "http://127.0.0.1:%d/nw/csp.html" % PORT,
        "passes": 10,
        "paths": {
            "/nw/csp-enforce-worker.js": ["main-thread"],
            "/nw/csp-report-worker.js": ["main-thread"],
            "/nw/allowed/allowed.js": ["network-thread"],
            "/nw/allowed/redirect-out.js": ["network-thread"],
            "/nw/blocked.js": ["main-thread"],
            "/nw/report-only.js": ["main-thread"],
            "/nw/allowed/static.js": ["network-thread"],
            "/nw/blocked-static.js": ["main-thread"],
            "/nw/allowed/classic-allowed.js": ["network-thread"],
            "/nw/blocked-classic.js": ["main-thread"],
        },
    },
    "nw-base": {
        "url": "http://localhost:%d/nw/page.html" % PORT,
        "passes": 14,
        "paths": {
            "/nw/worker.js": ["main-thread"],
            "/nw/classic.js": ["main-thread"],
            "/nw/classic-import.js": ["network-thread"],
            "/nw/plain.js": ["network-thread"],
            "/nw/redirect-absolute.js": ["network-thread"],
            "/nw/redirect-relative.js": ["network-thread"],
            "/nw/redirect-headers.js": ["network-thread"],
            "/nw/redirect-cross.js": ["network-thread", "main-thread-fallback"],
            "/nw/auth.js": ["network-thread", "main-thread-fallback"],
            "/nw/redirect-cookie.js": ["network-thread", "main-thread-fallback"],
            "/nw/cookie.js": ["main-thread"],
            "/nw/cookie-long.js": ["main-thread"],
            "/nw/cookie-expire.js": ["main-thread"],
        },
    },
    "nw-cookie-expiry": {
        "url": "http://127.0.0.1:%d/nw/expiry.html" % PORT,
        "passes": 3,
        "paths": {
            "/nw/expiry-after.js": ["network-thread"],
        },
        "headers": {
            "/nw/expiry-after.js": "Cookie=-",
        },
    },
    "nw-open-fails": {
        "url": "http://localhost:%d/nw/page.html" % PORT,
        "env": {"VGE_WORKER_NETWORK_FAIL_OPEN": "1"},
        "passes": 14,
        "paths": {
            "/nw/classic-import.js": ["main-thread-fallback"],
            "/nw/plain.js": ["main-thread-fallback"],
        },
    },
    "nw-headers-prefs": {
        "url": "http://localhost:%d/nw/page.html" % PORT,
        "env": {"VGE_PREFS": "privacy.donottrackheader.enabled=true;privacy.globalprivacycontrol.enabled=true;network.http.referer.trimmingPolicy=2"},
        "passes": 14,
        "paths": {
            "/nw/classic-import.js": ["network-thread"],
            "/nw/plain.js": ["network-thread"],
        },
        "headers": {
            "/nw/classic-import.js": "Referer=http://localhost:5191/ DNT=1 Sec-GPC=1 Priority=u=4",
            "/nw/plain.js": "DNT=1 Sec-GPC=1",
        },
    },
    "nw-cache": {
        "url": "http://127.0.0.1:%d/nw/cache.html?run=%d" % (PORT, int(time.time() * 1000)),
        "passes": 12,
        "paths": {
            "/nw/cache-fresh.js": ["network-thread", "network-thread"],
            "/nw/cache-etag.js": ["network-thread", "network-thread"],
            "/nw/cache-lm.js": ["network-thread", "network-thread"],
            "/nw/cache-shared-main.js": ["network-thread", "network-thread"],
            "/nw/cache-shared-worker.js": ["network-thread", "network-thread"],
        },
        "requests": {
            "/nw/cache-fresh.js": ["200"],
            "/nw/cache-etag.js": ["200", "304 conditional"],
            "/nw/cache-lm.js": ["200", "304 conditional"],
            "/nw/cache-shared-main.js": ["200"],
            "/nw/cache-shared-worker.js": ["200"],
        },
    },
    "nw-cache-bypass": {
        "url": "http://127.0.0.1:%d/nw/cache.html?run=%d" % (PORT, int(time.time() * 1000) + 1),
        "env": {"VGE_DEFAULT_LOAD_FLAGS": "200"},
        "passes": 12,
        "paths": {
            "/nw/cache-fresh.js": ["network-thread", "network-thread"],
            "/nw/cache-etag.js": ["network-thread", "network-thread"],
            "/nw/cache-lm.js": ["network-thread", "network-thread"],
        },
        "requests": {
            "/nw/cache-fresh.js": ["200", "200"],
            "/nw/cache-etag.js": ["200", "200"],
            "/nw/cache-lm.js": ["200", "200"],
        },
    },
    "nw-cache-reload": {
        "url": "http://127.0.0.1:%d/nw/cache-reload.html?run=%d" % (PORT, int(time.time() * 1000)),
        "passes": 2,
        "paths": {
            "/nw/cache-reload.js": ["network-thread", "network-thread"],
        },
        "requests": {
            "/nw/cache-reload.js": ["200"],
        },
    },
    "nw-cache-reload-loading": {
        "url": "http://127.0.0.1:%d/nw/cache-reload-loading.html?run=%d" % (PORT, int(time.time() * 1000)),
        "passes": 2,
        "paths": {
            "/nw/cache-reload-loading.js": ["network-thread", "network-thread"],
        },
        "requests": {
            "/nw/cache-reload-loading.js": ["200", "200"],
        },
    },
}
SERVER_LOG = RESULTS / "net-worker-server.log"


def check(label, case):
    env = dict(os.environ, MOZ_LOG="timestamp,WorkerNetwork:4,OffMainCache:4", **case.get("env", {}))
    log_start = SERVER_LOG.stat().st_size
    subprocess.run(
        [sys.executable, "-I", str(BENCH), label, "--url", case["url"], "--seconds", "12"],
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        check=True,
    )
    text = (RESULTS / f"{label}.log").read_text(encoding="utf-8", errors="replace")
    failures = re.findall(r"nwprobe FAIL [^\"\n]*", text)
    passes = len(re.findall(r"nwprobe PASS", text))
    if passes != case["passes"]:
        failures.append("passes %d of %d" % (passes, case["passes"]))
    if "nwprobe DONE" not in text:
        failures.append("no DONE")
    seen = {}
    for path, url in re.findall(r"(network-thread|main-thread-fallback|main-thread) (http\S+)", text):
        seen.setdefault(re.sub(r"\?.*$", "", re.sub(r"^http://[^/]+", "", url)), []).append(path)
    for url, expected in case["paths"].items():
        if seen.get(url) != expected:
            failures.append("%s served by %s, expected %s" % (url, seen.get(url), expected))
    if "requests" in case:
        served = {}
        log = SERVER_LOG.read_text(encoding="utf-8", errors="replace")
        run = re.search(r"[?&]run=(\d+)", case["url"])
        if run:
            log = "\n".join(line for line in log.splitlines() if "run=%s" % run[1] in line)
        for url, status, conditional in re.findall(
                r'"GET (/nw/[^ ?]+)\S* HTTP/1\.1" (\d+) \S+( conditional)?', log):
            served.setdefault(url, []).append(status + conditional)
        for url, expected in case["requests"].items():
            if served.get(url) != expected:
                failures.append("%s requests %s, expected %s" % (url, served.get(url), expected))
    if "headers" in case:
        with open(SERVER_LOG, "rb") as log_file:
            log_file.seek(log_start)
            own = log_file.read().decode("utf-8", errors="replace")
        for url, expected in case["headers"].items():
            lines = [line for line in own.splitlines() if '"GET %s' % url in line]
            if not lines or any(expected not in line for line in lines):
                failures.append("%s headers %s, expected %r" % (url, [line.split(" | ")[-1] for line in lines], expected))
    for line in failures:
        print("FAIL %s %s" % (label, line))
    if not failures:
        print("PASS %s" % label)
    return not failures


def wait_for_server():
    deadline = time.time() + 10
    while True:
        try:
            with urllib.request.urlopen("http://127.0.0.1:%d/nw/plain.js" % PORT, timeout=1):
                return
        except OSError:
            if time.time() > deadline:
                raise
            time.sleep(0.1)


def main():
    server_log = open(SERVER_LOG, "w", encoding="utf-8")
    server = subprocess.Popen(
        [sys.executable, "-I", str(HERE / "net-worker-server.py"), str(PORT)],
        stdout=subprocess.DEVNULL,
        stderr=server_log,
    )
    try:
        wait_for_server()
        results = [check(label, case) for label, case in CASES.items()]
    finally:
        server.kill()
        server.wait()
        server_log.close()
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
