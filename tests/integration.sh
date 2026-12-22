#!/usr/bin/env bash
# B1U end-to-end checks through the CLI. Generation uses only bin/b1u; ffprobe / python3+PIL
# are used (when present) purely as independent validators of the files B1U wrote.
set -u
B=${B1U_BIN:-./bin/b1u}
OUT=$(mktemp -d "${TMPDIR:-/tmp}/b1u-it.XXXXXX")
trap 'rm -rf "$OUT"' EXIT
pass=0
fail=0
ok() { pass=$((pass + 1)); printf '  ok   %s\n' "$1"; }
bad() { fail=$((fail + 1)); printf '  FAIL %s\n' "$1"; }
run() { local name=$1; shift; if "$@" >"$OUT/log" 2>&1; then ok "$name"; else bad "$name"; sed 's/^/       /' "$OUT/log" | tail -5; fi; }

echo "[cli generation]"
run "render object prompt (painted world)" "$B" render "golden torus spinning in a studio" -w 320 -h 180 -o "$OUT/torus.png"
run "render landscape" "$B" render "snowy mountains at dawn" -w 320 -h 180 -o "$OUT/mtn.png"
run "render motion-design words (painted world)" "$B" render "abstract geometric motion graphics" -w 320 -h 180 -t 3 -o "$OUT/mv.png"
run "render fight" "$B" render "two fighters duel in a dojo anime" -w 320 -h 180 -t 2 -o "$OUT/fight.png"
run "render style ink" "$B" render "red torii gate with cherry blossoms ink" -w 320 -h 180 -o "$OUT/ink.png"
run "render style pixel" "$B" render "pixel art castle on hills" -w 320 -h 180 -o "$OUT/pixel.png"
run "render paint forest" "$B" render "a forest path with stone ruins anime" -w 320 -h 180 -o "$OUT/pforest.png"
run "render paint corridor" "$B" render "an anime school hallway at sunset" -w 320 -h 180 -o "$OUT/pcorr.png"
run "render oil finish (fight)" "$B" render "two fighters duel in a dojo oil painting" -w 320 -h 180 -t 2 -o "$OUT/oil.png"
run "render sketch finish (PAINT)" "$B" render "a forest path with stone ruins pencil" -w 320 -h 180 -o "$OUT/pencil.png"
run "video paint avi+audio" "$B" video "anime forest glade" -w 192 -h 108 -d 1 --fps 8 -o "$OUT/pforest.avi"
run "video avi+audio" "$B" video "neon city at night" -w 320 -h 180 -d 2 --fps 12 -o "$OUT/city.avi"
run "video gif" "$B" video "abstract circles grid" -w 240 -h 135 -d 2 --fps 10 -o "$OUT/mv.gif"
run "video y4m" "$B" video "planet with rings in space" -w 160 -h 90 -d 1 --fps 8 -o "$OUT/space.y4m"
run "audio wav" "$B" audio "calm lake at dawn" -d 3 -o "$OUT/calm.wav"
run "voice wav" "$B" voice "konnichiwa sekai" -o "$OUT/voice.wav"
run "scene ir" "$B" scene "three marble pillars in a misty forest" -o "$OUT/p.b1s"
run "render from b1s" "$B" render --scene "$OUT/p.b1s" -w 320 -h 180 -o "$OUT/p.png"
run "compile + asm" "$B" compile "golden torus" -o "$OUT/t.b1x" --asm "$OUT/t.b1a"
run "verify b1x" "$B" verify "$OUT/t.b1x"
run "reassemble b1a" "$B" asm "$OUT/t.b1a" -o "$OUT/t2.b1x"
if cmp -s "$OUT/t.b1x" "$OUT/t2.b1x"; then ok "b1x -> b1a -> b1x is byte-identical"; else bad "b1x round trip differs"; fi
run "run raw program" "$B" run "$OUT/t.b1x" -w 160 -h 90 -o "$OUT/raw.png"
run "hand-written program" "$B" render --program examples/asm/plasma.b1a -w 160 -h 90 -o "$OUT/plasma.png"
run "cellular automaton video" "$B" video --program examples/asm/life.b1a -w 160 -h 90 -d 1 --fps 10 -o "$OUT/life.gif"
run "inspect image" "$B" inspect "$OUT/torus.png"
echo "[synth: learn a corpus, generate from it]"
run "learn corpus (png)" "$B" learn "$OUT/pforest.png" --tags "forest ruins path" "$OUT/mtn.png" --tags "mountains snow" -w 320 -h 180 -o "$OUT/c.b1w"
run "corpus is a sealed tensor pack" "$B" tensor info "$OUT/c.b1w"
run "render with corpus" "$B" render "a forest glade with ruins" -w 320 -h 180 --corpus "$OUT/c.b1w" --k 2 -o "$OUT/syn1.png" --threads 1
run "render with corpus (4 threads)" "$B" render "a forest glade with ruins" -w 320 -h 180 --corpus "$OUT/c.b1w" --k 2 -o "$OUT/syn4.png" --threads 4
if cmp -s "$OUT/syn1.png" "$OUT/syn4.png"; then ok "synth is thread-invariant (byte-identical PNG)"; else bad "synth differs across threads"; fi
run "video with corpus (field carried)" "$B" video "a forest glade with ruins" -w 160 -h 90 -d 0.5 --fps 8 --corpus "$OUT/c.b1w" --k 2 --no-audio -o "$OUT/syn.gif"
if command -v curl >/dev/null 2>&1; then
    PORT=$((20000 + RANDOM % 20000))
    mkdir -p "$OUT/srvtmp"
    TMPDIR="$OUT/srvtmp" "$B" serve --port $PORT --corpus "$OUT/c.b1w" --k 2 --grade 0 -w 320 -h 180 >"$OUT/serve.log" 2>&1 &
    SPID=$!
    for _ in $(seq 1 50); do curl -s -o /dev/null "http://127.0.0.1:$PORT/" && break; sleep 0.2; done
    Q="prompt=a%20forest%20glade%20with%20ruins&w=320&h=180&t=1"
    if curl -sf -o "$OUT/srv_syn.png" "http://127.0.0.1:$PORT/frame.png?$Q" && curl -sf -o "$OUT/srv_raw.png" "http://127.0.0.1:$PORT/frame.png?$Q&synth=0"; then
        if cmp -s "$OUT/srv_syn.png" "$OUT/srv_raw.png"; then bad "serve --corpus: synth frame equals the raw frame"; else ok "serve --corpus generates from the corpus (synth=0 opts out)"; fi
    else
        bad "serve --corpus frame requests"
    fi
    if timeout 4 curl -s -o "$OUT/stream.mjpg" "http://127.0.0.1:$PORT/stream?$Q&fps=6"; [ "$(grep -ac 'image/jpeg' "$OUT/stream.mjpg")" -ge 2 ]; then ok "live MJPEG stream through the corpus"; else bad "live stream with corpus"; fi
    if grep -q "k=2 .*grade=0 " "$OUT/serve.log"; then ok "serve takes the synth options it was given (--k 2 --grade 0)"; else bad "serve synth options"; fi
    # media exports, four at once: each renders into a private temporary file of the server's
    # TMPDIR (created exclusively, unpredictable name) and none is left behind
    U="http://127.0.0.1:$PORT"
    MQ="w=128&h=72&dur=0.5&fps=6&synth=0"
    curl -sf -o "$OUT/m1.gif" "$U/video.gif?prompt=abstract%20circles%20grid&$MQ" & C1=$!
    curl -sf -o "$OUT/m2.gif" "$U/video.gif?prompt=abstract%20circles%20grid&$MQ" & C2=$!
    curl -sf -o "$OUT/m.avi" "$U/video.avi?prompt=neon%20city%20at%20night&$MQ" & C3=$!
    curl -sf -o "$OUT/m.wav" "$U/audio.wav?prompt=calm%20lake%20at%20dawn&$MQ" & C4=$!
    if wait $C1 && wait $C2 && wait $C3 && wait $C4 &&
       [ "$(head -c 6 "$OUT/m1.gif")" = "GIF89a" ] && cmp -s "$OUT/m1.gif" "$OUT/m2.gif" &&
       [ "$(head -c 4 "$OUT/m.avi")" = "RIFF" ] && [ "$(dd if="$OUT/m.avi" bs=1 skip=8 count=4 2>/dev/null)" = "AVI " ] &&
       [ "$(dd if="$OUT/m.wav" bs=1 skip=8 count=4 2>/dev/null)" = "WAVE" ] && [ -z "$(ls -A "$OUT/srvtmp")" ]; then
        ok "GIF, AVI and WAV over HTTP, concurrently: valid, identical for identical requests, no temp files left"
    else
        bad "HTTP media exports"; ls -la "$OUT/srvtmp" "$OUT"/m*.gif "$OUT/m.avi" "$OUT/m.wav" 2>&1 | sed 's/^/       /' | head -8
    fi
    if command -v tsc >/dev/null 2>&1 && command -v node >/dev/null 2>&1; then
        if (cd tools/api && tsc -p tsconfig.json --outDir "$OUT/api") >"$OUT/tsc.log" 2>&1 &&
           timeout 300 node "$OUT/api/contract.test.js" "http://127.0.0.1:$PORT" >"$OUT/contract.log" 2>&1; then
            ok "HTTP API matches its TypeScript contract ($(grep -c '  ok ' "$OUT/contract.log") checks)"
        else
            bad "API contract"; grep -E "FAIL|error" "$OUT/contract.log" "$OUT/tsc.log" 2>/dev/null | sed 's/^/       /' | head -5
        fi
    else
        echo "  (tsc/node not found: API contract skipped)"
    fi
    if command -v php >/dev/null 2>&1; then
        # the PHP client, and the same request over HTTP and through the CLI (same corpus options)
        if B1U_BIN="$B" TMPDIR="$OUT" timeout 600 php tools/api-php/contract_test.php "http://127.0.0.1:$PORT" \
               --corpus "$OUT/c.b1w" --k 2 --grade 0 >"$OUT/php.log" 2>&1; then
            ok "PHP client: same contract as TypeScript; HTTP stills = CLI stills, pixel for pixel ($(grep -c '  ok ' "$OUT/php.log") checks)"
        else
            bad "PHP client / HTTP = CLI"; grep -E "FAIL|Fatal|error" "$OUT/php.log" | sed 's/^/       /' | head -5
        fi
    else
        echo "  (php not found: PHP client skipped)"
    fi
    if command -v node >/dev/null 2>&1 && node -e "require('playwright')" >/dev/null 2>&1; then
        if timeout 600 node tests/js/studio.test.js "http://127.0.0.1:$PORT" >"$OUT/studio.log" 2>&1; then
            ok "studio JavaScript works in a real browser ($(grep -c '  ok ' "$OUT/studio.log") checks, no page errors)"
        else
            bad "studio browser test"; grep -E "FAIL" "$OUT/studio.log" | sed 's/^/       /' | head -5
        fi
    else
        echo "  (node+playwright not found: studio browser test skipped)"
    fi
    kill $SPID 2>/dev/null; wait $SPID 2>/dev/null
