import { chromium } from "playwright";

const origin = new URL(process.env.RPCS3_WEB_URL ?? "http://127.0.0.1:4176");
const filter = process.argv[2];
const browser = await chromium.launch({
  executablePath: process.env.RPCS3_CHROME_PATH ?? "/usr/bin/google-chrome",
  headless: true,
});
try {
  const page = await browser.newPage();
  await page.goto(origin.href);
  const result = await page.evaluate(filter => new Promise((resolve, reject) => {
    const worker = new Worker("/unit-smoke-worker.mjs", { type: "module" });
    const timer = setTimeout(() => {
      worker.terminate();
      reject(new Error("Wasm unit tests did not finish within 60 seconds"));
    }, 60_000);
    worker.onmessage = event => {
      clearTimeout(timer);
      worker.terminate();
      resolve(event.data);
    };
    worker.onerror = event => {
      clearTimeout(timer);
      worker.terminate();
      reject(new Error(event.message));
    };
    worker.postMessage({ type: "run-units", filter });
  }), filter);
  const { passed = 0, failed = 0, skipped = 0, elapsedMs } = result.report ?? {};
  console.log(JSON.stringify({ passed, failed, skipped, elapsedMs, error: result.error }));
  if (!result.ok || !(passed + failed + skipped)) {
    for (const line of result.output ?? []) console.error(line);
    process.exitCode = 1;
  }
} finally {
  await browser.close();
}
