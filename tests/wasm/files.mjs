// Has a script in a staged browser build ask for files and save one, with the browser's own dialogs and downloads.
//   node tests/wasm/files.mjs <bundle directory> [seconds]
// Exits with 0 if the script reads what was picked, and the download is what it wrote.
import { mkdtemp, readFile, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { sleep, startTest } from './page.mjs';

const { page, quit } = await startTest();
const directory = await mkdtemp(join(tmpdir(), 'wasm-files-'));
const done = async (code, message) => {
  await rm(directory, { recursive: true, force: true });
  await quit(code, message);
};

const lines = [];
page.onLine = (line) => lines.push(...line.split('\n').map((text) => text.trim()));
const said = async (text) => {
  while (!lines.includes(text)) await sleep(100);
};

const picked = [join(directory, 'one.txt'), join(directory, 'two.txt')];
await writeFile(picked[0], 'The first one here. And more of it.');
await writeFile(picked[1], 'The second one here. And more of it.');
let choosers = 0;
page.onEvent = (method, { backendNodeId }) => {
  if (method !== 'Page.fileChooserOpened') return;
  choosers++;
  page.send('DOM.setFileInputFiles', { backendNodeId, files: picked });
};
await page.send('Page.setInterceptFileChooserDialog', { enabled: true });
await page.send('Browser.setDownloadBehavior', { behavior: 'allow', downloadPath: directory });

await page.load(['-stdout', '-lua_stdout', '-dofile', '/files.lua'], { '/files.lua': await readFile(new URL('files.lua', import.meta.url)) });
await said('READY');
await sleep(1000);

// The browser only opens a dialog for a click that somebody made.
const click = async (across) => {
  const { x, y } = await page.evaluate(`(() => {
    const canvas = document.getElementById('canvas');
    canvas.scrollIntoView();
    const { x, y, width, height } = canvas.getBoundingClientRect();
    return { x: x + width * ${across}, y: y + height * 0.3 };
  })()`);
  for (const type of ['mouseMoved', 'mousePressed', 'mouseReleased']) {
    await page.send('Input.dispatchMouseEvent', { type, x, y, button: type === 'mouseMoved' ? 'none' : 'left', clickCount: 1 });
    await sleep(200);
  }
};

await click(0.2);
await said('PICKED 2');
for (const line of ['PICKED one.txt The first one here. ', 'PICKED two.txt The second one here.'])
  if (!lines.includes(line.trim())) await done(1, `The script did not read a file right: ${lines.filter((l) => l.startsWith('PICKED')).join(', ')}`);
if (choosers !== 1) await done(1, `${choosers} dialogs were opened.`);
console.log('The script reads the files that were picked.');

await click(0.7);
await said('SAVED');
const line = 'What the emulator writes, the browser downloads.\n';
const wanted = line.repeat(Math.floor(20000000 / line.length));
const download = join(directory, 'written.txt');
while (!(await readdir(directory)).includes('written.txt')) await sleep(100);
if ((await readFile(download, 'utf8')) !== wanted) await done(1, 'The download is not what the script wrote.');
console.log('What the script writes is downloaded.');

// The page keeps none of that in its memory.
const kept = await page.evaluate(`(() => {
  const walk = (node) => FS.isDir(node.mode) ? Object.values(node.contents).reduce((sum, n) => sum + walk(n), 0) : node.contents.length;
  return walk(FS.lookupPath('/tmp/save').node);
})()`);
if (kept) await done(1, `The page has ${kept} bytes of the download in memory.`);

// The link that stays.
await rm(download);
await page.send('Runtime.evaluate', { expression: `document.querySelector('#downloads a').click()`, userGesture: true });
while (!(await readdir(directory)).some((name) => /^written.*txt$/.test(name))) await sleep(100);
await done(0, 'And can be saved again.');