else
    echo "  (curl not found: serve checks skipped)"
fi
for q in examples/quantum/*.b1q; do run "quantum $(basename "$q")" "$B" quantum "$q"; done

echo "[determinism]"
"$B" render "a lighthouse on islands by the ocean at sunset" -w 200 -h 112 --seed 9 -o "$OUT/d1.png" >/dev/null 2>&1
"$B" render "a lighthouse on islands by the ocean at sunset" -w 200 -h 112 --seed 9 --threads 1 -o "$OUT/d2.png" >/dev/null 2>&1
if cmp -s "$OUT/d1.png" "$OUT/d2.png"; then ok "same prompt+seed -> identical PNG (4 vs 1 threads)"; else bad "non-deterministic render"; fi
"$B" render "a lighthouse on islands by the ocean at sunset" -w 200 -h 112 --seed 10 -o "$OUT/d3.png" >/dev/null 2>&1
if ! cmp -s "$OUT/d1.png" "$OUT/d3.png"; then ok "different seed -> different image"; else bad "seed ignored"; fi
if "$B" quantum examples/quantum/grover.b1q --json | grep -q '"state":"1100001001"'; then ok "grover finds 777"; else bad "grover"; fi
echo "[dataset: moving clips per prompt x seed x rate, with a manifest]"
printf '# backgrounds\na forest glade in summer\n\nan anime school hallway at sunset\n' > "$OUT/plist.txt"
run "dataset (2 prompts x 1 seed x 16/30 fps)" "$B" dataset "$OUT/plist.txt" -o "$OUT/ds" --seeds 4 --rates 16,30 -d 0.5 -w 96 -h 54
"$B" dataset "$OUT/plist.txt" -o "$OUT/ds1" --seeds 4 --rates 16,30 -d 0.5 -w 96 -h 54 --threads 1 >/dev/null 2>&1
if python3 -I - "$OUT/ds" "$OUT/ds1" <<'PY'
import sys, json, hashlib, os
from PIL import Image
d, d1 = sys.argv[1], sys.argv[2]
rows = [json.loads(l) for l in open(os.path.join(d, "manifest.jsonl"))]
rows1 = [json.loads(l) for l in open(os.path.join(d1, "manifest.jsonl"))]
assert len(rows) == 4, len(rows)
assert [r["sha256"] for r in rows] == [r["sha256"] for r in rows1], "thread count changed a clip"
for r in rows:
    p = os.path.join(d, r["file"])
    assert hashlib.sha256(open(p, "rb").read()).hexdigest() == r["sha256"]
    im = Image.open(p)
    assert im.n_frames == r["frames"] == round(r["duration"] * r["fps"]), (r["file"], im.n_frames)
    total = 0
    for k in range(im.n_frames):
        im.seek(k)
        total += im.info["duration"]
    assert total == round(1000 * r["duration"]), (r["file"], total)  # GIF delays keep the rate exactly
print("ok")
PY
then ok "dataset manifest: SHA-256, frame counts, exact GIF timing, same on 1 thread"; else bad "dataset manifest"; fi
echo "[tensors + parameters]"
run "params export pack" "$B" params "an anime school hallway at sunset" -o "$OUT/corr.b1w" --param corr.sun=2.8,1.0,0.4
run "render with --params + tensor snapshot" "$B" render "an anime school hallway at sunset" -w 160 -h 90 --params "$OUT/corr.b1w" --dump-tensors "$OUT/s1.b1w" -o "$OUT/s1.png"
run "render snapshot (4 threads)" "$B" render "an anime school hallway at sunset" -w 160 -h 90 --threads 4 --params "$OUT/corr.b1w" --dump-tensors "$OUT/s2.b1w" -o "$OUT/s2.png"
"$B" render "an anime school hallway at sunset" -w 160 -h 90 --dump-tensors "$OUT/s0.b1w" -o "$OUT/s0.png" >/dev/null 2>&1
if "$B" tensor diff "$OUT/s1.b1w" "$OUT/s2.b1w" >/dev/null; then ok "snapshots bit-identical across thread counts"; else bad "snapshot thread variance"; fi
if ! "$B" tensor diff "$OUT/s0.b1w" "$OUT/s1.b1w" >/dev/null; then ok "parameter pack changes the tensors"; else bad "params ignored"; fi
if "$B" tensor info "$OUT/s1.b1w" | grep -q "seal verified"; then ok "tensor info verifies the seal"; else bad "tensor info"; fi
run "tensor convert f16" "$B" tensor convert "$OUT/s1.b1w" "$OUT/s1h.b1w" f16
run "tensor png" "$B" tensor png "$OUT/s1.b1w" plane.07 "$OUT/depth.png"
if "$B" trace "a forest path with stone ruins" -w 160 -h 90 --pixel 80,60 -o "$OUT/trace.b1w" | grep -q "first non-finite result: none"; then ok "atom trace (no NaN/inf on the path)"; else bad "atom trace"; fi
if "$B" tensor info "$OUT/trace.b1w" | grep -q "trace.result"; then ok "trace exported as tensors"; else bad "trace tensors"; fi
printf 'x' | dd of="$OUT/s1.b1w" bs=1 seek=4000 conv=notrunc 2>/dev/null
if ! "$B" tensor info "$OUT/s1.b1w" >/dev/null 2>&1; then ok "tampered pack rejected"; else bad "tampered pack accepted"; fi

echo "[format conformance: an independent Rust implementation of .b1w]"
if command -v cargo >/dev/null 2>&1 && (cd tools/b1w-rs && cargo build --release --offline -q) >"$OUT/cargo.log" 2>&1; then
    R=tools/b1w-rs/target/release/b1w
    "$B" params "an anime school hallway at sunset" -o "$OUT/params.b1w" >/dev/null 2>&1
    agree=1
    for f in "$OUT/c.b1w" "$OUT/params.b1w" "$OUT/s2.b1w"; do  # s1 is tampered on purpose above
        [ -f "$f" ] || continue
        rs=$("$R" verify "$f" | tail -n +2 | awk '{print $1, $NF}' | sort)
        cc=$("$B" tensor info "$f" 2>/dev/null | grep -E "^ +[^ ]+ +(f32|f16|u8|i32) " | awk '{print $1, $NF}' | sort)
        [ -n "$rs" ] && [ "$rs" = "$cc" ] || { agree=0; echo "       differ: $f"; }
    done
    if [ $agree = 1 ]; then ok "Rust verifies C-written packs; payload digests agree"; else bad "C -> Rust conformance"; fi
    if "$R" write-sample "$OUT/rs.b1w" >/dev/null && "$B" tensor info "$OUT/rs.b1w" >/dev/null 2>&1 &&
       [ "$("$R" verify "$OUT/rs.b1w" | tail -n +2 | awk '{print $1, $NF}' | sort)" = "$("$B" tensor info "$OUT/rs.b1w" 2>/dev/null | grep -E "^ +[^ ]+ +(f32|f16|u8|i32) " | awk '{print $1, $NF}' | sort)" ]; then
        ok "C reads the Rust-written pack; payload digests agree"
    else
        bad "Rust -> C conformance"
    fi
    cp "$OUT/rs.b1w" "$OUT/rs-bad.b1w"; printf '\001' | dd of="$OUT/rs-bad.b1w" bs=1 seek=60 conv=notrunc 2>/dev/null
    "$R" verify "$OUT/rs-bad.b1w" >/dev/null 2>&1; rr=$?
    if [ $rr = 3 ] && ! "$B" tensor info "$OUT/rs-bad.b1w" >/dev/null 2>&1; then ok "both implementations reject a flipped bit"; else bad "tamper rejection (rust exit $rr)"; fi
else
    echo "  (cargo not found or build failed: Rust conformance skipped)"
fi
echo "[render farm (Go): a video split across processes equals a single run]"
if command -v go >/dev/null 2>&1 && (cd tools/farm && go build -o "$OUT/b1u-farm" .) >"$OUT/go.log" 2>&1; then
    mkdir -p "$OUT/farm" "$OUT/single"
    if "$OUT/b1u-farm" -b1u "$B" -prompt "neon city at night" -w 160 -h 90 -d 1.5 -fps 8 -workers 3 -check 2 -o "$OUT/farm/f" >"$OUT/farm.log" 2>&1 &&
       "$B" video "neon city at night" -w 160 -h 90 -d 1.5 --fps 8 --no-audio -o "$OUT/single/f" >/dev/null 2>&1; then
        same=0; tot=0
        for f in "$OUT"/single/f_*.png; do tot=$((tot + 1)); cmp -s "$f" "$OUT/farm/$(basename "$f")" && same=$((same + 1)); done
        if [ "$tot" -gt 0 ] && [ "$same" = "$tot" ]; then ok "farm: $tot frames from 3 processes byte-identical to one run"; else bad "farm frames differ ($same/$tot)"; fi
    else
        bad "farm run"; tail -3 "$OUT/farm.log" | sed 's/^/       /'
    fi
    if ! "$OUT/b1u-farm" -prompt x -o "$OUT/x" -args "--corpus c.b1w" >/dev/null 2>&1; then ok "farm refuses stateful corpus synthesis without -allow-shots"; else bad "farm accepted --corpus"; fi
else
    echo "  (go not found: farm skipped)"
fi
echo "[scene DSL (Ruby): scenes composed in code render as composed]"
if command -v ruby >/dev/null 2>&1; then
    if B1U_BIN="$B" TMPDIR="$OUT" ruby tools/scene-dsl/test_scene_dsl.rb >"$OUT/dsl.log" 2>&1; then
        ok "Ruby scene DSL ($(grep -c '  ok ' "$OUT/dsl.log") checks: exact round trip, overrides, painted world fields)"
    else
        bad "Ruby scene DSL"; grep FAIL "$OUT/dsl.log" | sed 's/^/       /' | head -5
    fi
else
    echo "  (ruby not found: scene DSL skipped)"
fi
echo "[evaluation gate: synthetic cases against the blessed baseline]"
if command -v python3 >/dev/null 2>&1 && python3 -c "import numpy, PIL" >/dev/null 2>&1; then
    if python3 tools/eval/b1u_eval.py check --bin "$B" --cases syn-still,syn-video --keep "$OUT/eval" >"$OUT/eval.log" 2>&1; then
        ok "eval gate: synthetic cases match the baseline"
    else
        bad "eval gate"; sed 's/^/       /' "$OUT/eval.log" | tail -4
    fi
else
    echo "  (python3+numpy+PIL not found: gate skipped)"
fi
echo "[vector: svg, animate, vectorize plumbing]"
cat > "$OUT/sky.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 90"><defs><linearGradient id="g" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#102"/><stop offset="1" stop-color="#46a"/></linearGradient></defs>
<rect width="160" height="90" fill="url(#g)"/><circle cx="120" cy="25" r="12" fill="#ffd"/><path d="M0 70 Q 40 55 80 66 T 160 60 V90 H0Z" fill="#123"/></svg>
SVG
printf 'size 320 180\nfps 10\nduration 1\naudio "calm night"\nlayer sky sky.svg fit=slice depth=0.3\ncamera 1 zoom=1.2\n' > "$OUT/scene.b1v"
run "svg to png" "$B" svg "$OUT/sky.svg" -w 320 -o "$OUT/sky.png"
run "render a vector scene frame" "$B" render "$OUT/scene.b1v" -t 0.5 -o "$OUT/scene.png"
run "animate a vector scene (avi + music)" "$B" animate "$OUT/scene.b1v" -o "$OUT/scene.avi"
run "video of one svg (gif, push-in)" "$B" video "$OUT/sky.svg" -w 160 -d 1 --fps 8 -o "$OUT/sky.gif"
cat > "$OUT/fx.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 90"><defs><clipPath id="c"><circle cx="50" cy="45" r="40"/></clipPath>
<mask id="m"><rect width="160" height="90" fill="#fff"/><circle cx="50" cy="45" r="12" fill="#000"/></mask>
<filter id="s" x="-20%" y="-20%" width="150%" height="150%"><feGaussianBlur in="SourceAlpha" stdDeviation="3"/><feOffset dx="3" dy="3"/><feMerge><feMergeNode/><feMergeNode in="SourceGraphic"/></feMerge></filter></defs>
<rect width="160" height="90" fill="#eef"/><g clip-path="url(#c)" mask="url(#m)" opacity="0.8"><rect width="100" height="90" fill="#c33"/><rect y="30" width="100" height="20" fill="#33c"/></g>
<g filter="url(#s)"><rect x="100" y="20" width="40" height="40" rx="6" fill="#fc0"/></g></svg>
SVG
run "svg with clip path, mask, opacity and a blur filter" env B1U_SVG_THREADS=1 "$B" svg "$OUT/fx.svg" -w 640 -o "$OUT/fx1.png"
run "the same on 4 threads" env B1U_SVG_THREADS=4 "$B" svg "$OUT/fx.svg" -w 640 -o "$OUT/fx4.png"
if cmp -s "$OUT/fx1.png" "$OUT/fx4.png"; then ok "filtered svg: 4 threads = 1 thread, byte for byte"; else bad "filtered svg differs across threads"; fi
cat > "$OUT/text.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 90"><rect width="320" height="90" fill="#fff"/>
<text x="160" y="40" text-anchor="middle" font-family="Arial, sans-serif" font-size="28" font-weight="bold">B1U <tspan fill="#c33">text</tspan></text>
<text x="10" y="78" font-size="16" text-decoration="underline" letter-spacing="1">Kerning AV To, 中文 テスト</text></svg>
SVG
run "svg text on 1 thread" env B1U_SVG_THREADS=1 "$B" svg "$OUT/text.svg" -w 640 -o "$OUT/text1.png"
run "svg text on 4 threads" env B1U_SVG_THREADS=4 "$B" svg "$OUT/text.svg" -w 640 -o "$OUT/text4.png"
if cmp -s "$OUT/text1.png" "$OUT/text4.png"; then ok "svg text: 4 threads = 1 thread, byte for byte"; else bad "svg text differs across threads"; fi
if "$B" svg "$OUT/text.svg" --info 2>&1 | grep -q "not drawn"; then
    echo "  (no readable fonts on this machine: text is reported as not drawn)"
else
    ok "svg text drawn with this machine's fonts"
fi
if B1U_FONT_SYSTEM=0 B1U_FONT_PATH="$OUT/no-fonts" "$B" svg "$OUT/text.svg" --info 2>&1 | grep -q "not drawn: 2 (text)"; then
    ok "without fonts, text is reported as not drawn"
else
    bad "text without fonts not reported"
fi
cat > "$OUT/struct.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 90"><defs>
<pattern id="p" width="12" height="12" patternUnits="userSpaceOnUse" patternTransform="rotate(30)"><circle cx="6" cy="6" r="4" fill="#36c"/></pattern>
<marker id="a" viewBox="0 0 10 10" refX="5" refY="5" markerWidth="5" markerHeight="5" orient="auto"><path d="M0,0 L10,5 L0,10 Z" fill="#c33"/></marker>
<symbol id="y" viewBox="0 0 10 10"><circle cx="5" cy="5" r="7" fill="#3a3"/></symbol></defs>
<rect width="160" height="90" fill="#fff"/><rect x="5" y="5" width="70" height="80" fill="url(#p)" stroke="url(#p)" stroke-width="4"/>
<path d="M90,80 L110,20 L130,80 L150,20" fill="none" stroke="#333" stroke-width="2" marker-mid="url(#a)" marker-end="url(#a)"/>
<use href="#y" x="85" y="5" width="20" height="20"/></svg>
SVG
run "svg patterns, markers and a symbol on 1 thread" env B1U_SVG_THREADS=1 "$B" svg "$OUT/struct.svg" -w 640 -o "$OUT/struct1.png"
run "the same on 4 threads" env B1U_SVG_THREADS=4 "$B" svg "$OUT/struct.svg" -w 640 -o "$OUT/struct4.png"
if cmp -s "$OUT/struct1.png" "$OUT/struct4.png"; then ok "patterned svg: 4 threads = 1 thread, byte for byte"; else bad "patterned svg differs across threads"; fi
if "$B" svg "$OUT/struct.svg" --info 2>&1 | grep -q "not drawn"; then bad "a pattern or marker reported as not drawn"; else ok "patterns, markers and symbols all drawn"; fi
if command -v python3 >/dev/null 2>&1; then
    run "vectorize plumbing (test stub, not the model)" env B1U_USVG_SCRIPT=tests/fixtures/usvg_stub.py B1U_USVG_CACHE="$OUT/cache" "$B" vectorize "$OUT/sky.png" --engine model -o "$OUT/traced.svg"
fi
run "vectorize with the native tracer" "$B" vectorize "$OUT/sky.png" --engine native -o "$OUT/native1.svg" --png
run "the same again" "$B" vectorize "$OUT/sky.png" --engine native -o "$OUT/native2.svg"
if cmp -s "$OUT/native1.svg" "$OUT/native2.svg" && grep -q "native tracer" "$OUT/native1.svg" && [ -s "$OUT/native1.png" ]; then
    ok "native trace: same bytes twice, says its engine, preview drawn"
else bad "native trace not repeatable or unlabelled"; fi
cat > "$OUT/ink.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 150"><rect width="200" height="150" fill="#fbfaf6"/>
<g fill="none" stroke="#333" stroke-linecap="round"><path d="M30 110 C 60 40 120 40 160 100" stroke-width="3"/><circle cx="100" cy="95" r="22" stroke-width="2"/></g></svg>
SVG
run "an ink drawing to png" "$B" svg "$OUT/ink.svg" -w 400 -o "$OUT/ink.png"
if "$B" vectorize "$OUT/ink.png" --engine native -o "$OUT/ink-traced.svg" 2>&1 | grep -q "line art, 2 strokes"; then
    ok "a drawing on paper traces as line art: two strokes"
else bad "line art not found in the ink drawing"; fi
run "the same drawing, smaller" "$B" svg "$OUT/ink.svg" -w 240 -o "$OUT/ink-small.png"
run "traced in ink mode" "$B" vectorize "$OUT/ink-small.png" --mode ink -o "$OUT/ink-mode.svg"
if [ "$(grep -c data-width "$OUT/ink-mode.svg")" = 2 ] && grep -q "Real-ESRGAN" "$OUT/ink-mode.svg"; then
    ok "ink mode: the same two strokes, with their widths, and the network named"
else bad "ink mode"; fi
run "enlarge a picture on 1 thread" "$B" enlarge "$OUT/ink-small.png" -o "$OUT/big1.png" --threads 1
run "the same on 4 threads" "$B" enlarge "$OUT/ink-small.png" -o "$OUT/big4.png" --threads 4
if cmp -s "$OUT/big1.png" "$OUT/big4.png" && [ "$(od -An -tu1 -j16 -N8 "$OUT/big1.png" | tr -s ' ')" = " 0 0 3 192 0 0 2 208" ]; then
    ok "enlarged: 960 x 720, 4 threads = 1 thread, byte for byte"
else bad "enlarge differs across threads or in size"; fi
if command -v ffmpeg >/dev/null 2>&1; then
    run "vectorize a GIF's frames natively" "$B" vectorize "$OUT/sky.gif" --engine native --every 0.25 -o "$OUT/traced-gif"
    if grep -q "traced by the native tracer" "$OUT/traced-gif/frames.txt" 2>/dev/null; then ok "the frame list names the tracer"; else bad "frames.txt"; fi
    run "render the traced frames" "$B" render "$OUT/traced-gif" -t 0.5 -w 160 -o "$OUT/traced-gif.png"
fi
if command -v ffprobe >/dev/null 2>&1; then
    if ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$OUT/scene.avi" | tr '\n' ' ' | grep -q "mjpeg pcm_s16le"; then ok "ffprobe: vector AVI = MJPEG + PCM"; else bad "ffprobe vector AVI"; fi
fi

echo "[in-betweens: key drawings to the drawings between them]"
cat > "$OUT/key1.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="180" viewBox="0 0 240 180"><rect width="240" height="180" fill="#ffffff"/>
<path d="M80 20 L160 20" fill="none" stroke="#222" stroke-width="2"/><path d="M120 20 L120 120" fill="none" stroke="#222" stroke-width="2"/>
<circle cx="120" cy="132" r="12" fill="#e04030" stroke="#222" stroke-width="2"/></svg>
SVG
cat > "$OUT/key2.svg" <<'SVG'
<svg xmlns="http://www.w3.org/2000/svg" width="240" height="180" viewBox="0 0 240 180"><rect width="240" height="180" fill="#ffffff"/>
<path d="M80 20 L160 20" fill="none" stroke="#222" stroke-width="2"/><path d="M120 20 L206.6 70" fill="none" stroke="#222" stroke-width="2"/>
<circle cx="217" cy="76" r="12" fill="#e04030" stroke="#222" stroke-width="2"/></svg>
SVG
run "in-between two keys on twos" "$B" inbetween "$OUT/key1.svg" "$OUT/key2.svg" -o "$OUT/ib" --at 0,12 --png
n=$(ls "$OUT/ib"/ib_*.svg 2>/dev/null | wc -l)
if [ "$n" -eq 7 ] && grep -q "^fade 0$" "$OUT/ib/frames.txt" && [ -s "$OUT/ib/ib_00006.png" ] && cmp -s "$OUT/key1.svg" "$OUT/ib/ib_00000.svg"; then
    ok "7 drawings (the keys as drawn), cut not faded, previews drawn"
else bad "in-between output: $n SVGs"; fi
run "the same again" "$B" inbetween "$OUT/key1.svg" "$OUT/key2.svg" -o "$OUT/ib2" --at 0,12
same=1
for f in "$OUT/ib"/ib_*.svg; do cmp -s "$f" "$OUT/ib2/$(basename "$f")" || same=0; done
if [ "$same" -eq 1 ]; then ok "in-betweens: same bytes twice"; else bad "in-betweens differ between runs"; fi
sed 's/fill="#e04030"/fill="none"/' "$OUT/key1.svg" > "$OUT/line1.svg"
sed 's/fill="#e04030"/fill="none"/' "$OUT/key2.svg" > "$OUT/line2.svg"
run "pencil keys as pictures" "$B" svg "$OUT/line1.svg" -o "$OUT/key1.png"
run "pencil keys as pictures (2)" "$B" svg "$OUT/line2.svg" -o "$OUT/key2.png"
run "in-between traced keys into a GIF" "$B" inbetween "$OUT/key1.png" "$OUT/key2.png" -o "$OUT/ibp" --at 0,8 --on 1 --video "$OUT/ibp.gif"
if [ -s "$OUT/ibp.gif" ] && grep -q "native tracer" "$OUT/ibp/keys/key_01.svg" && [ "$(ls "$OUT/ibp"/ib_*.svg | wc -l)" -eq 9 ]; then
    ok "traced keys: labelled by the tracer, 9 drawings, a GIF"
else bad "traced-key in-betweens"; fi
if "$B" inbetween "$OUT/key1.svg" -o "$OUT/ib3" >/dev/null 2>&1; then bad "one key accepted"; else ok "one key is refused"; fi

echo "[independent validation of B1U-written files]"
if command -v ffprobe >/dev/null 2>&1; then
    if ffprobe -v error -show_entries stream=codec_name -of csv=p=0 "$OUT/city.avi" | tr '\n' ' ' | grep -q "mjpeg pcm_s16le"; then ok "ffprobe: AVI = MJPEG + PCM"; else bad "ffprobe AVI"; fi
    if ffmpeg -v error -i "$OUT/city.avi" -f null - 2>"$OUT/ff.log" && [ ! -s "$OUT/ff.log" ]; then ok "ffmpeg decodes AVI cleanly"; else bad "ffmpeg AVI decode"; fi
    if ffprobe -v error "$OUT/space.y4m" >/dev/null 2>&1; then ok "ffprobe: Y4M"; else bad "ffprobe Y4M"; fi
    if ffprobe -v error "$OUT/calm.wav" >/dev/null 2>&1; then ok "ffprobe: WAV"; else bad "ffprobe WAV"; fi
else
    echo "  (ffprobe not found: skipped)"
fi
if command -v python3 >/dev/null 2>&1 && python3 -c "import PIL" >/dev/null 2>&1; then
    if python3 -I - "$OUT" <<'PY'
import sys, glob
from PIL import Image
out = sys.argv[1]
for f in glob.glob(out + "/*.png") + glob.glob(out + "/*.gif"):
    im = Image.open(f)
    n = getattr(im, "n_frames", 1)
    for k in range(n):
        im.seek(k)
        im.load()
print("decoded")
PY
    then ok "PIL decodes every PNG and GIF frame"; else bad "PIL decode"; fi
else
    echo "  (python3+PIL not found: skipped)"
fi

echo
echo "integration: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
