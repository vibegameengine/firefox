import { execFileSync, spawn, spawnSync } from "node:child_process";
import { createRequire } from "node:module";
import { readFileSync, writeFileSync } from "node:fs";
import os from "node:os";
import path from "node:path";

const require = createRequire("<demo-dir>/");
const { chromium } = require("playwright-core");

const label = process.argv[2] ?? "chrome";
const seconds = Number(process.argv[3] ?? 80);
const results = "<bench-logs>";
const tools = "<gecko-src>/vge/bedrock/tools";
const chrome = process.env.CHROME_EXE ?? "<playwright-browsers>/chromium-1228/chrome-win64/chrome.exe";
const chromeDir = path.basename(path.dirname(path.dirname(chrome)));
const slots = path.join(os.homedir(), ".claude/skills/browser-slots/browser-slots.mjs");
const name = `chromebench-${label}`;

function powershell(command) {
  return execFileSync("powershell", ["-NoProfile", "-Command", command], { encoding: "utf8" }).trim();
}

function chromePids() {
  return powershell(`(Get-Process chrome | Where-Object { $_.Path -like '*${chromeDir}*' }).Id`)
    .split(/\s+/)
    .filter(Boolean);
}

function memory(file) {
  const pids = chromePids();
  const out = execFileSync("python", ["-I", `${tools}/regions.py`, `${results}/${label}.${file}.json`, ...pids], {
    encoding: "utf8",
  });
  const totals = { private_ws_mb: 0, shared_ws_mb: 0, commit_mb: 0, processes: 0 };
  for (const match of out.matchAll(/pws (\d+) MB sws (\d+) MB commit (\d+) MB/g)) {
    totals.private_ws_mb += Number(match[1]);
    totals.shared_ws_mb += Number(match[2]);
    totals.commit_mb += Number(match[3]);
    totals.processes++;
  }
  return totals;
}

function videoMemory() {
  const value = powershell(
    "$c = Get-Counter '\\GPU Process Memory(*)\\Dedicated Usage' -ErrorAction SilentlyContinue; " +
      `$ids = (Get-Process chrome | Where-Object { $_.Path -like '*${chromeDir}*' }).Id; ` +
      "$sum = 0; foreach ($s in $c.CounterSamples) { if ($s.InstanceName -match 'pid_(\\d+)_' -and $ids -contains [int]$Matches[1]) { $sum += $s.CookedValue } }; " +
      "[int]($sum / 1MB)",
  );
  return Number(value);
}

function trimAll() {
  const source = `import ctypes,sys
k=ctypes.WinDLL('kernel32');p=ctypes.WinDLL('psapi')
k.OpenProcess.restype=ctypes.c_void_p
p.EmptyWorkingSet.argtypes=[ctypes.c_void_p]
for pid in sys.argv[1:]:
    h=k.OpenProcess(0x1F0FFF,False,int(pid))
    if h: p.EmptyWorkingSet(h)
`;
  spawnSync("python", ["-I", "-c", source, ...chromePids()]);
}

function parseFrames(lines) {
  const samples = lines
    .map((line) => line.match(/frameprobe fps (\d+) longest ([\d.]+) over25 (\d+) over50 (\d+)/))
    .filter(Boolean)
    .map((match) => match.slice(1).map(Number));
  const spikes = lines
    .map((line) => line.match(/spike at (\d+) ms length ([\d.]+)/))
    .filter(Boolean)
    .map((match) => [Number(match[1]), Number(match[2])]);
  const steady = samples.slice(1);
  const late = spikes.filter(([time]) => time > 15000).map(([, length]) => length);
  return {
    first_frame_ms: Math.max(0, ...samples.map((sample) => sample[1])),
    fps_min: Math.min(...steady.map((sample) => sample[0])),
    late_spikes: late.length,
    late_max_ms: Math.max(0, ...late),
  };
}

