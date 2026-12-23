// Checks that a staged browser build keeps the screen on while a program runs, and only then.
//   node tests/wasm/wake-lock.mjs <bundle directory> [seconds]
// Exits with 0 if it does.
import { startChrome } from './page.mjs';

const seconds = Number(process.argv[3] ?? 300);
const page = await startChrome(process.argv[2]);

let timer;
const quit = async (code, message) => {
  clearTimeout(timer);
  console.log(message);
  await page.close();
  process.exit(code);
};
timer = setTimeout(() => quit(1, `Not done after ${seconds} seconds.`), seconds * 1000);
page.onDeath = (why) => quit(1, why);
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// The page's own locks, which it has no reason to show.
await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `
  globalThis.locks = [];
  const request = WakeLock.prototype.request;
  WakeLock.prototype.request = async function (...args) { const lock = await request.apply(this, args); locks.push(lock); return lock; };` });
const held = () => page.evaluate('locks.filter((lock) => !lock.released).length');
const expect = async (when, count) => {
  await sleep(3000);
  const got = await held();
  if (got !== count) await quit(1, `${when}: ${got} locks held, not ${count}.`);
  console.log(`${when}: ${got} held.`);
};

// The script follows what this test writes to a file.
const script = `function DrawImguiFrame()
  local f = io.open('/run.txt', 'r')
  if not f then return end
  local run = f:read('*a') == 'yes'
  f:close()
  if run then PCSX.resumeEmulator() else PCSX.pauseEmulator() end
end`;
await page.load(['-dofile', '/run.lua'], { '/run.lua': script });
while (!(await page.evaluate('!!globalThis.emulatorStarted'))) await sleep(500);
await expect('before the start', 0);
await page.evaluate(`FS.writeFile('/run.txt', 'yes')`);
await expect('running', 1);
await page.evaluate(`FS.writeFile('/run.txt', 'no')`);
await expect('paused', 0);
await page.evaluate(`FS.writeFile('/run.txt', 'yes')`);
await expect('running again', 1);
// The browser takes the lock away from a page nobody sees.
const { targetId } = await page.send('Target.createTarget', { url: 'about:blank' });
await sleep(1000);
if (await page.evaluate('document.visibilityState') !== 'hidden') await quit(1, 'The page could not be hidden.');
await expect('hidden', 0);
await page.send('Target.closeTarget', { targetId });
await page.send('Page.bringToFront');
await expect('in front', 1);
await quit(0, 'The screen stays on while a program runs.');
