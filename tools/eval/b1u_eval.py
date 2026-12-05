#!/usr/bin/env python3
"""
B1U evaluation gate: measure renders, compare them with a blessed baseline, refuse regressions.

    python3 tools/eval/b1u_eval.py run   [--cases a,b] [--bin bin/b1u] [--json out.json]
    python3 tools/eval/b1u_eval.py check [--cases a,b] [--strict-perf]   # exit 1 on regression
    python3 tools/eval/b1u_eval.py bless [--cases a,b]                   # write the baseline

Cases live in tools/eval/cases.json. A case's corpus is one of:
  "@synthetic", "@synthetic-chars"   learned here from B1U renders (runs anywhere)
  {"sources": [...], "w", "h"}       learned here from source files ($VARS and globs allowed)
  a path to a .b1w ($VARS allowed)    a prebuilt pack
A baseline applies only to the same corpus: learned corpora are identified by their sources
and settings (so a change to learning is judged on its results), prebuilt packs by their
seal. A case whose corpus is missing or differs is reported SKIPPED, never passed.

What is measured (and why):
  identical      output digest equals the baseline's: the strongest statement, nothing changed
  flicker_*      mean |RGB difference| between consecutive frames (0..255): median, mean, max,
                 and jumps (frames changing by more than 20) -- temporal stability
  patch_error    the synthesiser's final mean patch distance -- fit of output to corpus
  coherence      share of atoms continuing their neighbour's copy -- intact drawn structure
  coherence_detail   the same among atoms with drawn detail (output gradient above median)
  layout         correlation (x100) of the output's and the guide's luminance at 1/16 scale,
                 frame 0 -- the prompt's composition kept. patch_error and coherence reward
                 copying the corpus; this is what stops "copy a corpus frame whole" from
                 scoring as an improvement
  detail         mean luminance gradient -- reported, not gated (sharper is not always better)
  wall_s, peak_rss_mb   cost; warnings unless --strict-perf
A regression in a deterministic metric fails the check; an unchanged digest passes outright.
"""
import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

try:
    import numpy as np
    from PIL import Image
except ImportError as e:  # the gate needs both; say so plainly
    sys.stderr.write("b1u_eval: needs numpy and Pillow (%s)\n" % e)
    sys.exit(2)

# tolerances for deterministic metrics (values may only get worse by this much)
TOL = {"flicker_median": 0.05, "flicker_mean": 0.05, "flicker_max": 0.5, "jumps": 0,
       "patch_error_rel": 0.02, "coherence_pts": 0.5, "layout_pts": 2.0, "likeness_pts": 1.0}
PERF = {"wall_s": 1.5, "peak_rss_mb": 1.25}


def pack_seal(path):
    """the SHA-256 a .b1w pack is sealed with (its last 32 bytes, after "SEAL")"""
    with open(path, "rb") as f:
        f.seek(-36, os.SEEK_END)
        tail = f.read(36)
    if tail[:4] != b"SEAL":
        raise ValueError("%s is not a sealed .b1w pack" % path)
    return tail[4:].hex()


def run_child(cmd, log):
    """run cmd, its stderr to log; return (exit code, wall seconds, peak RSS MB of that child)"""
    t0 = time.time()
    with open(log, "w") as lf:
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=lf)
        _, status, ru = os.wait4(p.pid, 0)
    return os.waitstatus_to_exitcode(status), time.time() - t0, ru.ru_maxrss / 1024.0


SYNTHETIC = {
    # scenery only
    "@synthetic": [("a forest path with stone ruins anime", "forest ruins path stone trees"),
                   ("snowy mountains at dawn", "mountains snow lake")],
    # scenery plus B1U-drawn characters (inked, so the subject maps find them): exercises
    # character slots, compositing and the clean plate without any private material
    "@synthetic-chars": [("a forest path with stone ruins anime", "forest ruins path stone trees"),
                         ("a girl in a red kimono standing in a forest", "girl red kimono forest"),
                         ("a boy in a blue jacket standing in a forest", "boy blue jacket forest")],
}


