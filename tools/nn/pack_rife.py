#!/usr/bin/env python3
"""pack_rife.py IN.safetensors OUT.b1w [f32|f16]: the weights of RIFE 4.25 (Practical-RIFE's network for the
drawings between two pictures) as a sealed B1U tensor pack: the convolutions' weights as half floats (the
nearest to each; f32 keeps them as they are), the rest unchanged.

IN.safetensors is model.safetensors of https://huggingface.co/mlx-community/RIFE-4.25, a conversion of the
flownet.pkl that Practical-RIFE releases. Its SHA-256 is checked.
The repository keeps the result, src/nn/rife-4.25.b1w; this is how it was made."""
import hashlib, json, struct, sys

SHA = "40bd5bdc9b41d22ad2fad79da325dcd68988a90d8b8e8fb7b67ed5eedebccf5f"
F32, F16 = 0, 1


def main():
    if len(sys.argv) not in (3, 4) or sys.argv[3:] not in ([], ["f32"], ["f16"]):
        sys.exit(__doc__)
    raw = open(sys.argv[1], "rb").read()
    half = sys.argv[3:] != ["f32"]
    sha = hashlib.sha256(raw).hexdigest()
    if sha != SHA:
        sys.exit("%s: not the weights this was written for (sha256 %s)" % (sys.argv[1], sha))
    n = struct.unpack_from("<Q", raw)[0]
    head, base, tensors, used = json.loads(raw[8:8 + n]), 8 + n, [], set()

    def get(name):
        q = head[name]
        assert q["dtype"] == "F32"
        used.add(name)
        a, b = q["data_offsets"]
        return q["shape"], struct.unpack_from("<%df" % ((b - a) // 4), raw, base + a)

    def weights(name, src, up=False):
        # kept there as outputs x rows x columns x inputs; here outputs x inputs x rows x columns,
        # those of a transposed convolution inputs x outputs x rows x columns
        (o, kh, kw, i), v = get(src + ".weight")
        at = lambda a, b, y, x: v[((a * kh + y) * kw + x) * i + b]
        w = [at(q, p, y, x) if up else at(p, q, y, x) for p in range(i if up else o) for q in range(o if up else i) for y in range(kh) for x in range(kw)]
        shape = (i, o, kh, kw) if up else (o, i, kh, kw)
        tensors.append((name + ".w", F16 if half else F32, shape, struct.pack("<%d%s" % (len(w), "e" if half else "f"), *w)))
        shape, b = get(src + ".bias")
        tensors.append((name + ".b", F32, tuple(shape), struct.pack("<%df" % len(b), *b)))

    for k in range(4):
        weights("enc%d" % k, "encode.cnn%d" % k, k == 3)
    for i in range(5):
        for k in range(2):
            weights("b%d.in%d" % (i, k), "block%d.conv0.%d.conv" % (i, k))
        for k in range(8):
            weights("b%d.res%d" % (i, k), "block%d.convblock.%d.conv" % (i, k))
            _, g = get("block%d.convblock.%d.beta" % (i, k))
            tensors.append(("b%d.res%d.k" % (i, k), F32, (len(g),), struct.pack("<%df" % len(g), *g)))
        weights("b%d.out" % i, "block%d.lastconv" % i, True)
    assert used == set(head) - {"__metadata__"}, set(head) - used
    meta = "".join("%s=%s\n" % kv for kv in (
        ("name", "RIFE 4.25"),
        ("kind", "IFNet: the motion between two pictures, 5 blocks (192, 128, 96, 64, 32 wide), coarse to fine"),
        ("author", "hzwer and the Practical-RIFE contributors"),
        ("source", "https://github.com/hzwer/Practical-RIFE"),
        ("via", "https://huggingface.co/mlx-community/RIFE-4.25, model.safetensors"),
        ("sha256", SHA),
        ("license", "MIT, Copyright (c) 2021 hzwer (src/nn/LICENSE.rife)"),
        ("trained", "yes: by its authors, on video; not by B1U"))).encode()
    o = b"B1UW" + struct.pack("<HHII", 1, 0, len(tensors), len(meta)) + meta
    for name, dt, shape, data in tensors:
        nb = name.encode()
        o += struct.pack("<H", len(nb)) + nb + struct.pack("<BBH", dt, len(shape), 0)
        o += struct.pack("<%dI" % len(shape), *shape) + struct.pack("<ffHQ", 1.0, 0.0, 0, len(data)) + data
    o += b"SEAL" + hashlib.sha256(o).digest()
    open(sys.argv[2], "wb").write(o)
    print("%s: %d tensors, %d bytes" % (sys.argv[2], len(tensors), len(o)))


main()
