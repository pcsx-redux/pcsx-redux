// Runs random programs on the interpreter alone, then with hot code compiled to WebAssembly, then with all code
// compiled before it runs, and compares the state of the machine after every frame.
//   node tests/wasm/cpus.mjs <bundle directory> [first seed] [last seed]
// Exits with 0 if there is no difference.
import { startChrome } from './page.mjs';
import { randomProgram } from './random-program.mjs';

const first = Number(process.argv[3] ?? 1), last = Number(process.argv[4] ?? 3);
const frames = 200, seconds = 300;
const names = ['pc', 'RAM', 'scratchpad', 'registers', 'COP0', 'hardware registers', 'i-cache', 'GTE'];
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
async function run(cpu, exe, atOnce) {
  await page.load([cpu, '-fastboot', '-dofile', '/setup.lua', '-loadexe', '/test.ps-exe', '-run'],
                  { '/setup.lua': setup, '/test.ps-exe': exe }, '', atOnce ? 'Module._pcsxCompileAtOnce()' : '');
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

// How many frames both have. Ends the test if one is different.
async function compare(name, interpreted, compiled) {
  let same = 0;
  const end = Math.min(...[interpreted, compiled].map(({ states }) => Math.max(...states.keys())));
  const begin = Math.max(...[interpreted, compiled].map(({ states }) => Math.min(...states.keys())));
  for (const [cycle, state] of interpreted.states) {
    if (cycle < begin || cycle > end) continue;
    const other = compiled.states.get(cycle);
    const different = other && names.filter((_, i) => state[i] !== other[i]);
    if (!other || different.length)
      await quit(1, `${name} differs at cycle ${cycle}, after ${same} equal frames: ${other ? different.join(', ') : 'the frame ends at another cycle'}.`);
    same++;
  }
  if (same < frames / 2) await quit(1, `${name}: only ${same} frames to compare.`);
  return same;
}

// The last seed once more, with jumps to misaligned addresses.
const runs = [];
for (let seed = first; seed <= last; seed++) runs.push([`Seed ${seed}`, randomProgram(seed)]);
runs.push([`Seed ${last}, misaligned jumps`, randomProgram(last, 60, true)]);
for (const [program, exe] of runs) {
  const interpreted = await run('-interpreter', exe);
  if (interpreted.blocks) await quit(1, `${program}: the interpreter ran compiled code.`);
  for (const atOnce of [false, true]) {
    const name = `${program}${atOnce ? ', compiled at once' : ''}`;
    const compiled = await run('-dynarec', exe, atOnce);
    const same = await compare(name, interpreted, compiled);
    if (!compiled.blocks) await quit(1, `${name}: no compiled code ran.`);
    console.log(`${name}: ${same} frames, no difference, ${compiled.blocks} blocks ran compiled.`);
  }
}
await quit(0, 'The CPUs agree.');
