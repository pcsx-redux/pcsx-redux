// The page has to get SharedArrayBuffer from its service worker alone where the server doesn't send the
// headers for it, as GitHub Pages doesn't. Apple's browsers and Firefox on Android only know one of the two ways to
// ask for that, and Apple's may refuse memory that can grow to 4 GB.
//   node tests/wasm/isolation.mjs <bundle directory>
// Exits with 0 if the emulator starts for each browser.
import { readFile } from 'node:fs/promises';
import { join } from 'node:path';
import { sleep, startChrome } from './page.mjs';

const iPhone = 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Mobile/15E148 Safari/604.1';
const firefox = 'Mozilla/5.0 (Android 15; Mobile; rv:146.0) Gecko/146.0 Firefox/146.0';
const visits = {
  Chrome: {},
  'an iPhone': { agent: iPhone, lessMemory: true },
  'an iPhone that was here before': { agent: iPhone, lessMemory: true, returning: true },
  'Firefox on Android': { agent: firefox },
};
const seconds = 120;

for (const [name, { agent, lessMemory, returning }] of Object.entries(visits)) {
  const page = await startChrome(process.argv[2], { isolated: false, flags: agent ? [`--user-agent=${agent}`] : [] });
  let doing = 'loading the page';
  const quit = async (message) => {
    console.log(`${name}: ${message}`);
    await page.close();
    process.exit(1);
  };
  // A timer, because a page that hangs never answers.
  const timer = setTimeout(() => quit(`still ${doing} after ${seconds} seconds.`), seconds * 1000);
  // While the page isn't isolated the emulator dies in it, and then the page reloads itself.
  const onDeath = quit;
  page.onDeath = (why) => { if (/^Chrome/.test(why)) quit(why); };
  const evaluate = (expression) => page.evaluate(expression).catch(() => undefined);
  const until = async (what, expression) => {
    doing = what;
    for (;;) {
      const value = await evaluate(expression);
      if (value) return value;
      await sleep(500);
    }
  };
  if (lessMemory) {
    await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `{
      const Memory = WebAssembly.Memory;
      WebAssembly.Memory = function(descriptor) {
        if (descriptor.maximum > 0x8000) throw new RangeError('Out of memory');
        return new Memory(descriptor);
      };
      WebAssembly.Memory.prototype = Memory.prototype;
    }` });
  }
  if (returning) {
    // Chrome isolates with the policy the old worker asked for, so this one asks for something it doesn't know.
    const worker = (await readFile(join(process.argv[2], 'enable-threads.js'))).toString();
    await page.load([], { '/enable-threads.js': worker.replaceAll('"require-corp"', '"something-else"') });
    await until('waiting for the old service worker', `!!navigator.serviceWorker.controller && !crossOriginIsolated`);
    await sleep(3000);
  }
  await page.load([], {});
  await until('waiting to be isolated', 'crossOriginIsolated');
  page.onDeath = onDeath;
  await until('waiting for the emulator', '!!globalThis.emulatorStarted');
  await evaluate(`fetch('favicon.ico').then((r) => { globalThis.policy = r.headers.get('Cross-Origin-Embedder-Policy') ?? 'nothing'; }), 0`);
  const policy = await until('asking the service worker for a file', 'globalThis.policy');
  // Chrome takes both, so a page that is isolated here isn't yet one that would be on the other browser.
  const expected = agent ? 'require-corp' : 'credentialless';
  if (policy !== expected) await quit(`the service worker asks for ${policy} instead of ${expected}.`);
  clearTimeout(timer);
  console.log(`${name}: isolated with ${policy}, and the emulator started.`);
  await page.close();
}
process.exit(0);
