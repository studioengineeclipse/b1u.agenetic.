#!/usr/bin/env python3
"""B1U sidecar: trace images into SVG with Baidu's Unlimited-SVG model.

`b1u vectorize` runs this script; it can also be run by hand. Unlimited-SVG
(https://github.com/baidu/Unlimited-SVG, MIT) redraws an existing image as
an editable SVG. It does not invent images from text. This script runs it the
way the upstream README does (the image padded to 2048 x 2048 on grey
127/127/127, the prompt "<image> SVG:", greedy decoding, up to 30000 new
tokens), with these additions:

  * it runs on the CPU when there is no CUDA GPU (bf16; the model code calls
    .cuda() and autocast("cuda"), which are redirected to the CPU);
  * a progress line (tokens, tokens per second) is written to stderr;
  * an output cut off by the token limit is repaired: the last complete
    element is kept and the open elements are closed, and the result says so;
  * the root viewBox is narrowed from the padded square to the image's own
    area, and width/height are set to the image's size, so the SVG lines up
    with the input picture (the grey padding falls outside the view);
  * many images can share one model load (--job in out, repeatable).

One JSON line per job goes to stdout: {"in", "out", "ok", "tokens", "seconds",
"complete", "repaired", "error"}. `--check` reports what is installed and
whether the weights are present, without loading the model.

The model directory is a copy of the Hugging Face repository baidu/Unlimited-SVG
(config, code, tokenizer and model*.safetensors, 6.7 GB).
"""
import argparse
import contextlib
import json
import os
import re
import sys
import tempfile
import time

PAD = 2048
PAD_COLOR = (127, 127, 127)
PROMPT = "<image> SVG:"


# ---------------------------------------------------------------- geometry

def pad_box(w, h, size=PAD):
    """Where PIL's ImageOps.pad(image, (size, size), centering=(0.5, 0.5)) puts a
    w x h image: (x, y, width, height) in the padded square. Same arithmetic as
    PIL's contain() and pad()."""
    if w <= 0 or h <= 0:
        raise ValueError("empty image")
    cw, ch = size, size
    im_ratio = w / h
    if im_ratio != 1.0:
        if im_ratio > 1.0:
            nh = round(h / w * size)
            if nh != size:
                ch = nh
        else:
            nw = round(w / h * size)
            if nw != size:
                cw = nw
    x = y = 0
    if cw != size:
        x = round((size - cw) * 0.5)
    elif ch != size:
        y = round((size - ch) * 0.5)
    return x, y, cw, ch


_ATTR = re.compile(r'([^\s=/>]+)\s*=\s*("[^"]*"|\'[^\']*\')', re.S)
_NUM = re.compile(r'[-+]?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?')


def _root_tag(svg):
    m = re.match(r'\s*(<svg\b)(.*?)(/?>)', svg, re.S)
    if not m:
        raise ValueError("the text does not start with <svg")
    attrs = [(a, v[1:-1]) for a, v in _ATTR.findall(m.group(2))]
    return m, attrs


def _num(v):
    m = _NUM.match(v.strip()) if v else None
    return float(m.group()) if m else None


def _fmt(v):
    s = ("%.4f" % v).rstrip("0").rstrip(".")
    return s if s not in ("", "-0") else "0"


def crop_to_image(svg, w, h, size=PAD):
    """Narrow the root viewBox from the padded square to the image's area and set
    width/height to the image size. The model draws in the coordinates of the
    whole padded square, whatever numbers its viewBox uses, so the image's box
    (in padded pixels) is mapped proportionally into the viewBox."""
    m, attrs = _root_tag(svg)
    d = dict(attrs)
    vb = None
    if "viewBox" in d:
        nums = [float(x) for x in _NUM.findall(d["viewBox"])]
        if len(nums) == 4 and nums[2] > 0 and nums[3] > 0:
            vb = nums
    if vb is None:
        vw, vh = _num(d.get("width")), _num(d.get("height"))
        vb = [0.0, 0.0, vw or float(size), vh or float(size)]
    x, y, cw, ch = pad_box(w, h, size)
    nvb = [vb[0] + x / size * vb[2], vb[1] + y / size * vb[3], cw / size * vb[2], ch / size * vb[3]]
    keep = [(a, v) for a, v in attrs if a not in ("viewBox", "width", "height", "preserveAspectRatio", "data-b1u-padded-viewbox")]
    keep += [
        ("width", str(w)),
        ("height", str(h)),
        ("viewBox", " ".join(_fmt(v) for v in nvb)),
        ("preserveAspectRatio", "xMidYMid meet"),
        ("data-b1u-padded-viewbox", " ".join(_fmt(v) for v in vb)),
    ]
    if not any(a == "xmlns" for a, _ in keep):
        keep.insert(0, ("xmlns", "http://www.w3.org/2000/svg"))
    tag = "<svg " + " ".join('%s="%s"' % (a, v.replace('"', "&quot;")) for a, v in keep) + m.group(3)
    return svg[: m.start(1)] + tag + svg[m.end(3):]


