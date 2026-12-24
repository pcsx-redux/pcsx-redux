// Runs random programs on the interpreter alone, then with hot code compiled to WebAssembly, and
// compares the state of the machine after every frame.
//   node tests/wasm/cpus.mjs <bundle directory> [first seed] [last seed]
// Exits with 0 if there is no difference.
import { startChrome } from './page.mjs';
import { randomProgram } from './random-program.mjs';

const first = Number(process.argv[3] ?? 1), last = Number(process.argv[4] ?? 3);
const frames = 200, seconds = 300;
const names = ['pc', 'RAM', 'scratchpad', 'registers', 'COP0', 'hardware registers', 'call stacks', 'i-cache'];
// A program that faults would otherwise pause the emulator.
const setup = 'PCSX.settings.emulator.Debug.FirstChanceException = 0';

const page = await startChrome(process.argv[2]);
const quit = async (code, message) => {
  console.log(message);
  await page.close();
  process.exit(code);
};
page.onDeath = (why) => quit(1, why);
process.once('uncaughtException', (error) => quit(1, error.stack ?? String(error)));

// The states of one run by cycle count, and how many blocks ran as compiled code while they were recorded.
async function run(cpu, exe) {
  await page.load([cpu, '-fastboot', '-dofile', '/setup.lua', '-loadexe', '/test.ps-exe', '-run'],
                  { '/setup.lua': setup, '/test.ps-exe': exe });
  let started = false, text = '';
  // A timer, because a page that hangs never answers.
  const timer = setTimeout(
    () => quit(1, `Only ${text.split('\n').length - 1} of ${frames} frames after ${seconds} seconds with ${cpu}.`), seconds * 1000);
  for (;;) {
    await new Promise((resolve) => setTimeout(resolve, 500));
    if (!started) {
      started = await page.evaluate(`!!globalThis.emulatorStarted && (Module.ccall('pcsxRecordStates', null, ['number'], [${frames}]), true)`);
      continue;
    }
    text = await page.evaluate(`Module.ccall('pcsxRecordedStates', 'string', [], [])`);
    const lines = text.split('\n').slice(0, -1);
    if (lines.length < frames) continue;
    const blocks = await page.evaluate(`Module.ccall('pcsxCompiledBlocksRun', 'number', [], [])`);
    clearTimeout(timer);
    return { blocks, states: new Map(lines.map((line) => { const [cycle, ...rest] = line.split(' '); return [Number(cycle), rest]; })) };
  }
}

for (let seed = first; seed <= last; seed++) {
  const exe = randomProgram(seed);
  const interpreted = await run('-interpreter', exe), compiled = await run('-dynarec', exe);
  let same = 0;
  const end = Math.min(...[interpreted, compiled].map(({ states }) => Math.max(...states.keys())));
  const begin = Math.max(...[interpreted, compiled].map(({ states }) => Math.min(...states.keys())));
  for (const [cycle, state] of interpreted.states) {
    if (cycle < begin || cycle > end) continue;
    const other = compiled.states.get(cycle);
    const different = other && names.filter((_, i) => state[i] !== other[i]);
    if (!other || different.length)
      await quit(1, `Seed ${seed} differs at cycle ${cycle}, after ${same} equal frames: ${other ? different.join(', ') : 'the frame ends at another cycle'}.`);
    same++;
  }
  if (same < frames / 2) await quit(1, `Seed ${seed}: only ${same} frames to compare.`);
  if (interpreted.blocks) await quit(1, `Seed ${seed}: the interpreter ran compiled code.`);
  if (!compiled.blocks) await quit(1, `Seed ${seed}: no compiled code ran.`);
  console.log(`Seed ${seed}: ${same} frames, no difference, ${compiled.blocks} blocks ran compiled.`);
}
await quit(0, 'The CPUs agree.');
