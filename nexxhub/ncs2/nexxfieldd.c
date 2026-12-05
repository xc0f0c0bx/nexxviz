/* nexxfieldd - runs the field network on the Neural Compute Stick 2.
 *
 * The visualizer sends a small packet of audio values to a datagram socket.
 * For the newest packet this helper runs the field networks
 * (make_field_net.py) on the stick and writes the result, a push (dx, dy)
 * per grid point, into a shared framebuffer file that the visualizer maps
 * and uses as a texture.
 *
 * There is one network per band layer of the picture (low, mid, high), each
 * with its own weights and its own band's audio values. The stick limits
 * the data per network layer, so three full-width networks run one after
 * the other instead of one wide network. Their fields are stacked in the
 * framebuffer, low first (bottom), so height = layers * grid height.
 *
 * To keep the bend calm, the audio values are smoothed before they reach
 * the networks and every new field is blended with the one before.
 *
 * Zones: the helper keeps the fields of the last seconds. The picture is
 * divided into rings around the centre; the centre shows the newest field
 * and each ring further out shows the field from a little earlier, so a
 * movement of the bend travels outward. The rings have soft borders,
 * because a hard border would tear the picture. This costs the stick
 * nothing: it only mixes fields that were already computed.
 *
 * The helper is the only owner of the stick. It never blocks the visualizer:
 * the visualizer sends without waiting and reads the framebuffer when it
 * likes. Without packets the helper idles, the framebuffer gets old, and the
 * visualizer fades the bend out. On any inference error the helper exits
 * and systemd starts it again.
 *
 * Framebuffer layout (little endian):
 *   0  u32 magic 'NXFB'   4  u32 width   8  u32 height
 *   12 u32 seq (odd while a write is in progress)
 *   16 u64 time of the last write, CLOCK_MONOTONIC in ms
 *   24 u32 count of fields written   28 u32 number of stacked layers
 *   32 width*height*2 bytes: dx, dy per point, bottom row first,
 *      128 = no push, 1 = full push negative, 255 = full push positive
 * Packet layout: u32 magic 'NXFE', then NF floats.
 *
 * Beat and bar (optional, second thread): the helper also records the
 * audio output itself (pw-record, 22050 Hz), computes the log-mel
 * spectrogram that the "Beat This!" model expects (CPJKU, MIT licence) and
 * runs the small model on the stick every 2 seconds over the last 4
 * seconds. From the beat and downbeat peaks of the last runs it fits a
 * steady beat grid and votes for the first beat of the bar. The result
 * goes to the text file DIR/beat (one line):
 *   time of a recent beat (CLOCK_MONOTONIC, s), beat period (s),
 *   position of that beat in the bar (0 = first beat, -1 = not known),
 *   beat confidence 0..1, bar confidence 0..1, time of this update (s)
 * A fault in the beat part only switches the beat part off; the field
 * keeps running.
 *
 * usage: nexxfieldd MODEL_PREFIX [DEVICE]      (DEVICE default MYRIAD)
 *        loads MODEL_PREFIX0, MODEL_PREFIX1, ... (.xml/.bin)
 * environment: NXF_DIR (default /run/nexxfield), NXF_LAYERS (default 3),
 *              NXF_LOG=1 for a rate log,
 *              NXF_ZONES (rings, default 4, 1 = off), NXF_ZONE_DELAY
 *              (seconds between neighbouring rings, default 0.25),
 *              NXF_ZONE_EDGE (flat share of a ring, default 0.15),
 *              NXF_BEAT_MODEL (ONNX file; unset or missing = no beat part),
 *              NXF_SINK (PipeWire sink to record, default speakereq2x2)
 */
#define _GNU_SOURCE
#include <openvino/c/openvino.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define NF 12
#define MAXL 3
#define HIST 64             /* fields kept for the zones */
#define MAXZ 6
#define MAGIC_FB 0x4246584eu /* 'NXFB' */
#define MAGIC_FE 0x4546584eu /* 'NXFE' */

typedef struct {
    uint32_t magic, w, h, seq;
    uint64_t t_ms;
    uint32_t count, layers;
} FbHead;

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}

/* The Intel plugin asserts inside libusb when its objects are destroyed at
   a normal exit, so every way out is a direct _exit. */
static void die(const char *what, ov_status_e s) {
    fprintf(stderr, "nexxfieldd: %s failed: %d (%s)\n", what, (int)s, ov_get_error_info(s));
    fflush(stderr);
    _exit(1);
}
#define CK(x) do { ov_status_e s_ = (x); if (s_) die(#x, s_); } while (0)

/* ------------------------------------------------------------------ */
/* beat and bar: audio capture, log-mel frames, model, grid tracker   */

