// Opens a staged browser build on a phone, through a link with fullscreen in it. Nothing may play
// until the picture is tapped, and that one tap has to start the program, the sound and full screen.
// Turning the phone, leaving full screen and going back to it all have to leave the picture whole.
//   node tests/wasm/tap.mjs <bundle directory> [seconds]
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

const turn = (width, height) => page.send('Emulation.setDeviceMetricsOverride',
  { width, height, screenWidth: width, screenHeight: height, deviceScaleFactor: 2.625, mobile: true });
await turn(412, 915);
await page.send('Emulation.setTouchEmulationEnabled', { enabled: true });
const state = () => page.evaluate(`(() => {
  const play = document.getElementById('play'), { x, y, width, height } = play.getBoundingClientRect();
  return {
    x: x + width / 2, y: y + height / 2, text: play.textContent, waiting: !play.hidden,
    onTop: document.elementFromPoint(x + width / 2, y + height / 2) === play,
    running: !!Module.ccall('pcsxIsRunning', 'number', [], []),
    sound: Module.SDL3?.audioContext?.state, full: document.fullscreenElement?.id ?? null,
  };
})()`);

// A PS-X EXE that jumps to itself forever.
const exe = new DataView(new ArrayBuffer(4096));
[...'PS-X EXE'].forEach((c, i) => exe.setUint8(i, c.charCodeAt(0)));
exe.setUint32(0x10, 0x80010000, true);
exe.setUint32(0x18, 0x80010000, true);
exe.setUint32(0x1c, 2048, true);
exe.setUint32(0x30, 0x801ff000, true);
exe.setUint32(2048, 0x08004000, true);

const open = async () => {
  await page.load(null, { '/test.ps-exe': new Uint8Array(exe.buffer) }, '?exe=/test.ps-exe&fullscreen&fastboot');
  while (!(await page.evaluate(`!!globalThis.emulatorStarted && !document.getElementById('play').disabled`))) await sleep(100);
};
// A tap as early as can be, while the program is still being loaded, which pauses the emulator at its end.
await open();
await page.evaluate(`document.getElementById('play').click()`);
await sleep(10000);
if (!(await state()).running) await quit(1, 'An early tap did not start the program.');
console.log('An early tap started the program.');

await open();
await sleep(3000);
const before = await state();
console.log('before the tap:', JSON.stringify(before));
if (!before.waiting || !before.onTop || before.running || before.full || before.sound === 'running')
  await quit(1, 'It should wait for a tap.');

const tap = async (x, y) => {
  await page.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await page.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
};
await tap(before.x, before.y);
let after;
for (let tries = 0; tries < 20; tries++) {
  await sleep(500);
  after = await state();
  if (after.running && after.sound === 'running' && after.full === 'canvas' && !after.waiting) break;
}
console.log('after the tap:', JSON.stringify(after));
if (!after.running || after.sound !== 'running' || after.full !== 'canvas' || after.waiting)
  await quit(1, 'The tap did not start everything.');

// What is drawn has to cover the whole canvas, and the canvas has to be as large as it should.
const whole = async (when, width, height) => {
  await sleep(3000);
  const size = await page.evaluate(`(() => {
    const canvas = document.getElementById('canvas'), box = canvas.getBoundingClientRect();
    const gl = canvas.getContext('webgl2'), drawn = gl.getParameter(gl.VIEWPORT);
    return { box: [box.width, box.height], canvas: [canvas.width, canvas.height], drawn: [drawn[2], drawn[3]] };
  })()`);
  const near = (a, b) => Math.abs(a[0] - b[0]) <= 2 && Math.abs(a[1] - b[1]) <= 2;
  console.log(`${when}:`, JSON.stringify(size));
  if (!near(size.box, [width, height]) || !near(size.canvas, size.drawn)) await quit(1, 'The picture is not whole.');
};
await whole('full screen', 412, 915);
await turn(915, 412);
await whole('turned', 915, 412);
await page.evaluate('document.exitFullscreen()');
await whole('back on the page', 865, 541);
const button = await page.evaluate(`(() => {
  const button = [...document.querySelectorAll('#controls button')].find((b) => b.textContent === 'Fullscreen');
  button.scrollIntoView();
  const { x, y, width, height } = button.getBoundingClientRect();
  return { x: x + width / 2, y: y + height / 2 };
})()`);
// A browser may refuse, which can't be the end of it.
await page.evaluate(`document.querySelector('.frame').requestFullscreen = async () => { throw new TypeError('no'); }`);
await tap(button.x, button.y);
await sleep(2000);
const refused = await page.evaluate(`({ full: !!document.fullscreenElement, status: document.getElementById('status').textContent })`);
if (refused.full || /Exception/.test(refused.status)) await quit(1, `Refused full screen: ${JSON.stringify(refused)}`);
await page.evaluate(`delete document.querySelector('.frame').requestFullscreen`);
await tap(button.x, button.y);
await whole('full screen again', 915, 412);
await turn(412, 915);
await whole('turned again', 412, 915);
await quit(0, 'One tap started it, and the picture stayed whole.');
