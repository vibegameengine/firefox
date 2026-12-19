import http.server
import sys
import time

PAGE = b"""<!doctype html>
<title>worker network</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
const classic = new Worker("/nw/classic.js");
classic.onmessage = (event) => report("import-scripts", event.data === "ok", event.data);
const worker = new Worker("/nw/worker.js", { type: "module" });
worker.onmessage = (event) => {
  for (const [name, value] of Object.entries(event.data)) {
    report(name, value === "ok", value);
  }
  report("cookie-stored", document.cookie.includes("nwcookie=1"), document.cookie);
  report("redirect-cookie-stored", document.cookie.includes("nwredirect=1"), document.cookie);
  report("cookie-expired", !document.cookie.includes("nwexp="), document.cookie);
  setTimeout(() => console.log("nwprobe DONE"), 500);
};
worker.onerror = (event) => {
  report("worker-error", false, event.message);
  console.log("nwprobe DONE");
};
</script>
"""

CSP_PAGE = b"""<!doctype html>
<title>worker network csp</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
let pending = 5;
function finish() {
  if (--pending === 0) {
    console.log("nwprobe DONE");
  }
}
const blockedStatic = new Worker("/nw/csp-static-blocked-worker.js", { type: "module" });
blockedStatic.onmessage = (event) => {
  report("static-blocked", false, "worker ran " + JSON.stringify(event.data));
  finish();
};
blockedStatic.onerror = (event) => {
  event.preventDefault();
  report("static-blocked", true);
  finish();
};
for (const [label, url, type] of [["enforce", "/nw/csp-enforce-worker.js", "module"], ["report-only", "/nw/csp-report-worker.js", "module"], ["static", "/nw/csp-static-worker.js", "module"], ["classic", "/nw/csp-classic-worker.js", "classic"]]) {
  const worker = new Worker(url, { type });
  worker.onmessage = (event) => {
    for (const [name, value] of Object.entries(event.data)) {
      report(label + "-" + name, value === "ok", value);
    }
    finish();
  };
  worker.onerror = (event) => {
    report(label + "-worker-error", false, event.message);
    finish();
  };
}
</script>
"""

CSP_ENFORCE_WORKER = b"""
const results = {};
const violations = [];
self.addEventListener("securitypolicyviolation", (event) => violations.push(event.blockedURI));
async function check(name, url, expectLoad) {
  try {
    const module = await import(url);
    results[name] = expectLoad && module.value === name ? "ok" : "loaded " + module.value;
  } catch (error) {
    results[name] = expectLoad ? "error " + error : "ok";
  }
}
await check("allowed", "/nw/allowed/allowed.js", true);
await check("blocked", "/nw/blocked.js", false);
await check("allowed-redirect", "/nw/allowed/redirect-out.js", true);
await new Promise((resolve) => setTimeout(resolve, 200));
results["violation-reported"] = violations.length === 1 && violations[0].endsWith("/nw/blocked.js") ? "ok" : "violations " + JSON.stringify(violations);
postMessage(results);
"""

CSP_STATIC_WORKER = b"""
import { value } from "/nw/allowed/static.js";
postMessage({ "static-import": value === "static" ? "ok" : "wrong " + value });
"""

CSP_STATIC_BLOCKED_WORKER = b"""
import { value } from "/nw/blocked-static.js";
postMessage({ "static-blocked-import": value });
"""

CSP_CLASSIC_WORKER = b"""
const results = {};
try {
  importScripts("/nw/allowed/classic-allowed.js");
  results["import-allowed"] = self.classicAllowed === "classic-allowed" ? "ok" : "wrong " + self.classicAllowed;
} catch (error) {
  results["import-allowed"] = "error " + error;
}
try {
  importScripts("/nw/blocked-classic.js");
  results["import-blocked"] = "loaded " + self.blockedClassic;
} catch (error) {
  results["import-blocked"] = "ok";
}
postMessage(results);
"""

CSP_REPORT_WORKER = b"""
const results = {};
const violations = [];
self.addEventListener("securitypolicyviolation", (event) => violations.push(event.blockedURI));
try {
  const module = await import("/nw/report-only.js");
  results["loads"] = module.value === "loads" ? "ok" : "wrong " + module.value;
} catch (error) {
  results["loads"] = "error " + error;
}
await new Promise((resolve) => setTimeout(resolve, 200));
results["violation-reported"] = violations.length === 1 && violations[0].endsWith("/nw/report-only.js") ? "ok" : "violations " + JSON.stringify(violations);
postMessage(results);
"""