#define SR 22050
#define NFFT 1024
#define HOP 441            /* 50 frames per second */
#define NMEL 128
#define BT 200             /* frames per model window: 4 s */
#define MELRING 512        /* power of two, > BT */
/* seconds between model runs. A run holds the stick for about 0.33 s and
   the field waits that long, so runs are kept apart. */
#define BEAT_EVERY 2.0

static pthread_mutex_t mel_mu = PTHREAD_MUTEX_INITIALIZER;
static float melring[MELRING][NMEL];
static long mel_count = 0;        /* frames made since the capture started */
static double mel_off = 0;        /* CLOCK_MONOTONIC time of sample 0 */
static unsigned mel_epoch = 0;    /* counts capture restarts */
static const char *g_dir, *g_dev;
static ov_core_t *g_core;
static int g_lograte;

static float fb_w[NMEL][64]; static int fb_lo[NMEL], fb_n[NMEL];
static float fft_c[NFFT / 2], fft_s[NFFT / 2], hann[NFFT];
static int fft_rev[NFFT];

static double hz2mel(double f) { return f >= 1000.0 ? 15.0 + log(f / 1000.0) / (log(6.4) / 27.0) : f / (200.0 / 3.0); }
static double mel2hz(double m) { return m >= 15.0 ? 1000.0 * exp((log(6.4) / 27.0) * (m - 15.0)) : m * 200.0 / 3.0; }

/* Slaney mel filters, 30 Hz .. 11 kHz, no area normalisation (as
   torchaudio builds them for the model), Hann window, FFT tables */
static void mel_init(void) {
    double pts[NMEL + 2], m0 = hz2mel(30.0), m1 = hz2mel(11000.0);
    for (int i = 0; i < NMEL + 2; i++) pts[i] = mel2hz(m0 + (m1 - m0) * i / (NMEL + 1));
    for (int m = 0; m < NMEL; m++) {
        fb_lo[m] = -1; fb_n[m] = 0;
        for (int k = 0; k <= NFFT / 2; k++) {
            double f = (double)k * (SR / 2.0) / (NFFT / 2);
            double down = (f - pts[m]) / (pts[m + 1] - pts[m]), up = (pts[m + 2] - f) / (pts[m + 2] - pts[m + 1]);
            double w = down < up ? down : up;
            if (w > 0 && fb_n[m] < 64) { if (fb_lo[m] < 0) fb_lo[m] = k; fb_w[m][fb_n[m]++] = (float)w; }
        }
        if (fb_lo[m] < 0) fb_lo[m] = 0;
    }
    for (int i = 0; i < NFFT; i++) hann[i] = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * i / NFFT);
    for (int i = 0; i < NFFT / 2; i++) { fft_c[i] = cosf(2.0f * (float)M_PI * i / NFFT); fft_s[i] = -sinf(2.0f * (float)M_PI * i / NFFT); }
    for (int i = 0; i < NFFT; i++) { int r = 0; for (int b = 0; b < 10; b++) if (i & (1 << b)) r |= 1 << (9 - b); fft_rev[i] = r; }
}

static void fft1024(float *re, float *im) {
    for (int i = 0; i < NFFT; i++) { int j = fft_rev[i]; if (j > i) { float t = re[i]; re[i] = re[j]; re[j] = t; } }
    for (int len = 2; len <= NFFT; len <<= 1) {
        int half = len / 2, step = NFFT / len;
        for (int i = 0; i < NFFT; i += len)
            for (int j = 0; j < half; j++) {
                float c = fft_c[j * step], sn = fft_s[j * step];
                float xr = re[i + j + half] * c - im[i + j + half] * sn, xi = re[i + j + half] * sn + im[i + j + half] * c;
                re[i + j + half] = re[i + j] - xr; im[i + j + half] = im[i + j] - xi;
                re[i + j] += xr; im[i + j] += xi;
            }
    }
}

/* one log-mel frame from NFFT samples: |FFT| / sqrt(NFFT), mel, log1p(1000 x) */
static void mel_frame(const float *x, float *out) {
    static float re[NFFT], im[NFFT], mag[NFFT / 2 + 1];
    for (int i = 0; i < NFFT; i++) { re[i] = x[i] * hann[i]; im[i] = 0; }
    fft1024(re, im);
    for (int k = 0; k <= NFFT / 2; k++) mag[k] = sqrtf(re[k] * re[k] + im[k] * im[k]) * (1.0f / 32.0f);
    for (int m = 0; m < NMEL; m++) {
        float a = 0;
        for (int j = 0; j < fb_n[m]; j++) a += fb_w[m][j] * mag[fb_lo[m] + j];
        out[m] = log1pf(1000.0f * a);
    }
}

