// A PS-X EXE of random instructions that never ends, the same one for the same seed. It takes the
// vblank interrupt, reads timers, faults, and rewrites its own code, so a CPU that is wrong anywhere,
// or one cycle off, ends up somewhere else.
const base = 0x80010000;
const [at, k0, k1, gp, sp, s8, ra] = [1, 26, 27, 28, 29, 30, 31];
const free = Array.from({ length: 24 }, (_, i) => i + 2);

// With misaligned, many jumps go to addresses that are no instruction's, some with the interrupt due.
export function randomProgram(seed, blocks = 60, misaligned = false) {
  // Mulberry32.
  const bits = () => {
    seed = (seed + 0x6d2b79f5) | 0;
    let t = Math.imul(seed ^ (seed >>> 15), seed | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return (t ^ (t >>> 14)) >>> 0;
  };
  const chance = (p) => bits() < p * 0x100000000;
  const below = (n) => bits() % n;
  const pick = (list) => list[below(list.length)];

  const code = [];
  const emit = (word) => code.push(word >>> 0);
  const here = () => base + code.length * 4;
  const I = (op, rs, rt, imm) => (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xffff);
  const S = (funct, rs = 0, rt = 0, rd = 0, sa = 0) => (rs << 21) | (rt << 16) | (rd << 11) | (sa << 6) | funct;
  const jump = (op, target) => (op << 26) | ((target >>> 2) & 0x3ffffff);
  const li = (r, value) => { emit(I(15, 0, r, value >>> 16)); emit(I(13, r, r, value)); };
  const mtc0 = (rt, reg) => 0x40800000 | (rt << 16) | (reg << 11);

  // The exception handler acknowledges an interrupt, and steps over an instruction that faulted.
  const handler = [
    0x401b6800, 0x401a7000,                                                    // mfc0 k1, cause; mfc0 k0, epc
    0x337b007c, I(5, k1, 0, 5), 0,                                             // not an interrupt: skip five
    I(15, 0, k1, 0x1f80), I(43, k1, 0, 0x1070), S(8, k0), 0x42000010, 0,       // ISTAT = 0; jr k0; rfe
    I(9, k0, k0, 4), ...(misaligned ? [S(2, 0, k0, k0, 2), S(0, 0, k0, k0, 2)] : []), S(8, k0), 0x42000010,
  ];
  emit(mtc0(0, 12));
  li(k1, 0xa0000080); li(k0, jump(2, 0x500)); emit(I(43, k1, k0, 0)); emit(I(43, k1, 0, 4));
  li(k1, 0xa0000500);
  handler.forEach((word, i) => { li(k0, word); emit(I(43, k1, k0, i * 4)); });
  li(k1, 0x1f801070); emit(I(43, k1, 0, 0)); emit(I(9, 0, k0, 1)); emit(I(43, k1, k0, 4));
  li(gp, 0x80100000); li(s8, 0x1f800000); li(sp, 0x801ff000); li(ra, base);
  for (const r of free) li(r, pick([bits(), bits() & 0xffff, 0, 0xffffffff, 0x80000000, below(32)]));
  // More than an i-cache's worth of code, so that the handler is fetched again. Then interrupts on.
  for (let i = 0; i < 1100; i++) emit(0);
  li(k0, 0x40000401); emit(mtc0(k0, 12));

  const reg = () => pick([...free, 0]);
  const alu = () => pick([
    () => S(pick([0x21, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2a, 0x2b]), reg(), reg(), reg()),
    () => S(pick([0, 2, 3]), 0, reg(), reg(), below(32)),
    () => S(pick([4, 6, 7]), reg(), reg(), reg()),
    () => I(pick([9, 10, 11, 12, 13, 14]), reg(), reg(), bits()),
    () => I(15, 0, reg(), bits()),
    () => pick([S(0x20, reg(), reg(), reg()), S(0x22, reg(), reg(), reg()), I(8, reg(), reg(), bits())]),
  ])();
  const memory = () => {
    const op = pick([0x20, 0x21, 0x23, 0x23, 0x24, 0x25, 0x28, 0x29, 0x2b, 0x2b, 0x22, 0x26, 0x2a, 0x2e]);
    const align = { 0x21: 1, 0x25: 1, 0x29: 1, 0x23: 3, 0x2b: 3 }[op] ?? 0;
    const offset = below(64);
    return I(op, pick([gp, gp, s8]), reg(), chance(0.01) ? offset : offset & ~align);
  };
  const multiplier = () => pick([
    () => S(pick([0x18, 0x19, 0x1a, 0x1b]), reg(), reg()),
    () => S(pick([0x10, 0x12]), 0, 0, reg()),
    () => S(pick([0x11, 0x13]), reg()),
  ])();
  const gte = () => pick([
    () => 0x48800000 | (pick([0, 2]) << 21) | (reg() << 16) | (below(32) << 11),                       // mtc2, ctc2
    () => 0x48000000 | (pick([0, 2]) << 21) | (reg() << 16) | (below(32) << 11),                       // mfc2, cfc2
    () => 0x4a000000 | (bits() & 0x1fffc0) | pick([0x01, 0x06, 0x0c, 0x10, 0x11, 0x12, 0x13, 0x14, 0x16, 0x1b, 0x1c,
                                                   0x1e, 0x20, 0x28, 0x29, 0x2a, 0x2d, 0x2e, 0x30, 0x3d, 0x3e, 0x3f]),
    () => I(pick([0x32, 0x3a]), pick([gp, gp, s8]), below(32), chance(0.01) ? below(64) : below(16) * 4),
  ])();
  const simple = () => (chance(0.6) ? alu() : chance(0.6) ? memory() : chance(0.6) ? gte() : multiplier());

  const functions = [], targets = [];
  const branchOver = () => {
    const skip = 1 + below(5);
    const op = pick([1, 1, 4, 5, 6, 7]);
    emit(I(op, reg(), op === 1 ? below(2) : op > 5 && chance(0.7) ? 0 : reg(), skip + 1));
    for (let i = 0; i <= skip; i++) emit(simple());
  };
  const loop = () => {
    emit(I(9, 0, at, 2 + below(10)));
    const start = code.length;
    for (let i = below(5); i >= 0; i--) emit(simple());
    emit(I(9, at, at, -1)); emit(I(5, at, 0, start - code.length - 1)); emit(simple());
  };
  const device = () => {
    emit(I(15, 0, at, 0x1f80));
    emit(I(pick([0x23, 0x25, 0x21]), at, reg(), pick([0x1814, 0x1100, 0x1110, 0x1120, 0x1070, 0x1074])));
    if (chance(0.3)) emit(I(pick([0x29, 0x2b]), at, 0, pick([0x1100, 0x1120])));
  };
  const rewrite = () => {  // One of the instructions written down in targets, through the cache or not
    if (!targets.length) return;
    li(at, simple()); li(k1, (pick(targets) | pick([0, 0x20000000])) >>> 0); emit(I(43, k1, at, 0));
  };
  const call = () => { if (functions.length) { emit(jump(3, pick(functions))); emit(simple()); } };
  const dataCache = () => {  // Loads fill the scratchpad for a while
    li(k1, 0xfffe0130); li(at, 0x1e980); emit(I(43, k1, at, 0));
    loop();
    li(k1, 0xfffe0130); li(at, 0x1e988); emit(I(43, k1, at, 0));
  };
  const jumpBetween = () => { li(at, here() + 16 + 1 + below(3)); emit(S(8, at)); emit(simple()); };
  const cop0 = () => emit(0x40000000 | (reg() << 16) | (pick([12, 13, 14, 15]) << 11));
  const body = (count) => {
    for (let i = 0; i < count; i++) {
      for (let k = below(8); k >= 0; k--) emit(simple());
      if (chance(0.3)) { targets.push(here()); emit(simple()); }
      pick([branchOver, branchOver, branchOver, branchOver, loop, device, rewrite, call, call, cop0, dataCache,
            ...(misaligned ? Array(6).fill(jumpBetween) : [])])();
    }
  };

  const start = emit(0) - 1;
  emit(0);
  for (let i = 0; i < 6; i++) {
    const entry = here();
    emit(I(9, sp, sp, -24)); emit(I(43, sp, ra, 20));
    body(5);
    emit(I(35, sp, ra, 20)); emit(chance(0.5) ? simple() : 0); emit(S(8, ra)); emit(I(9, sp, sp, 24));
    functions.push(entry);
  }
  code[start] = jump(2, here());
  const top = here();
  body(blocks);
  emit(jump(2, top)); emit(0);

  const size = Math.ceil((code.length * 4) / 2048) * 2048;
  const exe = new DataView(new ArrayBuffer(2048 + size));
  [...'PS-X EXE'].forEach((c, i) => exe.setUint8(i, c.charCodeAt(0)));
  exe.setUint32(0x10, base, true);
  exe.setUint32(0x18, base, true);
  exe.setUint32(0x1c, size, true);
  exe.setUint32(0x30, 0x801ff000, true);
  code.forEach((word, i) => exe.setUint32(2048 + i * 4, word, true));
  return new Uint8Array(exe.buffer);
}