def synthetic_corpus(b1u, work, which="@synthetic"):
    """a corpus made from B1U renders, captioned; deterministic"""
    out = os.path.join(work, which.strip("@") + ".b1w")
    if os.path.exists(out):
        return out
    srcs = SYNTHETIC[which]
    args = [b1u, "learn"]
    for i, (prompt, tags) in enumerate(srcs):
        # the scenery corpus keeps its original file names: learn records them in the pack,
        # so renaming would change the corpus seal and orphan its baseline
        stem = "src%d" % i if which == "@synthetic" else "%s-src%d" % (which.strip("@"), i)
        png = os.path.join(work, stem + ".png")
        rc, _, _ = run_child([b1u, "render", prompt, "-w", "320", "-h", "180", "--seed", str(11 + i), "-o", png],
                             os.path.join(work, stem + ".log"))
        if rc != 0:
            raise RuntimeError("could not render synthetic corpus source %d" % i)
        args += [png, "--tags", tags]
    args += ["-w", "320", "-h", "180", "-o", out]
    rc, _, _ = run_child(args, os.path.join(work, which.strip("@") + "-learn.log"))
    if rc != 0:
        raise RuntimeError("could not learn the synthetic corpus")
    return out


def load_frames(paths):
    return [np.asarray(Image.open(p).convert("RGB"), dtype=np.float32) for p in paths]


def measure_frames(frames):
    m = {}
    lum = [f @ np.array([0.299, 0.587, 0.114], np.float32) for f in frames]
    det = [float(np.abs(np.diff(L, axis=0)).mean() + np.abs(np.diff(L, axis=1)).mean()) for L in lum]
    m["detail"] = round(float(np.mean(det)), 4)
    if len(frames) > 1:
        d = np.array([np.abs(frames[i + 1] - frames[i]).mean() for i in range(len(frames) - 1)])
        m["flicker_median"] = round(float(np.median(d)), 4)
        m["flicker_mean"] = round(float(d.mean()), 4)
        m["flicker_max"] = round(float(d.max()), 4)
        m["jumps"] = int((d > 20).sum())
    m["frames"] = len(frames)
    return m


