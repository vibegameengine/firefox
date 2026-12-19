import { execFileSync } from "node:child_process";
import { createRequire } from "node:module";
import os from "node:os";
import path from "node:path";
import { pathToFileURL } from "node:url";

const require = createRequire("<demo-dir>/");
const { chromium } = require("playwright-core");

const page = process.argv[2];
const doneLine = process.argv[3];
const chrome = process.env.CHROME_EXE ?? "<playwright-browsers>/chromium-1228/chrome-win64/chrome.exe";
const slots = path.join(os.homedir(), ".claude/skills/browser-slots/browser-slots.mjs");
const name = `chromeconsole-${process.pid}`;

execFileSync("node", [slots, "acquire", name], { stdio: "ignore" });
const browser = await chromium.launch({ executablePath: chrome, headless: true });
try {
  const tab = await browser.newPage();
  let resolveDone;
  const done = new Promise((resolve) => (resolveDone = resolve));
  tab.on("console", (message) => {
    const text = message.text();
    console.log(`console.log: ${JSON.stringify(text)}`);
    if (text === doneLine) {
      resolveDone();
    }
  });
  await tab.goto(pathToFileURL(path.resolve(page)).href);
  await Promise.race([done, new Promise((_, reject) => setTimeout(() => reject(new Error("timeout")), 60000))]);
} finally {
  await browser.close();
  execFileSync("node", [slots, "release", name], { stdio: "ignore" });
}