/* Records the sink monitor and makes one mel frame per HOP samples. Frame k
   is centred on sample k*HOP. The time of a sample comes from the sample
   counter plus a slowly tracked offset to the monotonic clock. */
static void *audio_thread(void *arg) {
    (void)arg;
    const char *sink = getenv("NXF_SINK") ? getenv("NXF_SINK") : "speakereq2x2";
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "exec pw-record --raw --target '%s' -P '{ stream.capture.sink = true, node.name = nexxfield-capture, "
             "media.role = Music }' --rate %d --channels 2 --format f32 --latency 20ms - 2>/dev/null", sink, SR);
    static float ring[2048], win[NFFT], fr[NMEL], buf[512];
    while (!g_quit) {
        FILE *p = popen(cmd, "r");
        if (!p) { sleep(2); continue; }
        long n = 0, next = 0; double off = 0; int have_off = 0;
        pthread_mutex_lock(&mel_mu); mel_count = 0; mel_epoch++; pthread_mutex_unlock(&mel_mu);
        memset(ring, 0, sizeof ring);
        while (!g_quit) {
            size_t got = fread(buf, sizeof(float) * 2, 256, p);
            if (got == 0) break;
            double est = now_s() - (double)(n + (long)got) / SR;
            if (!have_off) { off = est; have_off = 1; } else off += (est - off) * 0.01;
            for (size_t i = 0; i < got; i++) {
                ring[n & 2047] = 0.5f * (buf[2 * i] + buf[2 * i + 1]);
                n++;
                while (n >= next * HOP + NFFT / 2) {
                    long s0 = next * HOP - NFFT / 2;
                    for (int j = 0; j < NFFT; j++) win[j] = s0 + j < 0 ? 0.0f : ring[(s0 + j) & 2047];
                    mel_frame(win, fr);
                    pthread_mutex_lock(&mel_mu);
                    memcpy(melring[next & (MELRING - 1)], fr, sizeof fr);
                    mel_count = next + 1; mel_off = off;
                    pthread_mutex_unlock(&mel_mu);
                    next++;
                }
            }
        }
        pclose(p);
        if (!g_quit) {
            static double t_said = -1e9;             /* at most one line per minute */
            if (now_s() - t_said > 60.0) { fprintf(stderr, "nexxfieldd: audio recorder stopped after %ld samples; starting it again\n", n); t_said = now_s(); }
            sleep(2);
        }
    }
    return NULL;
}

/* peaks as in the reference code: logit > 0 and the maximum within +-3 */
static int find_peaks(const float *lg, int n, int *out) {
    int c = 0;
    for (int i = 3; i < n - 3; i++) {
        if (lg[i] <= 0) continue;
        int top = 1;
        for (int j = i - 3; j <= i + 3; j++) if (lg[j] > lg[i]) { top = 0; break; }
        if (top && (c == 0 || i - out[c - 1] > 3)) out[c++] = i;
    }
    return c;
}

#define MAXPK 160
typedef struct {
    double pk[MAXPK]; int npk;        /* beat peaks of the last 12 s, frame numbers */
    double dk[MAXPK]; int ndk;        /* downbeat peaks already counted */
    double P, t0; long n0; int have;  /* grid: beat number n0 at frame t0, period P */
    float vote[4]; float conf;
} Track;

static int add_peak(double *a, int *n, double v) {
    for (int i = 0; i < *n; i++) if (fabs(a[i] - v) <= 2.0) return 0;
    if (*n >= MAXPK) return 0;
    int i = *n; while (i > 0 && a[i - 1] > v) { a[i] = a[i - 1]; i--; }
    a[i] = v; (*n)++; return 1;
}
static void drop_old(double *a, int *n, double before) {
    int k = 0; while (k < *n && a[k] < before) k++;
    if (k) { memmove(a, a + k, (size_t)(*n - k) * sizeof(double)); *n -= k; }
}
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

