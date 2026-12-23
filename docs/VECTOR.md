# Vector: Unlimited-SVG tracing, the SVG renderer, and vector scenes

B1U has a vector path next to its procedural one. A picture or a video frame is redrawn
as an SVG by Baidu's [Unlimited-SVG](https://github.com/baidu/Unlimited-SVG) model (MIT),
or by B1U's own tracer in C. The SVG is drawn by B1U's own rasterizer at any size. SVG layers are animated by a scene file (keys, camera, parallax, sway, traced
sequences) and exported as video with the engine's music.

```
image / video ──► b1u vectorize ──┬─► Unlimited-SVG (Python sidecar) ──► .svg (+ cache)
                                  └─► native tracer (C) ───────────────► .svg
                                                                          │
key drawings (.svg, or pencil keys traced) ──► b1u inbetween ──► in-betweens + frames.txt
                                                                          │
.b1v scene (layers, keys, camera) ─────────────────────────────────────► vector scene
                                                                          │
               PNG / GIF / AVI (MJPEG + music) / Y4M ◄── native SVG rasterizer (C)
```

## What the model does and does not do

Unlimited-SVG **converts an existing image into SVG**: shapes, colours and gradients that
redraw the picture as editable vectors. It does **not** make images from a text prompt.
The pictures it traces come from somewhere else: your references, frames of a clip, or
art you made. B1U's text prompts still go to the procedural engine. The procedural
painter (PAINT/STROKE) is kept as it is; no further work is planned on it.

Three parts of B1U are machine learning, and all work on pictures you give them:

- Unlimited-SVG, which is optional. It runs inside `b1u vectorize`, in Python (PyTorch), as
  a separate process.
- The enlarger (below), a small network from Real-ESRGAN whose trained numbers are built
  into the library. `b1u enlarge` and the native tracer's ink mode use it.
- The motion network (below), RIFE 4.25 from Practical-RIFE, whose trained numbers are built in
  too. It finds where everything in one key drawing goes in the next. `b1u inbetween` uses it
  for inked and painted keys.

Everything else is B1U's own C code: tracing, reading SVG, rasterizing, animating, encoding.

`vectorize` picks its engine with `--engine auto|native|model`. `auto`, the default, uses
the model when `vectorize --check` passes and no `--mode` is given: the modes are the native
tracer's. Otherwise it says so and uses the native tracer (below). Every SVG names the
engine that traced it: the native tracer writes a comment, which also says when the enlarger
was used, and a traced video's `frames.txt` names the engine too.

## The native tracer

`src/svg/ntrace.c` and `src/svg/ink.c` trace in C, with no Python. They are deterministic:
only + − × ÷ and square roots (no libm powers or exponentials), and sorts with fixed
tie-breaks, so the same picture gives the same SVG bytes on every machine and with any
number of threads. There are three modes: colour, line art and ink. `--mode auto` (the
default) picks line art when the picture is mostly paper (at least 80% of pixels near the
local paper level and 85% nearly grey), and colour otherwise. It never picks ink, which
takes twenty times as long; ask for that with `--mode ink`.

| the picture | mode |
|---|---|
| a finished anime or manga frame: inked lines, flat or shaded colour, solid blacks | `ink` |
| a pencil key or rough, with or without shading | `line` |
| film stills, soft or painted pictures, and where speed matters | `color` |

**Colour** (cel frames, film stills):

1. **Ink lines.** Lines are found first: pixels darker in L\* by more than 8 than the
   brightest pixel within three steps on both sides, across, down or on a diagonal. Each
   diagonal step of a one-pixel line is bridged by its darker corner pixel, so the line is
   one 4-connected region.
2. **Cleaning.** Two passes of a 5 × 5 bilateral filter in CIE L\*a\*b\* (binomial in
   space; Tukey biweight in colour, 14 then 10) remove compression noise. Line pixels and
   the rest are smoothed apart, so a line is never washed into its surroundings.
3. **Zones and merging.** The picture is cut into quasi-flat zones: neighbours are joined
   in order of colour distance while a zone's range stays within 4 in each of L\*, a\* and
   b\*, so smooth shading splits into bands rather than chaining into one region. Speckles
   go to their nearest-coloured neighbour of the same kind (line or not). Then regions
   merge by Ward's cost: the squared error a merge adds. A region with 24 pixels or more is
   modelled as a plane per channel, so the bands of a gradient merge back into one shaded
   region. A line never merges with a colour region. `--detail` sets how much error a
   merge may add (area/200 at 0.5, about twice that at 0, a third at 1).
4. **Stacking.** Regions are drawn largest first, by area with holes filled. Each is
   filled over its holes and grown two pixels under the regions drawn after it, so no seam
   or gap shows between neighbours.
5. **Outlines.** Each region's outline follows the pixel cracks. Edge midpoints are used,
   and runs along the frame are pinned to it exactly. Corners are kept where the outline
   turns more than about 63° at a three-step scale. Between corners, four binomial passes
   smooth the outline. Schneider's method fits cubic Béziers within `--tolerance` pixels
   (0.6). A cubic whose handles reach so far along its chord that it would go back along
   itself (a hook where the outline turns, or a loop) is not taken: short handles are
   tried, and the span is split if they miss. On six frames of the reference clip this
   took out six hooks, up to 0.23 back; the drawn frames changed in a few pixels.
6. **Paint.** A region's paint comes from its inside pixels (not its edge pixels) in
   sRGB. A plane is fitted to them, and its main direction is taken. When the colour
   changes by more than three levels across the region, the region gets a
   `<linearGradient>` along that direction. Extra stops go where a channel reaches 0 or
   255. SVG blends gradients in sRGB, so the fitted line is drawn exactly. Otherwise the
   region gets its mean colour.

**Line art** (pencil keys, inked drawings, manga pages) is traced as a clean-up artist
traces a key: the lines once each, apart from the shading.

1. **Darkness.** The paper's level under each pixel is the brightest L\* within 6 pixels,
   averaged over 6. A pixel's darkness is how far it is below that.
2. **Line width.** Over the pixels at least half as dark as the drawing's dark ink (its
   99th percentile of darkness), the shorter of the across and down runs through each is
   taken. Their median is the drawing's usual line width.
3. **Line detector.** At that width, a detector looks for dark ridges in twelve directions,
   15° apart: minus the second derivative of a Gaussian across the line (scale half the
   line width) times a Gaussian three times as long along it, zero-mean, so flat ground
   answers 0 and a line answers with its own darkness. A pixel keeps its best direction.
   A line keeps its darkness along the detector; the grain of pencil shading has no
   direction and averages away. Wide lines are found on the picture shrunk by 2, 4 or 8.
4. **Lines.** Ridges stronger than 18 seed the lines; ridges stronger than 8 that touch
   them join (10 and 4 at `--detail 1`), where the pixel is also darker than the paper.
   Pinholes of up to 4 pixels are filled, and specks under 5 pixels are dropped.
5. **Centre lines and strokes.** The lines are thinned to one-pixel centre lines and cut
   into strokes at ends and junctions; closed loops stay closed. Spurs shorter than 4.5
   pixels are pruned.
6. **Width and colour.** Every ink pixel belongs to its nearest centre-line pixel. A
   stroke's colour is the mean of the darker half of its core pixels (the darkest pixel
   across it, step by step), as a clean line keeps one weight where the pencil pressed
   harder and softer. Its width keeps the ink it covers: darkness × area / (core darkness
   × length). Each point sits at the centre of the darkness it owns, so the curve runs
   down the middle of the line, except within two steps of a junction.
7. **Tone.** The shading under the lines (colour pencil, tone, painted areas) is cut from
   the picture with its lines taken out: each pixel under a line takes the mean of its
   neighbours, working in from the line's edges. That is blurred over the grain of the
   pencil and cut into flat regions as colour mode cuts a cel. The paper's regions are
   left out; the rest are drawn largest first at the mean colour of their pixels off the
   lines.
8. **Output.** Strokes are smoothed and fitted like outlines (ends pinned). They are drawn
   with round caps and joins over the tone regions, over a rectangle of the paper's
   colour.

**Ink** (`src/svg/ink.c`: inked frames and cel-painted anime) keeps what the other two modes
lose: lines that swell and taper, hair-thin lines, crisp solid blacks, and colour that runs
right up to a line.

1. **A fine grid.** A frame up to 863 pixels wide is enlarged four times by the enlarger, one
   up to 1,727 twice, and an HD one is used as it is; larger ones are made smaller. A line a
   pixel and a half wide becomes six samples of clean black. Every size below is given in
   units: a pixel of a picture 576 wide. The same drawing therefore traces the same at any
   size. A 576-pixel frame, and the same frame given at 2304 pixels, come out as the same 184
   strokes, 2 blacks and 332 areas. With `--no-enlarge` a small frame is enlarged smoothly
   instead.
2. **Ink.** A sample is ink where it is darker than half way between the darkest place within
   a unit and what lies beside a line there, if those differ enough for the `--detail` asked.
   What is as dark as the drawing's own lines is ink however wide it is. How dark that is
   comes from the drawing: its lines' darkest fifth, then the lightness 6 to 18 above that of
   which the picture has least. It stops at 22, so that the dark places of a film frame stay
   colours. A drawing in grey or brown lines has nothing between its ink and its colours, and
   there it goes higher. Pieces too small or too faint to be drawn go, and so do pinholes.
3. **Solid blacks.** The hearts of the ink more than six units thick, and all ink within three
   units of them. A tuft that leaves a solid and comes to a point belongs to it.
4. **The net of lines.** The rest is thinned to centre lines and read as a net: arcs between the
   places where lines meet, end, or run into a solid. Spurs shorter than 0.6 are cut. Meeting
   places less than a line's width apart are one place, as where two lines cross.
5. **Strokes.** Where lines meet, the two arcs that turn least into each other are one stroke,
   if they turn by less than 40°, then the next two. Every bit of ink goes to the stroke whose
   centre line is nearest through the ink.
6. **Middle lines and widths.** A stroke's centre line is evened, set half way between the two
   edges of its ink, and carried out to the point of a tapered end. Its width is the distance
   between those edges.
7. **Output,** from the back, in groups:
   - `areas`: the colour areas, cut as colour mode cuts them, from the picture with its ink
     taken out. Each place under a line, and in a rim of 0.6 beside it, takes the colour
     nearest it, so two areas meet under the middle of the line between them. Areas that meet
     softly in the picture are drawn soft (below).
   - `blacks`: the solids, each in its own colour, and `on-black`, what is drawn on them: areas
     that differ from the solid, the smaller the more.
   - `lines`: the strokes, lightest first. Each is a filled path, the outline of its own ink,
     in the colour of the darkest third of its middle. Its middle line is kept as `data-mid`
     and its widths at even steps along that as `data-width`, for the in-betweener.

**Soft shading** (`src/svg/soft.c`). A wall that goes slowly from light to dark is cut into bands,
each of one colour or one even slope, and drawn with edges those bands show as contours that
nobody painted. So ink mode measures the borders between its areas in the picture, and draws
the soft ones soft. Lengths are in units, as above.

1. **How soft a border is.** At each place along it, clear of the ink, the step between the two
   areas' colours is divided by how fast the picture changes there. That gives how far the
   change is spread (as the sigma of a blur). Drawn edges come out at 0.4 to 0.8, even where
   the frame is a little blurred. A border is soft from 1.0 on, if less than 40% of its step is
   at places sharper than 0.9.
2. **Groups.** Areas that meet softly become one group, the borders that show most first. Two
   groups are not joined across what is an edge between them.
3. **Drawing one.** A group is drawn as one thing, cut out along its own outline, so its rim is
   as sharp as any other. Its largest area fills it. The others lie on that, each blurred by as
   much as its borders with those under it are spread. Each reaches beyond the outline, and under
   the ones that lie on it, so it fades only where two of them meet.
4. **The check.** The engine composes the group and compares it with the picture, in its colours
   and in how they change from one pixel to the next. An area that comes no nearer to the
   picture for being soft is made less soft, or gets its edge back. A group that comes no nearer is
   drawn flat. Small sharp things, such as lettering on a glass, keep their edges that way.

In the SVG a group is a `<g class="soft">` of paths with `feGaussianBlur` filters. The flat areas
follow it in a `<g class="flat" display="none">`, for anyone who wants to work on them, and the
in-betweener by lines reads those. `--no-soft` draws every area with an edge.

Measured on seven colour frames, 576 × 324, drawn at twice that and compared with the enlarged
frame:

| | with edges | soft |
|---|---|---|
| contours the frame does not have, per 1,000 places | 1.48 | 0.30 |
| the same, in the frame with the most of them (window panes) | 3.34 | 0.24 |
| mean colour error, in levels of 255 | 3.03 | 2.95 |

A contour counts where the drawing steps by more than 4 levels from a pixel to the next, and the frame
by less than 2 anywhere beside it. The files are about a third larger, and take about three times as
long to draw (0.3 s for a 1152 × 648 picture on this machine).

The widths were checked on straight lines at four angles, drawn black with round ends on skin
colour. From 1.6 to 6 units wide they come out within 0.1 of what was drawn. Thinner ones come
out about a unit wide and lighter: 0.6 gives 1.0, 1.2 gives 1.2.

**Measured** on 15 frames from the reference clips, at the source's size (PSNR and mean
absolute error against the frame) and at four times that, against the enlarged picture (how
much of the ink is in the same place, as overlap over union, and the mean error in L\*):

| frames | mode | PSNR | mean abs error | ink overlap | L\* error |
|---|---|---|---|---|---|
| 8 inked frames, 576 × 262 | ink | 27.0 dB | 5.3 | 95.9% | 1.35 |
| | colour | 23.4 dB | 6.1 | 81.9% | 3.34 |
| | line art | 16.6 dB | 14.4 | 70.4% | 6.07 |
| 7 colour frames, 576 × 324 and 460 | ink | 30.3 dB | 5.3 | 90.6% | 1.12 |
| | colour | 31.1 dB | 4.0 | 82.4% | 2.39 |
| | line art | 22.3 dB | 10.4 | 73.6% | 4.62 |

On colour frames, colour mode is nearer to the frame at the frame's own size: it traces the
frame itself, blur and all, while ink mode traces a sharpened one. A frame has 15–500 strokes
and 142–832 areas, and takes 1.4 s on four threads or 2–5 s on one, most of it in the network.

**Measured**, colour and line art, on frames from the reference clips (not in the
repository). Each SVG was drawn back by B1U at the frame's size and compared with the frame, on this machine:

| frame | mode | paths | segments | time | PSNR | mean abs error |
|---|---|---|---|---|---|---|
| film still, 576 × 324 (toast) | colour | 550 regions, 418 shaded | 4,347 | 129 ms | 32.1 dB | 3.3 |
| film still, 576 × 324 (table) | colour | 682 regions, 505 shaded | 5,258 | 159 ms | 31.1 dB | 3.9 |
| pencil key, 576 × 430 | line art | 107 strokes, 1 tone region | 237 | 176 ms | 29.0 dB | 1.9 |
| pencil key, 576 × 430 | line art | 206 strokes, 8 tone regions | 408 | 193 ms | 27.4 dB | 3.0 |
| the first still at 1920 × 1080 (bicubic) | colour | 564 regions | 15,138 | 1.0 s | 35.2 dB | 2.3 |

The 1080p run peaked at 169 MB. Frames of a 576 × 1024 clip took 0.32–0.42 s each
(about 1,000–1,300 regions).

**Limits:**

- In colour mode soft film frames come out posterized. Glows and blur become bands of flat or
  linearly shaded regions, and regions in low-contrast areas have lumpy outlines. Ink mode
  draws them soft.
- Faint lines go. Ink lines fainter than 8 in L\* merge into their surroundings, and
  sketchy construction lines drop out of line art at the default detail (`--detail 1`
  keeps more).
- Line-art strokes have one width each, so tapering is not kept (ink mode keeps it). Dense
  hatching (an iris drawn with many lines) thins to its outline.
- Ink mode redraws what the enlarger made of the frame, and the enlarger guesses fine detail. In
  a blurred frame it draws edges round the soft parts, which are then traced as edges, and
  small white lettering breaks up. A round glow comes out a little square, since the areas under
  the blur are.
- In ink mode, a line wider than about two units is a colour area, not a stroke, where the
  picture has other dark colours near its own lightness (a brown line in a dim scene).
- A line broken where the pencil skipped, or crossed by hair, is traced as several short
  strokes. The shading under line art is kept as flat tone regions, without its grain.
- Video frames are traced one by one, so regions can change from frame to frame.
- Transparent parts of a picture are traced over white.

## The enlarger (`b1u enlarge`)

Frames taken from compressed video have soft, smeared lines. `b1u enlarge` draws a picture at
four times its size with sharp ones.

```sh
b1u enlarge frame.png -o big.png         # 576 x 324 -> 2304 x 1296
b1u enlarge frames/*.png -o big/         # each into big/
```

The network is `realesr-animevideov3` from
[Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN) by Xintao Wang and others, trained on
anime video. Its licence is BSD-3-Clause (`src/nn/LICENSE.realesrgan`). It has 18 small
convolutions and 621,424 trained numbers. The code that runs it (`src/nn/enlarge.c`) is B1U's
own C, with no ML runtime.

- **The weights** are in `src/nn/realesr-animevideov3.b1w`, a sealed pack like any other of B1U's
  (`b1u tensor info` lists it, with its author, source, licence and SHA-256). They are the
  published numbers, unchanged, as 16-bit floats. `tools/nn/pack_realesrgan.py` made the pack
  from the copy in the PyPI package `realesrgan-ncnn-py` 2.0.0, and refuses any file with
  another SHA-256. The pack (1.25 MB) is linked into the library. A build with
  `-DB1U_NO_PACKS` leaves it out; `--net FILE.b1w` then gives it.
