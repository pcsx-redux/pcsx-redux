// Serves a staged browser build and opens it in headless Chrome, for the tests next to this file.
// Needs Node 22 and Chrome, from $CHROME or as google-chrome.
import { spawn } from 'node:child_process';
import { existsSync, rmSync } from 'node:fs';
import { createServer } from 'node:http';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { extname, join, normalize } from 'node:path';

const types = { '.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm', '.webmanifest': 'application/manifest+json',
  '.png': 'image/png' };

export const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// A PS-X EXE of these instructions, at 80010000h.
export function program(code) {
  const exe = new DataView(new ArrayBuffer(4096));
  [...'PS-X EXE'].forEach((c, i) => exe.setUint8(i, c.charCodeAt(0)));
  exe.setUint32(0x10, 0x80010000, true);
  exe.setUint32(0x18, 0x80010000, true);
  exe.setUint32(0x1c, 2048, true);
  exe.setUint32(0x30, 0x801ff000, true);
  code.forEach((word, i) => exe.setUint32(2048 + 4 * i, word, true));
  return new Uint8Array(exe.buffer);
}

// Starts Chrome for a test called with a bundle directory and how many seconds it may take. quit() ends the
// test, which also happens when the time is up or the page dies.
export async function startTest() {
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
  return { page, quit };
}

// isolated is false for a server that doesn't isolate the page, like GitHub Pages, and flags are more for
// Chrome's command line.
export async function startChrome(bundle, { isolated = true, flags = [] } = {}) {
  // What the next page load starts the emulator with: its command line, unless the address says that,
  // files by path, which are also on the server, and a script to run once the emulator is there.
  let next = { args: [], files: {} };

  const server = createServer(async (request, response) => {
    const path = normalize(new URL(request.url, 'http://localhost').pathname);
    const name = path === '/' ? '/index.html' : path;
    try {
      let data = next.files[name] ?? await readFile(join(bundle, name));
      if (name === '/index.html') {
        // The arguments have to be there when the runtime script loads.
        const html = data.toString();
        const at = html.search(/<script[^>]*src="?pcsx-redux\.js/);
        if (at < 0) throw new Error('index.html does not load pcsx-redux.js');
        const files = Object.entries(next.files).map(([file, contents]) => [file, Buffer.from(contents).toString('base64')]);
        const inject = `${next.args ? `Module.arguments = ${JSON.stringify(next.args)};` : ''}
          Module.preRun.push(() => { for (const [file, contents] of ${JSON.stringify(files)})
            FS.writeFile(file, Uint8Array.from(atob(contents), (c) => c.charCodeAt(0))); });
          Module.postRun.push(() => { ${next.script ?? ''}; globalThis.emulatorStarted = true; });`;
        data = html.slice(0, at) + '<script>' + inject + '</script>' + html.slice(at);
      }
      response.writeHead(200, {
        'Content-Type': types[extname(name)] ?? 'application/octet-stream',
        ...(isolated && { 'Cross-Origin-Opener-Policy': 'same-origin', 'Cross-Origin-Embedder-Policy': 'require-corp' }),
      });
      response.end(data);
    } catch (error) {
      if (name === '/index.html') console.error(error);
      response.writeHead(404).end();
    }
  });
  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));

  const profile = await mkdtemp(join(tmpdir(), 'wasm-test-'));
  const chrome = spawn(process.env.CHROME ?? 'google-chrome', [
    '--headless=new', '--no-sandbox', '--no-first-run', '--enable-unsafe-swiftshader', '--use-angle=swiftshader',
    // ImGui asserts on a window larger than the screen, which is 800x600 by default.
    '--screen-info={1600x1200}', '--window-size=1280,1024', '--remote-debugging-port=0', `--user-data-dir=${profile}`, ...flags, 'about:blank',
  ], { stdio: ['ignore', 'ignore', 'pipe'] });
  // However this process ends, Chrome ends with it.
  process.once('exit', () => {
    if (!existsSync(profile)) return;
    chrome.kill('SIGKILL');
    // Its other processes write there until they notice.
    Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, 500);
    rmSync(profile, { recursive: true, force: true, maxRetries: 5 });
  });
  // A signal can come twice: timeout sends one to the process and one to its group.
  for (const signal of ['SIGINT', 'SIGTERM', 'SIGHUP']) process.on(signal, () => process.exit(1));
  const removeProfile = () => rm(profile, { recursive: true, force: true, maxRetries: 5 });
  const fail = async (why) => {
    lost = () => {};
    console.error(why);
    // Not there if it never started.
    if (chrome.pid && chrome.exitCode === null && chrome.signalCode === null) {
      const closed = new Promise((resolve) => chrome.once('exit', resolve));
      chrome.kill('SIGKILL');
      await closed;
    }
    await removeProfile();
    process.exit(1);
  };
  chrome.once('error', fail);
  // Until there is a page to report to, nothing waits longer than this for Chrome.
  let lost = fail;
  const startup = setTimeout(() => lost('Chrome did not start within 60 seconds.'), 60000);
  chrome.once('exit', () => lost('Chrome exited.'));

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
  const replies = new Map();
  const send = (method, params = {}) => new Promise((resolve) => {
    replies.set(++id, resolve);
    socket.send(JSON.stringify({ id, method, params }));
  });

  const self = {
    // Called with each line the page logs, and with what went wrong if the page or the emulator died.
    onLine: () => {},
    onDeath: () => {},
    // Called with every other DevTools event and what comes with it.
    onEvent: () => {},
    async load(args, files, query = '', script = '') {
      next = { args, files, script };
      await send('Page.navigate', { url: `http://127.0.0.1:${server.address().port}/${query}` });
    },
    // Where the pages are.
    origin: `http://127.0.0.1:${server.address().port}`,
    // A DevTools command, for what the methods here don't cover.
    send,
    // The value of an expression in the page.
    async evaluate(expression) {
      const { result, exceptionDetails } = await send('Runtime.evaluate', { expression, returnByValue: true });
      if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
      return result.value;
    },
    async close() {
      lost = () => {};
      const closed = new Promise((resolve) => chrome.once('exit', resolve));
      if (chrome.exitCode === null && chrome.kill()) await closed;
      server.close();
      server.closeAllConnections();
      await removeProfile();
    },
  };
  socket.onmessage = ({ data }) => {
    const { id, result, method, params } = JSON.parse(data);
    if (id) {
      replies.get(id)?.(result ?? {});
      replies.delete(id);
    } else if (method === 'Runtime.exceptionThrown') {
      const { text, exception } = params.exceptionDetails;
      self.onDeath(`Uncaught in the page: ${text} ${exception?.description ?? ''}`);
    } else if (method === 'Runtime.consoleAPICalled') {
      const line = params.args.map((arg) => arg.value ?? arg.description ?? '').join(' ');
      self.onLine(line);
      if (/Aborted\(|RuntimeError/.test(line)) self.onDeath('The emulator aborted.');
    } else {
      self.onEvent(method, params);
    }
  };
  await send('Runtime.enable');
  await send('Page.enable');
  clearTimeout(startup);
  // Replies that were still due never come.
  lost = (why) => self.onDeath(why);
  socket.onclose = () => lost('Chrome closed the connection.');
  return self;
}
