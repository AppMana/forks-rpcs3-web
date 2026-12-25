// Imports a library file into the browser OPFS of the local app
// origin so acceptance runs can boot it, by driving storage.html's
// auto-import (`storage.html?import=<name>&destination=games`) in
// headless Chrome with the same profile the runners use (OPFS is
// per origin, so the profile and origin must match the boot runs).
//
//   node web/scripts/import-library-game.mjs tekken6.iso [--destination games]
//
// Requires the vite dev server on 4175 serving the main tree and
// the library server (web/scripts/serve-library.mjs) on 4181 with
// the file in its index. Exits non-zero unless the import verifies.
import { homedir } from "node:os";
import path from "node:path";

const name = process.argv[2];
if (!name) {
  process.stderr.write("usage: import-library-game.mjs <library-file> [--destination games]\n");
  process.exit(2);
}
const destination = process.argv.includes("--destination")
  ? process.argv[process.argv.indexOf("--destination") + 1]
  : "games";
const profile = process.env.RPCS3_CHROME_PROFILE ||
  path.join(homedir(), ".cache", "rpcs3-web-chrome-profile");
const base = process.env.RPCS3_WEB_URL || "http://127.0.0.1:4175";

const { chromium } = await import("@playwright/test");
const context = await chromium.launchPersistentContext(profile, {
  headless: true,
  args: ["--enable-unsafe-swiftshader"],
});
try {
  const page = await context.newPage();
  const url = `${base}/storage.html?import=${encodeURIComponent(name)}&destination=${encodeURIComponent(destination)}`;
  await page.goto(url, { waitUntil: "load", timeout: 60_000 });
  // storage.html reports the finished import in its status element;
  // poll the page's import state through the storage module handle
  // it exposes for diagnostics.
  const deadline = Date.now() + 30 * 60_000;
  let lastProgress = "";
  while (Date.now() < deadline) {
    const state = await page.evaluate(() => {
      const el = document.querySelector("#library-status");
      return { text: el?.textContent ?? "", cls: el?.className ?? "" };
    }).catch(() => null);
    const line = state?.text ?? "";
    if (line && line !== lastProgress) {
      lastProgress = line;
      console.log(`[import] ${line}`);
    }
    if (/SHA-256 verified|already imported and verified/i.test(line)) {
      console.log(`[import] ${name} -> OPFS ${destination}/${name} complete`);
      process.exit(0);
    }
    if (state?.cls === "warn" && /fail|error|mismatch/i.test(line)) {
      throw new Error(`import failed: ${line}`);
    }
    await page.waitForTimeout(2_000);
  }
  throw new Error(`import of ${name} did not finish within 30 minutes (last: ${lastProgress})`);
} finally {
  await context.close().catch(() => {});
}
