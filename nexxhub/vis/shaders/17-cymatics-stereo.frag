// Cymatics Stereo — full-screen Chladni figures as three band layers.
// Bass is one figure over the full screen, always the rear layer. Mid and
// high are split by audio channel: the left channel draws the left half,
// the right channel the right half, as one continuous figure with no mirror
// axis, and both lie over the bass figure. The layers are composited in
// depth with opacity: low is always behind, and the louder of mid and high
// comes forward.
// The layers interconnect: each field bends the next, and nodes glow where
// the paths of two layers meet. Louder groups of paths weigh more and bend
// the plate around them.
// Bar, phrase and tempo: all slow motion runs on the beat counter iBar.z, so
// it follows the BPM; the first beat of a bar hits harder; a phrase (32
// beats) builds up, then flashes and picks a new mode family; the hue glides with the tempo.
// Three networks on the Neural Compute Stick 2, one per band, add a second,
// organic bend to each layer (iField, iFieldOn; nexxvis 0.6.5 or later with
// the helper nexxfieldd).
// Needs iStereo and iBar (nexxvis 0.6.3).
// nv:scale=0.55
//
vec3 hueShift(vec3 c, float a) {
    const vec3 k = vec3(0.57735027);
    float ca = cos(a);
    return c * ca + cross(k, c) * sin(a) + k * dot(k, c) * (1.0 - ca);
}
vec3 gA, gB;

float nvHash(vec2 p) {
    return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453);
}

/* The two product terms take different phases (pa, pb). With pa == pb the
   field obeys f(x,y) = -f(y,x) and is even in x and y at zero phase, which
   draws mirror axes through the centre and along the diagonal; unequal
   phases remove them. */
float nvChladni(vec2 q, float n, float m, float pa, float pb) {
    const float PI = 3.14159265;
    return cos(n * PI * q.x + pa) * cos(m * PI * q.y - pa)
         - cos(m * PI * q.x - pb) * cos(n * PI * q.y + pb);
}

/* field plus analytic gradient: (f, df/dx, df/dy) */
vec3 nvChladniG(vec2 q, float n, float m, float pa, float pb) {
    const float PI = 3.14159265;
    float c1 = cos(n * PI * q.x + pa), s1 = sin(n * PI * q.x + pa);
    float c2 = cos(m * PI * q.y - pa), s2 = sin(m * PI * q.y - pa);
    float c3 = cos(m * PI * q.x - pb), s3 = sin(m * PI * q.x - pb);
    float c4 = cos(n * PI * q.y + pb), s4 = sin(n * PI * q.y + pb);
    return vec3(c1 * c2 - c3 * c4,
                -n * PI * s1 * c2 + m * PI * s3 * c4,
                -m * PI * c1 * s2 + n * PI * c3 * s4);
}

/* one of the stacked push fields; layer 0 = low, 1 = mid, 2 = high. The
   row is clamped half a texel inside its own field, so the linear filter
   never mixes two layers. */
vec2 nvPush(vec2 st, float layer) {
    float rows = float(textureSize(iField, 0).y) / 3.0;
    float v = (clamp(st.y, 0.5 / rows, 1.0 - 0.5 / rows) + layer) / 3.0;
    return (texture(iField, vec2(st.x, v)).rg * 255.0 - 128.0) / 127.0;
}

