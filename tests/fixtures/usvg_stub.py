#!/usr/bin/env python3
"""TEST FIXTURE, not the model: stands in for tools/usvg/vectorize.py so the tests can
check b1u's tracing plumbing (arguments, JSON lines, cache, video frames) without the
6.7 GB Unlimited-SVG weights. Each "trace" is one rectangle the size of the PNG."""
import json
import struct
import sys

args = sys.argv[1:]
jobs, i = [], 0
while i < len(args):
    if args[i] == "--job":
        jobs.append((args[i + 1], args[i + 2]))
        i += 3
    elif args[i] == "--check":
        print(json.dumps({"ok": True, "missing": [], "stub": True}))
        sys.exit(0)
    elif args[i] in ("--keep-pad",):
        i += 1
    else:
        i += 2
for img, out in jobs:
    with open(img, "rb") as f:
        head = f.read(24)
    if head[:8] != b"\x89PNG\r\n\x1a\n":
        print(json.dumps({"in": img, "out": out, "ok": False, "error": "stub reads PNG only"}))
        continue
    w, h = struct.unpack(">II", head[16:24])
    # as the model's own code does: lines on stdout that are not the job's JSON
    print("=====================\nBASE:  torch.Size([1, 256, 1280])\nNO PATCHES\n=====================", flush=True)
    with open(out, "w") as f:
        f.write('<svg xmlns="http://www.w3.org/2000/svg" width="%d" height="%d" viewBox="0 0 %d %d">'
                '<rect width="%d" height="%d" fill="#336699"/></svg>' % (w, h, w, h, w, h))
    print(json.dumps({"in": img, "out": out, "ok": True, "tokens": 7, "seconds": 0.01, "complete": True,
                      "repaired": False, "error": None, "prefill_seconds": 0.0, "tokens_per_second": 700.0}), flush=True)
