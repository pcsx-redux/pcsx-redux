// Opens a staged browser build through a link with measure in it, which has to run the program after one tap,
// then show how fast it was. The speed is checked against the emulated clock as seen from here, once as fast
// as this machine goes and once with the page slowed down.
//   node tests/wasm/measure.mjs <bundle directory> [seconds]
// Exits with 0 if the numbers are right.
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
await page.send('Emulation.setTouchEmulationEnabled', { enabled: true });
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// A PS-X EXE that jumps to itself forever.
const exe = new DataView(new ArrayBuffer(4096));
[...'PS-X EXE'].forEach((c, i) => exe.setUint8(i, c.charCodeAt(0)));
exe.setUint32(0x10, 0x80010000, true);
exe.setUint32(0x18, 0x80010000, true);
exe.setUint32(0x1c, 2048, true);
exe.setUint32(0x30, 0x801ff000, true);
exe.setUint32(2048, 0x08004000, true);

const measure = async (slowdown) => {
  await page.load(null, { '/loop.ps-exe': new Uint8Array(exe.buffer) }, '?exe=/loop.ps-exe&measure&fastboot');
  while (!(await page.evaluate(`!!globalThis.emulatorStarted && !document.getElementById('play').disabled`))) await sleep(100);
  // Full screen and sound take a real touch.
  const { x, y } = await page.evaluate(`(() => {
    const { x, y, width, height } = document.getElementById('play').getBoundingClientRect();
    return { x: x + width / 2, y: y + height / 2 };
  })()`);
  await page.send('Input.dispatchTouchEvent', { type: 'touchStart', touchPoints: [{ x, y }] });
  await page.send('Input.dispatchTouchEvent', { type: 'touchEnd', touchPoints: [] });
  await sleep(5000);
  if (!(await page.evaluate(`document.fullscreenElement?.id === 'canvas'`))) await quit(1, 'The tap did not go full screen.');
  await page.send('Emulation.setCPUThrottlingRate', { rate: slowdown });
  await sleep(6000);
  const clock = () => page.evaluate(`[performance.now(), Module.ccall('pcsxGetCycles', 'number', [], [])]`);
  const from = await clock();
  await sleep(8000);
  const to = await clock();
  const seen = (to[1] - from[1]) / 33868.8 / (to[0] - from[0]);
  while (!(await page.evaluate('!!globalThis.pcsxMeasured'))) await sleep(200);
  await page.send('Emulation.setCPUThrottlingRate', { rate: 1 });
  await sleep(1000);
  const { measured, text, running, visible } = await page.evaluate(`(() => {
    const result = document.getElementById('measured'), box = result.getBoundingClientRect();
    return {
      measured: pcsxMeasured, text: result.textContent, running: !!Module.ccall('pcsxIsRunning', 'number', [], []),
      visible: box.top >= 0 && box.bottom <= innerHeight && !document.fullscreenElement,
    };
  })()`);
  console.log(`Slowed down ${slowdown} times: ${seen.toFixed(3)} seen from here.\n${text}\n`);
  if (running) await quit(1, 'The program still runs.');
  if (!visible) await quit(1, 'The numbers are not on the screen.');
  if (!text.startsWith('loop.ps-exe\n') || !text.includes(`Speed: ${(measured.speed * 100).toFixed(1)}%`))
    await quit(1, 'The text is not what was measured.');
  if (Math.abs(measured.speed - seen) > seen * 0.2) await quit(1, 'The speed is not right.');
  return measured;
};

const fast = await measure(1);
const slow = await measure(60);
if (slow.speed > fast.speed - 0.1 || slow.average < fast.average * 2) await quit(1, 'Being slowed down does not show.');
await quit(0, 'The numbers are right.');