- **Speed.** Each 3 × 3 convolution is done on 4 × 4 blocks at once (Winograd's method). On this
  machine a 576 × 262 frame takes 1.4 s on one thread and 0.4 s on four with AVX-512, 1.7 s and
  0.5 s with AVX2, and 3.3 s and 1.1 s in the portable build.
- **The same bits everywhere.** The vector widths, compilers (GCC and Clang) and thread counts
  tried all gave the same bytes. A tall picture is worked in bands that overlap by more than the
  network can see, so no seam shows.
- **Against PyTorch** running the same network in its plain form, two frames came out the same
  but for 0.002% of the values, which were one level off.
- **It redraws.** Detail that is not in the picture is guessed: lines come out crisp, and very
  soft parts can get edges they did not have. Transparent parts are drawn over white.

`include/b1u/enlarge.h` is the C interface.

## The motion network

To draw what lies between two keys, one has to know where everything in the first goes in the
second. For inked and painted keys `b1u inbetween` asks a trained network (**Carrying**, below).

It is RIFE 4.25, from [Practical-RIFE](https://github.com/hzwer/Practical-RIFE) by hzwer and
others, trained by them on video. Its licence is MIT (`src/nn/LICENSE.rife`). It has 5,664,776
trained numbers. The code that runs it (`src/nn/flow.c`) is B1U's own C, with no ML runtime.

- **What is used.** RIFE is made to mix the picture between two video frames from both of them.
  B1U does not use that picture: between drawings it shows lines twice, or faint. It uses the
  motion: for each pixel of the picture part-way, where the same thing is in either key.
- **The weights** are in `src/nn/rife-4.25.b1w`, a sealed pack (`b1u tensor info` lists it). They
  are the published numbers; the convolutions' are rounded to 16-bit floats. `tools/nn/pack_rife.py`
  made the pack from `model.safetensors` of the Hugging Face repository `mlx-community/RIFE-4.25`,
  and refuses any file with another SHA-256. The pack (11.4 MB) is linked into the library. A
  build with `-DB1U_NO_PACKS` leaves it out, and inked keys are then in-betweened by lines.
- **Against PyTorch** running the same network with the same 16-bit weights, 25 places of a test
  picture gave the same motion to a hundredth of a pixel, for two orders of its steps.
- **The same bits everywhere.** Each output of a convolution is one sum in a fixed order, so the
  vector width, the compiler and the number of threads make no difference.
- **Speed.** A whole in-between at 1328 × 748, with this network asked up to four times and all
  that **Carrying** does, took 7 to 10 s on one thread. The 171 in-betweens of a 15-second scene
  took 7.5 minutes in four processes of one thread each, on a Xeon with AVX-512.

`include/b1u/flow.h` is the C interface.

## Setup

The sidecar is `tools/usvg/vectorize.py`. It needs:

- Python 3.10+ with `torch torchvision transformers==4.46.3 tokenizers==0.20.3
  safetensors einops addict easydict pillow tqdm`. The transformers version is the one
  the model's code was written against.
- The model: every file of the Hugging Face repository `baidu/Unlimited-SVG`, including
  `model-00001-of-000001.safetensors` (6.7 GB). Put it in
  `~/.cache/b1u/models/Unlimited-SVG`, or pass `--model DIR` / set `B1U_USVG_MODEL`.

```sh
python3 -m venv ~/.venvs/usvg
~/.venvs/usvg/bin/pip install torch torchvision "transformers==4.46.3" "tokenizers==0.20.3" \
    safetensors einops addict easydict pillow tqdm huggingface_hub
~/.venvs/usvg/bin/hf download baidu/Unlimited-SVG --local-dir ~/.cache/b1u/models/Unlimited-SVG
export B1U_USVG_PYTHON=~/.venvs/usvg/bin/python
./bin/b1u vectorize --check        # lists anything missing; "ready" when it can run
```

On a machine with an NVIDIA GPU (bf16), the model runs there. Without one, it runs on
the CPU in bf16: the model code's `.cuda()` and `autocast("cuda")` calls are redirected
to the CPU.

## Commands

```sh
b1u vectorize photo.png -o photo.svg --png         # one image; --png also writes a preview
b1u vectorize refs/ -o traced/                      # every image in a directory
b1u vectorize clip.mp4 --every 0.5 -o shots/        # a frame every 0.5 s -> frame_00000.svg ..., frames.txt
b1u vectorize key.png --engine native --mode line -o key.svg   # the native tracer, line art
b1u svg photo.svg -w 3840 -o photo-4k.png           # draw an SVG at any size
b1u animate photo.svg -d 6 --push 1.1 -o shot.avi   # one SVG with a slow push-in, with no music
b1u animate a.svg b.svg c.svg --hold 2 --fade 0.5 -o board.gif   # cross-faded board
b1u animate shots/ --fade 0.1 -o retrace.avi        # a traced clip played back as vectors
b1u animate scene.b1v -o scene.avi                  # a layered scene with music
b1u render scene.b1v -t 2.5 -o frame.png            # render and video take .b1v, .svg and traced dirs too
b1u video scene.b1v -w 1920 -h 1080 -o scene.avi
```

`vectorize` options:

- `--engine auto|native|model` chooses the tracer (above).
- `--mode auto|color|line|ink`, `--detail 0..1` and `--tolerance PX` steer the native tracer
  (`--tolerance` not in ink mode). A `--mode` alone picks it. Images other than PNG (JPEG, WebP,
  BMP) reach it through ffmpeg.
- `--no-enlarge` leaves the network out of ink mode.
- `--no-soft` draws every colour area of ink mode with an edge, also where the picture is shaded
  softly.
- `--max-tokens N` sets the decoding limit (30000, as upstream). An SVG cut off by the
  limit keeps its complete elements and is closed. The run reports this as "cut off at
  the token limit and closed".
- `--device auto|cpu|cuda` chooses where the model runs, `--threads N` how many threads it or
  the enlarger uses.
- `--keep-pad` keeps the padded square as the viewBox.
- `--no-cache` traces again even when the cache has a result.

Every result is read back by the native reader, and its shape count is reported. Any
elements the rasterizer cannot draw are listed by name.

**The cache.** The key is the image's bytes plus the options that change the output. Only
complete traces are cached, in `~/.cache/b1u/usvg` (`B1U_USVG_CACHE` moves it). A traced
image is never traced twice.

**One model load per batch.** All of a command's images go to one sidecar process, so the
6.7 GB model loads once.

**The padding is undone.** The model sees each image padded to 2048 x 2048 on grey
(127, 127, 127), as upstream does. The sidecar narrows the SVG's viewBox to the image's
own area and sets its width and height to the image's size. The SVG therefore lines up
with the source picture, and the grey border falls outside the view.

## In-betweens (`b1u inbetween`)

An animator draws the keys and the breakdowns; the in-betweens are the drawings between
them. `b1u inbetween` makes the in-betweens from key drawings. A key is an SVG, or a picture
of a pencil or ink drawing, which the native tracer first traces as line art (`--mode ink`
traces it as an inked frame).

```sh
b1u inbetween k1.svg k2.svg -o ib/ --at 0,12 --png             # two keys 12 frames apart, on twos
b1u inbetween k1.png bd.png k2.png -o ib/ --at 0,8,20 --breakdown 2 --video swing.gif
b1u inbetween a.svg b.svg -o ib/ --on 1 --ease out --overshoot 0.1   # leave slowly, pass the key, settle
b1u inbetween a.svg b.svg -o ib/ --at 0,4 --on 1 --chart 0.1,0.25,0.7   # the animator's own spacing
b1u ground shot/*.svg -o still/                                 # a shot's background, drawn once for all its drawings
b1u animate ib/ -o shot.avi                                     # play it back: cut, not cross-faded
```

There are two ways to make the drawings, and `--by auto|lines|carry` picks one:

- **By carrying**: each drawing is the nearer key, carried whole to where it is at that moment and
  traced again. The motion network says where everything goes. `auto`, the default, does this for
  inked and painted keys (drawings of the native tracer's ink mode).
- **By lines**: the lines of the keys are paired, and each is moved from the one to the other. This
  needs no network. `auto` does it for all other keys: pencil keys, and SVGs drawn by hand.

### Carrying

A cel is moved under the camera; it does not melt into the next one. So a carried drawing is not a
mix of two keys. All of it is the nearer key, so its lines keep their weight and its shapes stay
closed. Only where that key cannot know what is there, because something was in front of it or its
frame ended, does the other key show.

1. **The keys are drawn large**: a whole number of pixels to a unit, about 2656 pixels along the
   longer side (`--size`). The motion is worked out at half that size.
2. **The motion** comes from the network. Close to a key the network is unreliable: it hardly moves the
   nearer key and loses the farther one. Half-way neither is far, and there it comes closest to what
   animators drew. So it is asked for half-way only, once for all the drawings between two keys, and
   step 6 does the rest.
3. **The ground is told from the cels.** The background of a shot is one painting; what moves lies
   over it on cels. With three keys or more, the shot itself shows which is which. Up to 15 keys on
   either side are drawn small and compared: what most of them have at the same place, and what stands
   still between the two keys in hand, is ground; what moves, and what hardly another drawing has
   there, is a cel. Flat colour says little either way, so a least cut divides the two where the
   drawing has a step. A step that stands still, like the edge of a window bar, is no outline of a
   thing that moves: both its sides are ground. A second round goes by colour, for flat patches that
   the other key hides. From then on only the cels are carried. The ground is shown where it is,
   out of whichever key has it in sight, so it does not bend or drag along, and a cel's outline is not
   held back by what stands still behind it. When the camera moves, nothing is the same from one
   drawing to the next, and all of the picture is carried, as with two keys.
4. **What holds still, holds.** Where both keys show the same thing at the same place (five by five
   pixels, no colour more than 4% off), a move of up to two pixels is taken as none.
5. **The motion is calmed.** As it comes, it swings by a pixel or two across every line and squeezes
   lines. Each place takes the mean of the motion round it (within 12 pixels), weighed by nearness,
   by how alike the motion is, so that a border between two moving parts stays, and by how much is
   drawn there, since lines know where they go and flat colour does not.
6. **The motion is timed.** A thing should go from where it is in the first key to where it is in the
   second straight, and by the share of the way that the timing chart says. So each place is shifted
   to where it belongs at that moment. That needs both ends. Where only one key shows a thing, it
   takes the shift of what is round it and goes its way. This is what makes slow in and slow out,
   winding up and overshoot come out right.
7. **Lines keep their shape.** Where a part was drawn anew (the spikes of hair in the wind), there is
   nothing to find, and the network's guess bends or notches lines that run smoothly in the key. The
   motion along a line shows it: how much it draws the line out, and how much it turns one stretch of
   the line against the next. That is taken twice: over 3 pixels each way, which finds hooks and
   steps, and over 12 along the line, which finds notches and bumps too wide to look bent at any one
   place. So, on cells of 4 by 4 pixels, a line keeps its own motion only as far as it is not bent
   (half of it at 10%, hardly any at 20%). Near a bend, that also goes for what the two
   keys do not agree on: the stretch between two bends is not bent, but as wrong as they are. For the
   rest, the line goes with what is round it (within 48 pixels) as one stiff piece: moved and turned,
   not bent. Only what is of the same thing counts: what lines run to, and what lies inside them, but
   not what is on the other side of the ground, by which the largest flat areas are meant. (A scarf's
   edge that flutters close under a still spark is not held back by it.) What the motion folds over or
   draws out, where one thing passes into another, is not counted as drawn.
8. **Flat colour goes with the lines.** Flat colour does not show where it goes, and the network guesses.
   A wrong guess beside a line pulls in a bit of the next line or frays the edge of this one. So only
   what is drawn has a say, and flat colour goes with the lines nearest to it. Steps 7 and 8 are done
   three times over, because what is mended carries what is next to it.
9. **Which key shows.** Wherever the two carried keys differ, each place is given to one of them. The
   nearer key has it unless the drawing would be torn, that is, unless places side by side would show
   what is not side by side in the key. Half-way between the keys neither is nearer, and each place
   may go to either. A least cut (`src/core/cut.h`) weighs tears, the steps along the border between
   the keys, and places outside a key's frame against each other. The first few pixels outside count
   little: lines that the frame cuts are drawn on there as they are at its edge. From 16 on, the key
   is taken to know nothing.
10. **The better of two.** The network works in steps, from coarse to fine, and their order can be
    chosen: coarse steps find big moves, fine ones put lines on lines. Going over the coarse ones twice
    comes closest to what animators drew, and steps 2 to 9 are done with that. Where the drawing comes
    out torn or bent, they are done again with another answer: with two keys, one in an order that
    starts less coarse; with a known ground, where the first was found on the cels alone, the ground
    laid over with its own mean colour, one found on the whole pictures. The better has fewer tears and
    bends, and its two carried keys agree more: where things really go, both keys show the same thing.
    Half-way, steps 7 to 9 are also done with the other key as the one the drawing is made of. Tears
    within 16 pixels of the picture's edge count a tenth: things come in and go out there, whichever
    way it is.
11. **It is drawn and traced again.** The key is painted at full size, each pixel by a cubic through 16
    of the key's, and the ink tracer makes the drawing of it. The SVG's comment says how it was made.

Not carried well:

- a part the animator redrew in another shape stays in the nearer key's shape until the middle, and
  is in the other's after it, as in the lines' way (no shape is melted into another);
- a swing of a large part of the frame between two drawings: the network can lose it;
- the move between two keys is straight. `--straight`, `--match` and `--tolerance` have no effect.

### The ground, drawn once

Every drawing is traced on its own, and so the background of a shot comes out a little different in
each, and shimmers. A studio paints it once and lays the cels over it. With three carried keys or more,
so does `b1u inbetween` (`--no-ground` leaves it out), and `b1u ground a.svg b.svg c.svg ... -o dir/`
does it for drawings that are there already, such as every drawing of a shot traced from film:

1. The keys (at most 24, spread over the shot) are drawn small and compared, each with each. In each
   place the one that most of the others look like leads.
2. The mean of all that look like it there is drawn large and traced. That is the ground: the
   painting, and all that stands still for most of the shot.
3. Each drawing is laid over the ground, cut out to where it does not look the same. It is held
   against that mean, by the colours within a place round (12 of 255 more or less), so a line may lie
   up to a pixel off. Where the ground did not come out like the mean, each drawing keeps its own.
4. A line that is only a little off is not cut up, a bit from here and a bit from there. Beside
   something that moves it is the drawing's own, for up to 8 cells (of 4 by 4 places at 1152 across);
   further on it is the ground's. Where the tracer drew the ground a little off the mean, the
   drawing's own goes on for 2 cells, so that no edge of the ground shows at the border.

The file holds the ground (`<g id="ground">`), the cut-out (`<clipPath id="moves">`) and the whole
drawing. Nothing is lost: without the clip path the drawing is as it was. In a drawing that shows
nothing of the ground, all is left as it is.

How much it helps, on the seven shots of a 15-second scene of an anime episode with painted
backgrounds. For the traced drawings, in the parts where the film stands still, from one drawing to
the next:

| shot | places that change by over 12 of 255 | with the ground drawn once | mean change | with the ground |
|---|---|---|---|---|
| the knife | 1.490 % | .273 % | 1.237 | .110 |
| the sandwich | 1.633 % | .382 % | 1.412 | .185 |
| the egg | 1.073 % | .531 % | .918 | .253 |
| eating | .787 % | .199 % | 1.250 | .190 |
| the phone | .476 % | .145 % | .487 | .077 |
| the balcony | .453 % | .238 % | .263 | .092 |
| the mug | 1.240 % | 1.073 % | 1.179 | .405 |

It is only for shots in which the camera stands. When it moves, hardly anything is the same from one
drawing to the next, and the drawings stay as they were.

### By lines

**Pairing the lines.** The keys' lines are paired in one of three ways:

- by element id, where the keys share ids;
- by drawing order, where the keys are built the same way (one key edited from the other),
  unless the pairs then lie far apart;
- otherwise by geometry. The first key is registered onto the second. A similarity for the
  whole drawing comes first, kept only if it fits better than no move. Then three
  placements are made, each finished by a smooth displacement field refined coarse to
  fine, and the lines' moves are chosen together, from a grid of moves and from what the
  three say (**Moves chosen together**, below). The three are:
  - the pieces of line, each placed by its own similarity. Placing starts from what has
    not moved. Each piece joined to a placed one is turned about the point where they
    meet, by the turn that lays it best on the other key (searched all round), and then
    fitted with its neighbours. So an arm finds its new angle about its shoulder however
    far it swung.
  - the whole drawing's similarity alone.
  - the whole drawing's similarity, then the drawing's flow between the keys as a block
    matcher finds it. Blocks of the first key, drawn soft, are found in the second by
    correlation, coarse to fine, and the flow is smoothed. This follows what moves inside
    a still outline: a face turning under hair that stays, where the nearest line would
    pull each feature onto the hair.

  **Moves chosen together.** A smooth field, or a piece fitted on its own, takes a line to
  whatever lies nearest. So where two things side by side go different ways (a face that
  slides down inside a head whose outline holds still, as it nods; a lock of hair over a
  brow), the lines of one are pulled onto the other's. So both drawings are cut into short
  pieces of line, and the pieces' moves are chosen together, for the least total of:

  - how far each piece, so moved, lies from the nearest line of the other key that runs its
    way (squared, up to nine sample spacings: a line the other key has not costs that much
    and no more, wherever it goes);
  - how differently two pieces move that follow on along a line, or lie near each other
    (squared, up to twenty sample spacings: things may part, and it costs that much and no
    more). A tie between two lines is as strong as where they lie further apart, in one key
    or the other. A brow drawn across the hair in one key and clear of it in the other goes
    with the face.

  A piece may take any of 33 × 33 moves round the whole drawing's, or go where one of the
  three placements has it: an arm swung about its shoulder goes further than the grid
  reaches. A low total is searched for by sequential tree-reweighted message passing
  (V. Kolmogorov, 2006), which need not find the lowest.

  It is solved from the first key and from the second, each on its own, then once more
  each from the other's answer. Where the two differ, the one that costs both keys less
  stands, a region at a time. From one side only, the brows of a face that slides up can
  look at home where the eyes were. A line has a partner when it leads to a line that
  leads back to it. Then twice more: what has a partner is taken, and a line without one
  looks only among what is not. A last smooth field, by the lines that found a partner,
  finishes the placement.

  This replaced a choice between the three placements: the one that fitted best and bent
  the drawing least was kept for all of it.

  Where a region holds still beside one that moves, the smooth field mixes the two motions:
  an eye that slides with the face under hair that holds still lands part way, on a strand
  of the hair, and would pair with it. So each small region of the first key (its points
  within one and a half line spacings of a middle, the middles a lattice half a region
  apart) tries the other motions the field gives round it, within four spacings. Each is
  refined by a few steps of shifting the region onto its nearest like lines of the other
  key, and scored by the share of the region's points that then lie on a line of the other
  key running their way. A region that one of them lays on the other key better than the
  field does, by three tenths of its points or more, takes that shift. A line takes the
  shifts only where most of it was voted to move, so the tip of a strand that reaches into
  an eye's region stays with its strand.

Each line of the first key is then paired with the line of the second it lands on, a run
of points at a time. A line keeps to one partner: points that land on a neighbouring line
(the top of an eye on the lid above it) are moved onto the line most of it lands on. The
runs must follow each other along the partner in the order they follow each other along the
line, one way round: of the runs on one partner, the in-order set with the most points is
kept, and a run squashed to a point or folded back on itself is dropped. A line paired
piece by piece in a jumbled order would cross itself on the way. Each run is re-aligned in
order along both lines, so it neither folds back nor lags. Then it is grown from its ends
along the same line, the way the run goes, while the next points keep to the run's own
move. Last, the points are spread evenly along each run, and all the way round a closed line
paired whole, so a line does not stretch in one place and bunch up in another. A traced line
that ends where it starts (line art draws a ring as an open stroke) is taken as a ring.

A line or tone that only one key has is in the drawings of that key's half of the move,
whole (a pencil key's shading is the exception: see **Tone** below). It is not drawn on like
a pen writing, and not faded. It rides on the paired lines
around it, in one piece: each point follows a similarity fitted to the nearest moving
lines, across them more than along them, held near no turn and no change of size. So an
eyelid drawn on one key stays on its eye, straight and its own length. Neighbouring points
fit their similarities to slightly different lines, so their carries differ a little, and
a line whose surroundings move different ways could fold on itself. So each point is
carried as a straight line through the carries of its neighbours along the line (within
about a vertex spacing) places it. A carry that slides, turns or evenly stretches the line
is kept as it is. Where a paired line
is longer in one key (a strand of hair that grows), the extra part is taken the same way: it
rides the lines round it and is in that key's half, whole. Only the parts both keys have
carry the mesh below, so a guess at where the other key would have a part never pulls on
the lines that are paired.

**Contours drawn twice.** A pencil key often goes over a line twice, and the tracer then
finds two strokes lying on each other. Where only one key has the second stroke, it is a
line only one key has, and the lines round it carry it. Where another line moves its own
way close by (a lock of hair swinging in under the line of a head), the carry is a blend of
the two, and the stroke parted from the line it is drawn on by more than its width (5.2 at
the middle drawing in the unit test). So each point of such a stroke that lies within half
the two lines' widths of a paired line, beside it (not past its end), and running the same
way within 30 degrees, is held where the key has it from the nearest point of that line:
along the line and across it, as the line runs in each drawing. The stroke's points off the
line move with the nearest points held, less and less over six times that move (four
sample spacings at least), so where the stroke leaves the line it bends smoothly away. A
line a lid times is left to the lid. On the reference clip this keeps the back of the head
(drawn twice in key 5) and the shoulder (twice in key 3) one line in the in-betweens, not
two lines opening apart. The scores barely move: F at 2 px .518, .579, .682, .614 and
.867 (against .516, .580, .679, .612 and .867); 55 line ends poke through a line, as
before, and those of lines only one key has cross it by 3.1 at the median (3.5); 609
touch (610).

**Eyes that open and shut.** A lid is drawn heavier than the lines round it. A line is
heavy if it is at least a fifth wider than the drawing's median line width and darker by
at least 0.15 than its median lightness (black 0, white 1), both medians weighted by length. Heavy
pieces that touch are taken as one, but for closed lines: an iris ringed dark is no lid.
A heavy feature can be more than its lid: the animator may draw the top of the iris heavy under
the lid, or run the lid's end on down and back round the iris. The lid is the feature's upper
edge: each point no more than three sample spacings under the feature's top, the top taken
within two spacings either way along it, over the feature's other lines there. The stretch of a
point's own line through that window is not over it, so the steep ends of a lid that arches
down to the corners are lid too. What hangs under the edge belongs to the eye under the lid. Where
one key has an eye shut (a heavy line curving down between the corners) and the other has it
open (a heavy lid arching up over the iris), the two heavy lines are paired along the eye,
corner to corner: each point with the point as far along the other line. Before they are
compared, the first key's line is carried by the face's own move there, the middle move of
the light lines round it. Two heavy lines are a candidate pair when:

- both lids are long and thin (across, their spread is at most a quarter of their spread
  along), not rings;
- they lie the same way, within about 30°;
- neither spans more than twice the other along the eye, and they overlap along it by three
  fifths of the shorter;
- they lie near each other: within three pairing reaches (a reach is the larger of three
  line spacings and 1.2% of the drawing's diagonal), or three fifths of their span along
  the eye if that is more. Where what lies between them says they are a lid (below), up to
  one and a quarter times their span: a head that nods as the eye shuts carries the shut
  line further down.

Of the candidates, the nearest pair is taken first, and each line is used once. A pair is a
lid only if it opens or shuts. Its points must move against the face by half a pairing
reach or more on average. Its ends, near the corners of the eye, must move on average at
most half as far as its farthest point. A heavy line that moves whole, ends and all, is a feature moving
with the face, and is paired as any other line.

Unless what lies between the two lines says it is a lid. An eye drawn open with its lid's
ends free (short of the lower lid) and squeezed shut low, where the lower lid is, has its
whole lid come down, ends and all. Then the band between the two lines (inside it, more than a
sample spacing from either) holds the iris in the open key and next to nothing in the shut one.
An eye opens upward, so the open key is the one whose line is the upper (a line that comes down
over the eye from above it, a brow lowered as the eye squeezes, is no lid). Only lines without a
partner in the other key count: the hair round a brow that comes down with the face lies in the
band too, but both keys have it. A pair whose ends move with it, or that lies further apart than
three reaches, is a lid too when either:

- the band holds, in the open key, at least as many such samples as the lid spans in sample
  spacings, and in the shut key at most a quarter as many. Every line counts that is not on an
  edge of a lid, so an iris drawn as dark as its lid counts too. (Not where the placement lays
  half of either line on the other: such a pair needs what follows);
- or the lid is at least a pairing reach long, and the band holds half as many samples as that
  or more in graphite in the open key (stroked grey, red, green and blue within 10 of 255 of
  each other), and a quarter of those at most in the shut key. The open key draws its iris there
  in graphite. The shut key may shade the lid there, a shadow's edge in colour or a highlight,
  but draws no graphite line.

A lid rides on the face as a line only one key has does, but it blends between its own two
keys. Each point is carried with the face from both keys and mixed by the drawing's share of
the move. So the lid comes up over the eye a share of the way at a time, flattening as it
goes, and keeps its curve. It is not a tent of straight sides. What only the open key has
under the lid (the iris, the pupil, the lower lid) shows where the lid has uncovered it:
each point of it is drawn once the lid has swept past it, and not before. Besides:

- a point past an end of the lid, along it (within a third of the lid's length), is drawn
  once that end has swept past it. The eye goes on beyond the lid's heavy line;
- a point a little past where an opening lid stops, up to three sample spacings (the top
  of the iris, drawn up to the lid and under its line), shows only at the key. Shutting,
  one a little short of where the lid sets off is covered from the first in-between;
- a line the lid sweeps over in less than half of it (a strand of hair whose tip reaches
  under a lid) is not uncovered piece by piece. It keeps to its half of the move, whole.

What hangs under the open key's lid (the top of the iris drawn heavy, the lid's end running
round the iris) is part of the eye under it. Shutting, the lid covers it as it comes down, as
it covers the iris. Opening, it is uncovered with the iris, and the shut key's line folds onto
the lid's edge alone. A lid times only its open key's lines. What the shut key draws over the
lid (a shadow's edge, a highlight, the tips of a fringe reaching down over it) is no part of
the open eye. The lid does not uncover it as it shuts; it comes in, or goes, at the middle
drawing, as a line only one key has does.

A lid also parts what can pair. A line in the opening of the open key's eye (three quarters of
its points or more between the open lid's line and the shut lid's, the first key's carried by
the face's move) is behind the lid in the shut key. What the shut key draws over its shut
lid's line, along it, is on the lid or over it. The two never pair, however near they lie. So
a line of the iris that runs beside the edge of a shadow on the shut lid is covered as the
lid comes down, and the shadow comes in at the middle drawing.

A fill partly uncovered is closed by a straight edge between the two points where the lid
crosses its outline, and the corners there are kept, so the fill never rounds up over the
lid. Its outline is drawn only along the uncovered part. The lids are drawn last, over what
they uncover. This holds with the head moving too, and over three keys (shut, half open,
open) each gap opens its own share.

A key drawn half open has its iris cut along the lid: the iris's lower part, closed where the
lid crosses it. Between that key and the open one, the iris is one shape that the lid
uncovers, not the cut shape stretched into the whole one, which would dent it as it goes. A
line is cut when a run of it at least a line spacing long, but not all of it, lies along its
key's lid (within half the lid's width and a sample spacing of the lid's middle). A cut line
and the line of the other key it lands on are one line drawn twice when the smaller one's
uncut part lies on the larger, carried by the face's move, nine in ten of its points within
two sample spacings. Then only the larger (the uncut one, or the one cut less) is drawn, and
the lid's sweep uncovers it (opening) or covers it (shutting). It is drawn where the cut one
was among the shapes, so the pupil stays over the iris. From the shut key to the half-open
one, the cut iris is uncovered like any other part only the half-open key has, and its cut
edge, which lies where the lid stops, stays under the lid until the key.

**An eye moves as one.** Between two keys that both show the iris (half open and open), its lines
used to pair one at a time. Such short lines fit whatever lies near about as well as what they
are, so they went part of the way and both keys' irises showed side by side. Now what the less
open key has under its lid, down to half the lid's length below it, is laid on the other key's
lines by one move, the one that fits it best within half the lid's length of the lids' own:

- the strokes there must say where the eye goes: as many samples as the lid is long, running more
  ways than one (a lower lid alone slides along anything). What runs along the lid itself, an iris
  closed along it, says nothing;
- a line that lies on the other key's where the lids take it as well as where the eye goes stays
  with the lids. The lower lid holds still while the eye looks aside;
- three in four of the samples must then lie within two sample spacings of the other key's lines,
  and more of them in lines that key draws whole than in lines it has not. The eye is then one:
  each line the other key draws whole is drawn as that key has it, moved by the one move and cut by
  the lid. It has the look of the one iris at each key;
- where no one move does that, the animator drew two different eyes, and each key's is in its own
  half of the move.

**An eye that looks aside under a lid that stays.** Here the lids hold still but for the face's
own move, and the iris and the pupil slide behind them. The placement carries what touches alike.
So it tore the iris off the lid, stopped it short of the lid, or slid the lash line along itself.
Now each pair of heavy lines that moves with the face is tried for an eye under it, as above, with
these differences:

- either key may be the one whose lines are laid on the other's, and the outline of a tone counts
  too when the other key has a tone of its colour there: an iris drawn as a flat colour has no
  other line. A pupil the lid cuts, drawn across it, goes with the eye;
- the lids' own move is taken from the lines of theirs that are the same in both keys, laid end to
  end. The eye goes as one when its move differs from that by more than two sample spacings, and
  either lays a tenth more of the eye on the other key's than the placement does, or the placement
  slides a line of the lid's by over two sample spacings along itself. The lid, a lash that joins
  it and the lower lid are then laid end to end on the same lines of the other key;
- an outline that the lid cuts at a different place in each key is made one line, as far as
  either key draws it. The lid shows more of the iris on one side in one key and on the other side
  in the next. What one key alone draws goes by the same move, from the end of what both draw.
  Where neither key draws the iris's top, under the lid, it is closed over by a smooth curve. An
  outline the animator closed along the lid is opened there: that edge is the lid's;
- in each drawing the lid cuts the iris where the lid is then. What one key alone draws shows,
  outward from what both draw, up to where it is as close under the lid's line as the iris comes
  in the keys.

On the reference blink, the near eye now shuts as a lid from key 1 to key 3 and from key 2 to
key 3. Before, it changed at the middle drawing. Its shut line in key 3 lies 27 to 30 away,
past three reaches, as the face nods while the eye shuts. Key 3 shades the lid in lavender:
the band holds 54 of its light points against key 1's 61 (52 against key 2's 60), but of
graphite 6 against key 1's 60 (none against key 2's 60). In key 2 the lid's line also runs on
down round the iris, too thick to be a lid whole (across, its spread is over a third of its
spread along). Half way, the lid is half way down over the iris. Two more pairs change. The
far eye's lid in 1 to 3, found before, is now its upper edge: the five points hanging under
it are covered as it comes down. And the mouth, open in key 5 (its outline heavy) and shut in
key 7, closes with its upper edge coming down. On the five triplets (on twos), and between
each pair of keys on ones:

| | before | after |
|---|---|---|
| ink switching at the middle drawing, triplets (px) | 2,030, 2,602, 2,246, 1,532, 1,061 (9,471) | 2,002, 2,602, 2,246, 1,532, 1,021 (9,403) |
| ink of the first key gone at the middle drawing (px) | 470, 676, 482, 378, 294 | 441, 676, 482, 378, 266 |
| ink one frame after the first key, more than 2 px from any of its (px) | 31.1, 0, 0, 0, 0 | 0, 0, 0, 0, 0 |
| ink one frame before the second key, more than 2 px from any of its (px) | 25.2, 40.0, 38.6, 13.3, 46.4 | 26.4, 40.0, 38.6, 13.3, 46.4 |
| lines turning back on themselves in the in-betweens, triplets | 65, 29, 37, 34, 28 | 48, 29, 37, 34, 30 |
| middle drawing against the animator's, F at 2 px | .516, .582, .684, .614, .868 | .510, .582, .685, .614, .869 |
| line ends poking 1.5 or more through a line / touching one | 53 / 611 | 53 / 613 |
| six neighbouring pairs: ink switching (px), pokes, touches, turn-backs | 7,259, 51, 606, 198 | 7,264, 51, 605, 200 |

Pairs that a lid parts are three lines on this blink: the right side of the near eye's iris
from key 1 to 3, and two short strokes at its top from 2 to 3. Each had paired with the edge
of the shadow key 3 draws on the lid, and stood over the lid for a few drawings. Now the lid
covers them. Nothing else in the drawings changes. Over the five triplets the switching ink
goes from 9,403 px to 9,417, the first key's ink gone at the middle from 2,243 to 2,253, the
ends poking through a line from 53 to 52, and those touching one from 613 to 618; over the six
pairs, the switching ink from 7,264 to 7,273 and the touching ends from 605 to 601.

The 31 px that came in one frame after key 1 were the fringe's teeth: key 3 draws them down
over the shut lid, and the lid uncovered them as it passed. Now they come in at the middle
drawing. The middle drawing of 1 to 3 scores a little lower against the animator's, which
still has the eyes open there: the animator shuts them late.

**Features drawn anew.** Sometimes the animator does not move a feature from one key to the
next but draws it anew. An eye squeezed shut in one key (a short heavy lid, the iris peeking
under it) is open in the next (a long heavy lash line, the iris, a pupil), drawn so
differently that the two heavy lines are no lid: one spans more than twice the other, or
they lie apart. Or an ear is redrawn as the head turns. The lines round such a feature still
pair with whatever lines of the other key lie nearest, and half way they make a tangle: the
shut lid and the iris under it pulled onto the open iris, crossing it. So:

- each key's heavy lines are joined into features, as for lids. A feature has a counterpart
  when half of it or more lies on a lid or a cut line, or is paired with a heavy line of the
  other key;
- two features without one, each at least a line spacing long, that come within a line
  spacing of each other (the first key's carried by the face's move) are a feature drawn
  anew. They are not if they are one line drawn twice: half the shorter one or more within
  two sample spacings of the other. Smaller features without a counterpart near either of
  them join them;
- a line is round the feature when most of it lies within a line spacing of the feature's
  heavy lines in its own key. A line of the first key round it, paired with a line round it
  in the second, is left unpaired.

Each key's drawing of the feature is then drawn whole in its half of the move, carried by
the face round it, and the feature changes at the middle drawing: a cut from one drawing to
the other, never the two pulled across each other. No half-open drawing is invented between
them. Where the face's move lays the heavy lines on each other, they are counterparts: an
open eye shutting, its lash line carried down onto the squeezed lid, turns from one drawing
into the other.

On the five triplets of the reference clip (the first and last keys in-betweened, on twos),
lines are left unpaired in all five: round the near eye (keys 1 to 3; 2 to 4, with the brow;
4 to 6, as it opens from squeezed shut), round the far eye (3 to 5) and round the ear as the
head turns (5 to 7). The middle drawing scores a little lower against the animator's own (F
at 2 px .491, .579, .678, .611 and .870, against .492, .581, .680, .613 and .882). Where
the animator drew the feature half way, the middle drawing now shows one key's drawing
whole. In the in-betweens, line ends touching a line fall from 669 to 648. Line ends poking
1.5 or more through a line go from 74 to 76: two fewer in 2 to 4, four more in 3 to 5. Those
four are at two places where two lines lie along each other, away from the eye that changed,
and a hundredth of a pixel tips them either way.

**Lines the pairing loses.** Some lines of the first key lie on a line of the second and are
still left unpaired, so they pop at the middle drawing: the first key's line goes and the
second's comes in. Two causes:

- the second key draws the line in pieces, broken where the first key's is not (a tracer
  breaks lines where it will). A thin fold whose two sides lie a few pixels apart is the
  plain case. Its points snap side by side onto the second key's two lines, but a line keeps
  to one partner, so the side that landed on the other line is moved onto the partner, 4
  away. The fold then runs out along one line and back, a run folded back on itself, and
  is dropped whole;
- the field carries the line a pairing reach or more off its counterpart, as a jaw that
  turns with the head beside a neck that holds still.

So each line of the first key that would vanish (too little of it paired) is fitted again
on its own. From where the field carried it, the similarity that lays it best on the second
key's points that no paired line reached is found by a few rounds of taking, for each of its
points, the nearest such point running its way, then fitting (turned 30° at most, scaled by
0.8 to 1.25). Where 80% or more of the line then lies within 1.5 sample spacings of those
points, and half of it within 0.75, it pairs with them where it lies on them. Longer lines
go first, and what one takes the next cannot. The lines round a feature drawn anew are left
out, in both keys, so the feature still changes whole at the middle drawing: fitted, parts
of a squeezed-shut eye went onto the open one, and the eye half turned and half popped.

And a line of the first key that does vanish now lets go of the second key's points it had
reached. Before, they were drawn by neither line from the middle drawing to the key: gaps
in the far eye's upper arc and in a hair clip, 3 to 5.

On the five triplets of the reference clip (the first and last keys in-betweened, on twos):

| | before | after |
|---|---|---|
| ink of the first key gone at the middle drawing (px) | 680, 735, 728, 515, 712 | 545, 680, 524, 378, 309 |
| ink of the second key in from the middle drawing (px) | 1,878, 2,007, 2,119, 1,381, 1,202 | 1,796, 1,955, 1,975, 1,251, 836 |
| middle drawing against the animator's, F at 2 px | .490, .579, .676, .610, .869 | .498, .578, .683, .608, .866 |
| line ends poking 1.5 or more through a line / touching one | 75 / 638 | 77 / 638 |

The collar's fold (5 to 7) now moves from key to key instead of switching. Scored in a small
box round each of the 63 lines fitted again, against the animator's middle drawing, 20 are
nearer it than before, 22 the same and 21 further, most by a hundredth or two. The far moves
hold up: the seven short lines moved more than half their length (7 to 17), taken out again,
score lower round them every time (round a lock of hair .24 against .40, round a strand by
the ear .35 against .48). The largest losses (.10) are where the two keys draw a feature
differently and not heavily, so it now changes over the move rather than at the middle
drawing. A nose angular in one key and round in the next (5 to 7) is half way between, more
pointed than the animator's, which is already round there (.90 against 1.00 round it).

**Lines the field carries a line spacing off.** The field bends a line with the lines round it.
From key 1 to key 3 of the reference clip the head nods and the face slides down it, about 20,
while the hair over the brow holds still. The field there is a blend of the two: it carried the
shadow loop down the nose 10 down and 4 right, where it moves 20 down, two line spacings short.
Fitted again from there, the nearest free points were the lines beside it, so the loop failed
the test and vanished, and key 3's nose came in at the middle drawing: the nose switched. The
field placed by block flow moves the nose the right way (1 right, 20 down), but it bent the
drawing more, and lost to the whole-drawing field in every pair of the clip. Voting region by
region between the two fields, or blending them, traded one tear for another across the clip (one
tooth of the fringe slashed across the others), and neither was kept. (The moves chosen together
came later. They carry the face down with the nod, and this still takes the lines they leave a
spacing off.)

So a line two line spacings long or more is also fitted from its own shape: drawn as the first
key has it, its middle where the field put the line's, then moved to the place within three line
spacings that lays most of its points within 1.5 sample spacings of the second key's free points
running its way (tried every two sample spacings, then at each one round the best). That fit is
tried only where the place is a line spacing or more from where the field put the line, and is
the only one: no place a line spacing or more from it lays more than 60% as many points. A strand
among strands lays as well on the strand beside its partner, and a short line lays somewhere by
chance, so both are left to the field. From that place the fit runs as the first does and must
pass the same tests. Where both fits pass, the one that lays more of the line on the second key
is kept, the field's on a tie. In the unit test, a loop that moves 16 down past a stroke only the
second key draws, above where the loop was, switched at the middle drawing; it now pairs and is
half way down there.

On the clip it takes nine lines in the eleven runs (the six neighbouring pairs and the five
triplets), each looked at in the in-betweens:
- the nose's shadow loop (62 points, 61 laid on, the next best place 27) and the side of the
  nose, 1 to 3. They move down with the face, the loop at 176, 179, 183, 189 and 192 on twos,
  where before key 1's held still to the middle drawing and key 3's came in there;
- a lock of hair, 2 to 4, and the outer contour of a lock, 3 to 5, which moves 28 onto key 5's;
- the top edge of a hair ornament, 1 to 2, which moves up with the ornament (14);
- a tuft and a stretch of the head's outline (1 to 2, 3 to 4), which the field's fit paired too.
  The shape lays them closer (21 points of 21 on, against 17; 28 of 28, against 27);
- two shadow patches (3 to 5, 5 to 7). The second's grey moves 14 with its patch and lightens,
  rather than fading where it was while key 7's pale patch grows. At the middle drawing it is
  right of the middle, where the animator's key 6 has it.

| | before | after |
|---|---|---|
| ink switching at the middle drawing, triplets (px) | 2,286, 2,644, 2,357, 1,532, 1,096 | 2,130, 2,622, 2,285, 1,532, 1,098 |
| ink of the first key gone at the middle drawing (px) | 554, 706, 528, 378, 310 | 470, 676, 499, 378, 310 |
| middle drawing against the animator's, F at 2 px | .518, .579, .682, .614, .867 | .515, .583, .684, .614, .867 |
| line ends poking 1.5 or more through a line / touching one | 55 / 609 | 55 / 612 |
| six neighbouring pairs: ink switching (px), pokes, touches, turn-backs | 7,575, 49, 628, 198 | 7,540, 49, 622, 198 |

F moves by under a hundredth either way. The five triplets take as long as before (12 s).

**Lines that fail alone, refitted as a group.** Where a key draws fine detail, the tracer breaks
it into short pieces: an iris drawn as a mesh of strokes, or a cluster of small pieces on a
collar. The two keys break it in different places, so a piece of the first key snaps by turns to
two or three pieces of the second and keeps no run long enough on any of them. In the far eye
from key 5 to key 7, one piece snaps 3, 1, 1 and then 7 times to two pieces of key 7, and another
snaps to three. Nor does the refit above take such pieces: it tries a line alone only when it is
a line spacing long or more, and the longer of those two failed its fit alone. Both went out at
the middle drawing as key 7's pieces came in.

So, last, the lines of the first key still unpaired are clustered where they come within a line
spacing of each other. Each must be three samples long or more, and the outlines of fills
(tone), lids and cut lines are left out. A cluster of two lines or more, with at least two line spacings of
samples, is shifted as one. It starts from the field's mean carry of it and moves to the place
within three line spacings that lays most of it on the second key's free points, found as for a
line's own shape. That place must be the only one: no place a line spacing or more from it may
lay more than 60% as many points. The cluster is then fitted as one, as a line is, and taken on a
line's terms: four fifths of its points on free points, and the median within 0.75 sample
spacings. Lines round a feature taken as drawn anew are clustered too, since a group of them that
lands whole on the second key was not drawn anew. The pass runs even where no line was refitted
alone. A fringe's teeth are the case it does not reach. A cluster of four teeth from key 2 to
key 4 lays 67 points at its best place and 55 at a place a line spacing away, so it has no one
place and is left. In the unit test, an iris drawn as four short strokes, which the second key
breaks half a stroke round from where the first does, held still to the middle drawing and then
jumped to the second key's place. Now its strokes pair, and it is half way there.

On the clip it takes five clusters in the eleven runs, each looked at in the in-betweens:
- the far eye's iris, 5 to 7: 17 of its 19 points lie on the second key at the best place, 8 at
  the next best, and the fit lays all 19 on. The two pieces now move into key 7's;
- the pieces on the collar, 3 to 5, 3 to 4 and 4 to 5;
- the tip of a lock of hair at the right of the head, 3 to 4. Its two lines lie round a feature
  taken as drawn anew; 22 of their 22 points lie on at the best place, 9 at the next best.

On the five triplets (on twos), and between each pair of keys on ones:

| | before | after |
|---|---|---|
| ink switching at the middle drawing, triplets (px) | 2,030, 2,602, 2,285, 1,532, 1,093 (9,542) | 2,030, 2,602, 2,246, 1,532, 1,061 (9,471) |
| ink of the first key gone at the middle drawing (px) | 470, 676, 499, 378, 310 | 470, 676, 482, 378, 294 |
| middle drawing against the animator's, F at 2 px | .516, .582, .684, .614, .867 | .516, .582, .684, .614, .868 |
| line ends poking 1.5 or more through a line / touching one | 53 / 610 | 53 / 611 |
| six neighbouring pairs: ink switching (px), pokes, touches, turn-backs | 7,379, 51, 606, 198 | 7,259, 51, 606, 198 |

**Line ends that turn over.** A line's end can turn the other way between the keys: a mouth's
corner drawn turned down in one key and up in the next, the lip between them only moved. The
field carries the lip and its corner together, and the pairing lays the first key's corner on
the second key's, the only line there, so the in-betweens swung the corner round through the
lip: a sixth of the way it pointed down and out, and from the middle drawing the joint kinked,
7.5 to 9.4 off where the mouth belongs. So each run of a line paired along one line of the
other key is laid on its partners by a similarity, each point weighted by how far its partner
moves on along the other line (points the pairing pressed onto one place count little). Where
three points or more at either end of the run, so turned, run against their partners' way
(turned more than 134° from them), they are no longer paired, with the points next to them
still turned more than 60°. That end is drawn anew: the first key's rides with the line till
the middle drawing and the second key's comes in there, as a feature drawn anew changes. The
rest of the line is laid along its partner again. A stretch that turns over inside a run is
left alone: there the line folds, and keeping the order along the other line presses it flat.
A closed line paired all round one line has no ends. Cut wherever the line turned over, the
inner cuts tangled a hair clip on the reference clip (3 to 5) and poked more than before.

The mouth now moves 14 down whole, the first key's corner on it till the middle drawing and
the second key's from there, within 0.14 of where it belongs. On the five triplets of the
reference clip (the first and last keys in-betweened, on twos):

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .498, .578, .683, .608, .866 | .507, .589, .682, .610, .870 |
| line ends poking 1.5 or more through a line | 11, 18, 24, 14, 10 (77) | 11, 12, 20, 12, 10 (65) |
| line ends touching a line | 638 | 652 |

Of the 15 pokes gone, the deepest are a line only the second key has crossing the top of the
head (8.4, 4 to 6), and short pieces only the second key has poking through the near eye's
dark line at its bottom (up to 6.1, 2 to 4 and 3 to 5): in 2 to 4 a tail that hooked out of
the eye. Three are new, in the fringe (4 to 6, up to 3.7), which crosses itself as much
before as after. The ends touching a line that come and go all touch
it exactly (0.00 deep): they are junctions held, not crossings.

**Rings paired along part of their length.** A closed line pairs point by point as any other,
but a line keeps to one partner, so a ring whose partner is an open line, or part of a line,
has points left without one. They went where the field put them, and the ring was drawn
closed through them up to the second key, which has nothing there: they went only at the
key. A ring the second key draws as a C, its right third gone, was pressed into a D, the bar
across the C's mouth drawn till the key (3.95 off the ring three quarters of the way). On the
reference blink (3 to 5), the near eye's outline, a ring in the first key, pairs with most of
the second key's eye line. The rest of the ring was carried onto a small closed shape beside
it, which the second key draws as a line of its own, so from the middle drawing the two lay
over each other, a long loop stretched across, and the ring's part of it went at the key.

So a ring paired along part of its length is opened at its longest stretch without a partner,
four points or more, together with the points beside that stretch that the pairing pressed
onto one end of an open line (all but the one furthest from it). That stretch is then the
first key's alone, as the ends of a line paired along part of it are: it rides the lines round
it and goes at the middle drawing. The first key's half draws the ring whole and closed.

The ring that opens into a C is now the first key's ring till the middle drawing, within 0.58
of it, and a C from there, within 0.26 of the ring moved, its mouth 90° wide at 0.6 of the way
and 102° at three quarters: it closes in from the 300° of the ring that pair to the second
key's 240°. On the reference clip, one ring is opened (the near eye, 3 to 5). Of the ink drawn
one frame before the second key (on ones), the part more than 2 px from any of the key's falls
there from 102 to 61 px (the five triplets: 58, 81, 61, 15 and 75). The middle drawing scores
.677 against the animator's, from .682 (the stretched loop lay over some of the animator's
lines). Line ends poking through a line go from 20 to 19 there, and touching one from 151 to 145.

**Samples left alone on a line.** A line pairs with one line of the other key where it can: a
sample that landed on another line than the one most of the line's samples landed on moves to
that line when it is within twice the snapping reach there. On the reference clip (5 to 7) the
top of the head is one long line in the first key, and three pieces in the second: a W of hair
at the left, a short Γ stroke, and a piece at the right. Most of the line's samples first
landed on the Γ, so the samples at the W's end, which the Γ's leg reaches across a gap, were
moved onto the leg. Then the Γ's own run went (twenty pixels of the line pressed onto six of
the stroke), and the three moved samples were left alone on the leg, about 10 px on from where
the field put them. The line ran on to them and back: a knot in the top of the head from the
middle drawing to the key.

