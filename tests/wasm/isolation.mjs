// The page has to get SharedArrayBuffer from its service worker alone where the server doesn't send the
// headers for it, as GitHub Pages doesn't. Apple's browsers only know one of the two ways to ask for that,
// and may refuse memory that can grow to 4 GB.
//   node tests/wasm/isolation.mjs <bundle directory>
// Exits with 0 if the emulator starts for each browser.
import { startChrome } from './page.mjs';

const agents = {
  Chrome: null,
  'an iPhone': 'Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Mobile/15E148 Safari/604.1',
};
const seconds = 120;

for (const [name, agent] of Object.entries(agents)) {
  const page = await startChrome(process.argv[2], { isolated: false, flags: agent ? [`--user-agent=${agent}`] : [] });
  const quit = async (message) => {
    console.log(`${name}: ${message}`);
    await page.close();
    process.exit(1);
  };
  page.onDeath = quit;
  if (agent) {
    await page.send('Page.addScriptToEvaluateOnNewDocument', { source: `{
      const Memory = WebAssembly.Memory;
      WebAssembly.Memory = function(descriptor) {
        if (descriptor.maximum > 0x8000) throw new RangeError('Out of memory');
        return new Memory(descriptor);
      };
      WebAssembly.Memory.prototype = Memory.prototype;
    }` });
  }
  // The first load is without isolation: the emulator dies in it, and the page reloads itself.
  const { onDeath } = page;
  page.onDeath = () => {};
  await page.load([], {});
  const deadline = Date.now() + seconds * 1000;
  const state = () => page.evaluate(`({ isolated: crossOriginIsolated, started: !!globalThis.emulatorStarted })`).catch(() => ({}));
  let now = {};
  while (!now.started) {
    if (Date.now() > deadline) await quit(`the emulator didn't start, and the page is ${now.isolated ? '' : 'not '}isolated.`);
    await new Promise((resolve) => setTimeout(resolve, 500));
    now = await state();
    if (now.isolated) page.onDeath = onDeath;
  }
  const policy = await page.evaluate(`fetch('favicon.ico').then((r) => globalThis.policy = r.headers.get('Cross-Origin-Embedder-Policy')), 0`)
    .then(() => new Promise((resolve) => setTimeout(resolve, 1000))).then(() => page.evaluate('globalThis.policy'));
  // Chrome takes both, so a page that is isolated here isn't yet one that would be on the other browser.
  const expected = agent ? 'require-corp' : 'credentialless';
  if (policy !== expected) await quit(`the service worker asks for ${policy} instead of ${expected}.`);
  console.log(`${name}: isolated with ${policy}, and the emulator started.`);
  await page.close();
}
process.exit(0);
