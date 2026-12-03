#!/usr/bin/env python3
"""Add iStereo (per-channel mid/high levels) and iBar (bar/phrase clock) to nexxvis.c.
Idempotent; aborts when an anchor is missing or ambiguous."""
import sys
p = sys.argv[1]; s = open(p).read()
if "iStereo" in s:
    print("already patched"); sys.exit(0)
def rep(a, b, n=1):
    global s
    c = s.count(a)
    assert c == n, f"anchor count {c} != {n}: {a[:60]!r}"
    s = s.replace(a, b)

rep("static int a_pos = 0;\n",
    "static int a_pos = 0;\n"
    "#define ST_N 4096\n"
    "static float a_ringL[ST_N], a_ringR[ST_N];   /* per channel, for the stereo levels */\n"
    "static int a_spos = 0;\n")
rep("                a_pos = (a_pos + 1) & (FFT_N - 1);\n",
    "                a_pos = (a_pos + 1) & (FFT_N - 1);\n"
    "                a_ringL[a_spos] = buf[2 * i]; a_ringR[a_spos] = buf[2 * i + 1];\n"
    "                a_spos = (a_spos + 1) & (ST_N - 1);\n")
rep("    float elem[4];   /* kick, snare, hat, vocal */\n} Analysis;\n",
    "    float elem[4];   /* kick, snare, hat, vocal */\n"
    "    float stereo[4]; /* mid L, mid R, high L, high R */\n"
    "    float st_agc[2]; /* one shared reference per band, so L/R keep their ratio */\n"
    "} Analysis;\n")
rep("    for (int i = 0; i < 4; i++) A->agc[i] = 0.05f;\n",
    "    for (int i = 0; i < 4; i++) A->agc[i] = 0.05f;\n"
    "    A->st_agc[0] = A->st_agc[1] = 1e-4f;\n")
rep("static int analysis_update(Analysis *A, float dt) {\n",
    "/* Per-channel mid (250..1200 Hz) and high (3..9 kHz) levels, the rekordbox\n"
    "   3-band edges, from one 4096-point FFT per channel. Left and right share\n"
    "   one slow AGC per band: separate ones would normalise each side to itself\n"
    "   and erase the stereo difference. */\n"
    "static void analysis_stereo(Analysis *A, const float *l, const float *r, int stale, float dt) {\n"
    "    static float re[ST_N], im[ST_N], win[ST_N];\n"
    "    static int have_win = 0;\n"
    "    if (!have_win) {\n"
    "        for (int i = 0; i < ST_N; i++) win[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / (ST_N - 1));\n"
    "        have_win = 1;\n"
    "    }\n"
    "    const float hz = 48000.0f / ST_N;\n"
    "    float e[2][2];\n"
    "    for (int ch = 0; ch < 2; ch++) {\n"
    "        const float *x = ch ? r : l;\n"
    "        for (int i = 0; i < ST_N; i++) { re[i] = stale ? 0 : x[i] * win[i]; im[i] = 0; }\n"
    "        fft(re, im, ST_N);\n"
    "        float pm = 0, ph = 0; int nm = 0, nh = 0;\n"
    "        for (int k = 1; k < ST_N / 2; k++) {\n"
    "            float f = k * hz, pw = re[k] * re[k] + im[k] * im[k];\n"
    "            if (f >= 250.0f && f < 1200.0f) { pm += pw; nm++; }\n"
    "            if (f >= 3000.0f && f < 9000.0f) { ph += pw; nh++; }\n"
    "        }\n"
    "        e[0][ch] = sqrtf(pm / (nm ? nm : 1));\n"
    "        e[1][ch] = sqrtf(ph / (nh ? nh : 1));\n"
    "    }\n"
    "    float attack = 1.0f - expf(-dt / 0.03f), release = 1.0f - expf(-dt / 0.25f);\n"
    "    for (int b = 0; b < 2; b++) {\n"
    "        float m = e[b][0] > e[b][1] ? e[b][0] : e[b][1];\n"
    "        float target = m > A->st_agc[b] ? m : A->st_agc[b] * (1.0f - dt / 20.0f);\n"
    "        A->st_agc[b] = target < 1e-4f ? 1e-4f : target;\n"
    "        for (int ch = 0; ch < 2; ch++) {\n"
    "            float v = sqrtf(e[b][ch] / A->st_agc[b]);\n"
    "            if (v > 1.0f) v = 1.0f;\n"
    "            float *lv = &A->stereo[b * 2 + ch];\n"
    "            *lv += (v - *lv) * (v > *lv ? attack : release);\n"
    "        }\n"
    "    }\n"
    "}\n\n"
    "static int analysis_update(Analysis *A, float dt) {\n")
