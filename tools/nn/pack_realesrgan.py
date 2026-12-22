#!/usr/bin/env python3
"""pack_realesrgan.py IN.bin OUT.b1w: the weights of realesr-animevideov3 (Real-ESRGAN's small network for
anime video, as ncnn half floats) as a sealed B1U tensor pack, the same numbers bit for bit.

IN.bin is realesr-animevideov3-x4.bin of the PyPI package realesrgan-ncnn-py 2.0.0 (the wheel's
realesrgan_ncnn_py/models/), which is the file Real-ESRGAN releases. Its SHA-256 is checked.
The repository keeps the result, src/nn/realesr-animevideov3.b1w; this is how it was made."""
import hashlib, struct, sys

SHA = "548a36f9c3f4ab8da56cd3b13badf23968bee207b396dad14d04b830e5f2ab2d"
FLAG = 0x01306B47  # ncnn: half floats follow
F32, F16 = 0, 1


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    raw = open(sys.argv[1], "rb").read()
    sha = hashlib.sha256(raw).hexdigest()
    if sha != SHA:
        sys.exit("%s: not the weights this was written for (sha256 %s)" % (sys.argv[1], sha))
    at, tensors = 0, []
    for l in range(18):
        nin, nout = 64 if l else 3, 64 if l < 17 else 48
        assert struct.unpack_from("<I", raw, at)[0] == FLAG
        at += 4
        n = nout * nin * 9
        tensors.append(("conv%02d" % l, F16, (nout, nin, 3, 3), raw[at:at + 2 * n]))
        at += 2 * n
        tensors.append(("bias%02d" % l, F32, (nout,), raw[at:at + 4 * nout]))
        at += 4 * nout
        if l < 17:
            tensors.append(("slope%02d" % l, F32, (nout,), raw[at:at + 4 * nout]))
            at += 4 * nout
    assert at == len(raw)
    meta = "".join("%s=%s\n" % kv for kv in (
        ("name", "realesr-animevideov3"),
        ("kind", "SRVGGNetCompact, 4x, 64 features, 16 convolutions, PReLU"),
        ("author", "Xintao Wang and the Real-ESRGAN contributors"),
        ("source", "https://github.com/xinntao/Real-ESRGAN"),
        ("via", "PyPI realesrgan-ncnn-py 2.0.0, realesr-animevideov3-x4.bin"),
        ("sha256", SHA),
        ("license", "BSD-3-Clause, Copyright (c) 2021, Xintao Wang (src/nn/LICENSE.realesrgan)"),
        ("trained", "yes: by its authors, on anime video; not by B1U"))).encode()
    o = b"B1UW" + struct.pack("<HHII", 1, 0, len(tensors), len(meta)) + meta
    for name, dt, shape, data in tensors:
        nb = name.encode()
        o += struct.pack("<H", len(nb)) + nb + struct.pack("<BBH", dt, len(shape), 0)
        o += struct.pack("<%dI" % len(shape), *shape) + struct.pack("<ffHQ", 1.0, 0.0, 0, len(data)) + data
    o += b"SEAL" + hashlib.sha256(o).digest()
    open(sys.argv[2], "wb").write(o)
    print("%s: %d tensors, %d bytes" % (sys.argv[2], len(tensors), len(o)))


main()
