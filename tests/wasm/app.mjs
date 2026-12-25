// Checks that a staged browser build can be installed as an app, and what it does with links and files it is
// opened with then: nothing takes the place of a running program without asking.
//   node tests/wasm/app.mjs <bundle directory>
// Exits with 0 if all is well.
import { program, sleep, startChrome } from './page.mjs';

const seconds = 240;
const page = await startChrome(process.argv[2]);
let doing = 'loading the page';
const quit = async (code, message) => {
  console.log(message);
  await page.close();
  process.exit(code);
};
setTimeout(() => quit(1, `Still ${doing} after ${seconds} seconds.`), seconds * 1000).unref();
page.onDeath = (why) => quit(1, why);
const until = async (what, ready) => {
  doing = what;
  while (!await ready()) await sleep(250);
};
const check = async (what, right) => { if (!right) await quit(1, `Wrong: ${what}.`); };

// Chrome only has a launch queue in an installed app, so the test is the one that launches.
await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `
  Object.defineProperty(window, 'launchQueue', { value: { setConsumer: (consumer) => { window.launch = consumer; } } });
  window.asked = [];
  window.confirm = (question) => { asked.push(question); return !!window.answer; };` });

const spin = program([0x08004000, 0]);
const files = { '/spin.ps-exe': spin, '/other.ps-exe': spin };

const started = () => page.evaluate('!!globalThis.emulatorStarted && !!window.launch && !!window.pcsxReady').catch(() => false);
const running = () => page.evaluate(`!!Module.ccall('pcsxIsRunning', 'number', [], []) && Module.ccall('pcsxGetCycles', 'number', [], []) > 1e6`);
const where = () => page.evaluate('location.search').catch(() => undefined);
const open = (address) => page.evaluate(`launch({ targetURL: new URL(${JSON.stringify(address)}, location.href).href, files: [] })`);
const openFile = (name, contents) => page.evaluate(`launch({ targetURL: location.origin + '/', files: [{
  getFile: async () => new File([Uint8Array.from(${JSON.stringify([...contents])})], ${JSON.stringify(name)}) }] })`);
const asked = () => page.evaluate('asked.splice(0)');

await page.load(null, files);
await until('starting', started);

const { errors, data } = await page.send('Page.getAppManifest');
await check(`the manifest, ${JSON.stringify(errors)}`, data && !errors.length);
const { installabilityErrors } = await page.send('Page.getInstallabilityErrors');
await check(`installable, ${JSON.stringify(installabilityErrors)}`, !installabilityErrors.length);
const manifest = JSON.parse(data);
const icons = await page.send('Runtime.evaluate', { awaitPromise: true, returnByValue: true, expression: `Promise.all(${JSON.stringify(manifest.icons)}.map(async ({ src, sizes }) => {
  const picture = await createImageBitmap(await (await fetch(src)).blob());
  return picture.width + 'x' + picture.height === sizes;
})).then((all) => all.every((right) => right))` });
await check('its icons are there', icons.result?.value === true);

const origin = await page.evaluate('location.origin');

// A file that takes a while to read, and something started meanwhile.
await page.evaluate(`launch({ targetURL: location.origin + '/', files: [{ getFile: async () => {
  const file = new File([new Uint8Array(4096)], 'slow.ps-exe');
  file.arrayBuffer = () => new Promise((resolve) => { window.read = () => resolve(new ArrayBuffer(4096)); });
  return file;
} }] })`);
await until('starting to read a file', () => page.evaluate('!!window.read'));
await check('nothing to ask while nothing runs', !(await asked()).length);
await page.evaluate(`Module.ccall('pcsxResume', null, [], [])`);
await until('starting the BIOS', running);
await page.evaluate('read()');
await until('asking when the file is read', async () => /slow\.ps-exe/.test((await asked()).join()));
await sleep(500);
await check('that file stays closed', await running() && !await page.evaluate(`FS.analyzePath('/tmp/load/0/slow.ps-exe').exists`));
await page.load(null, files);
await until('starting again', started);

// Nothing runs yet, so a link just opens.
await open('/?exe=spin.ps-exe');
await until('opening a link', async () => await where() === '?exe=spin.ps-exe' && await started() && await running());
await check('nothing to ask for the first program', !(await asked()).length);

await open('/');
await open('/?exe=spin.ps-exe');
await sleep(500);
await check('its icon and its own link only bring it to the front', !(await asked()).length && await running());

await open('/?exe=other.ps-exe');
await sleep(1000);
await check('it asks before another link, and says where it is from', new RegExp(`${origin}/other\\.ps-exe`).test((await asked()).join()));
await check('no leaves the program alone', await where() === '?exe=spin.ps-exe' && await running());
await openFile('file.ps-exe', files['/spin.ps-exe']);
await sleep(500);
await check('it asks before a file', /file\.ps-exe/.test((await asked()).join()));
await check('the file stays closed', !await page.evaluate(`FS.analyzePath('/tmp/load').exists`));

await page.evaluate('window.answer = true');
await openFile('disc.cue', new TextEncoder().encode('FILE "disc <b>track.bin" BINARY\r\n  TRACK 01 MODE2/2352\r\n'));
await until('missing the track of a cue sheet', () => page.evaluate(`/disc <b>track\\.bin/.test(document.getElementById('loadError')?.textContent)`));
await openFile('file.ps-exe', files['/spin.ps-exe']);
await until('opening a file', () => page.evaluate(`FS.analyzePath('/tmp/load/1/file.ps-exe').exists && !document.getElementById('loadError')`));
await page.evaluate(`launch({ targetURL: location.origin + '/', files: [{ getFile: async () => { throw new Error('it is gone'); } }] })`);
await until('reporting a file that is gone', () => page.evaluate(`/it is gone/.test(document.getElementById('loadError')?.textContent)`));
await page.evaluate('window.sameWindow = true');
await open('/?exe=spin.ps-exe');
await until('going back to the program in the address', async () => await started() && !await page.evaluate('!!window.sameWindow') && await running());
await page.evaluate('window.answer = true');
await open('/?exe=other.ps-exe');
await until('opening another link', async () => await where() === '?exe=other.ps-exe' && await started() && await running());
await quit(0, 'It can be installed, and asks before it replaces a program.');
