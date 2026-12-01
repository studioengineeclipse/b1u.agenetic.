# B1U Atom Fabric ISA

## Machine model

| element | per | contents |
|---|---|---|
| atom | pixel | registers `r0..r63` (float32), identity (x, y, index) |
| memory stack | atom | planes `0..63` (float32 cells), persistent across passes and frames |
| tile | 16×16 atoms | sequencer: program counter, `k0..k15` loop counters, call stack (depth 32) |
| scalar bank | program | uniforms `@time … @shake`, `@p0 … @p991`, then the constant pool |

- Every tile runs the same broadcast program.
- Control flow is decided per tile: `jany` and `jnone` test "any valid atom in the tile".
- `barrier` ends a pass. All tiles finish pass *N* before pass *N+1* starts.
- Registers do not survive a barrier. They read **0** at the start of every pass on every tile, so output never depends on scheduling. Planes do survive.
- Display convention: planes 0, 1, 2 hold display-referred RGB in [0, 1] and are dithered to 8-bit on readout.

## Encoding

Each instruction is 8 bytes, little endian: `op:u8 dst:u8 a:u16 b:u16 c:u16`.

Operand slot space (`u16`):

| slot | meaning |
|---|---|
| 0–63 | registers `r0..r63` |
| 64–1087 | uniforms (`@name` / `@pN`) |
| 1088– | constant pool (`#value`) |

## Assembly syntax (`.b1a`)

```
; comment                 // comment
.seed 1234                program seed: noise permutation + hash ops
.planes 12                planes required
.meta key "value"         provenance (not part of the executable digest)
.pool 1.0 0.5             pre-populate constant pool (exact round trips)
.def name operand         alias, used as $name
label:  op operands       registers rN, constants #1.5 (or bare numbers), uniforms @time
```

## Instructions

`d` = destination register. `a`, `b`, `c` = slots, which can be registers, uniforms, or
constants. A `P` is a plane index and `I` is a 16-bit signed immediate.

| group | instructions | semantics |
|---|---|---|
| move / identity | `mov d,a` · `attr d,I` | attribute I: 0 x+½, 1 y+½, 2 u, 3 v, 4 index, 5 sx (centred, aspect-correct), 6 sy (up), 7 lane |
| arithmetic | `add sub mul div min max pow atan2 mod` | `pow` = pow(max(a,0), b); `mod` = a − b·floor(a/b) |
| fused | `mad d,a,b,c` · `mix d,a,b,t` · `clamp d,x,lo,hi` · `sstep d,e0,e1,x` | a·b+c · a+(b−a)t · min(max(x,lo),hi) · smoothstep |
| geometry | `len2 d,a,b` · `len3 d,a,b,c` | Euclidean length |
| unary | `abs neg floor ceil fract round sqrt rsq rcp sin cos tan exp log sign sat not` | `sat` clamps to [0,1]; `not` = a>0 ? 0 : 1 |
| compare / logic | `lt le gt ge eq ne and or step sel` | results are 0/1; `step d,edge,x` = x<edge ? 0 : 1; `sel d,c,a,b` = c>0 ? a : b |
| procedural | `noise2 d,x,y` · `noise3 d,x,y,z` · `fbm2 d,x,y,oct` · `fbm3 d,x,y,z` · `worley2 d,x,y` · `hash2 d,x,y` · `hash3 d,x,y,z` | seeded gradient noise; `fbm2` octave count may be per-atom and fractional (smooth LOD); hashes of the floor cell in [0,1) |
| cellular | `voro d,x,y,jitter` | writes **five** consecutive registers d..d+4: F1, F2−F1 (cell-edge distance), cell id in [0,1), and the offset (dx, dy) from the atom to its nearest feature point. `d+4` must be < 64. Drives leaf clumps, stones, cobbles, cracks and scalloped silhouettes |
| memory stack | `ldp d,P` · `stp P,a` · `ldn d,P,dx,dy` · `gather d,P,idx` · `sample d,P,u,v` | own cell · write own cell · neighbour (clamped) · linear index · bilinear |
| control | `jmp L` · `jany a,L` · `jnone a,L` · `kset k,I` · `loop k,L` · `call L` · `ret` · `barrier` · `halt` · `nop` | `loop`: k−−, jump if k>0 |

## Verifier rules

`b1u verify` and every fabric run reject a program that breaks any of these:

- an opcode, register, `k` register, constant slot, or plane is out of range;
- a jump or call targets a different pass than the instruction that makes it (control flow may not cross a `barrier`);
- a plane is written (`stp`) and neighbour-read (`ldn`, `gather`, `sample`) in the same pass, which would race. Split the pass with `barrier`;
- a tile executes more than 50 M instructions (runaway-loop guard).

## Execution notes

- **Uniformity tracking:** when every operand of an op is lane-invariant (constants, uniforms, or registers proven uniform), the op runs once per tile. The result is bit-identical to full-lane execution.
- **Profiling:** `B1U_PROFILE=1` prints the hottest instructions and per-region instruction counts.
- **Debugging:** `B1U_POISON=1` NaN-fills registers at pass start instead of zeroing them, which exposes read-before-write bugs in generated or hand-written code.