Now a sample moved onto the line most of its line landed on goes back where it was when it
joins no run there long enough to keep: the same length a run needs to be kept at first (a
line spacing, or most of a short line), gaps of two samples or fewer bridged. A closed line is
read from its longest gap, as runs are ordered. The top of the head is now one clean curve
through the middle drawing (the second key's tracing has no line across most of it, so that
ink still goes at the key, as before). On the reference clip, the knot in the head and more
like it go: a Z where a line near the bottom of the frame ran over itself (1 to 3), a hook at
a line's end and a kink where another turns (3 to 5), and a tail on a line by the eye (5 to
7). Over the five in-betweens of each triplet, the places where a line turns back more than
120° within 2 px fall from 213 to 194 (71 to 67, 28, 42 to 35, 34 and 38 to 30). The middle
drawings score .509, .584, .679, .610 and .868 against the animator's, from .507, .589, .677,
.610 and .870. Line ends poking through a line go from 64 to 63. Ink of the frame before the
second key (on ones) more than 2 px from any of the key's goes from 290 to 263 px.

**Lines the other key draws as two strokes.** A tracer breaks a line where it will, and can
draw one line as two strokes laid end to end. A line paired with both runs along the first
stroke and then along the second, but the pairing keeps each sample near where the field
carries it, and at the joint that went wrong. On the reference clip (5 to 7) the side of the
face is one line in the first key; the second key's tracing draws it as a short heavy stroke
at the top and a longer light one below, joined end to end. The line's samples near the joint
were pressed onto the end of the top stroke, the next ones jumped across to the lower stroke
some way down, and the top of the lower stroke, which no sample reached, came in at the
middle drawing as a line of its own: the side of the face drawn twice there, side by side,
up to the key.