WORKER = b"""
const results = {};
async function check(name, url) {
  try {
    const module = await import(url);
    results[name] = module.value === name ? "ok" : "wrong " + module.value;
  } catch (error) {
    results[name] = "error " + error;
  }
}
await check("plain", "/nw/plain.js");
await check("absolute-redirect", "/nw/redirect-absolute.js");
await check("relative-redirect", "/nw/redirect-relative.js");
await check("redirect-headers", "/nw/redirect-headers.js");
await check("cross-origin-redirect", "/nw/redirect-cross.js");
try {
  await import("/nw/auth.js");
  results["auth-401"] = "loaded";
} catch (error) {
  results["auth-401"] = "ok";
}
await check("redirect-cookie", "/nw/redirect-cookie.js");
await check("set-cookie", "/nw/cookie.js");
await check("cookie-long", "/nw/cookie-long.js");
await check("cookie-expire", "/nw/cookie-expire.js");
postMessage(results);
"""


EXPIRY_PAGE = b"""<!doctype html>
<title>worker network cookie expiry</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
const worker = new Worker("/nw/expiry-worker.js", { type: "module" });
worker.onmessage = (event) => {
  for (const [name, value] of Object.entries(event.data)) {
    report(name, value === "ok", value);
  }
  report("cookie-gone", !document.cookie.includes("nwshort="), document.cookie);
  console.log("nwprobe DONE");
};
worker.onerror = (event) => {
  report("worker-error", false, event.message);
  console.log("nwprobe DONE");
};
</script>
"""

EXPIRY_WORKER = b"""
const results = {};
async function check(name, url) {
  try {
    const module = await import(url);
    results[name] = module.value === name ? "ok" : "wrong " + module.value;
  } catch (error) {
    results[name] = "error " + error;
  }
}
await check("expiry-set", "/nw/expiry-set.js");
await new Promise((resolve) => setTimeout(resolve, 2500));
await check("expiry-after", "/nw/expiry-after.js");
postMessage(results);
"""

CACHE_PAGE = b"""<!doctype html>
<title>worker network cache</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
const run = new URLSearchParams(location.search).get("run") || "0";
function round(label, next) {
  const worker = new Worker("/nw/cache-worker.js?run=" + run, { type: "module" });
  worker.onmessage = (event) => {
    for (const [name, value] of Object.entries(event.data)) {
      report(label + "-" + name, value === "ok", value);
    }
    worker.terminate();
    next();
  };
  worker.onerror = (event) => {
    report(label + "-worker-error", false, event.message);
    next();
  };
}
async function pageImport(name, value) {
  try {
    const module = await import("/nw/" + name + ".js?run=" + run);
    report("page-" + name, module.value === value, module.value);
  } catch (error) {
    report("page-" + name, false, "error " + error);
  }
}
(async () => {
  await pageImport("cache-shared-main", "cache-shared-main");
  round("first", () => round("second", async () => {
    await pageImport("cache-shared-worker", "cache-shared-worker");
    console.log("nwprobe DONE");
  }));
})();
</script>
"""

RELOAD_PAGE = b"""<!doctype html>
<title>worker network cache reload</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
const run = new URLSearchParams(location.search).get("run") || "0";
const step = Number(sessionStorage.getItem("nw-reload-" + run) || "0");
const worker = new Worker("/nw/cache-reload-worker.js?run=" + run, { type: "module" });
worker.onmessage = (event) => {
  report("reload-step" + step, event.data === "ok", event.data);
  worker.terminate();
  if (step === 0) {
    sessionStorage.setItem("nw-reload-" + run, "1");
    location.reload(true);
  } else {
    console.log("nwprobe DONE");
  }
};
worker.onerror = (event) => {
  report("reload-worker-error", false, event.message);
  console.log("nwprobe DONE");
};
</script>
"""

RELOAD_LOADING_PAGE = b"""<!doctype html>
<title>worker network cache reload while loading</title>
<script>
function report(name, ok, detail) {
  console.log("nwprobe " + (ok ? "PASS " : "FAIL ") + name + (detail === undefined ? "" : " " + detail));
}
const run = new URLSearchParams(location.search).get("run") || "0";
const step = Number(sessionStorage.getItem("nw-reload-loading-" + run) || "0");
const worker = new Worker("/nw/cache-reload-loading-worker.js?run=" + run, { type: "module" });
worker.onmessage = (event) => {
  report("reload-loading-step" + step, event.data === "ok", event.data);
  worker.terminate();
  if (step === 0) {
    sessionStorage.setItem("nw-reload-loading-" + run, "1");
    location.reload(true);
  } else {
    console.log("nwprobe DONE");
  }
};
worker.onerror = (event) => {
  report("reload-loading-worker-error", false, event.message);
  console.log("nwprobe DONE");
};
document.write('<img src="/nw/slow.png?run=' + run + '&step=' + step + '">');
</script>
"""

RELOAD_LOADING_WORKER = b"""
const run = new URL(self.location.href).searchParams.get("run");
try {
  const module = await import("/nw/cache-reload-loading.js?run=" + run);
  postMessage(module.value === "cache-reload-loading" ? "ok" : "wrong " + module.value);
} catch (error) {
  postMessage("error " + error);
}
"""

