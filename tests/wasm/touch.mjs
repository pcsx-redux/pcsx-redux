// Checks the touch buttons of a staged browser build on a phone: they come with a running program, reach
// the program through the emulated pad, also in full screen, and leave when a gamepad is there.
//   node tests/wasm/touch.mjs <bundle directory> [seconds]
// Exits with 0 if they do.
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
const until = async (what, ready, tries = 60) => {
  for (; tries > 0; tries--) {
    if (await ready()) return;
    await sleep(500);
  }
  await quit(1, `Never happened: ${what}.`);
};

const turn = (width, height) => page.send('Emulation.setDeviceMetricsOverride',
  { width, height, screenWidth: width, screenHeight: height, deviceScaleFactor: 2.625, mobile: true });
await turn(412, 915);
await page.send('Emulation.setTouchEmulationEnabled', { enabled: true, maxTouchPoints: 5 });
await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `
  globalThis.pads = [];
  navigator.getGamepads = () => pads;` });

// A PS-X EXE that has the BIOS read the pad each frame, InitPad(0x80020000, 34, 0x80020100, 34) and
// StartPad(), and then waits. What the pad answers is at 0x80020000: 00h, 41h, and the buttons.
const code = [
  0x3c048002, 0x24050022, 0x3c068002, 0x24c60100, 0x24070022, 0x240a00b0, 0x01400000 | 0xf809, 0x24090012,
  0x240a00b0, 0x01400000 | 0xf809, 0x24090013, 0x24040002, 0x0000000c, 0x0800400d, 0,
];
const exe = new DataView(new ArrayBuffer(4096));
[...'PS-X EXE'].forEach((c, i) => exe.setUint8(i, c.charCodeAt(0)));
exe.setUint32(0x10, 0x80010000, true);
exe.setUint32(0x18, 0x80010000, true);
exe.setUint32(0x1c, 2048, true);
exe.setUint32(0x30, 0x801ff000, true);
code.forEach((word, i) => exe.setUint32(2048 + 4 * i, word, true));

// Shows the page what the program has read.
const script = `function DrawImguiFrame()
  local ram = PCSX.getMemPtr()
  local f = io.open('/pad.txt', 'w')
  f:write(string.format('%02x%02x%02x%02x', ram[0x20000], ram[0x20001], ram[0x20002], ram[0x20003]))
  f:close()
end`;
await page.load(['-fastboot', '-dofile', '/pad.lua', '-loadexe', '/pad.ps-exe', '-run'],
  { '/pad.lua': script, '/pad.ps-exe': new Uint8Array(exe.buffer) });
const answer = () => page.evaluate(`FS.analyzePath('/pad.txt').exists ? FS.readFile('/pad.txt', { encoding: 'utf8' }) : ''`);
await until('the program reads a pad', async () => await page.evaluate('!!globalThis.emulatorStarted') && await answer() === '0041ffff', Infinity);
const shown = () => page.evaluate(`(() => {
  const pad = document.getElementById('pad'), b = pad.querySelector('[data-bit="14"]'), { x, y, width, height } = b.getBoundingClientRect();
  return width > 0 && pad.contains(document.elementFromPoint(x + width / 2, y + height / 2));
})()`);

const names = ['select', 'l3', 'r3', 'start', 'up', 'right', 'down', 'left', 'l2', 'r2', 'l1', 'r1', 'triangle', 'circle', 'cross', 'square'];
const at = (name) => page.evaluate(`(() => {
  const { x, y, width, height } = document.querySelector('#pad [data-bit="${names.indexOf(name)}"]').getBoundingClientRect();
  return { x: x + width / 2, y: y + height / 2 };
})()`);
const touch = (type, touchPoints) => page.send('Input.dispatchTouchEvent', { type, touchPoints });
const reads = async (when, pressed) => {
  const mask = pressed.reduce((bits, name) => bits & ~(1 << names.indexOf(name)), 0xffff);
  const wanted = '0041' + [mask & 0xff, mask >> 8].map((byte) => byte.toString(16).padStart(2, '0')).join('');
  let got;
  for (let tries = 0; tries < 40 && (got = await answer()) !== wanted; tries++) await sleep(250);
  if (got !== wanted) await quit(1, `${when}: the program reads ${got}, not ${wanted}.`);
};