def layout_score(out_png, guide_png):
    """how much of the guide's composition the output keeps: the correlation (x100) of their
    luminance, box-averaged to 1/16 of the size (masses of light and dark, not texture)"""
    def low(p):
        im = Image.open(p).convert("L")
        w, h = im.size
        return np.asarray(im.resize((max(1, w // 16), max(1, h // 16)), Image.BOX), dtype=np.float64).ravel()
    a, b = low(out_png), low(guide_png)
    if a.std() < 1e-9 or b.std() < 1e-9:
        return 0.0
    return round(100.0 * float(np.corrcoef(a, b)[0, 1]), 2)


SYNTH_RE = re.compile(r"synth: ([\d.]+) ms, ([\d.]+) G lane-ops, mean patch error ([\d.]+), coherence ([\d.]+)%(?: \(detail ([\d.]+)%\))?")


def file_sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(1 << 20), b""):
            h.update(blk)
    return h.hexdigest()


LEARNED = {}  # corpus identity -> pack learned in this run


def learned_corpus(b1u, work, spec, name):
    """learn a corpus from source files (paths may use $VARS and globs). Its identity is the
    sources (their bytes and captions) and the learn settings, not the resulting pack, so a
    change to learning itself (e.g. subject detection) is compared on its results instead of
    being skipped as a different corpus. -> (path, corpus_id) or (None, reason)"""
    import glob
    args, ident = [b1u, "learn"], hashlib.sha256()
    for src in spec["sources"]:
        pat = os.path.expandvars(src["path"])
        hits = sorted(glob.glob(pat)) if "$" not in pat else []
        if not hits:
            return None, "source not available: %s" % src["path"]
        args += [hits[0], "--tags", src.get("tags", "")]
        ident.update(file_sha(hits[0]).encode() + b"|" + src.get("tags", "").encode() + b"\n")
    opts = ["-w", str(spec["w"]), "-h", str(spec["h"]), "--every", str(spec.get("every", 0.25))]
    ident.update(" ".join(opts).encode())
    # cases with the same sources and settings share one corpus, learned once in this run
    if ident.hexdigest() in LEARNED:
        return LEARNED[ident.hexdigest()], "src:" + ident.hexdigest()
    out = os.path.join(work, name + "-learned.b1w")
    rc, _, _ = run_child(args + opts + ["-o", out], os.path.join(work, name + "-learn.log"))
    if rc != 0:
        return None, "learning failed (see %s)" % os.path.join(work, name + "-learn.log")
    LEARNED[ident.hexdigest()] = out
    return out, "src:" + ident.hexdigest()


LIKENESS = ("palette", "hue", "tone", "texture", "spectrum", "framing")


def _bars_cropped(a):
    """the picture without the near-black bands a reference may carry at its top and bottom"""
    L = a.mean(axis=(1, 2))
    top, bot = 0, len(L)
    while top < len(L) // 8 and L[top] < 20:
        top += 1
    while bot > len(L) - len(L) // 8 and L[bot - 1] < 20:
        bot -= 1
    return a[top:bot]


def framing_score(img, ref):
    """how much a render is framed like a reference: where its light and dark masses lie
    (correlation of 16x9 luminance maps) and which way its main lines run where (cosine of
    gradient-orientation energy in 8x5 cells, 8 directions, at 160x90). 0..100; the
    reference's thin black bands, if any, are cropped first."""
    def lum(a, w, h):
        im = Image.fromarray(a.astype(np.uint8)).resize((w, h), Image.BOX)
        return np.asarray(im, dtype=np.float64) @ [0.299, 0.587, 0.114]

    def orient(L, cw=8, ch=5, nb=8):
        gy, gx = np.gradient(L)
        mag = np.hypot(gx, gy)
        b = np.minimum((np.mod(np.arctan2(gy, gx), np.pi) / np.pi * nb).astype(int), nb - 1)
        H, W = L.shape
        yi = np.repeat((np.arange(H) * ch // H)[:, None], W, 1)
        xi = np.repeat((np.arange(W) * cw // W)[None, :], H, 0)
        out = np.zeros((ch, cw, nb))
        np.add.at(out, (yi, xi, b), mag)
        return out.ravel()

    r = _bars_cropped(ref)
    a16, r16 = lum(img, 16, 9), lum(r, 16, 9)
    a16, r16 = a16 - a16.mean(), r16 - r16.mean()
    corr = float((a16 * r16).sum() / np.sqrt((a16 * a16).sum() * (r16 * r16).sum() + 1e-12))
    oa, orr = orient(lum(img, 160, 90)), orient(lum(r, 160, 90))
    cos = float(oa @ orr / (np.linalg.norm(oa) * np.linalg.norm(orr) + 1e-12))
    return 50.0 * (max(0.0, corr) + cos)


def likeness_scores(img, ref):
    """how much a render looks like a reference image, by statistics that do not depend on
    where things are: palette (RGB histogram), hue (of the saturated pixels), tone (luminance
    histogram), texture (distribution of gradient strength) and spectrum (fall-off of the
    luminance power spectrum). Each is 0..100, 100 = the reference's own statistics. A sixth,
    framing, does depend on where things are (see framing_score)."""
    def prep(a):
        im = Image.fromarray(a.astype(np.uint8)).resize((320, 180), Image.BOX)
        return np.asarray(im, dtype=np.float64)

    def inter(h1, h2):
        h1 = h1 / max(h1.sum(), 1e-12)
        h2 = h2 / max(h2.sum(), 1e-12)
        return 100.0 * float(np.minimum(h1, h2).sum())

    a, r = prep(img), prep(ref)
    out = {}
    q = lambda x: np.clip((x // 32).astype(int), 0, 7)
    ha = np.bincount((q(a[..., 0]) * 64 + q(a[..., 1]) * 8 + q(a[..., 2])).ravel(), minlength=512)
    hr = np.bincount((q(r[..., 0]) * 64 + q(r[..., 1]) * 8 + q(r[..., 2])).ravel(), minlength=512)
    out["palette"] = inter(ha.astype(float), hr.astype(float))

    def hue_hist(x):
        mx, mn = x.max(-1), x.min(-1)
        sat = (mx - mn) / np.maximum(mx, 1e-6)
        m = sat > 0.2
        rr, gg, bb = x[..., 0], x[..., 1], x[..., 2]
        h = np.degrees(np.arctan2(np.sqrt(3) * (gg - bb), 2 * rr - gg - bb)) % 360
        return np.histogram(h[m], bins=24, range=(0, 360))[0].astype(float)
    out["hue"] = inter(hue_hist(a), hue_hist(r))
    la, lr = a @ [0.299, 0.587, 0.114], r @ [0.299, 0.587, 0.114]
    out["tone"] = inter(np.histogram(la, 32, (0, 256))[0].astype(float), np.histogram(lr, 32, (0, 256))[0].astype(float))

    def grad_hist(L):
        g = np.hypot(np.diff(L, axis=0)[:, :-1], np.diff(L, axis=1)[:-1, :])
        return np.histogram(np.log1p(g), 32, (0, np.log1p(255)))[0].astype(float)
    out["texture"] = inter(grad_hist(la), grad_hist(lr))

    def slope(L):
        F = np.abs(np.fft.fftshift(np.fft.fft2(L - L.mean()))) ** 2
        h, w = L.shape
        yy, xx = np.indices(F.shape)
        rad = np.hypot(yy - h / 2, xx - w / 2).astype(int)
        prof = np.bincount(rad.ravel(), F.ravel()) / np.maximum(np.bincount(rad.ravel()), 1)
        k = np.arange(2, min(h, w) // 2)
        return float(np.polyfit(np.log(k), np.log(prof[k] + 1e-9), 1)[0])
    out["spectrum"] = max(0.0, 100.0 - 50.0 * abs(slope(la) - slope(lr)))
    out["framing"] = framing_score(img, ref)
    return {k: round(v, 2) for k, v in out.items()}


def run_likeness(case, b1u, work):
    """render the prompt (no corpus) at several seeds and score how much it looks like the
    reference; scores are averaged over the seeds, so one lucky seed does not decide"""
    import glob
    pat = os.path.expandvars(case["reference"])
    hits = sorted(glob.glob(pat)) if "$" not in pat else []
    if not hits:
        return {"status": "SKIPPED", "reason": "reference not available: %s" % case["reference"]}
    ref = np.asarray(Image.open(hits[0]).convert("RGB"), dtype=np.float64)
    d = os.path.join(work, case["name"])
    os.makedirs(d, exist_ok=True)
    h, scores, wall, rss = hashlib.sha256(), {k: [] for k in LIKENESS}, 0.0, 0.0
    for seed in case.get("seeds", [7]):
        out = os.path.join(d, "seed%d.png" % seed)
        log = os.path.join(d, "seed%d.log" % seed)
        rc, w, r = run_child([b1u, "render", case["prompt"], "-w", str(case["w"]), "-h", str(case["h"]), "-t", str(case.get("t", 0)),
                              "--seed", str(seed), "-o", out], log)
        if rc != 0:
            return {"status": "ERROR", "reason": "exit %d (see %s)" % (rc, log)}
        wall, rss = wall + w, max(rss, r)
        with open(out, "rb") as f:
            h.update(f.read())
        for k, v in likeness_scores(np.asarray(Image.open(out).convert("RGB"), dtype=np.float64), ref).items():
            scores[k].append(v)
    m = {k: round(float(np.mean(v)), 2) for k, v in scores.items()}
    m.update({"digest": h.hexdigest(), "corpus_seal": "", "corpus_id": "ref:" + file_sha(hits[0]), "wall_s": round(wall, 2),
              "peak_rss_mb": round(rss, 1), "status": "MEASURED"})
    return m


def run_case(case, b1u, work):
    if case["kind"] == "likeness":
        return run_likeness(case, b1u, work)
    corpus = case["corpus"]
    corpus_id = None
    if isinstance(corpus, dict):
        corpus, why = learned_corpus(b1u, work, corpus, case["name"])
        if corpus is None:
            return {"status": "SKIPPED", "reason": why}
        corpus_id = why
    elif corpus in SYNTHETIC:
        # identified by its recipe (prompts, captions), so changes to learning stay comparable
        corpus_id = "syn:" + hashlib.sha256(json.dumps(SYNTHETIC[corpus]).encode()).hexdigest()
        corpus = synthetic_corpus(b1u, work, corpus)
    else:
        corpus = os.path.expandvars(corpus)
        if "$" in corpus or not os.path.exists(corpus):
            return {"status": "SKIPPED", "reason": "corpus not available: %s" % case["corpus"]}
    seal = pack_seal(corpus)
    corpus_id = corpus_id or "seal:" + seal
    d = os.path.join(work, case["name"])
    os.makedirs(d, exist_ok=True)
    base = [b1u, case["kind"], case["prompt"], "-w", str(case["w"]), "-h", str(case["h"]), "--corpus", corpus]
    base += case.get("args", [])
    guide = os.path.join(d, "guide.png")  # the first guide frame; does not change the output
    base += ["--guide", guide]
    if case["kind"] == "render":
        out = os.path.join(d, "out.png")
        cmd = base + ["-t", str(case.get("t", 0)), "-o", out]
    else:
        out = os.path.join(d, "f")
        cmd = base + ["-d", str(case["d"]), "--fps", str(case["fps"]), "--no-audio", "-o", out]
    log = os.path.join(d, "stderr.log")
    rc, wall, rss = run_child(cmd, log)
    if rc != 0:
        return {"status": "ERROR", "reason": "exit %d (see %s)" % (rc, log)}
    files = [out] if case["kind"] == "render" else sorted(
        os.path.join(d, x) for x in os.listdir(d) if x.startswith("f_") and x.endswith(".png"))
    if not files:
        return {"status": "ERROR", "reason": "no output written"}
    h = hashlib.sha256()
    for p in files:
        with open(p, "rb") as f:
            h.update(f.read())
    m = measure_frames(load_frames(files))
    if os.path.exists(guide):
        m["layout"] = layout_score(files[0], guide)
    stats = SYNTH_RE.findall(open(log).read())
    if stats:
        last = stats[-1]
        m["patch_error"] = float(last[2])
        m["coherence"] = float(last[3])
        if last[4]:
            m["coherence_detail"] = float(last[4])
    m.update({"digest": h.hexdigest(), "corpus_seal": seal, "corpus_id": corpus_id, "wall_s": round(wall, 2), "peak_rss_mb": round(rss, 1),
              "status": "MEASURED"})
    return m


def compare(name, cur, ref, strict_perf):
    """-> (verdict, notes). verdict: IDENTICAL, PASS, REGRESSION, WARN, SKIPPED, NO_BASELINE"""
    if cur.get("status") != "MEASURED":
        return cur.get("status", "ERROR"), [cur.get("reason", "")]
    if ref is None:
        return "NO_BASELINE", ["bless this case to start gating it"]
    # a baseline gates only the same corpus: by its sources for learned corpora, by its seal
    # for prebuilt packs (older baselines carry only the seal)
    ref_id = ref.get("corpus_id", "seal:" + ref.get("corpus_seal", "?"))
    if ref_id != cur["corpus_id"] and not (ref_id.startswith("seal:") and ref.get("corpus_seal") == cur["corpus_seal"]):
        return "SKIPPED", ["corpus differs from the baseline's (%s.. vs %s..)" % (cur["corpus_id"][:16], ref_id[:16])]
    notes, bad, warn = [], False, False
    for k in ("flicker_median", "flicker_mean", "flicker_max", "jumps"):
        if k in ref and k in cur and cur[k] > ref[k] + TOL[k]:
            bad = True
            notes.append("%s %.4g > baseline %.4g" % (k, cur[k], ref[k]))
    if "patch_error" in ref and "patch_error" in cur and cur["patch_error"] > ref["patch_error"] * (1 + TOL["patch_error_rel"]) + 1e-6:
        bad = True
        notes.append("patch_error %.5f > baseline %.5f" % (cur["patch_error"], ref["patch_error"]))
    if "coherence" in ref and "coherence" in cur and cur["coherence"] < ref["coherence"] - TOL["coherence_pts"]:
        bad = True
        notes.append("coherence %.1f%% < baseline %.1f%%" % (cur["coherence"], ref["coherence"]))
    if "coherence_detail" in ref and "coherence_detail" in cur and cur["coherence_detail"] < ref["coherence_detail"] - TOL["coherence_pts"]:
        bad = True
        notes.append("detail coherence %.1f%% < baseline %.1f%%" % (cur["coherence_detail"], ref["coherence_detail"]))
    for k in LIKENESS:
        if k in ref and k in cur and cur[k] < ref[k] - TOL["likeness_pts"]:
            bad = True
            notes.append("%s likeness %.2f < baseline %.2f" % (k, cur[k], ref[k]))
    if "layout" in ref and "layout" in cur and cur["layout"] < ref["layout"] - TOL["layout_pts"]:
        bad = True
        notes.append("layout %.2f < baseline %.2f (composition lost)" % (cur["layout"], ref["layout"]))
    for k, f in PERF.items():
        if k in ref and ref[k] > 0 and cur[k] > ref[k] * f:
            warn = True
            notes.append("%s %.1f > %.1fx baseline %.1f" % (k, cur[k], f, ref[k]))
    if cur["digest"] == ref.get("digest"):
        return ("WARN" if warn and strict_perf else "IDENTICAL"), notes
    if bad:
        return "REGRESSION", notes
    if warn and strict_perf:
        return "REGRESSION", notes
    return ("WARN" if warn else "PASS"), notes


def main():
    ap = argparse.ArgumentParser(description="B1U evaluation gate")
    ap.add_argument("mode", choices=["run", "check", "bless"])
    ap.add_argument("--bin", default=os.path.join(ROOT, "bin", "b1u"))
    ap.add_argument("--cases", default="", help="comma-separated case names (default: all)")
    ap.add_argument("--case-file", default=os.path.join(HERE, "cases.json"))
    ap.add_argument("--baseline", default=os.path.join(HERE, "baseline.json"))
    ap.add_argument("--json", default="", help="also write the measurements here")
    ap.add_argument("--strict-perf", action="store_true", help="time/memory beyond tolerance fail the check")
    ap.add_argument("--keep", default="", help="keep outputs in this directory")
    a = ap.parse_args()
    cases = json.load(open(a.case_file))["cases"]
    if a.cases:
        want = set(a.cases.split(","))
        cases = [c for c in cases if c["name"] in want]
    work = a.keep or tempfile.mkdtemp(prefix="b1u-eval-")
    os.makedirs(work, exist_ok=True)
    base = json.load(open(a.baseline)) if os.path.exists(a.baseline) else {"cases": {}}
    results, verdicts = {}, {}
    for c in cases:
        r = run_case(c, a.bin, work)
        results[c["name"]] = r
        v, notes = compare(c["name"], r, base["cases"].get(c["name"]), a.strict_perf)
        verdicts[c["name"]] = v
        shown = {k: r[k] for k in ("flicker_median", "jumps", "patch_error", "coherence", "coherence_detail", "layout", "detail") + LIKENESS +
                 ("wall_s", "peak_rss_mb") if k in r}
        print("%-16s %-11s %s%s" % (c["name"], v, json.dumps(shown), ("  " + "; ".join(notes)) if notes else ""))
    if a.json:
        json.dump(results, open(a.json, "w"), indent=1, sort_keys=True)
    if a.mode == "bless":
        for k, r in results.items():
            if r.get("status") == "MEASURED":
                base["cases"][k] = r
        base["note"] = "blessed with tools/eval/b1u_eval.py bless; a case gates only against the corpus it was measured on"
        json.dump(base, open(a.baseline, "w"), indent=1, sort_keys=True)
        print("baseline written: %s" % a.baseline)
        return 0
    if a.mode == "check":
        if any(v in ("REGRESSION", "ERROR") for v in verdicts.values()):
            return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
