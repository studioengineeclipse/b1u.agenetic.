# Tensors and parameters

Every number B1U computes or is driven by can be captured, inspected, edited, and replayed
exactly. That includes fabric planes, display frames, atom programs, uniforms, palettes,
light, and grading. The tools below work at the level of individual bits: diffs report
ULP distance (how many representable floats apart two values are), and packs are sealed
with SHA-256.

The parameters of B1U's own engine are authored by people or derived procedurally by the
compilers, not trained. Two packs hold trained weights, both of networks made by others: the
enlarger's (`src/nn/realesr-animevideov3.b1w`, from Real-ESRGAN) and the motion network's
(`src/nn/rife-4.25.b1w`, from Practical-RIFE; see [VECTOR.md](VECTOR.md) for both). Learned
corpora (`b1u learn`, see [SYNTH.md](SYNTH.md)) are data, not fitted parameters: real frames
with their sources and captions. Every pack records where its numbers came from.

## Tensor

A tensor is a named, typed, shaped array (rank ≤ 4) with optional `key=value` metadata.

| dtype | storage | notes |
|---|---|---|
| `f32` | IEEE-754 binary32 | the fabric's native type; snapshots are bit-exact |
| `f16` | IEEE-754 binary16 | round-to-nearest-even, with subnormals, ±inf, and quiet NaN |
| `u8` | affine bytes | `value = qzero + q · qscale`; the error is at most `qscale / 2` |
| `i32` | two's complement | |

The test suite checks the f16 path in three ways. Every one of the 65,536 binary16 bit
patterns round-trips through f32. 300,000 random f32 values (subnormal, normal, and
overflowing) are checked against a double-precision reference for correct rounding,
including ties-to-even. The boundaries are pinned explicitly: 65504, 65520→inf, 2⁻²⁴,
and the 2⁻²⁵ tie.

## Pack format (`.b1w`)

An ordered set of tensors. Every integer is little-endian.

```
"B1UW" u16 version=1 u16 flags=0 u32 count u32 meta_len meta[meta_len]
count × { u16 name_len name  u8 dtype u8 rank u16 0  u32 shape[rank]
          f32 qscale f32 qzero  u16 meta_len meta  u64 nbytes payload }
"SEAL" sha256[32]          ← SHA-256 of every byte before "SEAL" (the tag itself is not covered)
```

A reader rejects a wrong seal, truncation, size mismatches, and trailing bytes. Writing,
reading, and writing again is byte-identical.

**Two implementations.** `tools/b1w-rs` is a second, independent implementation of this
format, written in Rust from this page alone, with only the standard library: its own
SHA-256, parser, verifier and writer. The integration suite checks that the two agree:

- Rust verifies packs that C wrote (corpora, snapshots, parameter packs) and computes the
  same per-tensor payload digests.
- C reads a pack that Rust wrote, covering every dtype and ranks 0 to 4.
- Both reject a flipped bit.

```sh
(cd tools/b1w-rs && cargo build --release --offline)
tools/b1w-rs/target/release/b1w verify corpus.b1w    # exit 3: bad seal, exit 2: malformed
```

Writing the Rust reader exposed one ambiguity in this page: whether the seal covers the
"SEAL" tag. It does not, as stated above.

## Frame snapshots

```sh
b1u render "an anime school hallway at sunset" -t 2 --dump-tensors snap.b1w
```

A snapshot captures one rendered instant completely:

| tensor | dtype / shape | contents |
|---|---|---|
| `plane.00` … `plane.15` | f32 [H,W] | every memory-stack plane of the fabric, exactly as the atoms left them |
| `frame.rgb` | u8 [H,W,3] | the display frame (identical to the PNG's pixels) |
| `uniforms` | f32 [1024] | the uniform bank the program ran with |
| `program.b1x` | u8 [n] | the atom program binary (its digest is recorded in the metadata) |
| `param.<name>` | f32 [1–4] | every resolved PAINT parameter |

The metadata records the generator, prompt, seed, `program_sha256`, t, frame, and size. The
library API is `b1u_engine_snapshot()`.

## Inspecting

```sh
b1u tensor info  snap.b1w            # names, dtypes, shapes, min/max/mean/std, NaN/inf, SHA-256
b1u tensor stats snap.b1w            # + 32-bin histograms
b1u tensor diff  a.b1w b.b1w         # per tensor: bit-identical, or count differing, max |d|, RMS, max ULP
b1u tensor convert a.b1w a16.b1w f16 # requantise floating tensors; reports the error per tensor
b1u tensor png   snap.b1w plane.07 depth.png
```

`diff` exits with 0 when every tensor is bit-identical and 3 otherwise, so scripts can use
it as a determinism gate. The integration suite does exactly that, comparing snapshots
rendered with different thread counts.

## Parameters

Scenes carry named overrides (`param <name> v[,v,v,v]` lines in `.b1s`). The compiler that
owns a name applies the override. PAINT exposes its whole palette, light, and grading
model through one registry:

```sh
b1u params "an anime school hallway at sunset"              # resolved values, as .b1s lines
b1u params "an anime school hallway at sunset" -o hall.b1w  # the same as a parameter pack
b1u render "an anime school hallway at sunset" --params hall.b1w --param corr.sun=2.8,1.0,0.4
```

- **Forest template:** `pal.*`, covering the sky, sun, ambient, shadow, haze, four leaf tones, three grass tones, stone, moss, bark, soil, and flowers.
- **Corridor template:** `corr.*`, covering the sun colour and slope, ambient, bounce, wall, wainscot, floor (tiles or boards, their colours and gloss), door, curtain, sky, trees, shafts (colour + density), haze (colour + rate), motes, and whether the other wall is glazed (`corr.left_glass`).
- **Both templates:** `post.*`, covering exposure, highlight and shadow tints, bloom, saturation, grain, halftone, vignette, chromatic fringe, and letterbox bars (`post.letterbox`, 0 or 1; off by default).

Snapshots store parameters as `param.<name>`, so passing a snapshot to `--params`
re-applies the exact look it was rendered with. Names a template does not use produce a
warning rather than being silently ignored.

## Atom-level trace

`b1u trace` records every instruction a single atom (pixel) executes:

```sh
b1u trace "an anime school hallway at sunset" -w 320 -h 180 -t 2 --pixel 250,90 [--limit N] [-o trace.b1w]
```

Each line shows:

- the pass and the pc;
- the instruction, with uniforms by name and constants by value;
- the operand values exactly as this atom read them;
- the result, with its 32-bit pattern;
- `*` when the tile computed the value once for all its atoms (scalarised);
- each branch's outcome (`-> pc N` or `falls through`).

The summary gives:

- instructions executed per pass;
- the fraction that was scalarised;
- branches taken and the instructions they skipped;
- the opcode profile;
- the **first non-finite result**, which locates NaN and infinity bugs to one instruction;
- every plane's final value at that atom.

With `-o`, the trace is saved as tensors (`trace.pc`, `trace.next`, `trace.op`,
`trace.pass`, `trace.uniform`, `trace.operands` [n,3], `trace.result`) next to the
program's bytes.

The hook lives in the executor (`b1u_fabric.trace`). When tracing is off it costs one
predictable branch per instruction. Tests check that a traced render is bit-identical to an
untraced one, that recorded values match hand-computed ones, and that the last write to a
plane matches the plane.
