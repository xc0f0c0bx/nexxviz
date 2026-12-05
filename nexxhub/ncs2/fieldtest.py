#!/usr/bin/env python3
"""Test client for nexxfieldd: sends audio values, reads the framebuffer.

usage: fieldtest.py DIR measure          field statistics for a set of inputs
       fieldtest.py DIR soak SECONDS HZ  send a simulated track, count fields
       fieldtest.py DIR fold [GAIN]      fold-over margin over random inputs
       fieldtest.py DIR motion [SECONDS] restlessness on a simulated track
       fieldtest.py DIR dump OUT.ppm     one field as a picture
"""
import math, mmap, os, socket, struct, sys, time
import numpy as np

d = sys.argv[1]; mode = sys.argv[2]
sk = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
f = open(d + "/fb", "rb"); mm = mmap.mmap(f.fileno(), 0, prot=mmap.PROT_READ)

def feats(bass=0.5, mid=0.5, treb=0.5, beat=0.0, bar=0.0, phr=0.0, dm=0.0, dh=0.0, beats=0.0):
    T = 2 * math.pi
    return [bass, mid, treb, beat, math.sin(T * bar), math.cos(T * bar), math.sin(T * phr),
            math.cos(T * phr), dm, dh, math.sin(T * beats / 64), math.cos(T * beats / 128)]

def send(v):
    sk.sendto(struct.pack("<I12f", 0x4546584e, *v), d + "/feat.sock")

def head():
    return struct.unpack_from("<IIIIQII", mm, 0)

def field(v, timeout=2.0):
    c0 = head()[5]; send(v); t0 = time.time()
    while time.time() - t0 < timeout:
        _, w, h, seq, _, cnt, _ = head()   # h covers all stacked layers
        if cnt != c0 and seq % 2 == 0:
            a = np.frombuffer(mm, np.uint8, w * h * 2, 32).reshape(h, w, 2).astype(np.float32)
            if head()[3] == seq:
                return (a - 128.0) / 127.0
        time.sleep(0.001)
    raise SystemExit("no field within %.1f s" % timeout)

if mode == "measure":
    cases = {"silent": feats(0, 0, 0), "mid": feats(), "loud": feats(1, 1, 1, 1),
             "left": feats(dm=-0.8, dh=-0.7), "right": feats(dm=0.8, dh=0.7),
             "bar .25": feats(bar=0.25, phr=0.4, beats=13), "bar .75": feats(bar=0.75, phr=0.9, beats=29),
             "late": feats(0.8, 0.3, 0.9, 0.5, 0.5, 0.5, 0.2, -0.3, 700)}
    F = {k: field(v) for k, v in cases.items()}
    h, w, _ = F["mid"].shape
    cell = (1.0 / 0.55) / h                       # one texel in plate units
    print("grid %dx%d, one texel = %.4f plate units" % (w, h, cell))
    for k, a in F.items():
        gx = np.abs(np.diff(a, axis=1)).max() / cell; gy = np.abs(np.diff(a, axis=0)).max() / cell
        print("%-8s mean %+.3f %+.3f  range %+.2f..%+.2f  rms %.2f  max gradient %.2f per plate unit"
              % (k, a[..., 0].mean(), a[..., 1].mean(), a.min(), a.max(), math.sqrt((a * a).mean()), max(gx, gy)))
    ref = F["mid"]
    for k in ("silent", "loud", "left", "right", "bar .25", "late"):
        print("change mid -> %-8s rms %.3f" % (k, math.sqrt(((F[k] - ref) ** 2).mean())))
    a = field(feats(bar=0.99, phr=0.99)); b = field(feats(bar=0.0, phr=0.0))
    print("wrap bar/phrase 0.99 -> 0.00: rms %.3f" % math.sqrt(((a - b) ** 2).mean()))
    a = field(feats(beat=0.0)); b = field(feats(beat=1.0))
    print("beat pulse 0 -> 1: rms %.3f" % math.sqrt(((a - b) ** 2).mean()))
