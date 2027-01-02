// Runs the test programs of src/mips/tests in a staged browser build, with hot code compiled to WebAssembly, then
// with all code compiled before it runs: most of what they test runs once, and would stay with the interpreter.
//   node tests/wasm/guest.mjs <bundle directory> <directory with the .ps-exe files> [names...]
// Exits with 0 if every test passes.
import { readFile } from 'node:fs/promises';
import { join } from 'node:path';
import { startChrome } from './page.mjs';

const programs = process.argv.length > 4 ? process.argv.slice(4) : [
  'cop-branch', 'cpu', 'dcache', 'irq-branch-slot', 'irq-loop', 'isc-const', 'lwl-cases', 'gte', 'gte-write-to-use', 'libc',
  'memcpy', 'memset', 'timers',
  // For the software GPU, which draws on a thread of its own.
  'gpu-async-stress', 'gpu-vram-move',
];
const seconds = 180;

const page = await startChrome(process.argv[2]);
const quit = async (code, message) => {
  console.log(message);
  await page.close();
  process.exit(code);
};
process.once('uncaughtException', (error) => quit(1, error.stack ?? String(error)));

// What the interpreter did, as the opcodes and how often, most of it first.
const describe = (interpreted) => interpreted.map((count, op) => [op < 64 ? `op ${op.toString(16)}` : `funct ${(op - 64).toString(16)}`, count])
  .filter(([, count]) => count).sort((a, b) => b[1] - a[1]).map(([name, count]) => `${name}: ${count}`).join(', ');

async function run(name, atOnce) {
  const lines = [];
  const what = `${name}${atOnce ? ', compiled at once' : ''}`;
  const failed = async (why) => quit(1, `${lines.join('\n')}\n${what}: ${why}`);
  const done = new Promise((resolve) => {
    page.onLine = (line) => {
      lines.push(line);
      // The line the test framework ends with.
      const found = line.replace(/\x1b\[\d*m/g, '').match(/Synthesis: (\w+) Tests: (\d+) \| Passing: (\d+) \| Failing: (\d+)/);
      if (found) resolve(found.slice(1));
      // gte-write-to-use has its own.
      const coarse = line.match(/^GWU-COARSE-(\w+) mismatches=(\d+)/);
      if (coarse) resolve([coarse[1] === 'PASS' ? 'SUCCESS' : coarse[1], '1', coarse[2] === '0' ? '1' : '0', coarse[2]]);
    };
  });
  page.onDeath = failed;
  const timer = setTimeout(() => failed(`not done after ${seconds} seconds.`), seconds * 1000);
  await page.load(['-dynarec', '-softgputhreaded', '-fastboot', '-stdout', '-testmode', '-loadexe', '/test.ps-exe', '-run'],
                  { '/test.ps-exe': await readFile(join(process.argv[3], `${name}.ps-exe`)) }, '',
                  atOnce ? 'Module._pcsxCompileAtOnce()' : '');
  const [result, tests, passing, failing] = await done;
  clearTimeout(timer);
  const [blocks, interpreted] = await page.evaluate(
    `[Module._pcsxAllBlocksRun(), Array.from(HEAPU32.subarray(Module._pcsxInterpretedCode() >>> 2, (Module._pcsxInterpretedCode() >>> 2) + 128))]`);
  if (result !== 'SUCCESS' || failing !== '0' || passing === '0') await failed(`${failing} of ${tests} tests fail.`);
  if (!blocks) await failed('no compiled code ran.');
  // Loads and what belongs to the GTE have to be there, or this compared less than it says.
  // cop-branch is about branches on the GTE, which stay with the interpreter.
  // OpenBIOS looks for a cartridge's two boot hooks with one lbu each, and what is outside of RAM and the hardware
  // registers is always the interpreter's.
  const missed = atOnce && [0x12, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x32, 0x3a]
    .filter((op) => interpreted[op] > (op === 0x24 ? 2 : 0) && !(op === 0x12 && name === 'cop-branch'));
  if (missed && missed.length) await failed(`the interpreter ran some of it: ${describe(interpreted)}`);
  console.log(`${what}: ${passing} of ${tests} tests pass, ${blocks} blocks ran compiled.${atOnce ? ` Interpreted: ${describe(interpreted)}` : ''}`);
}

for (const name of programs) {
  await run(name, false);
  await run(name, true);
}
await quit(0, 'Every test passes.');
