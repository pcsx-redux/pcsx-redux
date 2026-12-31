// Takes a save state and a memory card out of a staged browser build and puts them back in, with the page's own list.
//   node tests/wasm/saves.mjs <bundle directory> [seconds]
// Exits with 0 if the state still loads after the browser lost it, and the emulator has the card it was given.
import { mkdtemp, readFile, readdir, rename, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { sleep, startTest } from './page.mjs';

const { page, quit } = await startTest();
const directory = await mkdtemp(join(tmpdir(), 'wasm-saves-'));
const done = async (code, message) => {
  await rm(directory, { recursive: true, force: true });
  await quit(code, message);
};
const until = async (what, check) => {
  console.log(`Waiting for ${what}.`);
  while (!(await check())) await sleep(100);
};

let picked = [], questions = [];
page.onEvent = (method, { backendNodeId, message }) => {
  if (method === 'Page.fileChooserOpened') page.send('DOM.setFileInputFiles', { backendNodeId, files: picked });
  if (method === 'Page.javascriptDialogOpening') {
    questions.push(message);
    page.send('Page.handleJavaScriptDialog', { accept: true });
  }
};
await page.send('Page.setInterceptFileChooserDialog', { enabled: true });
await page.send('Browser.setDownloadBehavior', { behavior: 'allow', downloadPath: directory });

const cycles = () => page.evaluate(`Module.ccall('pcsxGetCycles', 'number', [], [])`);
const start = async () => {
  await page.load(['-run'], {});
  await until('the BIOS to run', async () => (await page.evaluate('!!globalThis.emulatorStarted')) && (await cycles()) > 2e8);
  await page.evaluate(`document.getElementById('saves').open = true`);
};
const key = async (name, code) => {
  for (const type of ['rawKeyDown', 'keyUp']) {
    await page.send('Input.dispatchKeyEvent', { type, key: name, code: name, windowsVirtualKeyCode: code });
    await sleep(200);
  }
};
const items = () => page.evaluate(`[...document.querySelectorAll('#saves li')].map((item) => item.firstChild.textContent)`);
// The browser only opens a dialog for a click that somebody made.
const press = (item, text) => page.send('Runtime.evaluate', { userGesture: true, expression: `
  [...[...document.querySelectorAll('#saves li')].find((li) => li.textContent.includes(${JSON.stringify(item)})).querySelectorAll('button')]
    .find((button) => button.textContent.startsWith(${JSON.stringify(text)})).click()` });
const downloaded = async (name) => {
  await until(`the download of ${name}`, async () => (await readdir(directory)).includes(name));
  return readFile(join(directory, name));
};
const failure = () => page.evaluate(`document.getElementById('loadError')?.textContent ?? ''`);

await start();
await until('both memory cards in the list', async () => (await items()).length === 2);
await key('F1', 112);
await until('the save state in the list', async () => (await items()).some((item) => item.startsWith('BIOS, quick save')));
await press('BIOS, quick save', 'Save');
await downloaded('BIOS.sstate0');
const savedAt = await cycles();
// Names that look like what the files are called: " - " between game and state, and a number for a second download.
const names = ['Foo - Bar -/a - b (1)', 'c=2D - d', 'e (2)', 'Foo/- f'];
await page.evaluate(`for (const name of ${JSON.stringify(names)}) {
  const path = Module.ccall('pcsxGetSaveStateDir', 'string', [], []) + '/' + name + '.sstate';
  FS.mkdirTree(path.slice(0, path.lastIndexOf('/')));
  FS.writeFile(path, name);
}`);
const label = (name) => name.replace('/', ', ') + ' (';
const listed = async () => { const all = await items(); return names.every((name) => all.some((item) => item.startsWith(label(name)))); };
await until('the states with a name in the list', listed);
for (const [i, name] of names.entries()) {
  await press(label(name), 'Save');
  await until(`the download of ${name}`, async () => (await readdir(directory)).filter((file) => file.endsWith('.sstate')).length === i + 1);
}

await press('Memory card 1', 'Save');
const card = await downloaded('memcard1.mcd');
if (card.length !== 131072 || card.toString('latin1', 0, 2) !== 'MC') await done(1, 'What was saved is not the memory card.');

// Something that isn't a card leaves the card as it is.
const cardFile = `FS.readFile(Module.ccall('pcsxGetMemoryCardPath', 'string', ['number'], [1]))`;
const blockFive = async () => (await page.evaluate(`Array.from(${cardFile}.subarray(5 * 8192, 5 * 8192 + 4))`)).join();
for (const [name, size] of [['short.mcd', 2], ['long.mcd', 1 << 20]]) {
  picked = [join(directory, name)];
  await writeFile(picked[0], Buffer.alloc(size, 5));
  await press('Memory card 1', 'Replace');
  await until(`the page to refuse ${name}`, async () => (await failure()).includes(name));
  if ((await blockFive()) === '5,5,5,5' || (await page.evaluate(`${cardFile}.length`)) !== 131072)
    await done(1, 'A bad file ended up on the memory card.');
}

picked = [join(directory, 'other.mcd')];
card.set([1, 2, 3, 4], 5 * 8192);
// With the header of a VGS card, which only the emulator takes off: it has this card, and wrote it out.
await writeFile(picked[0], Buffer.concat([Buffer.alloc(64), card]));
await press('Memory card 1', 'Replace');
await until('the other memory card', async () => (await blockFive()) === '1,2,3,4');
if (questions.length !== 1) await done(1, `Asked ${questions.length} times before replacing the card.`);

// The browser loses everything.
await page.send('Page.navigate', { url: 'about:blank' });
await sleep(1000);
await page.send('Storage.clearDataForOrigin', { origin: page.origin, storageTypes: 'all' });
await start();
await until('the list without the save state', async () => (await items()).length === 2);
if ((await blockFive()) === '1,2,3,4') await done(1, 'The browser still had the memory card.');
// With the names a browser gives a second download.
picked = [];
for (const file of (await readdir(directory)).filter((file) => /\.sstate0?$/.test(file))) {
  picked.push(join(directory, file.replace('.sstate', ' (1).sstate')));
  await rename(join(directory, file), picked.at(-1));
}
await page.send('Runtime.evaluate', { userGesture: true, expression: `document.getElementById('addStates').click()` });
await until('the save state back in the list', async () => (await items()).some((item) => item.startsWith('BIOS, quick save')));
await until('the states with a name back in the list', listed);
for (const name of names) {
  const text = await page.evaluate(`FS.readFile(Module.ccall('pcsxGetSaveStateDir', 'string', [], []) + '/' + ${JSON.stringify(name)} + '.sstate', { encoding: 'utf8' })`);
  if (text !== name) await done(1, `${text} came back as ${name}.`);
}
await until('the BIOS to run past the save state', async () => (await cycles()) > savedAt + 3e8);
const before = await cycles();
await key('F2', 113);
await until('the save state to load', async () => (await cycles()) < before);

// And a reload keeps it.
await start();
await until('the save state after a reload', async () => (await items()).some((item) => item.startsWith('BIOS, quick save')));
await done(0, 'Save states and memory cards leave the browser and come back.');
