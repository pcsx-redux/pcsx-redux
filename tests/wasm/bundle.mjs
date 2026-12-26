// Boots a program and its PCdrv directory out of a zip, the way bundle= and pcdrv= in the address do, on a
// staged browser build. The program stops the emulator once it has read its file from there and seen that it
// can't create one.
//   node tests/wasm/bundle.mjs <bundle directory> [seconds]
// Exits with 0 if all of it works, and if what can't work says so.
import { deflateRawSync } from 'node:zlib';
import { program, sleep, startTest } from './page.mjs';

const { page, quit } = await startTest();

const zip = (files, deflate = true) => {
  const locals = [], directory = [];
  let at = 0;
  for (const [name, contents] of Object.entries(files)) {
    const data = deflate ? deflateRawSync(contents) : Buffer.from(contents);
    const header = Buffer.alloc(26);
    header.writeUInt16LE(20, 0);
    header.writeUInt16LE(deflate ? 8 : 0, 4);
    header.writeUInt32LE(data.length, 14);
    header.writeUInt32LE(contents.length, 18);
    header.writeUInt16LE(name.length, 22);
    const local = Buffer.concat([Buffer.from('PK\x03\x04'), header, Buffer.from(name), data]);
    const entry = Buffer.concat([Buffer.from('PK\x01\x02\x14\x00'), header, Buffer.alloc(14), Buffer.from(name)]);
    entry.writeUInt32LE(at, 42);
    locals.push(local);
    directory.push(entry);
    at += local.length;
  }
  const end = Buffer.alloc(22);
  end.write('PK\x05\x06');
  end.writeUInt16LE(directory.length, 8);
  end.writeUInt16LE(directory.length, 10);
  end.writeUInt32LE(Buffer.concat(directory).length, 12);
  end.writeUInt32LE(at, 16);
  return Buffer.concat([...locals, ...directory, end]);
};

const zero = 0, v0 = 2, v1 = 3, a0 = 4, a1 = 5, a2 = 6, a3 = 7, t0 = 8, t1 = 9, t2 = 10;
const immediate = (op, rt, rs, value) => ((op << 26) | (rs << 21) | (rt << 16) | (value & 0xffff)) >>> 0;
const lui = (rt, value) => immediate(0x0f, rt, 0, value), addiu = (rt, rs, value) => immediate(0x09, rt, rs, value);
const lw = (rt, offset, base) => immediate(0x23, rt, base, offset), sb = (rt, offset, base) => immediate(0x28, rt, base, offset);
const move = (rd, rs) => ((rs << 21) | (rd << 11) | 0x21) >>> 0;
const pcdrv = (call) => ((0x100 + call) << 6) | 0x0d;
const name = 0x400, wanted = 0x500, buffer = 0x600;
const code = [];
// What isn't as it should be ends in an endless loop.
const same = (a, b) => code.push(immediate(0x04, a, b, 2), 0, 0x1000ffff, 0);
code.push(lui(t0, 0x8001), pcdrv(1));
code.push(addiu(a0, t0, name), move(a2, zero), pcdrv(2), addiu(t1, zero, -1));
same(v0, t1);
code.push(addiu(a0, t0, name), move(a2, zero), pcdrv(3));
same(v0, zero);
code.push(move(a1, v1), addiu(a2, zero, 4), addiu(a3, t0, buffer), pcdrv(5));
same(v0, zero);
code.push(lw(t1, buffer, t0), lw(t2, wanted, t0), 0);
same(t1, t2);
code.push(lui(t1, 0x1f80), sb(zero, 0x2081, t1), 0x1000ffff, 0);
const exe = program(code);
exe.set(Buffer.from('data/file.txt\0'), 2048 + name);
exe.set(Buffer.from('zip!'), 2048 + wanted);

const files = {
  '/one.zip': zip({ 'game.ps-exe': exe, 'data/file.txt': 'zip!' }),
  '/stored.zip': zip({ 'game.ps-exe': exe, 'data/file.txt': 'zip!' }, false),
  '/two.zip': zip({ 'a.ps-exe': exe, 'b.exe': exe, 'more/c.ps-exe': exe, 'data/file.txt': 'zip!' }),
  // Only one of these is a program that can be started.
  '/odd.zip': zip({ './game.ps-exe': exe, 'x\nfalse.exe': exe, 'data/file.txt': 'zip!' }),
  '/data.zip': zip({ 'data/file.txt': 'zip!' }),
  '/not.zip': 'This is no zip file, and it says so.',
  '/game.ps-exe': exe,
};
const note = (id) => page.evaluate(`document.getElementById('${id}')?.textContent ?? ''`);
for (const [query, error] of [
  ['?bundle=/one.zip&fastboot'], ['?bundle=/stored.zip&fastboot'], ['?bundle=/two.zip&boot=more/c.ps-exe&fastboot'],
  ['?exe=/game.ps-exe&pcdrv=/data.zip&fastboot'], ['?bundle=/odd.zip&fastboot'], ['?bundle=/odd.zip&boot=game.ps-exe&fastboot'],
  ['?bundle=/two.zip', 'The bundle /two.zip needs a boot= parameter: it has a.ps-exe, b.exe at its root.'],
  ['?bundle=/data.zip', 'The bundle /data.zip needs a boot= parameter: it has no .ps-exe, .exe or .cue at its root.'],
  ['?bundle=/one.zip&boot=other.exe', 'The bundle /one.zip has no other.exe.'],
  ['?bundle=/not.zip', 'not a zip file'], ['?exe=/game.ps-exe&pcdrv=/not.zip', 'not a zip file'],
]) {
  await page.load(null, files, query);
  await sleep(500);
  while (!(await page.evaluate('!!globalThis.emulatorStarted'))) await sleep(200);
  const got = await note('bootError');
  if (got !== (error ?? '')) await quit(1, `${query}: said "${got}".`);
  if (!error) {
    if (!(await note('bootFrom'))) await quit(1, `${query}: doesn't say what it loaded.`);
    for (let tries = 0; await page.evaluate(`Module.ccall('pcsxIsRunning', 'number', [], [])`); tries++) {
      if (tries === 60) await quit(1, `${query}: the program didn't get what it wants.`);
      await sleep(500);
    }
    if (!(await page.evaluate(`Module.ccall('pcsxGetCycles', 'number', [], [])`))) await quit(1, `${query}: didn't run.`);
  }
  console.log(`${query}: ${error ? 'refused' : 'works'}`);
}
await quit(0, 'Zips boot.');
