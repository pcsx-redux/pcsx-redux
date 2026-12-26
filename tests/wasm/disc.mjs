// Gives the page of a staged browser build a disc image the way somebody picks one, and has a script read
// sectors of it through the emulator. The page has to leave the file where it is, and not copy it into memory.
//   node tests/wasm/disc.mjs <bundle directory> [seconds]
// Exits with 0 if every sector is the right one.
import { mkdtemp, open, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { sleep, startTest } from './page.mjs';

const { page, quit } = await startTest();
const directory = await mkdtemp(join(tmpdir(), 'wasm-disc-'));
const done = async (code, message) => {
  await rm(directory, { recursive: true, force: true });
  await quit(code, message);
};

// 118 MB. Each sector says which one it is, twice.
const sectors = 50000, cue = join(directory, 'disc.cue'), track = join(directory, 'track.bin');
await writeFile(cue, 'FILE "track.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n');
const image = await open(track, 'w');
for (let first = 0; first < sectors; first += 1000) {
  const data = Buffer.alloc(1000 * 2352);
  for (let i = 0; i < 1000; i++) {
    data.fill(0xff, i * 2352 + 1, i * 2352 + 11);
    data.writeUInt32LE(first + i, i * 2352 + 24);
    data.writeUInt32LE(first + i, i * 2352 + 2348);
  }
  await image.write(data);
}
await image.close();

const script = `local frames, wrong, count = 0, '', 0
local function sector(lba)
  local file = PCSX.getCurrentIso():open(lba, 2352, 'RAW')
  local a, b = file:readU32At(24), file:readU32At(2348)
  if a ~= lba or b ~= lba then wrong = wrong .. string.format('%d has %d and %d. ', lba, tonumber(a), tonumber(b)) end
  count = count + 1
end
function DrawImguiFrame()
  if frames == 100 then return end
  local iso = PCSX.getCurrentIso()
  if not iso or iso:failed() then return end
  frames = frames + 1
  for i = 0, 9 do sector(frames * 100 + i) end
  for i = 0, 9 do sector((frames * 7919 + i * 104729) % ${sectors}) end
  if frames < 100 then return end
  sector(0)
  sector(${sectors} - 1)
  local out = io.open('/disc.txt', 'w')
  out:write(wrong ~= '' and wrong or count .. ' right')
  out:close()
end`;
await page.load(['-dofile', '/disc.lua'], { '/disc.lua': script });
while (!(await page.evaluate('!!globalThis.emulatorStarted'))) await sleep(200);
const { root } = await page.send('DOM.getDocument');
const { nodeId } = await page.send('DOM.querySelector', { nodeId: root.nodeId, selector: '#loadFiles' });
await page.send('DOM.setFileInputFiles', { nodeId, files: [cue, track] });
const said = () => page.evaluate(`FS.analyzePath('/disc.txt').exists ? FS.readFile('/disc.txt', { encoding: 'utf8' }) : ''`);
let text;
while (!(text = await said())) {
  const error = await page.evaluate(`document.getElementById('loadError')?.textContent ?? ''`);
  if (error) await done(1, error);
  await sleep(200);
}
if (text !== '2002 right') await done(1, text);
const kept = await page.evaluate(`(() => {
  const { node } = FS.lookupPath('/tmp/load/0/track.bin');
  return node.contents.length;
})()`);
if (kept) await done(1, `The page has ${kept} bytes of the image in memory.`);
console.log('The disc is read from where it is.');

// A file that isn't there any more is an error, and not zeroes or an endless wait.
await rm(track);
const failed = await page.evaluate(`(() => {
  const stream = FS.open('/tmp/load/0/track.bin', 'r');
  try { return 'read ' + FS.read(stream, new Uint8Array(100), 0, 100, 60000000); } catch (e) { return e.name; }
})()`);
const error = await page.evaluate(`document.getElementById('loadError')?.textContent ?? ''`);
if (failed !== 'ErrnoError' || error !== 'A part of track.bin could not be read.') await done(1, `${failed}, and it says "${error}".`);
await done(0, 'It says so when the disc is gone.');