# ---------------------------------------------------------------- output text

def _well_formed(svg):
    from xml.etree import ElementTree
    try:
        ElementTree.fromstring(svg)
        return True
    except ElementTree.ParseError:
        return False


_TAG = re.compile(r'<!--.*?-->|<!\[CDATA\[.*?\]\]>|<(/?)([A-Za-z_][\w:.-]*)(?:"[^"]*"|\'[^\']*\'|[^<>"\'])*?(/?)>', re.S)


def extract_svg(raw):
    """(svg, complete, repaired) from the model's raw text; svg is None if there is
    no usable <svg>. A complete <svg ...>...</svg> is used as it is; an output cut
    off by the token limit keeps its complete elements and closes the open ones."""
    m = re.search(r"<svg\b.*?</svg>", raw, re.S)
    if m and _well_formed(m.group()):
        return m.group(), True, False
    i = raw.find("<svg")
    if i < 0:
        return None, False, False
    body = raw[i:]
    # the ends of complete tags, with the element stack after each
    ends, stack = [], []
    for t in _TAG.finditer(body):
        if t.group(2) is None:  # a comment or CDATA
            ends.append((t.end(), list(stack)))
            continue
        close, name, selfclose = t.group(1), t.group(2), t.group(3)
        if close:
            if stack and stack[-1] == name:
                stack.pop()
            else:
                break  # mismatched: stop here
        elif not selfclose:
            stack.append(name)
        ends.append((t.end(), list(stack)))
    # the longest prefix that closes into well-formed XML (try a few cut points back)
    for end, st in reversed(ends[-200:]):
        if not st:
            continue
        cand = body[:end] + "".join("</%s>" % n for n in reversed(st))
        if _well_formed(cand):
            return cand, False, True
    return None, False, False


# ---------------------------------------------------------------- model

def setup_device(device, threads):
    import torch
    if device == "auto":
        device = "cuda" if torch.cuda.is_available() else "cpu"
    if device == "cpu":
        if threads:
            torch.set_num_threads(threads)
        # the model code moves tensors with .cuda() and wraps generation in
        # torch.autocast("cuda"); on the CPU both become CPU operations
        torch.Tensor.cuda = lambda self, *a, **k: self
        torch.nn.Module.cuda = lambda self, *a, **k: self
        base = torch.autocast

        class cpu_autocast(base):
            def __init__(self, device_type, *a, **k):
                super().__init__("cpu", *a, **k)

        torch.autocast = cpu_autocast
    return device


def weight_files(model_dir):
    try:
        names = sorted(n for n in os.listdir(model_dir) if n.startswith("model") and n.endswith(".safetensors"))
    except OSError:
        return []
    return [os.path.join(model_dir, n) for n in names]


def load_model(model_dir, device, dtype_name):
    import torch
    from transformers import AutoModel, AutoTokenizer
    from safetensors import safe_open
    from safetensors.torch import load_file

    dtype = {"bf16": torch.bfloat16, "f32": torch.float32, "f16": torch.float16}[dtype_name]
    tokenizer = AutoTokenizer.from_pretrained(model_dir, trust_remote_code=True)
    options = {"low_cpu_mem_usage": True}
    weights = weight_files(model_dir)
    if not weights:
        raise FileNotFoundError("no model*.safetensors in %s (the 6.7 GB weights are not downloaded)" % model_dir)
    if len(weights) == 1:  # as upstream: a shard without metadata is loaded as a state dict
        with safe_open(weights[0], framework="pt", device="cpu") as shard:
            metadata = shard.metadata()
        if metadata is None:
            options = {"low_cpu_mem_usage": False, "state_dict": load_file(weights[0])}
    model = AutoModel.from_pretrained(model_dir, trust_remote_code=True, use_safetensors=True, torch_dtype=dtype,
                                      attn_implementation="eager", **options).eval()
    if device == "cuda":
        model = model.cuda()
    return model, tokenizer