void mainImage(out vec4 c, in vec2 p) {
    const float TAU = 6.2831853;
    vec2 uv = (p - 0.5 * iResolution.xy) / iResolution.y;
    float bass = iLevel.x, treb = iLevel.z;
    float beat = iBeat.x * iBeat.w;
    float phase = iBeat.y;          /* 0..1 between beats */
    float e1 = iEntropy.y, e2 = iEntropy.z, e3 = iEntropy.w;

    /* bar and phrase clock (iBar: bar phase, phrase phase, beats, live) */
    float beats = iBar.z;                        /* tempo-locked time */
    float barHit = exp(-iBar.x * 4.0 * 2.2) * iBar.w;   /* only with a beat source */
    float phrHit = exp(-iBar.y * 32.0 * 0.7) * iBar.w; /* first beats of a phrase */
    float build = iBar.y * iBar.y;               /* rises through the phrase */
    float fam = mod(floor(beats / 32.0), 3.0);   /* mode family of this phrase */
    float s64 = sin(TAU * beats / 64.0), c128 = cos(TAU * beats / 128.0);
    float s32 = sin(TAU * beats / 32.0);


    /* genetic variation (evolve.py) */
    float gDens  = clamp(iGenomeA.x / 120.0, 0.35, 2.0);
    float gBands = clamp(iGenomeA.y, 3.0, 8.0);
    float gGlow  = clamp(iGenomeA.w, 0.10, 0.90);
    float gInt   = clamp(iGenomeB.x, 0.70, 1.70);
    float gCol   = clamp(iGenomeB.y, 0.00, 1.00);
    float gZoom  = clamp(iGenomeB.z, 0.65, 1.35);
    float gBend  = clamp(iGenomeB.w, 0.00, 0.45);

    /* stereo: this pixel's side picks its channel */
    float side = smoothstep(-0.15, 0.15, uv.x), sg = side * 2.0 - 1.0;   /* smooth hand-over */
    float midS = mix(iStereo.x, iStereo.y, side);
    float higS = mix(iStereo.z, iStereo.w, side);
    /* hue: the track's hue, a slow tempo-locked glide (about 17 degrees
       each way over 128 beats) and a small offset between the two sides */
    float hue = iHue + 0.30 * c128 + 0.10 * sg;
    gA = hueShift(iCoverA, hue);
    gB = hueShift(iCoverB, hue);

    /* plate coordinates; the bar's first beat pushes the figure outward */
    vec2 q = uv / (0.55 * gZoom) * (1.0 - 0.025 * barHit);
    q += 0.006 * beat * vec2(sin(iTime * 57.0), cos(iTime * 49.0));
    q += gBend * 0.015 * vec2(sin(q.y * 3.1 + TAU * beats / 16.0),
                              cos(q.x * 2.9 - TAU * beats / 16.0));

    /* neural bending: three small networks on the compute stick, one per
       band, turn the audio values into a push per screen position (iField,
       three low-resolution fields stacked low, mid, high). Each band layer
       is bent by its own field, so the layers also move against each
       other. The push is divided by the zoom, so it is the same on screen
       at every zoom and the fold-over margin (fieldtest.py fold) does not
       depend on the genome. Without the stick iFieldOn is 0 and all three
       layers share the plain coordinates.

       informational bending: a group of paths is a mass. The bass figure
       sits in the middle, each channel's mid and high on its side; the
       louder a group, the more paths and weight it has and the more it
       bends the plate around itself, like a lens. The lens
           q - 0.20 * (wB*q + wL*(q + c) + wR*(q - c)),  c = (0.85, 0)
       is a scale and a shift of q once its three weights are known. The
       weights (the divisions) are taken once at the unpushed position and
       reused for the three pushed positions. So the lens still acts after
       the push, and where it squeezes the plate it squeezes the push too.
       0.20 with these softening terms stays below the fold-over point
       (the scale 1 - 0.20*(wB + wL + wR) stays positive). */
    float mB = bass * (1.0 + 0.3 * barHit);
    float mL = 0.5 * (iStereo.x + iStereo.z), mR = 0.5 * (iStereo.y + iStereo.w);
    vec2 dL = q + vec2(0.85, 0.0), dR = q - vec2(0.85, 0.0);
    float wB = mB / (dot(q, q) + 0.30);
    float wL = mL / (dot(dL, dL) + 0.24), wR = mR / (dot(dR, dR) + 0.24);
    float lensS = 1.0 - 0.20 * (wB + wL + wR);
    vec2 lensO = vec2(-0.17 * (wL - wR), 0.0);
    vec2 st = p / iResolution.xy;
    float kF = 0.26 / gZoom * iFieldOn;
    vec2 q0 = (q + kF * nvPush(st, 0.0)) * lensS + lensO;
    vec2 q1 = (q + kF * nvPush(st, 1.0)) * lensS + lensO;
    vec2 q2 = (q + kF * nvPush(st, 2.0)) * lensS + lensO;

    /* modal set: bass figure, plus one mid and one high figure per side */
    float n = 3.0 + 4.5 * bass + 0.9 * s64 + 0.5 * fam;
    n *= 0.85 + 0.15 * gDens;
    float m = 4.0 + 3.5 * treb + 0.9 * c128 + 0.35 * build;
    m = 2.0 + (m - 2.0) * (0.85 + 0.15 * gDens);
    float ph = (0.28 + 0.20 * gBend) * beat + 0.15 * gBend * s32
             + 0.16 * (e2 - 0.5) + 0.5 * barHit;

    vec3 G = nvChladniG(q0, n, m, ph + 0.6, ph - 0.5);
    float f0 = G.x;
    /* mid and high run as one continuous figure over the screen, no fold;
       each layer has its own pair of phase offsets, so no layer has a
       mirror axis and no two layers share a nodal line */
    float p1 = -0.5 * ph + 0.5 * sg * (iStereo.y - iStereo.x);
    float f1 = nvChladni(q1, n + 1.2 + 0.9 * midS + 0.25 * gBands, m + 1.0,
                         p1 + 0.9, p1 - 0.4);
    float p2 = 0.8 * ph + 0.4 * beat;
    float f2 = nvChladni(q2 + vec2(0.30, 0.17), n + 2.5 + 0.20 * gBands + 0.8 * higS,
                         m + 1.5, p2 - 0.7, p2 + 0.5);

    /* interconnect: each layer's field is bent by the one before it, so
       the three figures interlock instead of only crossing */
    f1 += 0.28 * f0;
    f2 += 0.28 * f1;

    /* layer weights; mid and high ring after the beat */
    float env = exp(-phase * 3.2);
    float w0 = 0.60 + 0.40 * min(1.0, bass * 1.2);   /* bass: the full screen */
    float w1 = (0.40 + 1.00 * midS) * (0.55 + 0.45 * env);
    float w2 = (0.22 + 0.95 * higS) * (0.30 + 0.70 * env);
    float W = 1.0 + 0.5 * (w1 + w2);

    /* strokes: h* are the wide falloffs, their powers the sharp cores */
    float hb = exp(-abs(f0) * 9.0);
    float hm = exp(-abs(f1) * 10.0);
    float ht = exp(-abs(f2) * 10.0);
    float dp = abs(G.x) / (length(G.yz) + 1e-3);   /* distance to the bass path */
    float db = exp(-dp * 105.0);

    /* depth: each layer hides what is behind it inside its opacity band */
    float o1 = min(1.0, 1.6 * w1 * hm);
    float o2 = min(1.0, 1.6 * w2 * ht);
    /* low is always behind. Mid and high order themselves by level, high
       in front when they are level (s12 = how far mid is in front) */
    float s12 = smoothstep(-0.08, 0.08, midS + 0.08 - (higS + 0.16));
    float v0 = (1.0 - o1) * (1.0 - o2) * 0.70;
    float v1 = (1.0 - o2 * (1.0 - s12)) * (1.0 - 0.15 * (1.0 - s12));
    float v2 = (1.0 - o1 * s12) * (1.0 - 0.15 * s12);
    float hb2 = hb * hb, db2 = db * db;
    float c0 = (hb2 * hb2 + 0.25 * db2 * db2) * w0 * v0;
    float c1 = hm * hm * hm * w1 * v1;
    float c2 = ht * ht * ht * w2 * v2;

    /* sand for the bass, the two cover colours for mid and high */
    float grain = nvHash(floor((uv + vec2(e3, e1) * 2.0) * 430.0));
    float spark = smoothstep(0.975, 1.0, grain);
    vec3 sand = mix(vec3(0.96, 0.88, 0.70), mix(gA, gB, gCol),
                    0.12 + 0.30 * gCol);
    sand *= 0.78 + 0.34 * grain;
    vec3 tM = mix(sand, gA * 1.25 + 0.08, 0.50);
    vec3 tH = mix(sand, mix(gB, vec3(1.0), 0.25) * 1.25 + 0.08, 0.50);

    vec3 lines = sand * c0 * (0.65 + 1.25 * beat + 0.80 * barHit)
               + tM * c1 * (1.30 + 1.10 * beat)
               + tH * c2 * (1.50 + 1.10 * beat);
    lines += sand * hb * w0 * v0 * (0.10 + 0.25 * gGlow)
           + tM * hm * w1 * v1 * 0.12;
    lines += vec3(0.9) * spark * (c0 + c1 + c2) * 1.4;
    /* junction nodes: a small weld of light where two layers' paths meet */
    float j01 = hb * hm, j12 = hm * ht, j02 = hb * ht;
    lines += (mix(sand, tM, 0.5) * j01 * j01 * w0 * w1
            + mix(tM, tH, 0.5) * j12 * j12 * w1 * w2
            + mix(sand, tH, 0.5) * j02 * j02 * w0 * w2) * (0.9 + 1.6 * beat);
    lines += mix(gA, gB, 0.5) * phrHit * 0.25 * (hb * w0 + hm * w1);
    lines *= gInt * (0.85 + 0.35 * build) / W;

    vec3 col = vec3(0.004, 0.004, 0.006)
             + mix(gA, gB, 0.6) * 0.04 / (1.0 + 6.0 * dot(uv, uv));
    col += lines;

    col *= 1.0 + 0.10 * beat;
    col *= 1.0 - 0.30 * smoothstep(0.75, 1.15, length(uv));
    c = vec4(col, 1.0);
}
