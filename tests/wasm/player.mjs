// Checks that a staged browser build counts as a media player on Android while a program runs, so
// that the buttons of a headset or a speaker work it, and that it stops when another app plays.
//   node tests/wasm/player.mjs <bundle directory> [seconds]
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

const { userAgent } = await page.send('Browser.getVersion');
await page.send('Emulation.setUserAgentOverride', { userAgent: userAgent.replace(/\([^)]*\)/, '(Linux; Android 10; K)') });
// The page's own element and buttons, which it has no reason to show.
await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `
  globalThis.players = [];
  globalThis.Audio = class extends Audio { constructor(...args) { super(...args); players.push(this); } };
  globalThis.buttons = {};
  const set = MediaSession.prototype.setActionHandler;
  MediaSession.prototype.setActionHandler = function (name, handler) { buttons[name] = handler; set.call(this, name, handler); };` });
const state = () => page.evaluate(`[!!Module.ccall('pcsxIsRunning', 'number', [], []) ? 'running' : 'stopped',
  players.some((player) => !player.paused && !player.error) ? 'playing' : 'silent'].join()`);
// It has to get there, and to stay there.
const expect = async (when, wanted) => {
  for (let tries = 0; tries < 40 && await state() !== wanted; tries++) await sleep(500);
  await sleep(1500);
  const got = await state();
  if (got !== wanted) await quit(1, `${when}: ${got}, not ${wanted}.`);
  console.log(`${when}: ${got}`);
};

const script = `function DrawImguiFrame()
  local f = io.open('/run.txt', 'r')
  if not f then return end
  local run = f:read('*a') == 'yes'
  f:close()
  os.remove('/run.txt')
  if run then PCSX.resumeEmulator() else PCSX.pauseEmulator() end
end`;
await page.load(['-dofile', '/run.lua'], { '/run.lua': script });
while (!(await page.evaluate('!!globalThis.emulatorStarted'))) await sleep(500);
await expect('before the start', 'stopped,silent');
// Browsers let no page play before it has been touched.
for (const type of ['mousePressed', 'mouseReleased'])
  await page.send('Input.dispatchMouseEvent', { type, x: 5, y: 5, button: 'left', clickCount: 1 });
await page.evaluate(`FS.writeFile('/run.txt', 'yes')`);
await expect('started', 'running,playing');
if (!(await page.evaluate('players.at(-1).loop && players.at(-1).duration > 5'))) await quit(1, 'Too short for Chrome to count it.');
// A speaker that connects sends this, and it must not disturb a running program.
await page.evaluate('buttons.play()');
await expect('play button while running', 'running,playing');
await page.evaluate('buttons.pause()');
await expect('pause button', 'stopped,silent');
await page.evaluate('buttons.play()');
await expect('play button', 'running,playing');
await page.evaluate(`FS.writeFile('/run.txt', 'no')`);
await expect('stopped in the emulator', 'stopped,silent');
await page.evaluate(`FS.writeFile('/run.txt', 'yes')`);
await expect('started in the emulator', 'running,playing');
// What Chrome does when another app plays, and when a call is over.
await page.evaluate('players.at(-1).pause()');
await expect('another app plays', 'stopped,silent');
const tap = `document.body.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true }));`;
await page.evaluate(tap);
await expect('tapped', 'running,playing');
await sleep(2000);
await page.evaluate('players.at(-1).pause()');
await expect('in a call', 'stopped,silent');
await page.evaluate(`${tap} players.at(-1).pause();`);
await expect('tapped in a call, which keeps the sound', 'running,silent');
await page.evaluate('buttons.pause()');
await expect('pause button in a call', 'stopped,silent');
await page.evaluate('buttons.play()');
await expect('play button after it', 'running,playing');
await page.evaluate('players.at(-1).pause()');
await expect('a call', 'stopped,silent');
await page.evaluate('players.at(-1).play()');
await expect('the call is over', 'running,playing');
const { targetId } = await page.send('Target.createTarget', { url: 'about:blank' });
await sleep(2000);
if (await page.evaluate('document.visibilityState') !== 'hidden') await quit(1, 'The page could not be hidden.');
if (!(await page.evaluate('players.every((player) => player.paused || player.error)'))) await quit(1, 'It still plays when nobody sees it.');
console.log('hidden: silent');
await page.send('Target.closeTarget', { targetId });
await page.send('Page.bringToFront');
await expect('in front', 'running,playing');
await quit(0, 'It is a player while a program runs.');