const check = async (where) => {
  await until(`touch buttons ${where}`, shown);
  for (const name of names.filter((name) => !/3$/.test(name))) {
    await touch('touchStart', [{ ...await at(name), id: 1 }]);
    await reads(`${name} ${where}`, [name]);
    await touch('touchEnd', []);
    await reads(`nothing ${where}`, []);
  }
  // Two thumbs, one of which slides from right to down, by way of both.
  const cross = { ...await at('cross'), id: 1 }, right = { ...await at('right'), id: 2 }, down = { ...await at('down'), id: 2 };
  await touch('touchStart', [cross]);
  await touch('touchStart', [cross, right]);
  await reads(`cross and right ${where}`, ['cross', 'right']);
  await touch('touchMove', [cross, { x: right.x, y: down.y, id: 2 }]);
  await reads(`cross, right and down ${where}`, ['cross', 'right', 'down']);
  await touch('touchMove', [cross, down]);
  await reads(`cross and down ${where}`, ['cross', 'down']);
  await touch('touchEnd', [down]);
  await reads(`cross ${where}`, ['cross']);
  await touch('touchEnd', []);
  await reads(`nothing ${where}`, []);
  console.log(`The program reads every button ${where}.`);
};
await check('under the picture');
await turn(915, 412);
await check('over the picture');
await page.evaluate(`document.addEventListener('click', () => Module.requestFullscreen(false, false), { once: true })`);
await turn(412, 915);
await sleep(500);
await page.evaluate('window.scrollTo(0, 0)');
await touch('touchStart', [{ x: 200, y: 60, id: 1 }]);
await touch('touchEnd', []);
await until('full screen', () => page.evaluate(`document.fullscreenElement?.id === 'canvas'`));
await turn(915, 412);
await sleep(1000);
await check('in full screen');

// With a finger on a button, a gamepad takes over.
await touch('touchStart', [{ ...await at('cross'), id: 1 }]);
await reads('cross', ['cross']);
await page.evaluate('pads = [{ connected: true }]; 0');
await until('no touch buttons with a gamepad', async () => !(await shown()));
await reads('cross on hidden buttons', []);
// The finger is still there.
await touch('touchMove', [{ x: 300, y: 300, id: 1 }]);
await sleep(1000);
await reads('a finger moving on hidden buttons', []);
await touch('touchEnd', []);
await page.evaluate('pads = []; 0');
await until('touch buttons without the gamepad', shown);
// The emulator's menu needs the room.
const menu = await page.evaluate(`(() => {
  const { x, y, width, height } = document.querySelector('#pad .menu').getBoundingClientRect();
  return { x: x + width / 2, y: y + height / 2 };
})()`);
const tapMenu = async () => { await touch('touchStart', [{ ...menu, id: 1 }]); await touch('touchEnd', []); };
// With a finger on a button, which stays there.
const up = { ...await at('up'), id: 2 };
await touch('touchStart', [up]);
await reads('up', ['up']);
await touch('touchStart', [up, { ...menu, id: 1 }]);
await until('no touch buttons over the menu', async () => !(await shown()));
await reads('up hidden by the menu', []);
await touch('touchEnd', []);
await tapMenu();
await until('touch buttons without the menu', shown);
await page.evaluate('document.exitFullscreen()');
await sleep(1000);
await until('touch buttons back on the page', shown);
await page.evaluate(`document.getElementById('padWanted').click()`);
await until('no touch buttons when switched off', async () => !(await shown()));
await quit(0, 'The touch buttons work.');
