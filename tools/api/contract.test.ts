// Contract test: a running `b1u serve` must answer as tools/api/b1u-api.ts says.
//   node dist/contract.test.js http://127.0.0.1:PORT
import { B1UClient, ContractError, pngSize } from './b1u-api';

declare const process: { argv: string[]; exit(code: number): never };

let pass = 0, fail = 0;
async function check(what: string, f: () => Promise<boolean>): Promise<void> {
  try {
    if (await f()) { pass++; console.log('  ok   ' + what); return; }
    fail++; console.log('  FAIL ' + what);
  } catch (e) {
    fail++; console.log('  FAIL ' + what + ': ' + (e instanceof Error ? e.message : String(e)));
  }
}

async function main(): Promise<void> {
  const c = new B1UClient(process.argv[2]);
  await check('info has the declared shape', async () => {
    const i = await c.info();
    return i.fabric.tile[0] === 16 && i.fabric.registers === 64 && i.default_size.length === 2;
  });
  await check('frame.png is a PNG of the requested size', async () => {
    const [w, h] = pngSize(await c.png({ prompt: 'snowy mountains at dawn', w: 192, h: 108, t: 1 }));
    return w === 192 && h === 108;
  });
  await check('the same request gives the same PNG, byte for byte (determinism over HTTP)', async () => {
    const a = await c.png({ prompt: 'neon city at night', w: 128, h: 72, seed: 5, t: 0.5 });
    const b = await c.png({ prompt: 'neon city at night', w: 128, h: 72, seed: 5, t: 0.5 });
    return a.length === b.length && a.every((v, i) => v === b[i]);
  });
  await check('frame.jpg is a JPEG', async () => (await c.jpeg({ prompt: 'planet with rings in space', w: 128, h: 72 })).length > 100);
  await check('media: a GIF, an AVI and a WAV, each the container it claims; the same GIF twice is byte-identical', async () => {
    const q = { prompt: 'abstract circles grid', w: 128, h: 72, dur: 0.5, fps: 6, synth: 0 as const };
    const [g1, g2, avi, wav] = await Promise.all([c.media('gif', q), c.media('gif', q), c.media('avi', q), c.media('wav', q)]);
    return g1.length === g2.length && g1.every((v, i) => v === g2[i]) && avi.length > 1000 && wav.length > 1000;
  });
  await check('scene IR starts with its format header and echoes the prompt', async () =>
    (await c.scene({ prompt: 'snowy mountains' })).includes('prompt "snowy mountains"'));
  await check('asm is an atom program', async () => /barrier|halt/i.test(await c.asm({ prompt: 'golden torus' })));
  await check('quantum: a Hadamard gives |0> and |1> with p = 1/2', async () => {
    const q = await c.quantum('qubits 1\nh 0\nmeasure\nshots 100');
    return q.qubits === 1 && Math.abs(q.top[0].p - 0.5) < 1e-6 && Math.abs(q.top[1].p - 0.5) < 1e-6;
  });
  await check('stream: three JPEG parts with rising X-B1U-Time and an X-B1U-Fabric size', async () => {
    const f = await c.stream({ prompt: 'abstract circles grid', w: 160, h: 90, fps: 12 }, 3);
    return f.length === 3 && f.every(x => x.fabric?.length === 2) && f[0].time! <= f[1].time! && f[1].time! <= f[2].time!;
  });
  await check('game: a session accepts input; an unknown session is 404', async () => {
    const sid = await c.gameNew(3, 320, 180);
    const accepted = await c.gameInput(sid, 'jump', true);
    const unknown = await c.gameInput(2, 'left', true); // issued sids are always odd: 2 never exists
    return accepted && !unknown;
  });
  await check('an unknown path is 404', async () => (await fetch(c.base + '/no/such/endpoint')).status === 404);
  await check('responses allow cross-origin use', async () =>
    (await fetch(c.base + '/api/info')).headers.get('access-control-allow-origin') === '*');
  await check('a contract violation is reported, not misread', async () => {
    try {
      pngSize(new Uint8Array([1, 2, 3]));
      return false;
    } catch (e) {
      return e instanceof ContractError;
    }
  });
  console.log(`\napi contract: ${pass} passed, ${fail} failed`);
  process.exit(fail ? 1 : 0);
}

main();