Now, where a line's run on one stroke of the other key ends near an end of another stroke
(within two sample spacings) and its next run is on that stroke, the samples from where the
first run stops to where the second starts (those pressed onto one place included) are laid
evenly along both strokes: along the first to its end, across the joint, and along the second
to where the next run picks it up. They are laid only when that goes on the way each run goes
along its stroke, when that stretch of the strokes is at most twice as many samples as the
line's own there (a line squeezed more than that is not the same line), and when the line runs
along the strokes there, not across them (the cosine of the angle between them is ½ or more
on average). The laid samples are not evened out again, as a line's samples are after
pairing: that drew the start of the second stroke back off the joint.

On the reference clip, samples are laid across 20 joints in the five triplets. The side of the
face (5 to 7) is one line through the middle drawing, the second key's bulge coming in along
it. On the five triplets (the first and last keys in-betweened, on twos):

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .509, .584, .679, .610, .868 | .507, .584, .679, .610, .867 |
| line ends poking 1.5 or more through a line | 11, 13, 21, 12, 6 (63) | 10, 10, 20, 9, 4 (53) |
| line ends touching a line | 654 | 623 |
| ink of the frame before the second key (on ones) more than 2 px from any of the key's | 58, 80, 49, 15, 61 (263) | 58, 80, 41, 15, 49 (243) |
| places where a line turns back more than 120° within 2 px | 194 | 192 |

Lines only the second key has, which come in at the middle drawing, are 167 px shorter
(7,806 to 7,639 px two thirds of the way, the five triplets together), and lines only the
first key has are 9 px longer (2,466 to 2,475 px a third of the way, all of it in 1 to 3). Of
the 10 pokes gone (none are new), 9 were pieces of a second stroke that came in through the
line now laid along it, and one a paired line's end 8.4 deep through another (4 to 6). Where
the second key draws a corner at the joint (3 to 5, 4 to 6), the line one frame before the
key rounds it a little; at one joint (1 to 3) it has a slight kink.

**Lines a tracer breaks at a corner.** A tracer also breaks lines at corners: the second
key draws one line of the first as two strokes, the second starting at an angle from the end
of the first. On the reference clip (1 to 3) the line under the jaw turns at the jaw's corner
and runs down the side of the neck to the collar: one line in the first key, two strokes
meeting at the corner in the second. The line ran along the jaw's stroke to the corner, but
the field carried its samples down the neck onto the collar's top line beside it, which the
first key's collar line pairs with. From the middle drawing on, the neck's line bent off the
corner over to the collar (the line between its two runs, as the second key would draw it,
crossed 35 px of bare paper), and the second key's neck stroke, which no sample reached, came
in beside it as a line of its own.