/* one model run: window ends at frame `end` (exclusive) */
static void track_update(Track *T, const float *beat, const float *down, long end) {
    int pb[BT], pd[BT];
    int nb = find_peaks(beat, BT, pb), nd = find_peaks(down, BT, pd);
    long start = end - BT;
    for (int i = 0; i < nb; i++) add_peak(T->pk, &T->npk, (double)(start + pb[i]));
    drop_old(T->pk, &T->npk, (double)(end - 600));
    drop_old(T->dk, &T->ndk, (double)(end - 1000));
    for (int i = 0; i < 4; i++) T->vote[i] *= 0.92f;
    T->conf = 0;
    if (T->npk < 10) { T->have = 0; return; }   /* too few beats in 12 s to trust a grid */
    double iv[MAXPK]; int ni = 0;
    for (int i = 1; i < T->npk; i++) { double d = T->pk[i] - T->pk[i - 1]; if (d >= 15 && d <= 50) iv[ni++] = d; }
    if (ni < 4) { T->have = 0; return; }
    qsort(iv, (size_t)ni, sizeof(double), cmp_d);
    double P = iv[ni / 2], b = T->pk[0];
    int inl = 0;
    /* start the fit from the peak that most other peaks agree with, so
       one stray peak at the start cannot push the good ones off the grid */
    for (int a = 0, top = -1; a < T->npk; a++) {
        int c = 0;
        for (int i = 0; i < T->npk; i++) {
            double r = (T->pk[i] - T->pk[a]) / P;
            if (fabs(r - round(r)) * P <= 2.0) c++;
        }
        if (c > top) { top = c; b = T->pk[a]; }
    }
    for (int it = 0; it < 3; it++) {             /* least squares on the peaks near the grid */
        double sn = 0, st = 0, snn = 0, snt = 0; int c = 0; inl = 0;
        for (int i = 0; i < T->npk; i++) {
            double k = round((T->pk[i] - b) / P), r = T->pk[i] - (b + k * P);
            if (fabs(r) > (it ? 2.0 : 3.5)) continue;
            sn += k; st += T->pk[i]; snn += k * k; snt += k * T->pk[i]; c++; inl++;
        }
        double den = c * snn - sn * sn;
        if (c < 5 || fabs(den) < 1e-9) { T->have = 0; return; }
        P = (c * snt - sn * st) / den; b = (st - P * sn) / c;
        if (P < 15 || P > 50) { T->have = 0; return; }
    }
    T->conf = (float)inl / (float)T->npk;
    if (T->conf < 0.5f) { T->have = 0; return; }      /* too many peaks off the grid */
    /* Keep the beat numbering continuous from one fit to the next. After
       a loss the numbering starts again, so the old bar votes mean
       nothing: they are cleared. */
    long nn = 0;
    if (T->have) nn = T->n0 + lround((b - T->t0) / T->P);
    else { memset(T->vote, 0, sizeof T->vote); T->ndk = 0; }
    T->P = P; T->t0 = b; T->n0 = nn; T->have = 1;
    for (int i = 0; i < nd; i++) {
        double d = (double)(start + pd[i]);
        if (!add_peak(T->dk, &T->ndk, d)) continue;       /* counted in an earlier run */
        double k = round((d - b) / P);
        if (fabs(d - (b + k * P)) > 3.0) continue;        /* not on a beat */
        long num = nn + (long)k;
        T->vote[((num % 4) + 4) % 4] += 1.0f;
    }
}

