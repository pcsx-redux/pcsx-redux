// Boots a staged browser build in headless Chrome and runs boot.lua in it.
//   node tests/wasm/boot.mjs <bundle directory> [seconds]
// Exits with 0 once the script reports success and the OpenBIOS kernel has printed its own line.
import { readFile } from 'node:fs/promises';
import { startTest } from './page.mjs';

const { page, quit } = await startTest();

let kernel = false, passed = false;
page.onLine = (line) => {
  if (!line.startsWith('gl3w NULL')) console.log('| ' + line);
  if (line.includes('WASM_BOOT_FAIL')) quit(1, 'The script failed.');
  if (line.includes('KERNEL SETUP!')) kernel = true;
  if (line.includes('WASM_BOOT_OK')) passed = true;
  if (kernel && passed) quit(0, 'Booted.');
};
await page.load(['-stdout', '-lua_stdout', '-run', '-dofile', '/boot.lua'],
                { '/boot.lua': await readFile(new URL('boot.lua', import.meta.url)) });
