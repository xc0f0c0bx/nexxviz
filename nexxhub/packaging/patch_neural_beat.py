#!/usr/bin/env python3
"""Add the beat and bar from the compute stick (nexxfieldd) to nexxvis.c.

The helper writes DIR/beat: time of a recent beat, period, position of that
beat in the bar, two confidences, time of the update. When no deck is live
and the helper is confident, nexxvis takes tempo, beat phase and pulse from
it (beat source 3) and shifts its bar counter so that the bar starts where
the helper hears it. NV_NEURAL_BEAT=0 switches this off.
Needs patch_field.py first. Idempotent; aborts when an anchor is missing."""
import sys
p = sys.argv[1]; s = open(p).read()
if "NeuralBeat" in s:
    print("already patched"); sys.exit(0)
def rep(a, b, n=1):
    global s
    c = s.count(a)
    assert c == n, f"anchor count {c} != {n}: {a[:60]!r}"
    s = s.replace(a, b)

rep("typedef struct { char name[256]; GLuint prog;", r'''/* ---- beat and bar from the compute stick (helper nexxfieldd) ---- */
typedef struct {
    char path[128]; double t_read;
    int ok; double t_beat, period, conf, cbar, t_upd; int pos;
} NeuralBeat;

static void nb_poll(NeuralBeat *b, double t) {
    if (t - b->t_read < 0.25) { if (b->ok && t - b->t_upd > 6.0) b->ok = 0; return; }
    b->t_read = t; b->ok = 0;
    FILE *f = fopen(b->path, "r");
    if (!f) return;
    double tb, pe, cf, cb, tu; int pos;
    if (fscanf(f, "%lf %lf %d %lf %lf %lf", &tb, &pe, &pos, &cf, &cb, &tu) == 6
            && pe > 0.25 && pe < 1.2 && t - tu < 6.0 && t - tu > -1.0) {
        b->t_beat = tb; b->period = pe; b->pos = pos; b->conf = cf; b->cbar = cb; b->t_upd = tu; b->ok = 1;
    }
    fclose(f);
}

typedef struct { char name[256]; GLuint prog;''')
rep("    FieldIn fld; field_init(&fld);\n",
    "    FieldIn fld; field_init(&fld);\n" + r'''    NeuralBeat nb; memset(&nb, 0, sizeof nb);
    snprintf(nb.path, sizeof nb.path, "%s/beat", envs("NV_FIELD_DIR", "/run/nexxfield"));
    int neural_beat = atoi(envs("NV_NEURAL_BEAT", "1")), nb_want = 0; double nb_t = 0.0;
    double nb_dph = 0.0; int nb_dph_ok = 0;   /* stick phase minus onset phase, for the beat log */
''')
rep("        /* Count beats from the phase: a drop of more than half a beat is a\n", r'''        /* The compute stick hears beat and bar with a neural network. It
           wins over the onset detector when it is confident; the deck
           still wins over both. Its answer is up to a few seconds old, so
           the beat is extended on its steady grid. */
        int nb_bar = -1;
        nb_poll(&nb, t);
        if (neural_beat && beat_source != 2 && nb.ok && nb.conf >= 0.7) {
            double x = (t - beat_offset - nb.t_beat) / nb.period, ph = x - floor(x);
            nb_dph_ok = 0;
            if (beat_source == 1 && fabs(beat_bpm * nb.period / 60.0 - 1.0) < 0.01) {
                nb_dph = ph - beat_phase; nb_dph -= floor(nb_dph + 0.5); nb_dph_ok = 1;
            }
            beat_pulse = exp(-ph * nb.period / 0.12);
            beat_phase = ph;
            beat_bpm = 60.0 / nb.period;
            beat_conf = nb.conf;
            beat_source = 3;
            if (nb.pos >= 0) nb_bar = (int)((((long)nb.pos + (long)floor(x)) % 4 + 4) % 4);
        }
''' + "        /* Count beats from the phase: a drop of more than half a beat is a\n")
rep("        if (beatlog && t - beat_log_t >= 1.0) {\n", r'''        /* bar from the stick: when its first beat of the bar differs from
           ours in the same way for 2 seconds, move our beat counter */
        if (nb_bar >= 0 && bc_live) {
            int cur = (int)fmod(floor(bc_beats), 4.0);
            int sh = ((nb_bar - cur) % 4 + 4) % 4;
            if (sh != nb_want) { nb_want = sh; nb_t = t; }
            else if (sh && t - nb_t > 2.0) {
                bc_n += sh; bc_beats = bc_n + beat_phase; nb_t = t;
                fprintf(stderr, "nexxvis: bar start moved by %d beats (compute stick, bar confidence %.2f)\n", sh, nb.cbar);
            }
        } else nb_want = 0;
        if (beatlog && t - beat_log_t >= 1.0 && beat_source == 3 && nb_dph_ok)
            fprintf(stderr, "nexxvis: stick beat is %+.2f beats from the onset beat\n", nb_dph);
''' + "        if (beatlog && t - beat_log_t >= 1.0) {\n")
open(p, "w").write(s)
print("patched: neural beat and bar")