Now, where a line's pairing goes from one line of the other key to another (runs on each,
gaps of two samples or fewer bridged), the line is torn there when the stretch between the
runs, as the second key would draw it (from the first run's last partner through where the
field carries the samples between to the next run's first partner), crosses more than a
snapping reach of bare paper, and the two partners are further apart than the line's own
length between them plus a snapping reach. Then the run that is another line's as well
(another line of the same key reaches more than half of its partners, or the samples beside
them) gives up its samples; if both runs are, the shorter one does. A run that is the line's
alone stays: a gap the tracer left in a line is not a tear (a lock of the fringe with such a
gap, 1 to 3, turned back on itself at its tip when its runs were torn apart there).

The end the torn run frees then goes on with the line. Where the line's last run ends at an
end of its stroke and a stroke nothing pairs with starts within two sample spacings of it, going
the way the line goes (the cosine between the line's direction there, turned as the field
turns it, and the stroke's is 0.7 or more), the freed samples are laid along that stroke from
where the line turns to it: evenly when the two lengths are within twice each other, one to
one otherwise, and only as far as the stroke goes the way the line does (cosine ½ or more).
The samples before the turn are pressed onto the corner. They are laid only when a run's
worth of them is, and the line laid so crosses no other paired line a quarter, half or three
quarters of the way. Where no stroke takes them and the freed end is at most three line
spacings long, it goes on along the stroke its run was on, past the run's last partner, as
far as that stroke goes the way the line goes (cosine ½ or more), and the rest is pressed
onto the last place reached.

On the reference clip three lines tear. The neck (1 to 3) is one line through the in-betweens,
under the jaw and down the neck, its 32 samples down the neck laid on the second key's neck
stroke from the corner, and the neck stroke no longer comes in at the middle drawing (a short
spur the second key draws up from the corner still does). On 2 to 4, the end of a lock at the
crown ran from the outline of the head onto the zigzag of the next lock, which that lock pairs
with: it swung out as a hook one frame before the key, and now its 14 samples are pressed onto
the end of the outline, a clean arc. And the top of the side of the face ran onto a short line
by the temple that another line pairs with: it is pressed onto where the second key's side of
the face starts, 20 px lower, so it draws back through the in-betweens, half way at the middle
drawing. The animator's middle drawing keeps it up, so that drawing scores .580 against the
animator's, from .584. Three pieces of the second key's eye (2 to 4), carried by the lines round
them, now sit about 5 px higher and poke up to 4.2 through a line there; the eye looks about
the same. On the five triplets (the first and last keys in-betweened, on twos):

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .507, .584, .679, .610, .867 | .515, .580, .679, .610, .867 |
| line ends poking 1.5 or more through a line | 10, 10, 20, 9, 4 (53) | 10, 12, 20, 9, 4 (55) |
| line ends touching a line | 623 | 625 |
| ink of the frame before the second key (on ones) more than 2 px from any of the key's | 58, 80, 41, 15, 49 (243) | 25, 45, 41, 15, 49 (175) |
| places where a line turns back more than 120° within 2 px | 192 | 192 |

Lines only the second key has, which come in at the middle drawing, are 26 px shorter (7,639
to 7,613 px two thirds of the way, the five triplets together); lines only the first key has
are as they were (2,475 px a third of the way).

**Lines drawn longer in one key.** A key often draws a line on further than the other does:
the side of the head or a strand of hair taken a little further, a line of the body run nearer
the frame's edge. Where the lines beside it hold the field, the field carries the first key's
line no further than its own end. The rest of the second key's line, which no line reached,
came in at the middle drawing as a piece of its own, and the line stopped short of it until
then (3 to 5: the far side of the head, 16 samples longer in the second key).

Now, where the rest at an end of a line of the second key is four samples or more, and the
sample of that line reached first is paired with an end of a line of the first key (one that
pairs), that end's run on the line (its samples on it, gaps of two or fewer inside it bridged)
is spread evenly from its inner partner out to the line's end. The line draws out along itself
as the key nears. This happens only where:

- the rest goes on the line's way (no turn of more than 60° within three samples);
- the first key's end runs that way too (turned as the field turns it, within 60°);
- the run is stretched no more than twice;
- no other line comes within two sample spacings of the first key's end, of the sample
  reached first or of the line's end. At a junction the end is another line's to keep:
  stretched there, an end where three lines meet (3 to 5) ran 33 samples on along one of
  them and poked 3 px through the others.

Lids and lines a lid cuts are left as they are.

On the reference clip 34 lines draw out so (6, 6, 11, 8 and 3 on the five triplets). 24 are
lines of the body running off the bottom of the frame, which each key draws a little more or
less of the way to the frame's edge. The rest are the crown of the head (1 to 3, 5 to 7), the
nape under the ear (1 to 3, 3 to 5), the far side of the head (3 to 5), a line behind the ear
and one down the face (4 to 6), a shoulder running off the frame's left edge (5 to 7) and two
strands of hair. On the five triplets (on twos):

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .515, .580, .679, .610, .867 | .516, .580, .680, .612, .867 |
| line ends poking 1.5 or more through a line | 10, 12, 20, 9, 4 (55) | 10, 12, 20, 9, 4 (55) |
| line ends touching a line | 625 | 612 |
| ink of the frame before the second key (on ones) more than 2 px from any of the key's | 25, 45, 41, 15, 49 (175) | 25, 45, 41, 15, 49 (175) |
| places where a line turns back more than 120° within 2 px | 192 | 191 |

Lines only the second key has, which come in at the middle drawing, are 258 px shorter (7,613
to 7,355 px two thirds of the way, the five triplets together: 1,741, 1,929, 1,916, 1,226 and
801 px to 1,703, 1,874, 1,822, 1,165 and 791); lines only the first key has are as they were
(2,475 px a third of the way).

**Gaps between dashes.** One key can draw a line in dashes where the other draws it whole: a
pencil line drawn lightly, which the tracer breaks, or a contour drawn in strokes. Key 1 draws
the back of the head so, key 3 draws it whole. Each dash pairs with its part of the whole line,
and the stretches of it between the dashes' partners, which no line reached, came in at the
middle drawing as pieces of their own. Until then the gaps held still, and then shut all at
once.

Now, where such a stretch inside an open stroke of the other key is two samples or more and
goes the line's way (no turn of more than 60° within three samples), the ends on either side of
it draw out along the line to meet, as a line drawn longer in one key does (above). The two
runs ending at it are each spread out to its middle, and the gap closes by its share of the
way. The same rules as above choose the ends (one that pairs, that runs the stretch's way, a run
stretched no more than twice, no other line near the end). Where only one side has such an
end, its run is spread over the whole stretch, or to the middle where it may not stretch so far.
This runs after the lines that would vanish are fitted again, when the most lines are paired.
Run earlier, with the stretching of line ends, it took 75 px off the switch below, not 125.

On the reference clip 22 gaps close so (12, 8, 1, 0 and 1 on the five triplets): 9 along the
back and the top of the head (1 to 3, 2 to 4), 6 along the shoulders, and the rest in the hair,
by the ear and on the collar. On the five triplets (on twos):

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .515, .583, .684, .614, .867 | .516, .582, .684, .614, .867 |
| line ends poking 1.5 or more through a line | 11, 12, 19, 9, 4 (55) | 9, 12, 19, 9, 4 (53) |
| line ends touching a line | 612 | 610 |
| places where a line turns back more than 120° within 2 px | 193 | 193 |
| ink that changes at the middle drawing (switch) | 2,130, 2,622, 2,285, 1,532, 1,098 (9,667 px) | 2,030, 2,602, 2,285, 1,532, 1,093 (9,542 px) |

Lines only the second key has are 117 px shorter two thirds of the way (7,184 to 7,067 px:
1,617, 1,857, 1,766, 1,153 and 791 to 1,526, 1,837, 1,766, 1,153 and 785); lines only the
first key has are as they were. Between each pair of keys on ones, the switch is 7,540 to
7,379 px, and ends poke through a line 51 times, not 49: a junction that poked by 1.5 px in two
drawings does so in two more (05-06), and a line that comes in at the middle drawing pokes 1.8
px past another (06-07).

**A line that parts.** A line of the first key can pair along one stretch with one line of the
second and along the next with another, a line spacing or more away, or with a line on both
sides of a gap in it. The second key draws nothing between the two. The bridge across was drawn
all the way to the key, longer and longer, and went at once there. Now the line is whole in the
first key's half, and from the middle drawing on it is what it turns into: two lines, or one with
a gap. The samples where it parts pair with nothing. They are as many as there are steps in how
far apart the two runs' moves take the line sideways, but no more than half of either run, and
they go by the two moves blended, so the line bends over to both. Lids and the outlines of filled
shapes stay whole.

**A piece goes on from its own line.** Where part of a line of the second key pairs, the rest of
it is a line only that key has, and rides the lines nearest it. Beside a line that moves another
way it came away from its own line at an angle, or crossed what its own line keeps clear of. So
from where the paired part ends, up to four line spacings along, the vertices of its own line
count as nearer than any other's, less the further along, and the piece goes on from its own line.

**A line in two weights.** One key can draw as one stroke what the other draws as two of
different weight or shade: a brow heavy along most of it and light at its end. The whole line used
to turn to the look of one of them, and to change at the key. Now each stretch turns to the look
of the stroke it lies on, and the line is drawn in as many parts as it has looks.

**What these changed.** The moves chosen together, the eye that goes as one, and the three rules
above went in together. On the reference clip, the five triplets with their first and last keys
in-betweened on twos, and each pair of neighbouring keys on ones:

| | before | after |
|---|---|---|
| middle drawing against the animator's, F at 2 px | .510, .582, .685, .614, .869 | .503, .635, .736, .599, .908 |
| ink that changes at the middle drawing (switch, px) | 2,016, 2,602, 2,246, 1,532, 1,021 (9,417) | 1,219, 1,455, 1,821, 1,133, 1,109 (6,737) |
| line ends poking 1.5 or more through a line | 8, 12, 19, 9, 4 (52) | 6, 4, 8, 1, 3 (22) |
| line ends touching a line | 618 | 590 |
| places where a line turns back more than 120° within 2 px | 178 | 133 |
| ink of the frame before the second key (on ones) more than 2 px from any of the key's | 165 | 33 |
| six neighbouring pairs: switch (px), pokes, touches, turn-backs | 7,273, 51, 601, 200 | 5,374, 9, 717, 162 |

The nose, the mouth and the eyes now move down with the face as the head nods, where many of them
used to stay in place till the middle drawing. Two middle drawings score a little lower (1 to 3
and 4 to 6), and more line ends touch a line in the neighbouring pairs.

The rules were then tried on drawings they were not made with, from another clip: a man closing a
fist and a big figure in dense ink (9 slow moves), crossed arms and fast action (13 fast ones). Each
drawing was left out in turn and in-betweened from the two beside it, with the same settings, and
the middle drawing scored against the animator's own:

| | before | after |
|---|---|---|
| slow moves: F at 2 px | .712 | .718 |
| slow moves: ink of the frame before the second key more than 2 px from any of the key's | 305 | 65 |
| slow moves: ink that changes at the middle drawing | 9,540 | 7,052 |
| fast moves: F at 2 px | .295 | .306 |
| fast moves: ink of the frame before the second key more than 2 px from any of the key's | 2,230 | 317 |
| fast moves: ink that changes at the middle drawing | 60,706 | 53,279 |

An animator's middle drawing is seldom half way: it is held, or favours one key. So each move's
drawings were also scored one by one, and the nearest to the animator's own taken:

| | before | after | the nearer key, on its own |
|---|---|---|---|
| slow moves: F at 2 px | .838 | .847 | .812 |
| fast moves: F at 2 px | .444 | .453 | .421 |

So on fast action an in-between is only a little nearer the animator's drawing than the nearer key
is. These drawings are inked, and the tracer breaks their fine lines and solid blacks into pieces
that differ from key to key, which leaves little to pair. And a limb that crosses half the frame
between two keys needs a breakdown drawn in between, as on paper.

A head that nods by 6 to 30 of a 400 × 300 page, each way, in steps of 4, its hair and outline
holding still: the middle drawing is within 1.5 of where the face belongs, with no line missing,
in 12 of the 14, against 3 before. The two left are the nods of 30, further than the grid of moves
reaches in full.

**Tone.** A pencil key's shading is traced as tone: filled shapes with no line, drawn under
the lines. The tracer cuts it into flat patches that differ from key to key. A patch in one
key is two in the next, or merged with its neighbour, or a little larger. Paired patch by
patch as lines are, a patch paired with part of another left the rest of it as an open
piece, never filled, so tone went missing near the second key. A patch only one key had came
or went whole at the middle drawing. So where both keys have their tone under their lines,
the tone is in-betweened as areas:

- each key's tone is carried to the in-between by the motion, each point by the vertices
  round it (as a line only one key has is), and laid on a grid of cells in the key's drawing
  order, each cell taking the tone drawn last over it;
- the tones of both keys are sorted by lightness into up to ten levels (k-means, each tone
  weighted by its area);
- level by level, lightest first, the area at that level or darker in each key is taken as
  a signed distance, felt no further than 2% of the drawing's diagonal outside it, and the
  two are blended by the drawing's share of the move;
- the tone at that level is cut into pieces (cells of tone in either key, side by side),
  each owning the cells nearer it than any other piece. In each piece, the edge is put where
  the area inside it is the piece's areas in the two keys, blended by the share of the move,
  and inside the edge of the level before, so the levels nest as the keys' do;
- each piece is drawn in the colour of its level's tone under it in each key, blended, so
  the in-betweens keep the keys' own greys. Its outline follows the cells to half a cell;
- a key's warm tones (yellow, cream, peach or pink highlights over grey or lavender shading:
  red over green, plus red and green over blue, by more than 2%) are as light as some of its
  shading, and one key's shading may be a level darker in the next. A piece coloured by every
  tone of its level then took the highlights' colour across the body. So the warm tones are
  also a stack of levels of their own, nested by lightness among themselves and drawn over
  the rest. Below that stack they still nest with the other tones, so no paper shows where a
  highlight leaves, but they give no colour there.

Where the keys' tones overlap once carried, one turns into the other. A piece only one key
has shrinks away evenly over the move, toward the middle of its shape, or grows from it. No
piece takes another's area, nothing is left open, and nothing changes at the middle drawing.
A tone on a lid, or one the lid uncovers, keeps its own timing and is in-betweened as before,
and so is a tone paired with a shape that is not a tone. Keys whose fills are their drawing
(cels, or fills drawn over the lines) are in-betweened as before.

Measured on the reference blink with a head turn (traced keys 3 and 5, on twos):

| | tone as patches | tone as areas |
|---|---|---|
| tone missing at the last in-between, against the second key (px) | 4,835 | 409 |
| tone in the in-betweens (px; the keys have 27,849 and 28,354) | 24,804 to 28,245 | 28,193 to 28,777 |
| tone that changes from one drawing to the next (px) | 1,351 to 15,318, the most into the second key | 2,196 to 10,489, the most mid-move (2,808 into the key) |
| middle drawing's tone against the animator's frame, round the face: overlap (IoU) / F-score at 2 px | .761 / .912 | .829 / .940 |

Round the face, the keys themselves overlap the animator's frame by .799 and .760, so the
middle drawing's tone is now nearer the animator's than either key's is. On the five
triplets of the reference clip (the first and last keys in-betweened, the middle drawing
scored over the whole frame against the animator's own), the middle drawing's tone overlaps
the animator's by .794 on average, against .733 before. It is better on all five.

The warm stack, measured on the reference clip's eleven pairs of keys (each key to the next,
and each to the one after; on twos):

| | warm tones in their levels | warm tones a stack of their own |
|---|---|---|
| warm fill in the in-betweens of 2→4, 4→6, 5→7 and 6→7 (px; the keys have 555 to 1,594) | 0 to 28,689 (the body tinted, or the highlights gone) | 675 to 1,464 |
| a patch of the body at the middle drawing of 5→7 (the keys #f0eef4 and #e8e6ee) | #f1f0e8 | #f0eef4 |
| the top of the hair at the middle drawing of 6→7 (the keys #efeef3 and #eeedf2) | #efefe8 | #eeedf3 |
| the tone's mean warmth (red and green over blue, of 255) outside the keys', worst pair / sum of the eleven | 0.87 / 2.71 | 0.21 / 1.06 |
| pixels more than 6 off the key, one drawing from it (the 22 drawings next to a key) | — | fewer in 19, 5 to 43 more in 3 |
| slivers of paper between tones at the middle drawing | — | within 25 px of before on each pair |

The lines are the same in all 77 drawings. Before, a highlight that shared a level with the
shading took the level's blended colour (in 4→6 the highlights were gone at the middle
drawing); now it keeps its cream and moves with the hair. Drawn as two stacks side by side instead (the warm tones cut out of
the shading below), the shading and a highlight shrank away from each other where both
left, and paper showed between them: 106 px more slivers on 4→6.

**Moving them.** The paired lines carry a mesh: vertices along the lines, linked along them
and to their nearest neighbours. Between the keys, each link turns by its share of its
rotation and stretches by its share of its change of length, fitted by least squares. So:

- a part that turns swings on an arc about its pivot, and keeps its length and its volume. A
  straight average cuts the corner and shrinks it; `--straight` shows that, for comparison;
- vertices that do not move between the keys are held exactly, so a still line stays still
  and what turns about it keeps its pivot. A vertex holds only with something still beside
  it (a still line, a pivot on one): one point of a moving part that happens to land where
  it was does not hold the part in place;
- a link between parts that slide past each other (a feature moving over a still outline)
  does not turn: it runs straight from one key to the other, so the moving part does not
  swing about the still one;
- each region of a part is placed where the spirals of the pieces round it put it, by a
  consensus weighted by nearness (three vertex spacings wide) and reweighted against
  pieces that disagree. So the fit's slow drift through a large part (a head linked from
  crown to chin) does not move a region off where both keys put it;
- a closed line that looks the same turned (a circle, an eye, a wheel) is started so that
  it turns with the lines around it, and does not pull against them.

**Junctions.** In line art, ends of lines meet other lines: a strand standing on the
hairline, a crease running into an outline, two strokes meeting end to end at a joint.
Each line moves with its own vertices, so between the keys such an end can poke through
the line it stands on, or stop short of it. On the reference clip, most of the places where
an in-between's lines cross are such meetings in the keys. So:

- in each key, an end of an open line that comes within half the two lines' widths, plus
  a sample spacing, of another line is a junction. It records where the end is along that
  line and across it. If it meets the other line within two samples of that line's end,
  the two ends meet;
- in each drawing, the end is held across the line it met, at the key's distance from it,
  and free to slide along it (the line's own points slide along it between the keys).
  Where two ends meet, it is held to the other end;
- a key's junction counts as much as the drawing is near that key, for an end that both
  keys' halves draw. A line both keys have also holds its end where the motion puts it, as
  much as both keys together, so the end moves part of the way. That move fades out along
  the line (over about six times its size, four sample spacings at least), so the line
  keeps its shape away from the end. A line one key has moves whole with its one held end,
  or stretches between two;
- the ends go where they best meet all of this, by least squares, the lines they meet
  moving with them. Lines that a lid times (uncovered as it sweeps) are left to the lid;
- a junction that the end misses by much in the middle drawing counts less, and from
  twice that not at all: the lines have gone different ways there rather than slipped
  (from 0.4 to 0.8 vertex spacings on a line both keys have, and from 1.5 to 3 on a line
  one key has, which the motion only carries). This is measured once, in the middle
  drawing, so it is the same in every drawing. Measured in each drawing, it changes fast
  where two lines close in fast, and an end jumped by 3 in two drawings as its junction
  took hold.

On the five triplets of the reference clip (the first and last keys of each in-betweened,
on twos), the five in-betweens of each have 74 line ends poking 1.5 or more through a line,
against 109 before (12, 21, 20, 12 and 9, against 19, 23, 34, 18 and 15). The middle drawing
scores about the same against the animator's at 2 px (F .492, .581, .680, .613 and .882,
against .496, .582, .673, .608 and .875). On ones, the line ends move as smoothly as
before: an end's move changes by more than 2 from one drawing to the next 19 times over
the five, as before (the same lines), and by more than 1 50 times, against 47. Lines fold
on themselves 58 times over ten drawings of each triplet, against 63. It takes no longer:
1.66 s for the reference blink's five in-betweens, against 1.63 s.

**Arcs through the keys.** With three or more keys, a part held by no still line follows a
circle spline through the keys' centres, so a breakdown bends its path.

**Timing.** The spacing follows the timing chart:

- `--ease both|out|in|even` and `--ease-power` set the cushions: slow out of a key, slow
  into the next;
- `--breakdown i` names a key the motion passes through at speed, with no cushion;
- `--chart 0.1,0.4,0.8:0.5` is the chart itself: where each drawing lies between its two keys (0 is
  the one, 1 the next; below 0 it backs off, above 1 it goes past), one list for each gap, with a colon
  between the lists. A gap whose list is empty goes by `--ease`. This is how an animator's own timing,
  or one measured on film, is given;
- `--anticipate a` backs off by a fraction `a` of the first move before it starts;
- `--overshoot o` passes the last key by a fraction `o`, then settles back;
- `--on 1|2|3` draws on ones, twos (the default) or threes, at `--fps` (24);
- `--at f1,f2,...` puts the keys on frames; else they are `--every` frames apart (12).

**The way.**

- `--by auto|lines|carry`: see above. `auto` looks at how the keys were made;
- `--size N` draws carried keys about N pixels along the longer side (2656). Half of that is quicker,
  and coarser;
- `--threads N` sets how many threads carrying uses (all the machine has);
- `--no-ground`: carried drawings each stand for themselves, and are not laid over the shot's still
  ground (above).

**Output.**

- `ib_00000.svg` and so on: one file per drawing, named by its frame. The keys are copied
  as drawn.
- `frames.txt`: each drawing's time, and `fade 0`, so that a vector scene cuts between the
  drawings rather than cross-fading them. `--fade` on `animate` overrides it.
- `--png` draws each drawing; `--video out.gif|.avi|.y4m` renders the sequence.
- Paint is blended between the keys. The paper stays where it is.
- `--tolerance` sets how closely the written curves follow the moved lines (0.1 drawing
  units). No written curve goes back along itself: a cubic that would (a hook where a line
  turns sharply) is fitted again with short handles, or split. On the five triplets of the
  reference clip, the five in-betweens of each had about 250 such hooks, up to 1.55 back;
  now one is left, going back by less than a hundredth. The middle drawings score as
  before against the animator's (F at 2 px .490, .579, .676, .610 and .869, against .491,
  .579, .678, .611 and .870). Line ends poking through a line go from 76 to 75, and those
  touching one from 648 to 638.

It is deterministic. It uses only + − × ÷ and square roots, with its own series for
turns, so the same keys give the same bytes on every machine. A drawing is also the same
whichever drawings are asked for: on ones, on twos, or the middle one alone. The moment a
lid uncovers each point is worked out from the keys alone. That used to take the way each
line runs from whichever drawing had been worked out first, so on the reference clip the first triplet's
drawings 2 and 4 came out differently on ones and on twos, and the middle drawing of the
first and the third triplets differed when drawn alone. A stray dash by the eye in the
middle drawing of the blink (keys 3 to 5) is gone with it. The scores barely move: F at
2 px .516, .580, .679, .612 and .867 (the third was .680); pokes 55, touching 610 (612).

**Measured** (the unit tests):

- A pendulum swung from 0° to 80° by two keys:
  - the bob stays 200 ± 0.3 from the pivot and turns evenly;
  - the ceiling and the pivot stay within 0.02;
  - the ring stays round.
  - With straight lines instead, the bob is 153 from the pivot halfway.
- A swing over three keys (−60°, 0° as a breakdown, +60°), on ones:
  - it keeps its arc within 1.5;
  - it slows out of the first key and into the last;
  - it passes the breakdown at speed.
- The same pendulum drawn as pictures and traced pairs by geometry and swings on its arc.
- A face turning under its hair: a head outline and 19 strands of hair that stay, and two
  eyes and a mouth that move 22 left and 8 down, paired by geometry:
  - every line pairs, none by drawing order;
  - halfway, the eyes and the mouth are within 1 of halfway along their move;
  - the eyes keep their size within 0.6, and the mouth its length within 1;
  - the tips of the hair stay within 1 of where they are drawn.
- A line only one key has is in that key's half of the drawings, whole, from the first
  drawing of its half.
- An eye that moves 40 right under a still line, with a lid only the second key has:
  - the eye pairs with the eye, and the still line with itself;
  - halfway, the eye is within 0.5 of halfway;
  - the lid rides on the eye, within 2 of its place above it, its length within 0.6 of 30
    and straight.
