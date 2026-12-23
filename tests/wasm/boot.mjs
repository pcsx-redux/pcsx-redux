// Boots a staged browser build in headless Chrome and runs boot.lua in it.
//   node tests/wasm/boot.mjs <bundle directory> [seconds]
// Needs Node 22 and Chrome, from $CHROME or as google-chrome. Exits with 0 once the script reports
// success and the OpenBIOS kernel has printed its own line.
import { spawn } from 'node:child_process';
import { createServer } from 'node:http';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { extname, join, normalize } from 'node:path';

const bundle = process.argv[2];
const seconds = Number(process.argv[3] ?? 300);
const types = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm' };
const script = await readFile(new URL('boot.lua', import.meta.url), 'utf8');
const args = ['-stdout', '-lua_stdout', '-run', '-dofile', '/boot.lua'];

const server = createServer(async (request, response) => {
  const path = normalize(new URL(request.url, 'http://localhost').pathname);
  const name = path === '/' ? '/index.html' : path;
  try {
    let data = await readFile(join(bundle, name));
    if (name === '/index.html') {
      // The arguments have to be there when the runtime script loads.
      const html = data.toString();
      const at = html.search(/<script[^>]*src="?pcsx-redux\.js/);
      if (at < 0) throw new Error('index.html does not load pcsx-redux.js');
      const inject = `Module.arguments = ${JSON.stringify(args)};
        Module.preRun.push(() => FS.writeFile('/boot.lua', ${JSON.stringify(script).replace(/</g, '\\u003c')}));`;
      data = html.slice(0, at) + '<script>' + inject + '</script>' + html.slice(at);
    }
    response.writeHead(200, {
      'Content-Type': types[extname(name)] ?? 'application/octet-stream',
      'Cross-Origin-Opener-Policy': 'same-origin',
      'Cross-Origin-Embedder-Policy': 'require-corp',
    });
    response.end(data);
  } catch (error) {
    if (name === '/index.html') console.error(error);
    response.writeHead(404).end();
  }
});
await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));

const profile = await mkdtemp(join(tmpdir(), 'wasm-boot-'));
const chrome = spawn(process.env.CHROME ?? 'google-chrome', [
  '--headless=new', '--no-sandbox', '--no-first-run', '--enable-unsafe-swiftshader', '--use-angle=swiftshader',
  // ImGui asserts on a window larger than the screen, which is 800x600 by default.
  '--screen-info={1600x1200}', '--window-size=1280,1024', '--remote-debugging-port=0', `--user-data-dir=${profile}`, 'about:blank',
], { stdio: ['ignore', 'ignore', 'pipe'] });

let timer;
const quit = async (code, message) => {
  clearTimeout(timer);
  console.log(message);
  const closed = new Promise((resolve) => chrome.once('exit', resolve));
  if (chrome.exitCode === null && chrome.kill()) await closed;
  server.close();
  server.closeAllConnections();
  await rm(profile, { recursive: true, force: true, maxRetries: 5 });
  process.exit(code);
};
timer = setTimeout(() => quit(1, `No result after ${seconds} seconds.`), seconds * 1000);
chrome.once('error', (error) => { console.error(error); process.exit(1); });

const browser = await new Promise((resolve) => {
  let text = '';
  chrome.stderr.on('data', (chunk) => {
    text += chunk;
    const found = text.match(/DevTools listening on ws:\/\/([^/]+)/);
    if (found) resolve(found[1]);
  });
});
let page;
while (!page) {
  // The page can show up after DevTools starts listening.
  page = (await (await fetch(`http://${browser}/json`)).json()).find((target) => target.type === 'page');
  if (!page) await new Promise((resolve) => setTimeout(resolve, 100));
}
const socket = new WebSocket(page.webSocketDebuggerUrl);
await new Promise((resolve) => { socket.onopen = resolve; });
let id = 0;
const send = (method, params = {}) => socket.send(JSON.stringify({ id: ++id, method, params }));

let kernel = false, passed = false;
socket.onmessage = ({ data }) => {
  const { method, params } = JSON.parse(data);
  if (method === 'Runtime.exceptionThrown') {
    const { text, exception } = params.exceptionDetails;
    quit(1, `Uncaught in the page: ${text} ${exception?.description ?? ''}`);
  }
  if (method !== 'Runtime.consoleAPICalled') return;
  const line = params.args.map((arg) => arg.value ?? arg.description ?? '').join(' ');
  if (!line.startsWith('gl3w NULL')) console.log('| ' + line);
  if (line.includes('WASM_BOOT_FAIL')) quit(1, 'The script failed.');
  if (/Aborted\(|RuntimeError/.test(line)) quit(1, 'The emulator aborted.');
  if (line.includes('KERNEL SETUP!')) kernel = true;
  if (line.includes('WASM_BOOT_OK')) passed = true;
  if (kernel && passed) quit(0, 'Booted.');
};
send('Runtime.enable');
send('Page.navigate', { url: `http://127.0.0.1:${server.address().port}/` });