execFileSync("node", [slots, "acquire-perf", name, "--yes-timing", "Chromium baseline of the game"], { stdio: "ignore" });
let browser;
let persistent;
try {
  const probe = (process.env.CHROME_PROBE ?? `${tools}/../test/frame-probe.js`)
    .split(";")
    .map((file) => readFileSync(file, "utf8"))
    .join("\n");
  const extra = (process.env.CHROME_ARGS ?? "").split(" ").filter(Boolean);
  const options = {
    headless: false,
    executablePath: chrome,
    args: ["--window-size=1280,800", ...extra],
  };
  const viewport = { width: 1264, height: 761 };
  const profileDir = process.env.CHROME_PROFILE_DIR;
  let page;
  if (profileDir) {
    persistent = await chromium.launchPersistentContext(profileDir, { ...options, viewport });
    page = persistent.pages()[0] ?? (await persistent.newPage());
  } else {
    browser = await chromium.launch(options);
    page = await browser.newPage({ viewport });
  }
  const lines = [];
  const consoleLines = [];
  page.on("console", (message) => {
    const text = message.text();
    consoleLines.push(`${message.type()}: ${text}`);
    if (text.includes("frameprobe") || text.includes("stageprobe")) lines.push(text);
  });
  page.on("pageerror", (error) => consoleLines.push(`pageerror: ${error.stack ?? error}`));
  const trace = process.env.CHROME_TRACE;
  if (trace) {
    await browser.startTracing(page, {
      path: `${results}/${label}.trace.json`,
      categories: ["v8", "disabled-by-default-v8.gc", "devtools.timeline", "blink.user_timing"],
    });
  }
  const memdump = process.env.CHROME_MEMDUMP;
  let cdp;
  const dumpEvents = [];
  if (memdump) {
    cdp = await browser.newBrowserCDPSession();
    cdp.on("Tracing.dataCollected", (event) => {
      for (const value of event.value) {
        if (value.ph === "v") dumpEvents.push(value);
      }
    });
    await cdp.send("Tracing.start", {
      transferMode: "ReportEvents",
      traceConfig: {
        includedCategories: ["disabled-by-default-memory-infra"],
        memoryDumpConfig: { triggers: [] },
      },
    });
  }
  await page.goto(process.env.BENCH_URL ?? "https://claybound-56949.web.app/");
  await page.evaluate(probe);
  const pid = powershell(
    `(Get-Process chrome | Where-Object { $_.Path -like '*${chromeDir}*' -and $_.MainWindowHandle -ne 0 } | Select-Object -First 1).Id`,
  );
  const watchFile = `${results}/${label}.screen.json`;
  const watch = spawn("python", [`${tools}/windowwatch.py`, pid, String(seconds), watchFile], { stdio: "inherit" });
  const watchDone = new Promise((resolve) => watch.on("exit", resolve));
  if (process.env.CHROME_DONE_SELECTOR) {
    const selector = process.env.CHROME_DONE_SELECTOR;
    const resultDone = page
      .waitForFunction((sel) => !!document.querySelector(sel)?.textContent, selector, { timeout: 0, polling: 1000 })
      .then(() => watch.kill())
      .catch(() => {});
    await Promise.race([watchDone, resultDone]);
    await watchDone;
  } else {
    await watchDone;
  }
  if (trace) {
    await browser.stopTracing();
  }
  if (memdump) {
    const dump = await cdp.send("Tracing.requestMemoryDump", { deterministic: false, levelOfDetail: "detailed" });
    const complete = new Promise((resolve) => cdp.once("Tracing.tracingComplete", resolve));
    await cdp.send("Tracing.end");
    await complete;
    writeFileSync(`${results}/${label}.memdump.json`, JSON.stringify({ dump, traceEvents: dumpEvents }));
  }
  const before = memory("before");
  const video = videoMemory();
  trimAll();
  await new Promise((resolve) => setTimeout(resolve, 15000));
  const after = memory("after");
  const result = {
    label,
    frames: parseFrames(lines),
    stages: lines
      .map((line) => line.match(/stageprobe (\d+) (.+)/))
      .filter(Boolean)
      .map((match) => [Number(match[1]), match[2]]),
    memory_before_trim: before,
    memory_15s_after_trim: after,
    video_mb: video,
    screen: (() => {
      try {
        return JSON.parse(readFileSync(watchFile, "utf8"));
      } catch {
        return null;
      }
    })(),
  };
  writeFileSync(`${results}/${label}.json`, JSON.stringify(result, null, 1));
  writeFileSync(`${results}/${label}.log`, lines.join("\n"));
  writeFileSync(`${results}/${label}.console.log`, consoleLines.join("\n"));
  console.log(JSON.stringify(result));
} finally {
  await browser?.close();
  await persistent?.close();
  execFileSync("node", [slots, "release", name], { stdio: "ignore" });
}
