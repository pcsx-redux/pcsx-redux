// Opens a staged browser build, and in it the About window, whose link has to open in a tab, and whose copies
// have to be in the browser's clipboard. A text from there has to paste into the emulator. Then once more in a
// browser that refuses both unless the click is on the page itself: the page has to ask for one, and that has
// to work, full-screen too.
//   node tests/wasm/links.mjs <bundle directory> [seconds]
// Exits with 0 if all of it does.
import { readFile } from 'node:fs/promises';
import { sleep, startTest } from './page.mjs';

const { page, quit } = await startTest();
let box = '', width = 0, menu;
page.onLine = (line) => {
  if (line.startsWith('BOX ')) box = line.slice(4).trim();
  if (line.startsWith('WIDTH ')) width = Number(line.slice(6));
  if (line.startsWith('MENU ')) menu = line.slice(5).split(' ').map(Number);
};
const until = async (what, seconds = 5) => {
  for (let i = 0; i < seconds * 10; i++) {
    const got = await what();
    if (got) return got;
    await sleep(100);
  }
};

await page.send('Browser.grantPermissions', { permissions: ['clipboardReadWrite', 'clipboardSanitizedWrite'] });
// A tab that opens takes the focus, which the clipboard wants.
await page.send('Emulation.setFocusEmulationEnabled', { enabled: true });
const clipboard = async () => (await page.send('Runtime.evaluate',
  { expression: 'navigator.clipboard.readText()', awaitPromise: true, returnByValue: true })).result?.value ?? '';
const setClipboard = (text) => page.send('Runtime.evaluate',
  { expression: `navigator.clipboard.writeText(${JSON.stringify(text)})`, awaitPromise: true, userGesture: true });
const tab = async (url) => {
  const { targetInfos } = await page.send('Target.getTargets');
  const found = targetInfos.find((target) => target.type === 'page' && target.url === url);
  if (found) await page.send('Target.closeTarget', { targetId: found.targetId });
  return found;
};
const mouse = async (x, y) => {
  await page.send('Input.dispatchMouseEvent', { type: 'mouseMoved', x, y });
  await sleep(100);
  for (const type of ['mousePressed', 'mouseReleased']) {
    await page.send('Input.dispatchMouseEvent', { type, x, y, button: 'left', clickCount: 1 });
    await sleep(100);
  }
};
// In the canvas's own pixels.
const click = async (x, y) => {
  const { left, top, scale } = await page.evaluate(`(() => {
    const canvas = document.getElementById('canvas'), { left, top, width } = canvas.getBoundingClientRect();
    return { left, top, scale: width / canvas.width };
  })()`);
  await mouse(left + x * scale, top + y * scale);
};
const key = async (key, code, keyCode, more = {}) => {
  await page.send('Input.dispatchKeyEvent', { type: 'rawKeyDown', key, code, windowsVirtualKeyCode: keyCode, ...more });
  await sleep(100);
  await page.send('Input.dispatchKeyEvent', { type: 'keyUp', key, code, windowsVirtualKeyCode: keyCode, ...more, commands: [] });
  await sleep(100);
};

const open = async () => {
  await page.load(['-stdout', '-lua_stdout', '-dofile', '/links.lua'],
    { '/links.lua': await readFile(new URL('links.lua', import.meta.url)) });
  await until(() => page.evaluate('!!globalThis.emulatorStarted'), 120);
  await sleep(2000);
  await page.evaluate(`document.getElementById('canvas').scrollIntoView()`);
  // Help's last entry is About.
  await click(369, 10);
  if (!await until(() => menu)) await quit(1, 'The Help menu did not open.');
  await click(menu[0] + 10, menu[1] - 12);
  await sleep(500);
};
const copyAll = () => click(260, 193), changeset = () => click(290, 236), copyChangeset = () => click(312 + width, 236);
const paste = async () => {
  const control = { key: 'Control', code: 'ControlLeft', windowsVirtualKeyCode: 17 };
  await page.send('Input.dispatchKeyEvent', { type: 'rawKeyDown', ...control, modifiers: 2 });
  await sleep(100);
  await key('v', 'KeyV', 86, { modifiers: 2, commands: ['paste'] });
  await page.send('Input.dispatchKeyEvent', { type: 'keyUp', ...control });
};

await open();
if (!width) await quit(1, 'The script did not run.');
const { changeset: sha } = JSON.parse(await page.evaluate(`FS.readFile('/version.json', { encoding: 'utf8' })`));
const commit = `https://github.com/pcsx-redux/pcsx-redux/commit/${sha}`;

await setClipboard('nothing');
if (!await until(async () => { await copyAll(); return (await clipboard()).includes(`Changeset: ${sha}`); }))
  await quit(1, `"Copy to clipboard" left this in the clipboard: ${await clipboard()}`);
await copyChangeset();
if (!await until(async () => await clipboard() === sha)) await quit(1, `Not the changeset in the clipboard: ${await clipboard()}`);
console.log('Copies get to the clipboard.');

await changeset();
if (!await until(() => tab(commit))) await quit(1, 'The changeset did not open a tab.');
console.log('A link opens a tab.');

await setClipboard('from outside, \u00e9');
await click(938, 59);
await paste();
if (!await until(() => box === 'from outside, \u00e9')) await quit(1, `Pasted: "${box}"`);
await paste();
if (!await until(() => box === 'from outside, \u00e9from outside, \u00e9')) await quit(1, `Pasted twice: "${box}"`);
await page.send('Runtime.evaluate', { awaitPromise: true, userGesture: true, expression: `new Promise((resolve) => {
  const canvas = document.createElement('canvas');
  canvas.toBlob((blob) => navigator.clipboard.write([new ClipboardItem({ 'image/png': blob })]).then(resolve));
})` });
box = '';
await paste();
await sleep(500);
if (box) await quit(1, `A picture pasted as "${box}".`);
console.log('A text from outside pastes, and only a text.');

const asked = () => until(() => page.evaluate(`(() => {
  const act = document.querySelector('#ask[open] a, #ask[open] button');
  if (!act) return null;
  const { x, y, width, height } = act.getBoundingClientRect();
  return { x: x + width / 2, y: y + height / 2, seen: document.elementFromPoint(x + width / 2, y + height / 2) === act };
})()`));
const refuse = async (where) => {
  await page.evaluate(`window.open = () => null; navigator.clipboard.writeText = () => Promise.reject(new Error('refused'));`);
  await changeset();
  let act = await asked();
  if (!act?.seen) await quit(1, `${where}: no link in the page after the browser refused to open a tab.`);
  await mouse(act.x, act.y);
  if (!await until(() => tab(commit))) await quit(1, `${where}: the link in the page did not open a tab.`);
  await copyChangeset();
  act = await asked();
  if (!act?.seen) await quit(1, `${where}: no button in the page after the browser refused to copy.`);
  await mouse(act.x, act.y);
  if (!await until(async () => await clipboard() === sha)) await quit(1, `${where}: the button in the page did not copy: ${await clipboard()}`);
  await until(async () => !await page.evaluate(`!!document.getElementById('ask')`));
  console.log(`${where}: the page asks, and a click there does it.`);
};
await refuse('Refused');
await page.evaluate(`delete navigator.clipboard.writeText`);
await setClipboard('nothing');
await page.send('Runtime.evaluate', { expression: 'Module.requestFullscreen(false, false)', userGesture: true });
if (!await until(() => page.evaluate('!!document.fullscreenElement'))) await quit(1, 'No full screen.');
await sleep(2000);
await refuse('Refused, full-screen');
await quit(0, 'Links and the clipboard work.');