- Four stems standing on a bar that bends between the keys (each foot on the bar in both
  keys, a little further along it in the second, the stem leaning): half way, the feet are
  within 1.42 of the bar, and within 1.16 and 1.13 a quarter and three quarters of the way.
  Carried with their stems alone, they are 2.54, 2.08 and 1.87 off. The second key is as
  drawn.
- An eye that opens, on a face that holds still: a shut eye (a heavy line curving down) to
  an open one (a heavy lid 20 high over an iris and a pupil, and a light lower lid):
  - a quarter of the way and half way, the top of the lid is within 1.5 of that share of the
    way up (148, then 142);
  - the iris shows below the lid, cut by it, down to its bottom (157);
  - less of the iris shows a quarter of the way than half way;
  - shutting, half way, the lid is half way down and the iris shows below it;
  - near either key (4% and 96% of the way), the lid is within 1.5 of its place and nothing
    of the iris or the pupil shows over it.
- Through a key drawn half open (the lid 9 high, the iris cut along it), half way each time:
  - from the shut key, the lid is at 147.5 and the iris's cut edge stays under it;
  - on to the open key, and back, the lid is at 135.5 and the iris is one ellipse the lid
    cuts: its outline within 0.6 of the ellipse (the cut iris stretched into the whole one
    is 3.2 off), with the pupil over it.
- An eye squeezed shut low (a heavy line nearly straight, where the lower lid is) to one
  open with its lid's ends free (a heavy arch 18 either side of its middle, its ends 12
  above the squeezed line, and the iris toward the outer corner, reaching 4 past the lid's
  end):
  - a quarter of the way and half way, the top of the lid is within 1.5 of that share of the
    way up (150.6, then 145.75), and 4% of the way it is within 1.5 of its place;
  - the iris shows below the lid, less of it a quarter of the way than half way;
  - shutting, half way, the lid is half way down and the iris shows below it;
  - opening or shutting, nothing of the iris or the pupil shows over the lid's top edge by
    more than 0.3, past the lid's end included.
  - Taken as lines that move whole (as before), the squeezed line slides down into the
    open key's lower lid, and the open lid and the iris come whole at the middle drawing: a
    quarter of the way there is no lid over the eye, and half way its top is at 133.3,
    above where the open key has it (136).
- An eye drawn anew: squeezed shut in one key (a short heavy lid, the bottom of the iris
  peeking under it) and open in the next (a heavy lash line arching 40 over it, the iris to
  one side with a heavy bar of a pupil, a lower lid), in-betweened on even spacing with the
  lines paired by shape:
  - a quarter and 0.4 of the way, the eye is the first key's, whole: its lines within 0.09
    of it, their length within 0.1%. At 0.6 and three quarters it is the second key's
    (within 0.08, the same length);
  - the squeezed eyes' 4 lines (the face has two eyes) are only in the first key's half,
    the open eyes' 8 or more only in the second's;
  - either key's eye moved 3 to the right pairs whole with itself: 15 and 19 lines paired,
    none left over;
  - no curve in the drawing goes back along itself.
  - Paired line by line instead, the drawing is 1.5 to 2.3 off either key's eye. With the
    curves written as before, the curve under each lid (the drawing has two eyes) had a
    hook where it starts, and a quarter of the way the eye was 0.21 off the first key's and
    4% too long.
- A fold (out 60 along a gentle curve, round and back 4 below) that the second key draws as
  two lines broken in its turn, and moves 3 down, under a drawing that holds still, on even
  spacing with the lines paired by shape: all 11 lines pair, none in one key only, and a
  quarter, half and three quarters of the way the fold is one line, 0.13, 0.16 and 0.20 off
  where it belongs, its whole length. Before, the fold was gone from the middle drawing and
  the second key's two lines were there instead, 1.56 off.
- A mouth (a lip 40 long and its corner 20 long) that moves 14 down, its corner turned down
  in the first key and up in the second, under a drawing that holds still, on even spacing
  with the lines paired by shape: at a quarter, 0.4, half, 0.6 and three quarters of the way,
  the mouth is the first key's (before half way) or the second key's, moved that share of
  the 14, within 0.14 of it, 99% to 100% of its length, and no curve goes back along itself.
  Only the second key's corner is drawn as a line of its own. Before, the corner swung round
  through the lip, 7.47 to 9.38 off.
- A ring (radius 12) that the second key draws open, a C with its right third gone, 10 to the
  right, under a drawing that holds still, on even spacing with the lines paired by shape: a
  quarter and 0.4 of the way it is the first key's ring, whole and closed, within 0.32 and 0.58
  of it moved that share of the 10; at 0.6 and three quarters it is a C on the ring so moved,
  within 0.26 and 0.24, its mouth on the right 90° and 102° wide. One line, no curve going back
  along itself, and the ring pairs with the C. Before, the ring was pressed into a D, its mouth
  shut up to the key, 1.06 to 3.95 off the ring.
- A line 36.5 long under a drawing that holds still, which the second key draws in three
  pieces: its first 4, a bar 1.5 long just below it 13 further on with a leg down to the left
  (a Γ), and its last 4, on even spacing with the lines paired by shape. At a quarter, half and
  three quarters of the way the line is drawn once, never going back along itself, 36.5 long
  each time. Before, the samples at the first piece's end were left alone on the Γ's leg:
  the line went back on itself by 1.05 and 2.57 at half and three quarters, 41.1 and 43.5 long.
- A line 90 long on the right of a drawing that holds still, which the second key draws 5 to
  the right as two strokes joined end to end half way down, the lower one bent 4 to the left,
  on even spacing with the lines paired by shape: a quarter, half and three quarters of the
  way it is one line, 0.10, 0.14 and 0.10 off where it belongs, 100% to 101% of its
  length, and all 11 lines pair, none in one key only. Before, from the middle drawing the
  lower stroke's start was drawn as a line of its own as well: two lines, 0.45 and 0.40 off
  where the line belongs, 113% of its length, and one line only in the second key.
- A line on the right of a drawing that turns down at a corner (as the line under a jaw turns
  down the side of the neck), with a line 3 to the left of the neck, which the second key
  moves with the drawing 8 to the left while the neck holds still (or 12 to the left, the neck
  moving 3 to the right) and draws as two strokes meeting at the corner, on even spacing with
  the lines paired by shape: a quarter, half and three quarters of the way the neck is where
  its share of the move puts it, within 0.10, down to its end and no further, nothing comes in
  beside it, and all 12 lines pair. Before, the neck's end was carried over toward the line
  beside it, 2.57, 5.35 and 8.21 off (4.79, 9.39 and 13.79 with the neck moving), on past the
  neck's end to y 193.6, and the part of the neck it left came in at the middle drawing as a
  line only in the second key.
- A line 40 long on the right of a drawing that holds still, beside a line 8 to its left that
  holds still too, which the second key draws 25 longer at its lower end (or 15 longer and 2
  to the right, the still line 10 to its left), on even spacing with the lines paired by
  shape: a quarter, half and three quarters of the way the line ends within 0.07 of its share
  of the way to the second key's end and lies within 0.13 of its place across, nothing comes
  in beside it, and all 12 lines pair. Before, its end held at the first key's (y 180), or
  lagged 1.3 to 3.8 behind its share with the line moving, and the rest came in at the middle
  drawing as a line only in the second key.
- The same drawing with a line 70 long on its right that the first key draws as two dashes,
  a gap 14 long between them (or 20 long, the second key drawing the line whole 2 to the
  right), on even spacing with the lines paired by shape: a quarter, half and three quarters
  of the way the line is two pieces, the gap between them 0.18, 0.36 and 0.54 longer than its
  share of the first key's gap (the two ends meet a sample spacing apart in the second key),
  and all 12 lines pair, none in one key only. Before, the gap stayed near the first key's (13.7
  to 13.1 long, or 19.1 to 17.3), and the stretch between came in at the middle drawing as a
  line only in the second key.
- The same drawing with an iris on its right: a ring of radius 3.5 drawn as four short strokes
  with gaps of 10° between them, which the second key moves 4 right (or 5 left) and breaks half
  a stroke round from where the first does. On even spacing with the lines paired by shape, the
  middle drawing has the iris's four strokes, its middle within 0.25 of half way, and all 14
  lines pair. Before, the first key's four strokes and the second key's four were each in one
  key only, and the middle drawing had the second key's iris where that key has it (x 314, or
  305, where half way is 312, or 307.5).
- A head that nods: the face (brows, eyes, nose, mouth, jaw) slides 14 down, 14 up or 22 up inside
  a head whose outline and hair hold still, on even spacing with the lines paired by shape. All 27
  lines pair, and a quarter, half and three quarters of the way every line is within 0.46 of where
  it belongs, with none missing by more than 0.82. Before, brows and eyes were pulled onto the hair
  and onto each other.
- Two, three or four creases 9 apart that move 3, 6 or 9 up or down on a drawing that holds still:
  half way each is within 0.13 of where it belongs. Moved by 9, a crease lands where its neighbour
  was; before, they paired one along.
- A line that the second key has two for, 14 apart, or in two dashes with a gap of 14 or 20: whole
  in the first key's half (140.4 and 141.3 long, of 140), and from the middle drawing on the two,
  each on its way, within 0.25. No bridge between them.
- A brow that the second key draws half heavy and half light: half way it is 3.00 wide on the left
  and 1.75 on the right, and at 0.95 of the way 3.90 and 1.53, as the two weights blended.
- An eye between half open and open, both ways: its iris outlined, in a dark ring, or a tone; cut
  along the lid in the half-open key or stopping at it; looking ahead or aside. At a tenth, half
  and nine tenths of the way there is one iris, within 0.71 of the one an eye has there, with at
  most 10 pixels unlike it, in the weight and shade between the keys'.
- An eye that looks aside under a lid that stays: nine eyes, each way (an iris outlined, in a dark
  ring or a tone, under a lid open or half open; an iris and a pupil both cut by the lid; a small
  look and one as far as it goes). At a tenth, half and nine tenths of the way the iris is within
  1.30 of the one an eye has there, with no pixel unlike it, and no line is in one key alone. Before,
  all eighteen were wrong, most by 4 to 10. Over 62 such glances measured apart from the tests (the
  lid at six heights, holding still or moving by 2 or 3), at most 2 pixels are unlike the eye
  wanted in every one, against 10 of the 62 before.
- A brow that comes down past a short stroke only the first key has: the stroke goes with the brow
  till the middle drawing, 2 wide as drawn.
- Tone between two keys whose lines move 20 right, with tone under them that differs as
  traced keys' does: a patch the second key has cut in two (in two greys) and grown 2
  taller, a small patch only the first key has and one only the second has, and a thin
  strip, far from any other tone, only the first key has. At nine shares of the move:
  - the shared patch's centre is within 0.11 of its share of the way;
  - the tone's area is within 2.6% of the keys' areas blended by the share (the shared
    patch's within 2.1%): no dip and no swell;
  - a patch only one key has shrinks away, or grows, within 8% of evenly;
  - the far strip thins over the move and never goes at once: 184 of its 311 pixels at the
    middle drawing;
  - at either end, the tone is that key's (they overlap by 1.000);
  - the middle drawing is in the keys' own grey, #b4b4be, not faded;
  - the same bytes twice.
- The same move with lavender shading and a cream highlight over it, #fbefd2, exactly as
  light as the first key's shading, #f0eef4; the second key's shading is a level darker,
  #e2e0ea. At five shares of the move, no pixel of the shading is warmer than the keys' (the
  warmest is the first key's own -5 of red and green over blue; before the warm stack, 3,175
  pixels were, up to +16.5), the highlight keeps its cream and its area exactly and moves
  with the drawing (its centre within 0.5), and no paper shows between them.

**Limits.**

- Keys from pictures are traced as line art, which is how keys are drawn. Colour is not
  carried: in-between the line art, then colour it. Keys traced as colour regions
  (`--mode color`) in-between poorly, because thin lines break into fragments.
- Geometry pairing follows a drawing that moves, turns, or bends at its joints, and
  features that move inside a still outline. It cannot tell which lines match when the
  keys differ by more than their placement, such as a head turned from front to profile.
  A line one key draws in pieces pairs when it fits on them, but a line the two keys draw
  over different stretches (a jaw line that runs higher in one key and lower in the
  other) does not. Such lines are each in their own key's half of the drawings. Give the
  keys matching ids, or draw a breakdown between them.
- On the reference blink with a head turn (keys 3 and 5), 1,546 px of the second key's lines
  still come in at the middle drawing: the far eye, the nose and the lower lip, which the two
  keys draw differently, the side of the face beside that eye, two hair clips and the tips of
  the bangs.
- A line the tracer breaks into many short pieces (an eye half hidden under hair) can pair
  piece by piece with the wrong pieces, and the pieces cross on the way.
- A lid is found only where it is drawn heavier than most of the line, and only where its
  corners stay while its middle moves, or the band between its two lines shows an eye
  opening or shutting. A lid drawn as light as the rest pairs as any other line, and so does
  one whose heavy line is drawn in one stroke with another heavy line, as the two together
  are not long and thin.
- On the reference blink with a head turn (traced keys 3 and 5), the near eye, squeezed
  shut in the first key and open in the second, is now found as a lid. Half way, its lid is
  across the eye with the iris below it, as in the animator's frame; before, the eye was
  already open there, its iris whole. The animator's frame has the iris under the
  middle of the lid; ours has it where the open key has it, toward the outer corner, about 9
  away, since only the open key has an iris. The far eye is not found (its shut line is one
  stroke with the nose beside it, and its open lid is heavy for 7 px), so it changes at the
  middle drawing.
- On the triplet before it (traced keys 1 and 3), both eyes shut as lids. Half way they
  are half way down over the iris, where the animator's middle drawing still has them open:
  the animator shuts them late. That middle drawing scores .503 at 2 px, the lowest of the
  five.
- An eye goes as one only where the two keys' irises lie on each other by one move (three in four
  of their samples). Where the animator drew the iris anew, larger or turned, each key's is in its
  own half of the move and changes at the middle drawing. And one opened from half shut while it
  looks aside is up to 10 pixels off at its edges.
- A face that slides by more than 32 sample spacings from the whole drawing's move (23 on a
  400 × 300 page) is past the grid of moves, and goes only as far as one of the three
  placements takes it: a nod of 26 still comes out whole, one of 30 does not.
- A junction holds a paired line's end only part of the way to the line it meets (the
  motion's own place for the end counts as much), so the stems' feet above still miss the
  bar by up to 1.4. Of the 22 ends still poking through a line on the reference clip's
  triplets, 7 can be seen: they stand out past the line by more than 1. The others stop within
  1 of it, inside its width.
- Some ink still goes at the keys: of the ink drawn one frame before the second key (on
  ones), 33 px over the reference clip's five triplets lies more than 2 px from any of the
  key's. The frame after the first key has none more than 2 px from that key's.
- The lines move in the plane. A turn in depth needs the animator's breakdowns, as on
  paper.
- Tone goes into levels by lightness, with the warm tones in a stack of their own. Tones of
  other hues and the same lightness (a blue and a green, or a pink and a yellow) still share
  a level, and where they touch, the piece they make takes a blend of their colours.
- Tone that moves across the drawing more than the lines round it do (a shadow sliding
  over a face) shrinks where the first key has it and grows where the second has it,
  rather than sliding.
- The tone takes time: when it came in, the reference blink's five in-betweens took about
  1.9 s here, against 1.15 s with the tone as patches. The warm stack adds about a quarter
  (2.3 s to 2.85 s with the keys, as measured now).

## Vector scenes (`.b1v`)

```
size 1280 720
fps 24
duration 8
background #0b0d18
audio "quiet night forest, soft piano"     # engine music for this prompt (AVI); audio none for silence
seed 7
layer sky   night.svg   fit=slice depth=0.2
layer girl  girl.svg    fit=meet x=0.62 y=0.56 scale=0.8 depth=1
key girl 0   opacity=0 x=0.66
key girl 1.5 opacity=1 x=0.62
sway girl amp=0.004 rate=0.3 rot=0.5
camera 4 zoom=1.12 x=0.03
layer clip  shots/   fit=meet fade=0.15 start=4    # a traced sequence (frames.txt)
```

**Layers.** Layers draw in order. Each fits its SVG into the frame (`fit=meet|slice|fill`),
then applies scale, rotation and flip about the frame centre, then moves to `x, y` (frame
fractions).

**Keys.** `x y scale rot opacity` ease (smoothstep) between keys. Before the first key, a
property eases from the layer's own value at time 0.

**Camera.** `x y zoom rot` move each layer by its `depth`: 1 moves fully with the camera,
0 stays put. The difference between layers is the parallax.

**Sway.** A slow idle motion: `amp` in frame heights, `rate` in Hz, `rot` in degrees.

**Sequences.** A directory layer plays its SVGs at the times in `frames.txt`, or
`hold=` seconds each when there is none. `fade=` cross-fades between SVGs and `loop=1`
repeats the sequence. `start=` and `end=` limit when a layer shows.

**Layer opacity and fades.** A layer with opacity below 1, or in a cross-fade, is drawn
to its own transparent buffer and then composited. Its opacity is therefore the group's
opacity, not the sum of each shape's.

A scene renders the same bytes every time, at any thread count.

## The renderer (`src/svg/svg.c`, `src/svg/svgfx.c`)

From scratch in C, like B1U's codecs. It supports the following:

- **Document structure.** XML with comments, CDATA and entities. `<style>` CSS with
  simple selectors (`tag`, `.class`, `#id`, combinations; rules apply in document order),
  presentation attributes and `style=""`, and transforms. Nested `<svg>`, `<use>` and
  `<symbol>`.
- **Viewports.** A nested `<svg>` and a `<symbol>` drawn through `<use>` clip to their
  viewport unless `overflow` is `visible` or `auto`. `preserveAspectRatio` (the nine
  alignments, `meet`, `slice` and `none`) applies on the root, nested `<svg>`, `<symbol>`,
  `<marker>` and `<pattern>`. A zero-size viewBox, width or height draws nothing.
- **Shapes.** Every path command, arcs included. `rect` (rounded), `circle`, `ellipse`,
  `line`, `polyline`, `polygon`.
- **Paint.** Linear and radial gradients: focal points, `href` chains, both unit systems,
  `pad`/`reflect`/`repeat` and `gradientTransform`. Also `currentColor`, the CSS named
  colours, `rgb()`/`rgba()`, `hsl()`/`hsla()` (the hue in degrees, grads, radians or
  turns), `#rgb`/`#rrggbb`/`#rrggbbaa`, and the opacity properties.
- **Strokes.** Miter, round and bevel joins with the miter limit, butt/round/square caps,
  and dash arrays with offsets. A closed path's last dash joins its first. `pathLength`
  scales the dashes and their offset.
- **Markers.** `marker-start`, `marker-mid`, `marker-end` and the `marker` shorthand on
  paths, lines, polylines and polygons. There is one vertex per path command (an arc is
  one), as in Blink. Closing a subpath bisects its closing segment with its first, and an
  exact reversal turns left, as Chromium does. Also supported: `orient` (`auto`,
  `auto-start-reverse`, or an angle in deg, rad, grad or turn), `markerUnits`,
  `refX`/`refY` (with the SVG 2 keywords), the viewBox, and clipping to the marker
  viewport.