RELOAD_WORKER = b"""
const run = new URL(self.location.href).searchParams.get("run");
try {
  const module = await import("/nw/cache-reload.js?run=" + run);
  postMessage(module.value === "cache-reload" ? "ok" : "wrong " + module.value);
} catch (error) {
  postMessage("error " + error);
}
"""

CACHE_WORKER = b"""
const run = new URL(self.location.href).searchParams.get("run");
const results = {};
for (const name of ["cache-fresh", "cache-etag", "cache-lm", "cache-shared-main", "cache-shared-worker"]) {
  try {
    const module = await import("/nw/" + name + ".js?run=" + run);
    results[name] = module.value === name ? "ok" : "wrong " + module.value;
  } catch (error) {
    results[name] = "error " + error;
  }
}
postMessage(results);
"""


def module(name):
    return ("export const value = %r;\n" % name).replace("'", '"').encode()


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        conditional = self.headers.get("If-None-Match") or self.headers.get("If-Modified-Since")
        sent = " ".join("%s=%s" % (name, self.headers.get(name, "-"))
                        for name in ("Referer", "DNT", "Sec-GPC", "Priority", "Cookie"))
        sys.stderr.write("%s %s%s | %s\n" % (self.headers.get("Host"), fmt % args,
                                             " conditional" if conditional else "", sent))

    def send_body(self, body, content_type, extra=(), cache_control="no-store"):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", cache_control)
        for key, value in extra:
            self.send_header(key, value)
        self.end_headers()
        self.wfile.write(body)

    def redirect(self, location, cors=False, cookie=None):
        self.send_response(301)
        self.send_header("Location", location)
        if cookie:
            self.send_header("Set-Cookie", cookie)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", "0")
        if cors:
            self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()

    def do_GET(self):
        port = self.server.server_address[1]
        host = self.headers.get("Host", "127.0.0.1:%d" % port)
        other = "localhost" if host.startswith("127.0.0.1") else "127.0.0.1"
        path = self.path.split("?")[0]
        js = "text/javascript"
        cors = [("Access-Control-Allow-Origin", "*")]
        allowed_csp = "script-src http://%s/nw/allowed/" % host
        if path == "/nw/page.html":
            self.send_body(PAGE, "text/html")
        elif path == "/nw/cache.html":
            self.send_body(CACHE_PAGE, "text/html")
        elif path == "/nw/cache-reload.html":
            self.send_body(RELOAD_PAGE, "text/html")
        elif path == "/nw/cache-reload-worker.js":
            self.send_body(RELOAD_WORKER, js)
        elif path == "/nw/cache-reload.js":
            self.send_body(module("cache-reload"), js, cache_control="max-age=600")
        elif path == "/nw/cache-reload-loading.html":
            self.send_body(RELOAD_LOADING_PAGE, "text/html")
        elif path == "/nw/cache-reload-loading-worker.js":
            self.send_body(RELOAD_LOADING_WORKER, js)
        elif path == "/nw/cache-reload-loading.js":
            self.send_body(module("cache-reload-loading"), js, cache_control="max-age=600")
        elif path == "/nw/slow.png":
            time.sleep(3)
            self.send_body(b"", "image/png")
        elif path == "/nw/cache-worker.js":
            self.send_body(CACHE_WORKER, js)
        elif path == "/nw/cache-fresh.js":
            self.send_body(module("cache-fresh"), js, cache_control="max-age=600")
        elif path == "/nw/cache-shared-main.js":
            self.send_body(module("cache-shared-main"), js, cache_control="max-age=600")
        elif path == "/nw/cache-shared-worker.js":
            self.send_body(module("cache-shared-worker"), js, cache_control="max-age=600")
        elif path == "/nw/cache-etag.js":
            if self.headers.get("If-None-Match") == '"cache-etag-v1"':
                self.send_response(304)
                self.send_header("ETag", '"cache-etag-v1"')
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
            else:
                self.send_body(module("cache-etag"), js, [("ETag", '"cache-etag-v1"')], cache_control="no-cache")
        elif path == "/nw/cache-lm.js":
            stamp = "Wed, 18 Nov 2026 10:00:00 GMT"
            if self.headers.get("If-Modified-Since") == stamp:
                self.send_response(304)
                self.send_header("Last-Modified", stamp)
                self.send_header("Cache-Control", "no-cache")
                self.end_headers()
            else:
                self.send_body(module("cache-lm"), js, [("Last-Modified", stamp)], cache_control="no-cache")
        elif path == "/nw/csp.html":
            self.send_body(CSP_PAGE, "text/html")
        elif path == "/nw/csp-enforce-worker.js":
            self.send_body(CSP_ENFORCE_WORKER, js, [("Content-Security-Policy", allowed_csp)])
        elif path == "/nw/csp-static-worker.js":
            self.send_body(CSP_STATIC_WORKER, js, [("Content-Security-Policy", allowed_csp)])
        elif path == "/nw/csp-static-blocked-worker.js":
            self.send_body(CSP_STATIC_BLOCKED_WORKER, js, [("Content-Security-Policy", allowed_csp)])
        elif path == "/nw/csp-classic-worker.js":
            self.send_body(CSP_CLASSIC_WORKER, js, [("Content-Security-Policy", allowed_csp)])
        elif path == "/nw/allowed/static.js":
            self.send_body(module("static"), js)
        elif path == "/nw/blocked-static.js":
            self.send_body(module("blocked-static"), js)
        elif path == "/nw/allowed/classic-allowed.js":
            self.send_body(b'self.classicAllowed = "classic-allowed";\n', js)
        elif path == "/nw/blocked-classic.js":
            self.send_body(b'self.blockedClassic = "blocked-classic";\n', js)
        elif path == "/nw/csp-report-worker.js":
            self.send_body(CSP_REPORT_WORKER, js, [("Content-Security-Policy-Report-Only", allowed_csp)])
        elif path == "/nw/allowed/allowed.js":
            self.send_body(module("allowed"), js)
        elif path == "/nw/allowed/redirect-out.js":
            self.redirect("/nw/redirect-target.js")
        elif path == "/nw/redirect-target.js":
            self.send_body(module("allowed-redirect"), js)
        elif path == "/nw/blocked.js":
            self.send_body(module("blocked"), js)
        elif path == "/nw/report-only.js":
            self.send_body(module("loads"), js)
        elif path == "/nw/worker.js":
            self.send_body(WORKER, js)
        elif path == "/nw/redirect-absolute.js":
            self.redirect("http://%s/nw/target-absolute.js?v=2" % host)
        elif path == "/nw/target-absolute.js":
            self.send_body(module("absolute-redirect"), js)
        elif path == "/nw/redirect-relative.js":
            self.redirect("target-relative.js")
        elif path == "/nw/target-relative.js":
            self.send_body(module("relative-redirect"), js)
        elif path == "/nw/redirect-cross.js":
            self.redirect("http://%s:%d/nw/target-cross.js" % (other, port), cors=True)
        elif path == "/nw/target-cross.js":
            self.send_body(module("cross-origin-redirect"), js, cors)
        elif path == "/nw/redirect-headers.js":
            self.redirect("target-headers.js")
        elif path == "/nw/target-headers.js":
            referer = self.headers.get("Referer", "")
            dest = self.headers.get("Sec-Fetch-Dest", "")
            site = self.headers.get("Sec-Fetch-Site", "")
            value = "redirect-headers" if referer and dest == "script" and site == "same-origin" else "missing referer=%s dest=%s site=%s" % (referer, dest, site)
            self.send_body(module(value), js)
        elif path == "/nw/auth.js":
            self.send_response(401)
            self.send_header("WWW-Authenticate", 'Basic realm="nw"')
            self.send_header("Content-Type", "text/html")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif path == "/nw/redirect-cookie.js":
            self.redirect("target-cookie.js", cookie="nwredirect=1; Path=/; Max-Age=2")
        elif path == "/nw/target-cookie.js":
            self.send_body(module("redirect-cookie"), js)
        elif path == "/nw/expiry.html":
            self.send_body(EXPIRY_PAGE, "text/html")
        elif path == "/nw/expiry-worker.js":
            self.send_body(EXPIRY_WORKER, js)
        elif path == "/nw/expiry-set.js":
            self.send_body(module("expiry-set"), js, [("Set-Cookie", "nwshort=1; Path=/; Max-Age=1")])
        elif path == "/nw/expiry-after.js":
            self.send_body(module("expiry-after"), js)
        elif path == "/nw/cookie-long.js":
            self.send_body(module("cookie-long"), js, [("Set-Cookie", "nwexp=1; Path=/; Max-Age=60")])
        elif path == "/nw/cookie-expire.js":
            self.send_body(module("cookie-expire"), js, [("Set-Cookie", "nwexp=; Path=/; Max-Age=0")])
        elif path == "/nw/cookie.js":
            self.send_body(module("set-cookie"), js, [("Set-Cookie", "nwcookie=1; Path=/; Max-Age=2")])
        elif path == "/nw/classic.js":
            self.send_body(b'importScripts("/nw/classic-import.js"); postMessage(self.classicValue === "imported" ? "ok" : "missing");', js)
        elif path == "/nw/classic-import.js":
            self.send_body(b'self.classicValue = "imported";', js)
        elif path == "/nw/plain.js":
            self.send_body(module("plain"), js)
        else:
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 5191
    http.server.ThreadingHTTPServer(("0.0.0.0", port), Handler).serve_forever()