static void *beat_thread(void *arg) {
    const char *path = (const char *)arg;
    char fpath[512], ftmp[520];
    snprintf(fpath, sizeof fpath, "%s/beat", g_dir); snprintf(ftmp, sizeof ftmp, "%s.new", fpath);
    ov_model_t *model = NULL; ov_compiled_model_t *cm = NULL; ov_infer_request_t *req = NULL;
    ov_tensor_t *tin = NULL; float *in = NULL; ov_partial_shape_t ps;
    int64_t dims[3] = { 1, BT, NMEL };
    const char *what = "read"; ov_status_e st;
    double t0 = now_s();
    if ((st = ov_core_read_model(g_core, path, NULL, &model))) goto fail;
    what = "reshape";
    if ((st = ov_partial_shape_create_static(3, dims, &ps))) goto fail;
    if ((st = ov_model_reshape_single_input(model, ps))) goto fail;
    what = "compile";
    if ((st = ov_core_compile_model(g_core, model, g_dev, 0, &cm))) goto fail;
    if ((st = ov_compiled_model_create_infer_request(cm, &req))) goto fail;
    if ((st = ov_infer_request_get_input_tensor_by_index(req, 0, &tin))) goto fail;
    if ((st = ov_tensor_data(tin, (void **)&in))) goto fail;
    fprintf(stderr, "nexxfieldd: beat model on %s, window %d frames, ready in %.1f s\n", g_dev, BT, now_s() - t0);

    static Track T; unsigned epoch = 0; double tlast = 0, tlog = now_s(), tsum = 0; int nrun = 0;
    what = "infer";
    while (!g_quit) {
        double t = now_s();
        pthread_mutex_lock(&mel_mu);
        long end = mel_count; double off = mel_off; unsigned ep = mel_epoch;
        int ready = end >= BT && t - tlast >= BEAT_EVERY;
        if (ready) for (int i = 0; i < BT; i++) memcpy(in + (size_t)i * NMEL, melring[(end - BT + i) & (MELRING - 1)], NMEL * sizeof(float));
        pthread_mutex_unlock(&mel_mu);
        if (!ready) { usleep(20000); continue; }
        if (ep != epoch) { memset(&T, 0, sizeof T); epoch = ep; }   /* capture restarted */
        tlast = t;
        if ((st = ov_infer_request_infer(req))) goto fail;
        ov_tensor_t *tb, *td; float *b, *d;
        if ((st = ov_infer_request_get_tensor(req, "beat", &tb))) goto fail;
        if ((st = ov_infer_request_get_tensor(req, "downbeat", &td))) goto fail;
        if ((st = ov_tensor_data(tb, (void **)&b))) goto fail;
        if ((st = ov_tensor_data(td, (void **)&d))) goto fail;
        double te = now_s(); tsum += te - t; nrun++;
        track_update(&T, b, d, end);

        float vs = T.vote[0] + T.vote[1] + T.vote[2] + T.vote[3]; int best = 0;
        for (int i = 1; i < 4; i++) if (T.vote[i] > T.vote[best]) best = i;
        float cbar = vs >= 3.0f ? T.vote[best] / vs : 0.0f;
        FILE *f = fopen(ftmp, "w");
        if (f) {
            if (T.have) {
                double m = floor(((double)end - T.t0) / T.P);        /* last grid beat in the window */
                long num = T.n0 + (long)m;
                int pos = cbar >= 0.55f ? (int)((((num - best) % 4) + 4) % 4) : -1;
                fprintf(f, "%.4f %.5f %d %.2f %.2f %.3f\n", off + (T.t0 + m * T.P) * HOP / SR, T.P * HOP / SR, pos, T.conf, cbar, te);
            } else
                fprintf(f, "0 0 -1 0.00 0.00 %.3f\n", te);
            fclose(f); rename(ftmp, fpath);
        }
        if (g_lograte && te - tlog >= 10.0) {
            fprintf(stderr, "nexxfieldd: beat %.1f BPM, conf %.2f, %d peaks in 12 s, bar votes %.1f %.1f %.1f %.1f, %.0f ms per run\n",
                    T.have ? 60.0 * SR / (T.P * HOP) : 0.0, T.conf, T.npk, T.vote[0], T.vote[1], T.vote[2], T.vote[3], 1000.0 * tsum / nrun);
            tlog = te; tsum = 0; nrun = 0;
        }
    }
    return NULL;
fail:
    fprintf(stderr, "nexxfieldd: beat part off (%s failed: %d, %s); the field continues\n", what, (int)st, ov_get_error_info(st));
    unlink(fpath);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--meltest")) {
        /* self test: stereo f32 file at 22050 Hz in, log-mel frames out */
        FILE *fi = fopen(argv[2], "rb"), *fo = fopen(argv[3], "wb");
        if (!fi || !fo) return 1;
        static float ring[2048], win[NFFT], fr[NMEL]; float b2[2]; long n = 0, next = 0;
        mel_init();
        while (fread(b2, sizeof b2, 1, fi) == 1) {
            ring[n & 2047] = 0.5f * (b2[0] + b2[1]); n++;
            while (n >= next * HOP + NFFT / 2) {
                long s0 = next * HOP - NFFT / 2;
                for (int j = 0; j < NFFT; j++) win[j] = s0 + j < 0 ? 0.0f : ring[(s0 + j) & 2047];
                mel_frame(win, fr); fwrite(fr, sizeof fr, 1, fo); next++;
            }
        }
        fclose(fo); return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "--tracktest")) {
        /* self test of the grid tracker: a file of saved model outputs
           (per window BT beat logits, then BT downbeat logits; windows
           1 s apart) is replayed, every STEP-th window as one run */
        FILE *fi = fopen(argv[2], "rb"); int step = atoi(argv[3]);
        if (!fi || step < 1) return 1;
        static Track T; static float w[2 * BT]; int k = 0, lock = 0, runs = 0;
        while (fread(w, sizeof w, 1, fi) == 1) {
            if (k++ % step) continue;
            long end = BT + 50L * (k - 1);
            track_update(&T, w, w + BT, end); runs++;
            float vs = T.vote[0] + T.vote[1] + T.vote[2] + T.vote[3]; int best = 0;
            for (int i = 1; i < 4; i++) if (T.vote[i] > T.vote[best]) best = i;
            if (T.have) {
                lock++;
                /* frame of the first bar start at or after frame 0: must stay the same from run to run */
                double bar0 = T.t0 + (double)(best - T.n0) * T.P; bar0 -= floor(bar0 / (4 * T.P)) * 4 * T.P;
                printf("run %2d end %4ld: %.2f BPM conf %.2f peaks %2d bar votes %.1f %.1f %.1f %.1f (share %.2f) first bar start at frame %.1f\n",
                       runs, end, 60.0 * SR / (T.P * HOP), T.conf, T.npk, T.vote[0], T.vote[1], T.vote[2], T.vote[3], vs > 0 ? T.vote[best] / vs : 0, bar0);
            } else
                printf("run %2d end %4ld: no grid (conf %.2f, peaks %d)\n", runs, end, T.conf, T.npk);
        }
        printf("locked in %d of %d runs\n", lock, runs);
        return 0;
    }
    if (argc < 2) { fprintf(stderr, "usage: nexxfieldd MODEL_PREFIX [DEVICE]\n"); return 2; }
    const char *dev = argc > 2 ? argv[2] : "MYRIAD";
    const char *dir = getenv("NXF_DIR") ? getenv("NXF_DIR") : "/run/nexxfield";
    int lograte = getenv("NXF_LOG") != NULL;
    char xml[512], bin[512], spath[512], fpath[512], ftmp[520];
    snprintf(xml, sizeof xml, "%s.xml", argv[1]);
    snprintf(bin, sizeof bin, "%s.bin", argv[1]);
    snprintf(spath, sizeof spath, "%s/feat.sock", dir);
    snprintf(fpath, sizeof fpath, "%s/fb", dir);
    snprintf(ftmp, sizeof ftmp, "%s.new", fpath);
    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    /* the networks, one per layer */
    int NL = getenv("NXF_LAYERS") ? atoi(getenv("NXF_LAYERS")) : 3;
    if (NL < 1 || NL > MAXL) { fprintf(stderr, "nexxfieldd: NXF_LAYERS must be 1..%d\n", MAXL); _exit(1); }
    ov_core_t *core = NULL; ov_infer_request_t *req[MAXL]; float *in[MAXL];
    uint32_t W = 0, H = 0;
    CK(ov_core_create(&core));
    double t0 = now_s();
    for (int l = 0; l < NL; l++) {
        ov_model_t *model; ov_compiled_model_t *cm; ov_tensor_t *tin, *tout; ov_shape_t so; size_t nin;
        snprintf(xml, sizeof xml, "%s%d.xml", argv[1], l);
        snprintf(bin, sizeof bin, "%s%d.bin", argv[1], l);
        CK(ov_core_read_model(core, xml, bin, &model));
        CK(ov_core_compile_model(core, model, dev, 0, &cm));
        CK(ov_compiled_model_create_infer_request(cm, &req[l]));
        CK(ov_infer_request_get_input_tensor_by_index(req[l], 0, &tin));
        CK(ov_tensor_get_size(tin, &nin));
        CK(ov_tensor_data(tin, (void **)&in[l]));
        if (nin != NF) { fprintf(stderr, "nexxfieldd: model wants %zu inputs, not %d\n", nin, NF); _exit(1); }
        memset(in[l], 0, NF * sizeof(float));
        CK(ov_infer_request_infer(req[l]));
        CK(ov_infer_request_get_output_tensor_by_index(req[l], 0, &tout));
        CK(ov_tensor_get_shape(tout, &so));
        if (so.rank != 4 || so.dims[1] != 2) { fprintf(stderr, "nexxfieldd: output is not [1,2,H,W]\n"); _exit(1); }
        if (l && (H != (uint32_t)so.dims[2] || W != (uint32_t)so.dims[3])) { fprintf(stderr, "nexxfieldd: layers differ in size\n"); _exit(1); }
        H = (uint32_t)so.dims[2]; W = (uint32_t)so.dims[3];
    }
    size_t np = (size_t)W * H;
    float *acc = calloc(np * 2 * NL, sizeof(float));   /* blended fields */
    if (!acc) _exit(1);
    fprintf(stderr, "nexxfieldd: %s on %s, %d layers of %ux%u, ready in %.1f s\n", argv[1], dev, NL, W, H, now_s() - t0);

    /* zones: per grid point its ring and how far it is into the next one */
    int NZ = getenv("NXF_ZONES") ? atoi(getenv("NXF_ZONES")) : 4;
    float zdelay = getenv("NXF_ZONE_DELAY") ? (float)atof(getenv("NXF_ZONE_DELAY")) : 0.25f;
    /* share of a ring that is flat on each side of its border, 0 .. 0.45:
       0 = the rings melt into each other, larger = more separate rings
       but steeper borders (fold-over risk, see fieldtest.py) */
    float zedge = getenv("NXF_ZONE_EDGE") ? (float)atof(getenv("NXF_ZONE_EDGE")) : 0.15f;
    zedge = fminf(0.45f, fmaxf(0.0f, zedge));
    if (NZ < 1) NZ = 1;
    if (NZ > MAXZ) NZ = MAXZ;
    size_t fsz = np * 2 * NL;
    uint8_t *hist = malloc(HIST * fsz), *zi = malloc(np); float *zf = malloc(np * sizeof(float));
    double htime[HIST]; int hpos = 0, hcount = 0;
    if (!hist || !zi || !zf) _exit(1);
    for (uint32_t j = 0; j < H; j++)
        for (uint32_t i = 0; i < W; i++) {
            float dx = (i + 0.5f) / W * 2.0f - 1.0f, dy = (j + 0.5f) / H * 2.0f - 1.0f;
            float u = sqrtf((dx * dx + dy * dy) * 0.5f) * (float)(NZ - 1);   /* 0 centre .. NZ-1 corner */
            float fl = floorf(u), fr = u - fl;
            fr = fminf(1.0f, fmaxf(0.0f, (fr - zedge) / (1.0f - 2.0f * zedge)));   /* flat part, soft border */
            fr = fr * fr * (3.0f - 2.0f * fr);
            if (fl >= (float)(NZ - 1)) { fl = (float)(NZ - 1); fr = 0.0f; }
            zi[j * W + i] = (uint8_t)fl; zf[j * W + i] = fr;
        }

    /* the framebuffer */
    size_t fbsz = sizeof(FbHead) + np * 2 * NL;
    /* A new file under a temporary name, renamed into place when complete.
       An old file is never truncated: the visualizer may still have it
       mapped, and reading a truncated mapping would kill it. */
    unlink(ftmp);
    int fd = open(ftmp, O_RDWR | O_CREAT | O_EXCL, 0644);
    if (fd < 0 || ftruncate(fd, (off_t)fbsz) < 0) { perror(ftmp); _exit(1); }
    uint8_t *fb = mmap(NULL, fbsz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { perror("mmap"); _exit(1); }
    FbHead *hd = (FbHead *)fb;
    uint8_t *px = fb + sizeof(FbHead);
    memset(px, 128, np * 2 * NL);
    hd->w = W; hd->h = H * NL; hd->layers = NL; hd->seq = 0; hd->t_ms = 0; hd->count = 0; hd->magic = MAGIC_FB;
    if (rename(ftmp, fpath) < 0) { perror(fpath); _exit(1); }

    /* the socket */
    int sk = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un sa; memset(&sa, 0, sizeof sa); sa.sun_family = AF_UNIX;
    if (strlen(spath) >= sizeof sa.sun_path) { fprintf(stderr, "nexxfieldd: socket path too long\n"); _exit(1); }
    memcpy(sa.sun_path, spath, strlen(spath));
    unlink(spath);
    if (sk < 0 || bind(sk, (struct sockaddr *)&sa, sizeof sa) < 0) { perror(spath); _exit(1); }
    chmod(spath, 0666);

    /* beat and bar: only when a model file is given and present */
    g_dir = dir; g_dev = dev; g_core = core; g_lograte = lograte;
    const char *bm = getenv("NXF_BEAT_MODEL");
    if (bm && access(bm, R_OK) == 0) {
        pthread_t ta, tb;
        mel_init();
        pthread_create(&ta, NULL, audio_thread, NULL);
        pthread_create(&tb, NULL, beat_thread, (void *)bm);
    }

    struct { uint32_t magic; float f[NF]; } pk, last;
    double tlog = now_s(), tsum = 0, tprev = 0, tmax = 0; int nlog = 0;
    float sm[NF]; int have_sm = 0;                  /* smoothed audio values */
    /* time constants of the input smoothing, in seconds, per value:
       levels, beat pulse, bar, phrase, stereo difference, slow drift */
    static const float tau[NF] = { 0.35f, 0.35f, 0.35f, 0.10f, 0.15f, 0.15f, 0.15f, 0.15f, 0.50f, 0.50f, 0.0f, 0.0f };
    const float TAU_FIELD = 0.22f;                  /* blend of successive fields */
    while (!g_quit) {
        struct pollfd pf = { sk, POLLIN, 0 };
        if (poll(&pf, 1, 1000) <= 0) continue;      /* idle: no packets, no work */
        int got = 0;
        for (;;) {                                  /* drain, keep the newest */
            ssize_t n = recv(sk, &pk, sizeof pk, MSG_DONTWAIT);
            if (n < 0) break;
            if (n == (ssize_t)sizeof pk && pk.magic == MAGIC_FE) { last = pk; got = 1; }
        }
        if (!got) continue;
        double ta = now_s();
        if (have_sm && ta - tprev < 0.04) continue;   /* at most 25 fields per second */
        float dt = (float)(ta - tprev);
        int resume = !have_sm || dt > 1.0f;         /* first packet, or after a pause */
        tprev = ta;
        for (int i = 0; i < NF; i++) {
            float v = last.f[i];
            v = isfinite(v) ? fminf(4.0f, fmaxf(-4.0f, v)) : 0.0f;
            if (resume || tau[i] <= 0.0f) sm[i] = v;
            else sm[i] += (v - sm[i]) * (1.0f - expf(-dt / tau[i]));
        }
        have_sm = 1;
        /* Each layer sees its own band: its level, its share of the beat
           and its stereo difference. Bar, phrase and the slow drift are
           common. Packet order: bass, mid, treble, beat, bar sin/cos,
           phrase sin/cos, mid R-L, high R-L, two slow drift values. */
        static const float beat_gain[MAXL] = { 0.50f, 0.25f, 0.15f };
        for (int l = 0; l < NL; l++) {
            float *v = in[l];
            v[0] = l == 0 ? sm[0] : 0.0f;
            v[1] = l == 1 ? sm[1] : 0.0f;
            v[2] = l == 2 ? sm[2] : 0.0f;
            if (NL == 1) { v[0] = sm[0]; v[1] = sm[1]; v[2] = sm[2]; }
            v[3] = beat_gain[l] * sm[3];
            v[4] = 0.5f * sm[4]; v[5] = 0.5f * sm[5];
            v[6] = sm[6]; v[7] = sm[7];
            v[8] = (l == 1 || NL == 1) ? sm[8] : 0.0f;
            v[9] = (l == 2 || NL == 1) ? sm[9] : 0.0f;
            v[10] = sm[10]; v[11] = sm[11];
        }
        float kb = resume ? 1.0f : 1.0f - expf(-dt / TAU_FIELD);
        for (int l = 0; l < NL; l++) {
            ov_tensor_t *tout; float *out;
            CK(ov_infer_request_infer(req[l]));
            CK(ov_infer_request_get_output_tensor_by_index(req[l], 0, &tout));
            CK(ov_tensor_data(tout, (void **)&out));
            /* remove the mean push of each channel: a constant push would
               only shift the whole picture */
            double m0 = 0, m1 = 0;
            for (size_t i = 0; i < np; i++) { m0 += out[i]; m1 += out[np + i]; }
            float a0 = (float)(m0 / np), a1 = (float)(m1 / np);
            float *a = acc + (size_t)l * np * 2;
            for (size_t i = 0; i < np; i++) {
                float x = out[i] - a0, y = out[np + i] - a1;
                if (!isfinite(x)) x = 0;
                if (!isfinite(y)) y = 0;
                a[2 * i] += (x - a[2 * i]) * kb;
                a[2 * i + 1] += (y - a[2 * i + 1]) * kb;
            }
        }
        /* the new field goes into the history */
        if (resume) hcount = 0;
        uint8_t *cur = hist + (size_t)hpos * fsz;
        for (size_t i = 0; i < fsz; i++) {
            float x = fminf(127.0f, fmaxf(-127.0f, acc[i] * 127.0f));
            cur[i] = (uint8_t)(128 + (int)lrintf(x));
        }
        htime[hpos] = ta;
        /* for each ring the newest field that is old enough */
        const uint8_t *zsrc[MAXZ];
        for (int z = 0; z < NZ; z++) {
            int e = hpos;
            for (int k = 0; k <= hcount && k < HIST; k++) {
                e = (hpos - k + HIST) % HIST;
                if (ta - htime[e] >= z * zdelay) break;
            }
            zsrc[z] = hist + (size_t)e * fsz;
        }
        hpos = (hpos + 1) % HIST;
        if (hcount < HIST - 1) hcount++;
        hd->seq++;                                   /* odd: write in progress */
        __sync_synchronize();
        if (NZ == 1) memcpy(px, cur, fsz);
        else for (int l = 0; l < NL; l++) {
            size_t o = (size_t)l * np * 2;
            for (size_t i = 0; i < np; i++) {
                int z = zi[i], z2 = z + 1 < NZ ? z + 1 : z; float f = zf[i];
                const uint8_t *a = zsrc[z] + o + 2 * i, *b = zsrc[z2] + o + 2 * i;
                px[o + 2 * i] = (uint8_t)lrintf(a[0] + (b[0] - a[0]) * f);
                px[o + 2 * i + 1] = (uint8_t)lrintf(a[1] + (b[1] - a[1]) * f);
            }
        }
        double tb = now_s();
        hd->t_ms = (uint64_t)(tb * 1000.0);
        hd->count++;
        __sync_synchronize();
        hd->seq++;                                   /* even: complete */
        tsum += tb - ta; nlog++;
        if (tb - ta > tmax) tmax = tb - ta;
        if (lograte && tb - tlog >= 10.0) {
            fprintf(stderr, "nexxfieldd: %.1f fields/s, %.1f ms each, slowest %.0f ms\n", nlog / (tb - tlog), 1000.0 * tsum / nlog, 1000.0 * tmax);
            tlog = tb; tsum = 0; nlog = 0; tmax = 0;
        }
    }
    unlink(spath);
    _exit(0);
}