- **Patterns.** `<pattern>` as a fill or a stroke. Supported: both unit systems for the
  tile and for its content, `viewBox` with `preserveAspectRatio`, `patternTransform`, and
  `href` chains. Attributes come from the first pattern in the chain that has them, and
  content from the first with child elements, as in Blink. Patterns can nest. A pattern
  that cannot paint (no content, a zero tile, or used inside its own content) gives way to
  the paint's fallback colour, as in Chromium. The tile is rasterized at the device scale
  (rounded up to whole pixels, at most 2048² in area), as Skia's picture shader does.
  Each tile is drawn once per render, shared by the bands, and repeated with bilinear
  sampling.
- **Compositing groups.** `opacity` on a group, or on a shape with both a fill and a
  stroke, draws the content offscreen first, so overlaps do not darken. A group with one
  single-paint shape folds its opacity into that shape instead, with the same result.
- **Clip paths.** `clipPath` in user or bounding-box units, its own `transform`,
  `clip-rule`, and `<use>` inside it. The coverage is anti-aliased. An empty clip path
  hides the element.
- **Masks.** `mask` with luminance (the default) or `mask-type: alpha`, `maskUnits` and
  `maskContentUnits`, the mask region, and `color-interpolation: linearRGB`.
- **Filters.** `feGaussianBlur`, `feOffset`, `feFlood`, `feComposite` (all operators,
  arithmetic included), `feMerge`, `feBlend` (all 16 modes), `feColorMatrix`,
  `feComponentTransfer`, `feDropShadow`, `feMorphology`, `feTurbulence` (the
  specification's reference noise, stitching included), `feDisplacementMap` and `feTile`.
  Also `in`/`in2`/`result` chains, `SourceGraphic`/`SourceAlpha`, filter and primitive
  units, filter regions and primitive subregions, and `color-interpolation-filters`
  (linearRGB by default). The order is the specification's: filter, then clip, then
  mask, then opacity.
- **Text.** `text` and `tspan` (and `a` inside text), drawn from the machine's own fonts as
  outlines. See [Text](#text) below.
- **Rasterization.** Fills get the anti-aliasing Chromium's Skia gives them on the CPU (see
  [Edge coverage](#edge-coverage) below), with the nonzero and evenodd fill rules. Output
  is sRGB over RGB or RGBA. Rows render in bands on threads, with per-shape culling.

**Edge coverage.** `src/svg/aaa.c` is a port of Skia's analytic anti-aliasing
(`SkScan_AAAPath`, with `SkAnalyticEdge` and `SkEdgeBuilder`), of the clippers that cut a
path to the device (`SkEdgeClipper` and `SkLineClipper`) and of its rectangle fillers
(`SkScan::AntiFillRect` and `AntiFrameRect`). The shapes reach it the way Blink and Skia
build them:

- A `<rect>` with no radii and a simple stroke is drawn as a rect, as Blink draws it:
  `AntiFillRect` for the fill, `AntiFrameRect` for a miter-joined stroke. Any radius makes
  it a path, as in Blink, even when Skia then turns it back into a plain rect or an oval
  (`SkRRect`'s radius fitting is ported).
- Circles and ellipses are `SkPath::Oval` on Blink's box (`cx - rx`, width `2 rx`): four
  conics of weight √2/2 with the box corners for control points. Rounded corners are the
  same conics. `Q` and `T` stay quads, as Blink keeps them. B1U still holds a cubic for each
  of these, for its stroker and area rasterizer; the cubic carries the quad or conic
  Chromium has there, and the coverage and the hairlines are computed from that.
- Transform lists are composed as Blink composes a CSS transform: scales and translations
  in float, anything else in double, with exact sines and cosines at multiples of 45°,
  then rounded to float. A matrix entry one bit off moves a point by a few millionths of a
  pixel, and that can move Skia's rounding of a curve's points: on a rotated group it
  changed pixels by up to 31 of 255.
- Strokes wider than a pixel are B1U's own stroke outlines. Those of straight-line shapes,
  dashed or not, go through the same coverage; curved ones stay with B1U's area rasterizer
  (16 sub-scanlines per row, exact horizontal coverage, curves flattened to a tenth of a
  pixel), because B1U's stroke pieces overlap where Skia's single stroke outline does not.
  Glyphs stay with the area rasterizer too: Chromium draws them with FreeType.
- Text decorations are filled as rects, as Chromium fills them.
- The page is drawn in Chromium's raster tiles, each a device of its own. Tiles are 256
  pixels, or 512 along a side when the page is under 256 the other way, or one tile when
  the page is under 512 both ways (cc's `TileSizeCalculator`), and they overlap by a border
  pixel on each side (`kBorderTexels`): tile i starts at 254 i and the page shows its
  pixels from 254 i + 1 to 254 (i + 1) + 1. A shape crossing a tile's edge is cut there by
  the edge clipper, which splits its curves at their x and y extremes and at the edge, so
  the steps fall where Chromium's do. The shape is mapped into each tile by a matrix with
  the tile's corner taken off its translation, as Skia's tile canvas does. A tile that
  reaches past the page (the last one along a side, or a single tile, whose size is rounded
  up) is cut at the page's edge, because Blink clips an SVG image's picture to the image's
  rectangle (`SVGImage::DrawInternal`), so a shape crossing the page's edge is cut there
  too. A filter's input is not cut there: B1U draws it once, in the page's tiles, where
  Chromium draws it tile by tile into a layer whose bounds are the tile's clip mapped back
  through the filter (see the accuracy notes below). `B1U_SVG_TILES=0` draws the page as one
  device.
- A path reaching far beyond a tile is cut to it by the clipper, as in Skia, however far
  it reaches; where the clipper's arithmetic overflows, nothing is drawn, as in Skia. A
  rect beyond ±32,767 pixels of its tile is filled as a path, as Skia fills it. A path
  with a point that is not finite goes to the area rasterizer. `B1U_SVG_AAA=0` sends every
  shape there.
- A solid colour drawn straight onto the 8-bit page is blended as Chromium's tiles blend
  it, by Skia's legacy 32-bit blitters, in their integer arithmetic. The paint is rounded
  to 8 bits half up, as Chromium rounds it (an opacity of 0.7, 178.5 of 255, draws with
  alpha 179), and premultiplied. Each coverage value is then blended by the rule of the
  blitter call that carries it in Skia: runs (`SkBlitRow::Color32` and `SkAlphaMulQ`),
  the pairs at curved edges (`SkFastFourByteInterp` when opaque, `SkBlendARGB32` when
  not), and the coverage mask Skia fills for a shape up to 32 pixels wide. A shape cut by
  a tile's left or right edge has its pairs blended as runs, as Skia's clip blitter splits
  them. Thin strokes in a solid colour are blended the same way (below), and so are solid
  colours in a group opacity's layer (next). Gradients, patterns, the layers of clips,
  masks and filters, and RGBA output keep B1U's float blend.
- Group opacity draws into a layer of 8-bit premultiplied pixels, as Skia's `saveLayer`
  keeps it, when neither the group nor a group around it has a clip path, mask or filter,
  and the page is 8-bit RGB. The layer is blended back with the group's alpha rounded to 8
  bits half up, by `SkBlendARGB32`, or at an alpha of 255 (an opacity of 0.999, say) by a
  plain source-over. A group of one shape with one paint (a fill or a stroke, not both)
  needs no layer: its opacity goes into the shape's paint, a pattern's as well, as Chromium
  folds a layer that holds a single draw. Chromium folds only when no clip or transform
  comes between the opacity and the draw: the group keeps its layer when, inside it, the
  shape has a transform of its own, sits in a transformed group, or is drawn by a `<use>`
  with x or y or inside a nested `<svg>`.
- Each such layer is as big as Blink bounds it (`paint_chunks_to_cc_layer.cc`): the union
  of its drawings' visual rects, a nested layer's bounds included and the clip of a nested
  `<svg>` left out. A shape's visual rect is its box (the path's tight bounds) grown by half
  the stroke width, times the miter limit for a path with miter joins (a square cap with a
  limit under √2 gives √2), or √2 for square caps on a path or a line; a `<rect>`, circle or
  ellipse grows by half the width alone, and a path of one segment, a move and a line, is a
  line (`SkPath::isLine`). The rect is rounded out in the shape's own space, before its
  transform; Skia rounds the union out on the canvas and makes the layer that big, inside
  the tile's clip. A path whose control points reach past the layer is cut at its extremes
  against the layer's edge (Skia's edge clipper), which moves its edge pixels. B1U knows
  these rects for fills and strokes but not for text or markers; a group holding those, or
  a clip path, mask or filter, keeps the old layer, as wide as the tile.
- A paint at alpha 0 is still a drawing to Chromium, and a group at opacity 0 still a layer
  that blends nothing: each counts toward the bounds of the layer it is in, and keeps a
  group that also holds another drawing from folding. B1U keeps them as drawings that put
  down no ink. A fill of `none`, a hidden shape and a shape of no size are not drawn at all.

**Threads and exactness.** The bytes do not depend on the thread count, filters
included. A blur reads rows beyond its band, so each band draws that margin of rows too.
Blurs are three box blurs on exact integer sums (the specification's approximation, which
browsers use for every deviation). Every other filter is computed per pixel. Bands are
kept at least twice a filter's reach tall, so a large blur does not repeat most of its
work in every band.

**Not drawn**, but counted and named in the reader's stats: `image`,
`foreignObject`, `textPath`, `tref`, and the filter primitives `feImage`,
`feConvolveMatrix` and the two lighting filters. Those primitives pass their input
through unchanged. None of them are in Unlimited-SVG's filter vocabulary, which is blur,
offset, flood, composite, merge, blend, colour matrix, turbulence and displacement. Text
is reported as not drawn only on a machine with no readable font.

**Limits.** A filter reads at most 256 pixels beyond the canvas, which bounds its buffers.
Morphology radii are capped at 128 pixels and turbulence at 24 octaves. Under a rotation,
filter regions, mask regions and primitive subregions use their axis-aligned bounds.

**Thin strokes.** A stroke no wider than a pixel on the canvas is drawn the way Chromium's
Skia draws it on the CPU, as a hairline:

- The test is Skia's. The stroke width is measured along each of the element's own axes on
  the canvas, with Skia's quick length (the longer component plus half the shorter). If
  both lengths are at most a pixel, the stroke is drawn one pixel wide, its alpha scaled by
  the mean of the two lengths in Skia's integers: the paint's 8-bit alpha times the mean
  scaled to 256, shifted down by 8 bits.
- The path is cut into lines as Skia cuts it. Cubics go in 2^k equal steps. Circles,
  ellipses and rounded corners are the conics Chromium draws there, on the same points
  (see [Edge coverage](#edge-coverage)), cut into quads and then lines; a circle of radius
  3 pixels becomes an octagon. `Q` and `T` stay quads.
- Each line is walked a pixel at a time in Skia's 26.6 fixed point, covering the two pixels
  that straddle it across its minor axis. The pixels at its ends are scaled by how much of
  them it spans. Where lines meet, the pixel is blended once for each. A solid colour is
  blended by Skia's legacy blitters, as a fill is: the coverage of a horizontal or vertical
  line as runs, that of any other line as pairs (the blitters of `SkScan_Antihair`).
- Each tile clips the path for itself, as `SkScan_Hairline` does. The path's bounds, rounded
  out and grown by a pixel (two with caps), decide whether the tile clips it at all, and
  each curve's whether it lies inside the tile, outside it or across its edge. A line that
  crosses the edge is cut to the tile grown by a pixel (`SkLineClipper::IntersectLine`)
  before it goes to fixed point, and its walk starts and stops at the edge. Where its
  pixels reach across the edge along the minor axis, Skia's rect clip blitter drops the
  ones outside and blends the pairs as runs.
- Caps move open ends out by 1/2 pixel (square) or π/8 (round); there are no joins. A
  contour that ends in a close has no caps, as in Skia's `hair_path`, except on a piece
  whose points all coincide; Chromium draws a closed path, polygon or rounded rect with
  square or round caps just as with butt caps.
- A plain rectangle with miter joins is the exception, as in Chromium: it is framed at its
  true width.

The viewBox transform is worked out in double precision, as Blink does. In single
precision an exact fit can leave an offset a rounding error off zero, and a hairline
lying on a pixel boundary then moves by a row.

**Accuracy.** Measured against Chromium (headless, via Playwright) on fifteen feature
sheets and one sheet of thin strokes drawn at five scales:

| Sheet | Mean diff (of 255) | Pixels off by more than 64 |
| --- | --- | --- |
| shapes | 0.18 | 0.000% |
| paths and arcs | 0.22 | 0.000% |
| gradients | 0.10 | 0.000% |
| transforms, CSS, use, symbol | 0.02 | 0.000% |
| strokes and dashes | 0.21 | 0.030% |
| group opacity | 0.07 | 0.000% |
| clip paths | 0.05 | 0.000% |
| masks | 0.09 | 0.000% |
| blurs and a drop shadow | 0.06 | 0.000% |
| colour filters, morphology, turbulence | 0.60 | 0.078% |
| all of it nested, rotated, tiled, displaced | 0.71 | 0.456% |
| viewports, preserveAspectRatio, symbols | 0.03 | 0.000% |
| markers | 0.12 | 0.001% |
| patterns | 0.04 | 0.000% |
| patterns: chains, fallbacks, masks, filters, text | 0.05 | 0.000% |
| thin strokes at 0.45×, 0.6×, 0.8×, 1× | 0.05, 0.06, 0.04, 0.03 | 0.012% or less |
| thin strokes at 1.5× (most of them wider than a pixel there) | 0.15 | 0.005% |

Before the coverage port, with every fill on the area rasterizer, shapes measured 0.30,
gradients 0.21, strokes 0.42, opacity 0.46, blurs 0.18 and patterns 0.19.

- A sheet of filled circles, ellipses, rounded rects, quads and polygons, some of them
  under rotations and skews, matches to a mean of 0.01 (largest difference 2 of 255).
  The unit test's sheet of eight such shapes matches Chromium exactly, pixel for pixel.
- Strokes wider than a pixel are outlined by B1U's own stroker, not Skia's, and curved ones
  are still filled by the area rasterizer. Most of what is left on the paths and strokes
  sheets is along such strokes: at joins, along curves, and at the ends of dashes on
  curves, where dash lengths are measured along the flattened curve.
- Arcs (`A`) are still cubics, where Blink builds conics. A filled arc is most of the rest
  of the paths sheet.
- Blurs with a deviation of 2 or more match Chromium's to within 1 of 255.
- The largest component-transfer differences are in the darkest linear-light values.
  B1U keeps filter results in floats. Chromium most likely keeps them in 8 bits; that is
  an inference from the numbers, not checked in its source.
- The outliers on the nested, rotated and displaced sheet are in `feDisplacementMap`,
  where a displacement of one pixel more or less moves a sharp line. Rounding to the
  nearest pixel matched Chromium best of the rules tried; the rest is probably its 8-bit
  map (again an inference).
- A pattern tile draws the same pixels as its content drawn directly, to within 1 of 255,
  in B1U as in Chromium. The pattern sheets' differences are the edges of the shapes
  inside the tiles.
- On the thin-stroke sheet, hairlines at every angle, circles of radius 6 to 28, rounded
  rects, curves, dashes and caps each match to a mean of 0.2 of 255 or better. At 0.8×
  every hairline in a solid colour matches Chromium exactly, pixel for pixel; the one in a
  gradient is still blended in float, and the other differences there are the two strokes
  wider than a pixel. Two things are drawn differently: a dash on a curve is cut from
  B1U's flattened curve, and a glyph outline is cut as cubics where Skia cuts a TrueType
  font's quads.
- The rest of the 1.5× figure is strokes wider than a pixel, outlined by B1U's stroker as
  above.
- The pattern sheet drawn at 1.5× measures 0.08, and at 0.65× it measures 0.57. Four
  fifths of the 0.65× figure is a rotated tile 13 pixels wide: Chromium's float
  arithmetic comes to a hair over 13 and rounds up to 14. B1U takes a size within 1e-5 of
  a whole number as that number. Before the coverage port, forcing 14 pixels brought the
  sheet from 0.83 to 0.09, so that cause is confirmed. Which way the rounding falls
  depends on the last bit of each matrix entry, so B1U does not try to copy it.

- Tiles: a triangle, two quads, a cubic and two more shapes crossing a tile's edge at 600 ×
  400, and a quad shape crossing the edges at 256 and 512 in x and y at 800 × 600, each
  match Chromium exactly, pixel for pixel. Before the tiles were copied they were off by
  up to 233 of 255 along the edge. A sheet of 6,000 filled quad shapes at 960² matches
  Chromium exactly, pixel for pixel. It measured 0.01 before the tiles were cut at the
  page's edge (1,972 of its pixels were off), 0.04 with B1U's float blend, 0.10 before
  the tiles, and 0.31 on the area rasterizer. Fills and thin strokes crossing the page's
  right and bottom edges, on a page of one tile and on the last of two, match exactly.
- Group opacity: a sheet of 128 groups at sixteen opacities from 0.1 to 0.95, each with two
  colour fills, matches Chromium exactly, pixel for pixel; with the layers in float, 131,400
  of its pixels were off. A sheet of eight groups, one holding another (circles, thin
  strokes, a rect with a stroke, a gradient, a quad, 0.999, black and white), matches
  exactly but for one of them: a gradient in a layer is 1 of 255 off at 1,165 pixels, as
  B1U blends gradients in float. The quad at 0.45 there was off at 107 pixels, by up to 12
  of 255, until the layers were bounded as Blink bounds them; Chromium confirms the cause,
  as widening the layer with a faint rect changes exactly those pixels. 34 sheets of that
  quad, with lines, paths, rects, a scaled rect, square caps, miter limits 4 and 4.2,
  invisible and hidden rects and groups at opacity 0 setting the layer's right edge just
  short of or just past the quad's control point, match Chromium on the quad pixel for
  pixel, but for a quad inside a nested `<svg>` that clips (1 off at 72 pixels: B1U draws
  that clip in float). Two rows of groups, a rect at 0.5 beside a rect at alpha 0, of no
  paint, hidden, of no width, in a group at opacity 0, or a shape with one paint at alpha
  0, give Chromium's 126 or 127 in all 12. A 520 × 120 sheet of shapes crossing the page's
  edge, at a group opacity of 0.999, matches exactly; it was 1 off at 212 pixels.
- Filters are where B1U is furthest from Chromium now. Chromium draws a filter's input tile
  by tile, each into an 8-bit layer whose bounds are the tile's clip mapped back through
  the filter. B1U draws a filter's input once and keeps it, and the layers of clips and
  masks, in floats. On the 520 × 120 sheet, an `feOffset` of zero leaves Chromium's pixels
  as they were drawn plain, to within 1 of 255, while B1U's differ from Chromium's at 301
  pixels, by up to 20 of 255 at the edge.
- Colours: a sheet of opaque, translucent and overlapping colour fills (curved shapes,
  shapes small enough for Skia's coverage mask, a rect, and two shapes across a tile's
  edge) matches Chromium exactly, pixel for pixel. B1U's float blend was 1 of 255 off at
  3,739 of its pixels, and blending pairs as pairs where a tile's edge cuts a shape, at
  97. Opacities of 0.7 and 0.3, fractional `rgb()` values and `hsl()`
  colours match too.

**Speed.** 6,000 curved filled shapes, best of three runs on 4 cores, with the area
rasterizer (`B1U_SVG_AAA=0`) in brackets:

| Size | 1 thread | 4 threads |
| --- | --- | --- |
| 960² | 0.15 s (0.23 s) | 0.04 s (0.06 s) |
| 1920² | 0.48 s (0.70 s) | 0.13 s (0.19 s) |

## Text

Unlimited-SVG writes lettering as `<text>`: its vocabulary has `text`, `tspan`, the font
properties, `text-anchor`, `textLength`, `baseline-shift`, `dominant-baseline` and
`letter-spacing`, and tokens for the family names Arial, Times, Georgia, Impact and
Courier, and the Chinese "Sim…" and "Song…" families.
B1U draws it with its own font reader (`src/svg/font.c`) and lays it out the way Chromium
does. The glyphs become ordinary filled outlines, so fills, strokes, gradients, clip paths,
masks, filters and transforms all apply to text.

**Fonts.** The reader takes TrueType (`glyf`) and OpenType CFF outlines, collections
(`.ttc`), CID-keyed CFF (as in CJK fonts), and `cmap` formats 0, 4, 6 and 12. Every read is
bounds-checked. It scans `$B1U_FONT_PATH` (directories, colon-separated) first, then, unless
`B1U_FONT_SYSTEM=0`, the usual system and user font directories on Linux and macOS. The
scan reads only each file's directory, names, style and character coverage; a face is read
in full the first time it draws.

**Choosing a face.** CSS rules: the family list in order, then the CSS weight and style
match. Missing families take a metric-compatible substitute when there is one (Arial →
Liberation Sans or Arimo, Times New Roman → Liberation Serif or Tinos, Courier New →
Liberation Mono or Cousine, Calibri → Carlito, Cambria → Caladea), then a similar face
(sans, serif, mono and CJK lists; SimHei, for example, becomes Noto Sans CJK SC, Source Han
Sans or WenQuanYi Zen Hei, whichever is installed first in that order). The generic
families and the default (serif) resolve as they did in Chromium on the test machine. After
the family list comes a fixed fallback list (a sans face, a CJK face, DejaVu Sans,
FreeSerif, the Noto symbol fonts, Symbola). A character none of those has comes from the
face on the machine whose map covers it and whose style is closest, with Unifont last.

**Layout.** Per character, as in Chromium:

- `x`, `y`, `dx`, `dy` and `rotate` lists, which start new text chunks; `text-anchor` per
  chunk.
- White space: collapsed across tspans, newlines to spaces, and `xml:space="preserve"`.
- Advances with kerning (GPOS `kern`, else the old `kern` table, across tspans too), and
  standard ligatures (`liga`, `clig`, `rlig`). `letter-spacing` and `word-spacing`.
- `textLength` with `lengthAdjust` `spacing` and `spacingAndGlyphs`, inner elements first.
- `dominant-baseline`, `alignment-baseline` and `baseline-shift` (`sub`, `super`, lengths,
  percentages), using Chromium's whole-pixel ascent and descent.
- `text-decoration`: underline, overline and line-through, with Chromium's thickness and
  placement.
- The `font` shorthand and `font-size` keywords and units. Synthetic bold and italic
  where the face lacks them, by Chromium's rules: bold when the face is at least 200 lighter
  than asked (or a substitute at 500 or less for a bold request), grown by Skia's amount;
  italic as a 0.25 slant.
- Text inside `clipPath`, and `objectBoundingBox` paints sized to the text's box.

**Accuracy.** Against Chromium on the same machine, with the same fonts:

| Sheet | Mean diff (of 255) | Pixels off by more than 64 | Notes |
| --- | --- | --- | --- |
| fonts: Arial, Times New Roman, Georgia, Inter, WenQuanYi Zen Hei, monospace, sans-serif | 0.85 | 0.033% | Inter's contextual colon |
| layout: anchors, lists, rotate, textLength, baselines | 0.59 | 0.049% | Chromium's baseline snapping |
| mixed: bold, italic, CJK, synthetic styles | 0.39 | 0.002% | |
| decorations | 0.26 and 0.05 | 0.000% | |
| a page of 60 lines at 14 px | 3.04 | 0.000% | hinting |
| halfwidth katakana from a fallback face | 0.18 | 0.001% | |

Glyph advances and kerning match Chromium's to within 0.02 px. The page of small text
differs most because Chromium hints glyph outlines at small sizes and B1U does not; no
pixel there is off by more than 65.

**Limits.**

- No `textPath` or `tref` (counted as not drawn), no vertical writing, no bidirectional
  (right-to-left) reordering, and no complex shaping (Arabic joining, Indic reordering).
  Contextual alternates (`calt`) are not applied.
- No colour glyphs: emoji come from a monochrome outline font, if the machine has one.
- No hinting. Chromium also moves each glyph's baseline to a whole device pixel (at most
  half a pixel); B1U keeps exact positions so text scales without jumping.
- B1U maps Verdana to DejaVu Sans, as the author probably meant. Chromium on Linux draws it
  in the default serif face.
- Text depends on the fonts installed. Two machines with the same fonts draw the same
  bytes. To pin the fonts, set `B1U_FONT_PATH` to a directory and `B1U_FONT_SYSTEM=0`.
- Limits on hostile input: 2^20 characters and 4,096 elements per `text`, composite
  glyphs 8 deep, and a cap on CFF charstring work. Fonts larger than 256 MB are not read.

**Speed.** A page of 60 lines of 14 px text (5,100 characters, 800 × 1000) rasterizes in
about 85 ms on one thread and 27 ms on four. The whole command, with the font scan, the
layout and the PNG, takes 0.10 s on four threads (on this repository's 4-core test
machine).

## How fast the model is here

Measured on this machine (4 CPU cores with AMX/AVX-512 bf16, 16 GB, no GPU) with the real
weights from Hugging Face. The picture was a 576 × 404 pencil key from a reference clip.

- **Loading:** 28–33 s.
- **Image encoding and prefill:** 26 s to the first token.
- **Decoding:** about 11 tokens/s with the machine to itself. This run shared the cores
  with other work for most of its length and averaged 5.8/s: 4,334 tokens in 773 s. The
  SVG ended on its own, far below the 30,000-token limit.
- **Memory:** loading the 6.7 GB checkpoint briefly takes most of 16 GB. One load was
  killed by the kernel while another PyTorch job ran beside it. Decoding holds about 8 GB.
  Run nothing large beside the load.

Upstream says a complex image needs more than 10,000 tokens. On this CPU, that is a
quarter of an hour or more per image. A traced video at one frame per second therefore
takes hours on a CPU. The cache makes each frame a one-time cost. A CUDA GPU is the
intended setting.

**What it draws.** The model redraws the picture; it does not follow each line. The key
came back as 49 shapes in named groups (`background`, `rear-hair` and so on), with three
gradients (`hairShade`, `skinShade`, `clothShade`) for the tone. The native tracer gave 255
shapes, in milliseconds. The outlines of the head, hair, collar and suit are kept. The
face is not:

- the squeezed-shut eye comes back as an open eye under a fold;
- the nose's dark stroke comes back as two thin lines;
- every line has the same weight.

That is a clean, layered redrawing, useful as a start for editing. It is not a trace of
the key. For this reason `b1u inbetween` traces PNG keys with the native tracer: an
in-between needs the key's own lines.

**Stray output.** The model's own code prints to stdout (feature shapes, rules of `=`).
The sidecar sends those prints to stderr, and `b1u` passes over any line that is not a
job's JSON.

## Tests

- `bin/b1u-test` covers the renderer and vector scenes:
  - exact rect coverage; circle area within 0.5%; fill rules;
  - relative commands and arcs; stroke, cap and dash areas;
  - gradient midpoints; transforms, CSS class and `use`;
  - opacity; fit; matrices; hostile input;
  - parallax zoom by depth; eased camera; fades and cross-fades; scene errors; GIF export;
  - text, with two fonts the test writes itself (so every machine sees the same ones): glyph
    edges, kerning, anchors, tspans, spacing, `textLength`, baselines, underline, synthetic
    bold and italic, text as a clip path, missing glyphs, fallback by coverage, and the same
    bytes on 1 and 7 threads;
  - viewports: clipping, `overflow`, the `preserveAspectRatio` alignments, `symbol`, and a
    zero viewBox;
  - markers: placement on the vertices, `orient` with `auto-start-reverse`, and stroke-width
    units;
  - patterns: both unit systems, a viewBox, `patternTransform`, `href` chains, a pattern on
    a stroke, fallbacks, a cyclic pattern, tile coverage at 10×, and the same bytes on 1 and
    5 threads;
  - `pathLength` dashes;
  - hairlines: a horizontal one alone on its row at Skia's alpha, a 45° one a pixel per
    row, the three caps, a small circle, a plain rect framed at its true width, a turned
    stroke that Skia's test keeps a true stroke, an exact viewBox fit with no offset, and
    the same bytes on 1 and 7 threads;
  - fill coverage: eight black shapes (a path edge and a `<rect>` edge at x.3, a circle, a
    triangle, a quad, a rounded rect, an ellipse under a transform list, smooth quads),
    each at exactly the darkness Chromium gives it, fifteen edge pixels at Chromium's
    exact values, the same bytes on 1 and 7 threads, and `B1U_SVG_AAA=0` going back to the
    area rasterizer;
  - raster tiles: five black shapes crossing the tile seams of a 600 × 400 page, each at
    Chromium's darkness, twelve seam pixels at Chromium's values (all twelve off with
    `B1U_SVG_TILES=0`), the same bytes on 1 and 7 threads, and paths reaching 10^7 pixels
    beyond the page cut to the tiles with Chromium's edge rows;
  - colour blending: opaque, translucent and overlapping colour fills (curved shapes, two
    shapes in Skia's coverage mask, a rect, two shapes across a tile's edge) with the ink
    of each channel and sixteen edge pixels at Chromium's values, and the paint's rounding
    (opacities 0.7 and 0.3, fractional `rgb()`) and five `hsl()` forms at Chromium's
    values;
  - thin strokes and page edges: coloured hairlines at part opacity and width (lines
    blended as runs and as pairs, circles), lines across a tile's edge, and strokes and
    fills across the page's right and bottom edges, with the ink of each channel and
    thirteen pixels at Chromium's values; and caps, none on a closed path or rounded rect,
    square ones on an open path, with the ink and six pixels at Chromium's values;
  - layers: group opacity at 0.6, 0.5 inside 0.7, 0.999 and 0.3, with the ink of each
    channel and eleven pixels at Chromium's values, black at 0.5 at Chromium's 126, a
    pattern-filled rect whose opacity folds into its paint (243 112 112 inside the stars,
    where a layer would give 243 111 111), ten arrangements of one shape at 0.5, folded
    or not as Chromium folds them (transforms, `<use>`, a nested `<svg>`), and twelve with
    drawings at alpha 0 beside them, at Chromium's 126 or 127;
  - layer bounds: fourteen sheets of two quads at 0.45 whose layer ends short of or past
    the quads' control points (lines, paths of one segment and of two, square caps, miter
    limits, a `<rect>`'s stroke, a rect rounded out before its scale, rects at alpha 0, of
    no paint and hidden, a group at opacity 0, a layer inside a layer), six of the quads'
    edge pixels on each at Chromium's values, and the bounded layers drawn in tiles at
    1600 × 1200 the same on 1 and 7 threads.
- `bin/b1u-test` covers the native tracer:
  - a cel (a sky ramp, a red disc with an ink ring, a green block): traced in colour mode,
    with a handful of regions and the sky as a gradient; the same bytes twice; drawn back
    within 30 dB; the disc, the ink ring, the block and both ends of the sky at their
    colours;
  - a drawing on paper (two ink strokes and a ring): traced as line art, as three strokes
    (the ring closed), at widths near the drawn 3 and 2 pixels; ink on the line and paper
    off it; drawn back within 24 dB; colour mode when forced;
  - a one-pixel picture, a transparent one, an empty one (refused), and a PNG file in and
    an SVG file out, at the picture's size, with a missing file named.
  - a wall with a round light that fades slowly, a cast shadow with an edge and a disc in an
    ink line, in ink mode: with soft shading fewer than 20 places on the wall step by more than
    the picture does (more than 2,000 with edges), the shadow and the disc stay as sharp, the
    flat areas are kept beside the soft ones, the in-between by lines is the same as from flat
    keys, and the bytes are those every build gives;
  - a dark ring drawn on a solid black: its middle stays black.
- `bin/b1u-test` covers the in-betweener:
  - a pendulum swung from 0° to 80°:
    - the bob keeps its distance from the pivot (an arc) and turns evenly with u;
    - the ceiling and the pivot stay put, and the ring stays round;
    - the same bytes twice, and u = 1 is the second key;
    - straight lines (`--straight`) cut the corner;
    - a broken key is refused;
  - a line only the second key has comes whole in its key's half, never drawn on, and a lid
    only one key has rides its eye, straight and its own length;
  - stems standing on a bar that bends: their feet keep nearer the bar a quarter, half and
    three quarters of the way than carried with their stems alone, and the second key is
    as drawn;
  - three keys over 24 frames on ones, the middle one a breakdown:
    - 25 drawings, the keys as drawn;
    - the arc kept, slow out of the first key and into the last, and no cushion at the
      breakdown;
    - no frame going back;
    - `frames.txt` cut, not faded, and read by a vector scene;
    - keys out of order and a lone key are refused;
  - a ball with anticipation and overshoot: it backs off, passes the key and settles, and
    keeps its shape;
  - pictures of the pendulum traced as line art, paired by geometry, swing on the arc;
  - eyes that open and shut: a shut eye to an open one, through a key drawn half open, and
    an eye squeezed shut low to one open with its lid's ends free. The lid is that share of
    the way, the iris shows below it as it uncovers it, and nothing of the iris or the
    pupil shows over it (nor, for the squeezed eye, past its ends). With the head turning
    as the eye opens or shuts, the drawings come out byte for byte alike on ones and on
    twos;
  - a contour drawn twice: a stroke only the second key has, drawn over a line that holds
    still while another line swings in under it, stays within 0.25 of where the key has it
    on the line in each drawing of that half, and is the second key's alone;
  - a loop that moves down a line spacing and more, past a stroke only the second key draws
    near where it was: it pairs, and is half way down at the middle drawing (within 2);
  - a line the first key draws as two dashes and the second whole: two pieces in each
    drawing, the gap between them its share of the first key's (within 0.75), nothing coming
    in;
  - an iris of four short strokes that the keys break in different places: its strokes pair
    as a group, and it is half way at the middle drawing (within 0.25), drawn once;
  - tone under moving lines, in-betweened as areas: it rides the drawing, its area goes
    evenly from one key's to the other's, a patch only one key has shrinks or grows
    evenly, a thin strip far from other tone never goes at once, each end is its key's
    tone, the greys are the keys' own, and the same bytes twice;
  - a warm highlight as light as the shading round it, the shading a level darker in the
    second key: the shading keeps the keys' lavender, the highlight its cream and its place,
    and no paper shows between them;
  - which line goes where (each measured both ways: every line drawn against where it belongs,
    and every line wanted against what is drawn):
    - a face that slides 14 or 22 inside a head that holds still, and creases that move as far
      as they lie apart;
    - a line that parts in two, or into dashes: whole, then the two, with no bridge;
    - a brow in two weights; a brow that comes down past a stroke only one key has;
    - lines a little longer in one key, a stroke in the open that only one key has, a line that
      turns off at its end, and one that stops short of another;
    - an eye between half open and open, its iris outlined, ringed or a tone, looking ahead or
      aside: one iris all the way, drawn as both keys draw it;
    - an eye that looks aside under a lid that stays: nine eyes, each way.
  For the enlarger and the ink tracer, they cover:
  - the network against itself written out plainly in double precision; the bytes every build
    gives, by their SHA-256; one thread and five; a tall picture with no seam between its bands;
    transparency; an empty size, a pack with one bit flipped, another kind of pack and a missing
    one, each refused with its reason;
  - a drawing with a tapering line, crossing lines, a solid black with a light drawn on it and
    two colours that meet under a line: the strokes, their ends and widths, the layers, and the
    picture drawn back within 28 dB (26 dB through the network, the same bytes on one thread and
    three);
  - one drawing at 576, 1,158 and 3,462 pixels wide, which traces alike;
  - broad lines in dark and in lighter grey: two strokes, and nothing of them left to the areas;
  - pictures of one and two pixels, all paper and all black;
  - a drawing whose units are not the picture's pixels: line widths and all the rest as large as
    if they were.
  For the motion network and carrying, they cover:
  - the network: its name and licence, PyTorch's numbers for 25 places of a picture and two orders
    of its steps, a face that goes where it was drawn, the bits every build gives (by their SHA-256),
    one thread and five; and what is refused, with its reason (odd sizes, a pack with one bit
    flipped, another pack, a missing one);
  - the least cut, on small grids, against every way there is to cut them;
  - carrying: a disc is on its way at three moments, round, its line whole and of its width, and
    nothing of it shows twice; two keys that are the same give that drawing; the bytes every build
    gives, on one thread and three, with registers of another width, and for a moment asked for by
    itself or after others; and a line whose motion was given a dent, close to another thing
    that moves another way, gets most of it taken out while the rest of it and the other thing go
    where they went; a line that turns counts as not bent, a wide notch in one does; and half-way, a
    thing that the frame cuts in one key and that has another colour in the other is all of one key;
  - in-betweens that are carried: on ones through three keys, the keys as they were, timing with a
    step back at the start, the network named in each file, one thread and four, and which keys are
    carried and which go by lines; and the same laid over the ground: the wall is the same in all
    seven, to the bit, and the disc is whole, with nothing of the ground's own disc showing in it.
  For the ground that is drawn once, they cover:
  - where two pictures look the same, against the plain way to find out, within one, two and three
    places round;
  - a disc that goes past a wall of panes: what stands still is the same in all seven drawings (less
    than one place in a thousand is not; before, 74 in a hundred), the disc is each drawing's own, each
    drawing looks as it did, and one thread and three give the same bytes;
  - what is left as it is: drawings laid over a ground already, two drawings, drawings that have nothing
    in common, and all of them when one cannot be read.
- `tests/fixtures/usvg_stub.py` is a test stand-in, not the model. It speaks the
  sidecar's protocol so the tracing plumbing (arguments, JSON, cache) is checked without
  the weights. Like the model's code, it prints stray lines before each job's JSON.
- `tools/usvg/test_vectorize.py` checks:
  - the pad geometry, against PIL itself, on 47 sizes;
  - the viewBox crop;
  - the repair of outputs cut off by the token limit.
- `tests/integration.sh` covers the CLI: `svg`, `render`/`video`/`animate` of scenes,
  `ffprobe` on the AVI, text with the machine's fonts (1 thread = 4 threads, and text
  reported as not drawn when there are no fonts), and patterns, markers and a symbol
  (1 thread = 4 threads, nothing reported as not drawn). For the native tracer, it checks
  the same bytes twice, the engine named, a preview drawn, an ink drawing traced as two
  strokes, in ink mode as two tapering ones, and a GIF's frames traced and rendered back. For
  the enlarger, it checks the size, and one thread against four. For `inbetween`, it checks:
  - seven drawings on twos, with the keys as drawn and previews;
  - the same bytes twice;
  - pencil keys given as pictures, traced and labelled, in-betweened into a GIF;
  - a lone key refused.