elif mode == "fold":
    # The shader maps q -> q + k * push(q). The picture folds over where
    # det(I + k * J) <= 0, J = d push / d q. Smallest value over random inputs.
    k = float(sys.argv[3]) if len(sys.argv) > 3 else 0.30
    rng = np.random.default_rng(1); worst = 9.0; steep = 0.0
    for n in range(200):
        v = feats(*rng.uniform(0, 1, 4), rng.uniform(), rng.uniform(), rng.uniform(-1, 1), rng.uniform(-1, 1), rng.uniform(0, 1024))
        for a in np.split(field(v), max(1, head()[6]), axis=0):      # each stacked layer
            cell = (1.0 / 0.55) / a.shape[0]
            dxx = np.diff(a[..., 0], axis=1)[:-1, :] / cell; dxy = np.diff(a[..., 0], axis=0)[:, :-1] / cell
            dyx = np.diff(a[..., 1], axis=1)[:-1, :] / cell; dyy = np.diff(a[..., 1], axis=0)[:, :-1] / cell
            det = (1 + k * dxx) * (1 + k * dyy) - k * dxy * k * dyx
            worst = min(worst, float(det.min())); steep = max(steep, float(np.abs([dxx, dxy, dyx, dyy]).max()))
    print("200 random inputs, gain %.2f: smallest det(I + k J) = %.2f (fold-over at 0), steepest slope %.2f per plate unit" % (k, worst, steep))
elif mode == "motion":
    # how restless the field is: rms change per second on a simulated track
    secs = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
    t0 = time.time(); prev = None; acc = 0.0; n = 0
    while time.time() - t0 < secs:
        t = time.time() - t0; beats = t * 2.0; ph = beats % 1.0
        a = field(feats(0.5 + 0.4 * math.sin(t * 2.3), 0.5 + 0.3 * math.sin(t * 3.1), 0.5 + 0.3 * math.sin(t * 4.7),
                        math.exp(-ph * 4), (beats % 4) / 4, (beats % 32) / 32, 0.3 * math.sin(t * 0.9),
                        0.3 * math.sin(t * 1.3), beats))
        if prev is not None: acc += math.sqrt(((a - prev) ** 2).mean()); n += 1
        prev = a; time.sleep(max(0.0, t0 + (n + 1) / 17.0 - time.time()))
    print("motion: rms change %.3f per second (%d fields in %.0f s, rms size %.2f)" % (acc / secs, n + 1, secs, math.sqrt((prev ** 2).mean())))
elif mode == "dump":
    a = field(feats(0.6, 0.5, 0.5, 0.5, 0.3, 0.4, 0.0, 0.0, 37))
    h, w, _ = a.shape
    rgb = np.dstack([a[::-1, :, 0], a[::-1, :, 1], np.zeros((h, w))]) * 127 + 128
    open(sys.argv[3], "wb").write(b"P6\n%d %d\n255\n" % (w, h) + rgb.astype(np.uint8).tobytes())
elif mode == "soak":
    secs, hz = float(sys.argv[3]), float(sys.argv[4])
    t0 = time.time(); c0 = head()[5]; n = 0; tl = t0; cl = c0
    while time.time() - t0 < secs:
        t = time.time() - t0; beats = t * 2.0          # 120 BPM
        ph = beats % 1.0
        send(feats(0.5 + 0.4 * math.sin(t * 0.7), 0.5 + 0.3 * math.sin(t * 1.1), 0.5 + 0.3 * math.sin(t * 1.7),
                   math.exp(-ph * 4), (beats % 4) / 4, (beats % 32) / 32, 0.3 * math.sin(t * 0.2),
                   0.3 * math.sin(t * 0.31), beats)); n += 1
        if time.time() - tl >= 60:
            c = head()[5]; age = time.clock_gettime(time.CLOCK_MONOTONIC) * 1000 - head()[4]
            temp = open("/sys/class/thermal/thermal_zone0/temp").read().strip()
            print("t=%4.0f s  %.1f fields/s  newest field %.0f ms old  %.1f C" % (t, (c - cl) / (time.time() - tl), age, int(temp) / 1000), flush=True)
            tl = time.time(); cl = c
        time.sleep(max(0.0, t0 + n / hz - time.time()))
    print("sent %d, fields written %d" % (n, head()[5] - c0))