class Progress:
    """A transformers streamer that counts generated tokens and reports the rate."""

    def __init__(self, label, every=2.0):
        self.label, self.every = label, every
        self.n, self.first, self.t0, self.last = 0, True, time.time(), 0.0
        self.t_first = None  # when the first token came (the image encoding and prefill before it)
        self.ids = []

    def put(self, value):
        if self.first:  # the prompt
            self.first = False
            self.t0 = time.time()
            return
        flat = value.reshape(-1).tolist()
        now = time.time()
        if self.t_first is None:
            self.t_first = now
        self.ids.extend(flat)
        self.n += len(flat)
        if now - self.last >= self.every:
            self.last = now
            sys.stderr.write("\r  %s: %d tokens, %.1f/s   " % (self.label, self.n, self.rate(now)))
            sys.stderr.flush()

    def prefill_seconds(self):
        return (self.t_first or time.time()) - self.t0

    def rate(self, now=None):
        """decode tokens per second after the first token"""
        now = now or time.time()
        if self.t_first is None or self.n < 2:
            return 0.0
        return (self.n - 1) / max(now - self.t_first, 1e-6)

    def end(self):
        dt = max(time.time() - self.t0, 1e-6)
        sys.stderr.write("\r  %s: %d tokens in %.1f s (first token after %.1f s, then %.1f/s)\n"
                         % (self.label, self.n, dt, self.prefill_seconds(), self.rate()))
        sys.stderr.flush()


def flatten_alpha(image):
    from PIL import Image
    if image.mode not in ("RGBA", "LA", "PA") and "transparency" not in image.info:
        return image.convert("RGB")
    rgba = image.convert("RGBA")
    white = Image.new("RGB", rgba.size, (255, 255, 255))
    white.paste(rgba, mask=rgba.getchannel("A"))
    return white


def trace(model, tokenizer, image_path, out_path, max_tokens, keep_pad, label):
    """One image to one SVG file; returns the job's result record."""
    import torch
    from PIL import Image, ImageOps

    rec = {"in": image_path, "out": out_path, "ok": False, "tokens": 0, "seconds": 0.0,
           "complete": False, "repaired": False, "error": None}
    t0 = time.time()
    with Image.open(image_path) as im:
        im = flatten_alpha(ImageOps.exif_transpose(im))
        w, h = im.size
        padded = ImageOps.pad(im, (PAD, PAD), method=Image.Resampling.BICUBIC, color=PAD_COLOR)
    rec["width"], rec["height"] = w, h
    progress = Progress(label)
    original = model.generate

    def generate(*args, **kwargs):  # the upstream README's decoding settings, plus progress
        kwargs.pop("temperature", None)
        kwargs.update(max_new_tokens=max_tokens, no_repeat_ngram_size=0, do_sample=False, repetition_penalty=1,
                      streamer=progress)
        return original(*args, **kwargs)

    model.generate = generate
    raw = ""
    try:
        with tempfile.TemporaryDirectory() as d:
            prepared = os.path.join(d, "input.png")
            padded.save(prepared)
            # the model's own code prints (feature shapes, "=====" rules) to stdout, which
            # carries one JSON line per job to b1u: its prints go to stderr
            with torch.inference_mode(), contextlib.redirect_stdout(sys.stderr):
                raw = model.infer(tokenizer, prompt=PROMPT, image_file=prepared, output_path=d, base_size=PAD,
                                  image_size=PAD, crop_mode=False, eval_mode=True)
    except KeyboardInterrupt:
        # keep what was generated so far
        raw = tokenizer.decode(progress.ids)
        rec["error"] = "interrupted"
    finally:
        model.generate = original
    rec["tokens"] = progress.n
    rec["seconds"] = round(time.time() - t0, 2)
    rec["prefill_seconds"] = round(progress.prefill_seconds(), 2)
    rec["tokens_per_second"] = round(progress.rate(), 2)
    with open(out_path + ".raw.txt", "w", encoding="utf-8") as f:
        f.write(raw or "")
    svg, complete, repaired = extract_svg(raw or "")
    rec["complete"], rec["repaired"] = complete, repaired
    if svg is None:
        rec["error"] = rec["error"] or "no usable <svg> in the model output (see %s.raw.txt)" % out_path
        return rec
    if not keep_pad:
        svg = crop_to_image(svg, w, h)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(svg)
    rec["ok"] = True
    return rec