rep("    last = a_last;\n    pthread_mutex_unlock(&a_mtx);\n    int stale = (now_s() - last) > 0.5;        /* no audio flowing -> decay to silence */\n",
    "    static float st_l[ST_N], st_r[ST_N];\n"
    "    for (int i = 0; i < ST_N; i++) {\n"
    "        st_l[i] = a_ringL[(a_spos + i) & (ST_N - 1)];\n"
    "        st_r[i] = a_ringR[(a_spos + i) & (ST_N - 1)];\n"
    "    }\n"
    "    last = a_last;\n    pthread_mutex_unlock(&a_mtx);\n    int stale = (now_s() - last) > 0.5;        /* no audio flowing -> decay to silence */\n"
    "    analysis_stereo(A, st_l, st_r, stale, dt);\n")
rep("    float level[4], band8[8], elem[4];\n    BeatDetector bd;\n",
    "    float level[4], band8[8], elem[4], stereo[4];\n    BeatDetector bd;\n")
rep("        memcpy(g_snap.elem, g_an.elem, sizeof g_snap.elem);\n",
    "        memcpy(g_snap.elem, g_an.elem, sizeof g_snap.elem);\n"
    "        memcpy(g_snap.stereo, g_an.stereo, sizeof g_snap.stereo);\n")
rep('    "uniform float iHue;\\n"\n',
    '    "uniform float iHue;\\n"\n'
    '    "uniform vec4 iStereo; /* mid L, mid R, high L, high R */\\n"\n'
    '    "uniform vec4 iBar; /* bar phase, phrase phase, beats mod 1024, beat source live */\\n"\n')
rep("uEntropy, uElements,", "uEntropy, uStereo, uBar, uElements,")
rep('        v->uElements = glGetUniformLocation(p, "iElements");\n',
    '        v->uElements = glGetUniformLocation(p, "iElements");\n'
    '        v->uStereo = glGetUniformLocation(p, "iStereo");\n'
    '        v->uBar = glGetUniformLocation(p, "iBar");\n')
rep("            glUniform4f(v->uElements, S.elem[0], S.elem[1], S.elem[2], S.elem[3]);\n",
    "            glUniform4f(v->uElements, S.elem[0], S.elem[1], S.elem[2], S.elem[3]);\n"
    "            glUniform4f(v->uStereo, S.stereo[0], S.stereo[1], S.stereo[2], S.stereo[3]);\n"
    "            glUniform4f(v->uBar, (float)(fmod(bc_beats, 4.0) / 4.0), (float)(fmod(bc_beats, 32.0) / 32.0),\n"
    "                        (float)fmod(bc_beats, 1024.0), bc_live ? 1.0f : 0.0f);\n")
rep("    double beat_log_t = 0.0;\n",
    "    double beat_log_t = 0.0;\n"
    "    /* bar/phrase clock: an unwrapped beat counter (see iBar) */\n"
    "    double bc_beats = 0.0, bc_n = 0.0, bc_prev = 0.0, bc_bpm = 120.0; int bc_live = 0;\n")
rep("        if (beatlog && t - beat_log_t >= 1.0) {\n",
    "        /* Count beats from the phase: a drop of more than half a beat is a\n"
    "           wrap. Bar = 4 beats, phrase = 32 beats (8 bars). Audio gives no\n"
    "           downbeat, so the count is anchored at the track change; without a\n"
    "           beat source the clock free-runs at the last tempo. */\n"
    "        if (beat_source) {\n"
    "            if (!bc_live) bc_n = floor(bc_beats);\n"
    "            else if (bc_prev - beat_phase > 0.5) bc_n += 1.0;\n"
    "            else if (beat_phase - bc_prev > 0.5 && bc_n >= 1.0) bc_n -= 1.0;\n"
    "            bc_prev = beat_phase; bc_beats = bc_n + beat_phase; bc_live = 1;\n"
    "            if (beat_bpm > 1.0) bc_bpm = beat_bpm;\n"
    "        } else {\n"
    "            bc_live = 0; bc_beats += dt * bc_bpm / 60.0;\n"
    "        }\n"
    "        if (beatlog && t - beat_log_t >= 1.0) {\n")
rep("            if (hue_event) {\n",
    "            if (hue_event) { bc_n = 0.0; bc_beats = bc_live ? bc_prev : 0.0; }   /* new track: bar 1 */\n"
    "            if (hue_event) {\n")
open(p, "w").write(s); print("patched", p)
