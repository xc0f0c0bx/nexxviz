#!/usr/bin/env python3
"""Write the field network for the Neural Compute Stick 2 as OpenVINO IR.

The network is a compositional pattern-producing network: it turns a screen
position and a few audio values into a push (dx, dy) for that position. The
positions are constants inside the network, so the host only sends the audio
values. Output: [1, 2, H, W], each value in -1..1. The weights are not
trained; they come from a seeded random generator.

usage: make_field_net.py OUT_PREFIX [--w 128 --h 72 --hidden 24 --feat 12
                                     --seed 7 --full-input]
--full-input: the host sends a full [1, feat, H, W] map instead of a
[1, feat, 1, 1] vector (for devices that cannot broadcast an addition).
"""
import argparse, math, random, struct

ap = argparse.ArgumentParser()
ap.add_argument("out")
ap.add_argument("--w", type=int, default=128)
ap.add_argument("--h", type=int, default=72)
ap.add_argument("--hidden", type=int, default=24)
ap.add_argument("--feat", type=int, default=12)
ap.add_argument("--seed", type=int, default=7)
ap.add_argument("--gc", type=float, default=0.7)   # gain of the position weights
ap.add_argument("--gf", type=float, default=0.9)   # gain of the audio weights
ap.add_argument("--gh", type=float, default=1.0)   # gain of the hidden weights
ap.add_argument("--full-input", action="store_true")
a = ap.parse_args()
W, H, N, F = a.w, a.h, a.hidden, a.feat
rnd = random.Random(a.seed)
blob = bytearray()
layers, edges = [], []

def dims(s):
    return "".join("<dim>%d</dim>" % d for d in s)

def add(typ, name, data="", ins=(), out=None):
    """ins: list of (layer id, port id, shape); returns (id, port, shape)"""
    i = len(layers)
    x = '<layer id="%d" name="%s" type="%s" version="opset1">' % (i, name, typ)
    if data:
        x += "<data %s/>" % data
    if ins:
        x += "<input>" + "".join('<port id="%d">%s</port>' % (k, dims(s[2]))
                                 for k, s in enumerate(ins)) + "</input>"
        for k, s in enumerate(ins):
            edges.append((s[0], s[1], i, k))
    p = len(ins)
    if out is not None:
        x += '<output><port id="%d" precision="FP32">%s</port></output>' % (p, dims(out))
    layers.append(x + "</layer>")
    return (i, p, out)

def const(name, shape, vals):
    off = len(blob)
    blob.extend(struct.pack("<%df" % len(vals), *vals))
    return add("Const", name, 'element_type="f32" shape="%s" offset="%d" size="%d"'
               % (",".join(map(str, shape)), off, 4 * len(vals)), out=shape)

def conv(name, x, cout, gain):
    cin = x[2][1]
    w = const(name + "_w", [cout, cin, 1, 1],
              [rnd.gauss(0.0, gain / math.sqrt(cin)) for _ in range(cout * cin)])
    return add("Convolution", name,
               'strides="1,1" dilations="1,1" pads_begin="0,0" pads_end="0,0" auto_pad="explicit"',
               [x, w], [1, cout, x[2][2], x[2][3]])

def bias(name, x, spread):
    c = x[2][1]
    b = const(name + "_b", [1, c, 1, 1], [rnd.uniform(-spread, spread) for _ in range(c)])
    return add("Add", name, 'auto_broadcast="numpy"', [x, b], x[2])

def tanh(name, x):
    return add("Tanh", name, "", [x], x[2])

# position channels, bottom row first (as an OpenGL texture is stored)
xs = [((i + 0.5) / W * 2 - 1) * W / H for i in range(W)]
ys = [(j + 0.5) / H * 2 - 1 for j in range(H)]
chan = [lambda x, y: x, lambda x, y: y, lambda x, y: math.hypot(x, y),
        lambda x, y: math.sin(1.7 * x + 0.6 * y), lambda x, y: math.sin(2.1 * y - 0.8 * x)]
pos = const("pos", [1, len(chan), H, W], [f(x, y) for f in chan for y in ys for x in xs])
fs = [1, F, H, W] if a.full_input else [1, F, 1, 1]
feat = add("Parameter", "feat", 'shape="%s" element_type="f32"' % ",".join(map(str, fs)), out=fs)

hp = conv("pos_fc", pos, N, a.gc * math.sqrt(len(chan)) / 1.5)
hf = conv("feat_fc", feat, N, a.gf * math.sqrt(F) / 1.5)
h = add("Add", "mix", 'auto_broadcast="numpy"', [hp, hf], [1, N, H, W])
h = tanh("t1", bias("b1", h, 0.6))
h = tanh("t2", bias("b2", conv("fc2", h, N, a.gh), 0.3))
h = tanh("t3", bias("b3", conv("fc3", h, N, a.gh), 0.3))
o = tanh("push", conv("fc4", h, 2, 1.6))
add("Result", "out", "", [o])

with open(a.out + ".xml", "w") as f:
    f.write('<?xml version="1.0"?>\n<net name="nexxfield" version="11">\n<layers>\n'
            + "\n".join(layers) + "\n</layers>\n<edges>\n"
            + "\n".join('<edge from-layer="%d" from-port="%d" to-layer="%d" to-port="%d"/>' % e
                        for e in edges) + "\n</edges>\n</net>\n")
with open(a.out + ".bin", "wb") as f:
    f.write(blob)
print("wrote %s.xml/.bin: %dx%d, hidden %d, feat %d, %d bytes of weights"
      % (a.out, W, H, N, F, len(blob)))
