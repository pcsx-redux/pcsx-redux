// Opens a staged browser build on screens of several sizes and pixel ratios. The picture has to keep
// its shape and fit the page, and the mouse and a finger have to land where they are.
//   node tests/wasm/size.mjs <bundle directory> [seconds]
// Exits with 0 if they do.
import { readFile } from 'node:fs/promises';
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
const screen = (width, height, deviceScaleFactor, mobile) =>
  page.send('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor, mobile });

const screens = [
  ['phone', 412, 915, 2.625, true],
  ['phone on its side', 915, 412, 2.625, true],
  ['phone upright again', 412, 915, 2.625, true],
  ['narrow window', 700, 900, 1, false],
  ['narrow window, sharp display', 700, 900, 2, false],
  ['wide window, sharp display', 1500, 1000, 2, false],
];

await screen(...screens[0].slice(1));
await page.send('Emulation.setTouchEmulationEnabled', { enabled: true });
await page.load(['-dofile', '/size.lua'], { '/size.lua': await readFile(new URL('size.lua', import.meta.url)) });
while (!(await page.evaluate(`!!globalThis.emulatorStarted && FS.analyzePath('/pointer.txt').exists`))) await sleep(500);

const measure = () => page.evaluate(`(() => {
  const canvas = document.getElementById('canvas');
  canvas.scrollIntoView();
  const { x, y, width, height } = canvas.getBoundingClientRect();
  const ratio = canvas.width / canvas.height, room = canvas.parentElement.clientWidth;
  return { x, y, width, height, ratio, room, view: innerHeight };
})()`);

// Where ImGui sees the pointer, as a share of its window, once it has moved to a place on the canvas.
async function lands(name, move, box, across, down) {
  // SDL's window is 1280 by 800 whatever the page shows it at.
  let seen;
  await move(box.x + box.width * across, box.y + box.height * down);
  for (let tries = 0; tries < 20; tries++) {
    await sleep(250);
    const [x, y] = (await page.evaluate(`FS.readFile('/pointer.txt', { encoding: 'utf8' })`)).split(' ').map(Number);
    seen = [x / 1280, y / 800];
    if (Math.abs(seen[0] - across) < 0.02 && Math.abs(seen[1] - down) < 0.02) return [];
  }
  return [`${name} at ${across}, ${down} is seen at ${seen.map((v) => v.toFixed(3)).join(', ')}`];
}
const mouse = (x, y) => page.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
const finger = async (x, y) => {
  await page.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await sleep(300);
  await page.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
};

let failures = 0;
const report = (name, box, wrong) => {
  console.log(`${name}: ${box.width.toFixed()}x${box.height.toFixed()}, ${wrong.length ? wrong.join('; ') : 'right'}`);
  failures += wrong.length;
};
const shape = (box) => (Math.abs(box.width / box.height / box.ratio - 1) > 0.01
  ? [`shown ${(box.width / box.height).toFixed(3)} wide for 1 high, drawn ${box.ratio.toFixed(3)}`] : []);
for (const [name, ...metrics] of screens) {
  await screen(...metrics);
  await sleep(1500);
  const box = await measure();
  const wrong = shape(box);
  if (box.width > box.room + 1) wrong.push(`${box.width} wide in ${box.room}`);
  // Both places are in the upper part, which is on screen even if the canvas is taller than it.
  wrong.push(...await lands('mouse', mouse, box, 0.7, 0.3), ...await lands('finger', finger, box, 0.3, 0.2));
  report(name, box, wrong);
}

// Full screen fills the screen, and leaving it gives the page its picture back.
await screen(...screens[1].slice(1));
await sleep(1500);
const before = await measure();
await page.send('Runtime.evaluate', { expression: 'Module.requestFullscreen(false, false)', userGesture: true });
await sleep(3000);
const full = await measure();
const wrong = shape(full);
if (Math.abs(full.width - screens[1][1]) > 2 || Math.abs(full.height - screens[1][2]) > 2) wrong.push('not the whole screen');
report('full screen', full, wrong);
await page.evaluate('document.exitFullscreen()');
await sleep(3000);
const after = await measure();
report('after full screen', after, [...shape(after), ...(Math.hypot(after.width - before.width, after.height - before.height) > 2 ? [`was ${before.width.toFixed()}x${before.height.toFixed()}`] : [])]);
await quit(failures ? 1 : 0, failures ? 'Wrong.' : 'Right on every screen.');