# ---------------------------------------------------------------- check

def check(model_dir):
    info = {"python": sys.version.split()[0], "model_dir": model_dir, "ok": False, "missing": []}
    for mod in ("torch", "torchvision", "transformers", "tokenizers", "safetensors", "PIL", "einops", "addict", "easydict", "tqdm"):
        try:
            m = __import__(mod)
            info[mod] = getattr(m, "__version__", "yes")
        except Exception as e:  # noqa: BLE001 - report any import failure
            info[mod] = None
            info["missing"].append("python package %s (%s)" % (mod, type(e).__name__))
    try:
        import torch
        info["cuda"] = bool(torch.cuda.is_available())
        info["threads"] = torch.get_num_threads()
    except Exception:  # noqa: BLE001
        info["cuda"] = False
    try:
        with open("/proc/cpuinfo") as f:
            flags = f.read()
        info["cpu_bf16"] = " amx_bf16" in flags or " avx512_bf16" in flags
    except OSError:
        info["cpu_bf16"] = None
    need = ["config.json", "modeling_unlimitedsvg.py", "modeling_deepseekv2.py", "deepencoder.py", "conversation.py",
            "configuration_deepseek_v2.py", "tokenizer.json", "tokenizer_config.json"]
    for n in need:
        if not os.path.isfile(os.path.join(model_dir, n)):
            info["missing"].append("model file %s" % n)
    ws = weight_files(model_dir)
    info["weights"] = [{"file": os.path.basename(p), "bytes": os.path.getsize(p)} for p in ws]
    if not ws:
        info["missing"].append("weights model*.safetensors (6.7 GB, from huggingface.co/baidu/Unlimited-SVG)")
    info["ok"] = not info["missing"]
    return info


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--model", default=os.environ.get("B1U_USVG_MODEL") or os.path.expanduser("~/.cache/b1u/models/Unlimited-SVG"))
    ap.add_argument("--job", nargs=2, action="append", metavar=("IMAGE", "OUT_SVG"), default=[])
    ap.add_argument("--device", default="auto", choices=["auto", "cpu", "cuda"])
    ap.add_argument("--dtype", default="bf16", choices=["bf16", "f16", "f32"])
    ap.add_argument("--threads", type=int, default=0)
    ap.add_argument("--max-tokens", type=int, default=30000)
    ap.add_argument("--keep-pad", action="store_true", help="keep the padded square's viewBox")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args(argv)
    if a.check:
        info = check(a.model)
        print(json.dumps(info))
        return 0 if info["ok"] else 1
    if not a.job:
        ap.error("nothing to do: give --job IMAGE OUT_SVG (repeatable) or --check")
    info = check(a.model)
    if not info["ok"]:
        for m in info["missing"]:
            sys.stderr.write("  missing: %s\n" % m)
        for img, out in a.job:
            print(json.dumps({"in": img, "out": out, "ok": False, "error": "not installed: " + "; ".join(info["missing"])}))
        return 1
    device = setup_device(a.device, a.threads)
    t0 = time.time()
    sys.stderr.write("  loading Unlimited-SVG from %s on %s (%s)\n" % (a.model, device, a.dtype))
    model, tok = load_model(a.model, device, a.dtype)
    sys.stderr.write("  loaded in %.1f s\n" % (time.time() - t0))
    rc = 0
    for k, (img, out) in enumerate(a.job):
        label = "%d/%d %s" % (k + 1, len(a.job), os.path.basename(img))
        try:
            rec = trace(model, tok, img, out, a.max_tokens, a.keep_pad, label)
        except Exception as e:  # noqa: BLE001 - one bad job does not stop the batch
            rec = {"in": img, "out": out, "ok": False, "error": "%s: %s" % (type(e).__name__, e)}
        rc |= 0 if rec.get("ok") else 1
        print(json.dumps(rec), flush=True)
        if rec.get("error") == "interrupted":
            break
    return rc


if __name__ == "__main__":
    sys.exit(main())
