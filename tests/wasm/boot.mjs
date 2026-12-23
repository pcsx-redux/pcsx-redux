// Boots a staged browser build in headless Chrome and runs boot.lua in it.
//   node tests/wasm/boot.mjs <bundle directory> [seconds]
// Exits with 0 once the script reports success and the OpenBIOS kernel has printed its own line.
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
timer = setTimeout(() => quit(1, `No result after ${seconds} seconds.`), seconds * 1000);

let kernel = false, passed = false;
page.onDeath = (why) => quit(1, why);
page.onLine = (line) => {
  if (!line.startsWith('gl3w NULL')) console.log('| ' + line);
  if (line.includes('WASM_BOOT_FAIL')) quit(1, 'The script failed.');
  if (line.includes('KERNEL SETUP!')) kernel = true;
  if (line.includes('WASM_BOOT_OK')) passed = true;
  if (kernel && passed) quit(0, 'Booted.');
};
await page.load(['-stdout', '-lua_stdout', '-run', '-dofile', '/boot.lua'],
                { '/boot.lua': await readFile(new URL('boot.lua', import.meta.url)) });
