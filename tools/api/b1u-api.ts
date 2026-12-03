// The B1U HTTP API, as a typed contract (TypeScript). The server is src/serve/serve.c; this
// file is the authoritative description of what it accepts and returns, and B1UClient checks
// every response against it (status, content type, format markers), so a client built on it
// fails loudly on drift instead of misreading a response.
//
// Contract version 1. All endpoints are GET except /quantum (POST, circuit source as body).
// Every response carries Access-Control-Allow-Origin: * and Cache-Control: no-store.

export const CONTRACT_VERSION = 1;

/** what the prompt renders: shared by stills, streams, video, audio, scene IR and assembly */
export interface RenderParams {
  prompt: string;
  seed?: number;          // default 0, as the CLI: a request is the CLI render with the same arguments
  w?: number;             // clamped to [64, 1920]
  h?: number;             // clamped to [64, 1080]
  quality?: 0 | 1 | 2;
  dur?: number;           // seconds, up to the server's --max-seconds
  synth?: 0 | 1;          // with a server corpus (b1u serve --corpus): 0 opts out
}
export interface StillParams extends RenderParams { t?: number }      // seconds, [0, 3600]
export interface StreamParams extends RenderParams { fps?: number }   // [1, 60]

export interface Info {
  engine: 'B1U';
  version: string;
  fabric: { tile: [number, number]; registers: number; max_planes: number; uniforms: number; atom_pitch_um: number; isa_ops: number };
  default_size: [number, number];
  threads: number;
}

export interface QuantumResult {
  engine: string;
  qubits: number;
  amplitudes: number;
  gates: number;
  norm: number;
  ms: number;
  seed: number;
  top: { state: string; index: number; p: number }[];
}

export type GameKey = 'left' | 'right' | 'jump' | 'restart';

/** one frame of a live MJPEG stream */
export interface StreamFrame {
  jpeg: Uint8Array;
  time?: number;              // X-B1U-Time: seconds since the stream started (render streams)
  fabric?: [number, number];  // X-B1U-Fabric: the atom grid it was rendered on (dynamic resolution)
}

export const ENDPOINTS = {
  studio: { path: '/', type: 'text/html' },
  info: { path: '/api/info', type: 'application/json' },
  png: { path: '/frame.png', type: 'image/png' },
  jpeg: { path: '/frame.jpg', type: 'image/jpeg' },
  stream: { path: '/stream', type: 'multipart/x-mixed-replace; boundary=b1uframe' },
  gif: { path: '/video.gif', type: 'image/gif' },
  avi: { path: '/video.avi', type: 'video/x-msvideo' },
  wav: { path: '/audio.wav', type: 'audio/wav' },
  scene: { path: '/scene', type: 'text/plain' },
  asm: { path: '/asm', type: 'text/plain' },
  quantum: { path: '/quantum', type: 'text/plain | application/json' },
  gameNew: { path: '/game/new', type: 'application/json' },
  gameInput: { path: '/game/input', type: 'text/plain' },
  gameStream: { path: '/game/stream', type: 'multipart/x-mixed-replace; boundary=b1uframe' },
} as const;

export class ContractError extends Error {}

function query(p: object): string {
  const q = new URLSearchParams();
  for (const [k, v] of Object.entries(p)) if (v !== undefined) q.set(k, String(v));
  return q.toString();
}

function expectType(r: Response, prefix: string, what: string): void {
  const ct = r.headers.get('content-type') || '';
  if (!r.ok) throw new ContractError(`${what}: HTTP ${r.status}`);
  if (!ct.startsWith(prefix)) throw new ContractError(`${what}: content-type '${ct}', expected '${prefix}'`);
}

const PNG_SIG = [0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a];

/** width and height from a PNG's IHDR; throws if it is not a PNG */
export function pngSize(b: Uint8Array): [number, number] {
  if (b.length < 24 || PNG_SIG.some((v, i) => b[i] !== v)) throw new ContractError('not a PNG');
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  return [dv.getUint32(16), dv.getUint32(20)];
}

export type MediaKind = 'gif' | 'avi' | 'wav';

/** the container a media response must be: GIF89a, or RIFF with form type AVI / WAVE */
export function mediaKind(b: Uint8Array): MediaKind | null {
  const s = (o: number, n: number) => String.fromCharCode(...b.subarray(o, o + n));
  if (b.length > 13 && s(0, 6) === 'GIF89a') return 'gif';
  if (b.length > 12 && s(0, 4) === 'RIFF') return s(8, 4) === 'AVI ' ? 'avi' : s(8, 4) === 'WAVE' ? 'wav' : null;
  return null;
}

export function isJpeg(b: Uint8Array): boolean {
  return b.length > 4 && b[0] === 0xff && b[1] === 0xd8 && b[b.length - 2] === 0xff && b[b.length - 1] === 0xd9;
}

export class B1UClient {
  constructor(readonly base: string) {}

  async info(): Promise<Info> {
    const r = await fetch(this.base + ENDPOINTS.info.path);
    expectType(r, 'application/json', 'info');
    const j = (await r.json()) as Info;
    if (j.engine !== 'B1U' || typeof j.version !== 'string' || j.fabric.tile.length !== 2)
      throw new ContractError('info: unexpected shape');
    return j;
  }

  async png(p: StillParams): Promise<Uint8Array> {
    const r = await fetch(`${this.base}${ENDPOINTS.png.path}?${query(p)}`);
    expectType(r, 'image/png', 'frame.png');
    const b = new Uint8Array(await r.arrayBuffer());
    pngSize(b);
    return b;
  }

  async jpeg(p: StillParams): Promise<Uint8Array> {
    const r = await fetch(`${this.base}${ENDPOINTS.jpeg.path}?${query(p)}`);
    expectType(r, 'image/jpeg', 'frame.jpg');
    const b = new Uint8Array(await r.arrayBuffer());
    if (!isJpeg(b)) throw new ContractError('frame.jpg: not a JPEG');
    return b;
  }

  /** a rendered video (GIF, or MJPEG + PCM AVI) or the scene's audio (WAV), as bytes */
  async media(kind: MediaKind, p: StreamParams): Promise<Uint8Array> {
    const ep = ENDPOINTS[kind];
    const r = await fetch(`${this.base}${ep.path}?${query(p)}`);
    expectType(r, ep.type, ep.path);
    const b = new Uint8Array(await r.arrayBuffer());
    if (mediaKind(b) !== kind) throw new ContractError(`${ep.path}: not a ${kind.toUpperCase()} file`);
    return b;
  }

  async scene(p: RenderParams): Promise<string> {
    const r = await fetch(`${this.base}${ENDPOINTS.scene.path}?${query(p)}`);
    expectType(r, 'text/plain', 'scene');
    const t = await r.text();
    if (!t.startsWith('b1u-scene ')) throw new ContractError('scene: missing "b1u-scene" header');
    return t;
  }

  async asm(p: RenderParams): Promise<string> {
    const r = await fetch(`${this.base}${ENDPOINTS.asm.path}?${query(p)}`);
    expectType(r, 'text/plain', 'asm');
    return r.text();
  }

  async quantum(src: string, seed = 0): Promise<QuantumResult> {
    const r = await fetch(`${this.base}${ENDPOINTS.quantum.path}?${query({ json: 1, seed })}`, { method: 'POST', body: src });
    expectType(r, 'application/json', 'quantum');
    const j = (await r.json()) as QuantumResult;
    if (!Array.isArray(j.top) || typeof j.qubits !== 'number') throw new ContractError('quantum: unexpected shape');
    return j;
  }

  async gameNew(seed = 1, w = 640, h = 360): Promise<number> {
    const r = await fetch(`${this.base}${ENDPOINTS.gameNew.path}?${query({ seed, w, h })}`);
    expectType(r, 'application/json', 'game/new');
    const j = (await r.json()) as { sid: number };
    if (!Number.isInteger(j.sid) || j.sid <= 0) throw new ContractError('game/new: bad sid');
    return j.sid;
  }

  /** true if the session exists (HTTP 200), false for an unknown session (HTTP 404) */
  async gameInput(sid: number, key: GameKey, down: boolean): Promise<boolean> {
    const r = await fetch(`${this.base}${ENDPOINTS.gameInput.path}?${query({ sid, key, down: down ? 1 : 0 })}`);
    if (r.status === 404) return false;
    expectType(r, 'text/plain', 'game/input');
    return true;
  }

  /** read n frames of a live render stream, parsing the multipart MJPEG body */
  async stream(p: StreamParams, n: number): Promise<StreamFrame[]> {
    const ac = new AbortController();
    const r = await fetch(`${this.base}${ENDPOINTS.stream.path}?${query(p)}`, { signal: ac.signal });
    expectType(r, 'multipart/x-mixed-replace', 'stream');
    if (!(r.headers.get('content-type') || '').includes('boundary=b1uframe')) throw new ContractError('stream: boundary');
    const reader = r.body!.getReader();
    let buf = new Uint8Array(0);
    const frames: StreamFrame[] = [];
    const dec = new TextDecoder();
    try {
      while (frames.length < n) {
        const { value, done } = await reader.read();
        if (done) break;
        const nb = new Uint8Array(buf.length + value.length);
        nb.set(buf);
        nb.set(value, buf.length);
        buf = nb;
        for (;;) {
          // part = "--b1uframe\r\n" headers "\r\n\r\n" body(Content-Length) "\r\n"
          const text = dec.decode(buf.subarray(0, Math.min(buf.length, 512)));
          const hEnd = text.indexOf('\r\n\r\n');
          if (!text.startsWith('--b1uframe\r\n') || hEnd < 0) break;
          const heads = text.slice(0, hEnd).split('\r\n');
          const hv = (k: string) => heads.find(l => l.toLowerCase().startsWith(k.toLowerCase() + ':'))?.split(':')[1].trim();
          const len = Number(hv('Content-Length'));
          const start = new TextEncoder().encode(text.slice(0, hEnd + 4)).length;
          if (!Number.isFinite(len) || buf.length < start + len + 2) break;
          const jpeg = buf.slice(start, start + len);
          if (!isJpeg(jpeg)) throw new ContractError('stream: a part is not a JPEG');
          const fab = hv('X-B1U-Fabric');
          frames.push({ jpeg, time: hv('X-B1U-Time') ? Number(hv('X-B1U-Time')) : undefined,
            fabric: fab ? (fab.split('x').map(Number) as [number, number]) : undefined });
          buf = buf.slice(start + len + 2);
          if (frames.length >= n) break;
        }
      }
    } finally {
      ac.abort();
    }
    return frames;
  }
}
