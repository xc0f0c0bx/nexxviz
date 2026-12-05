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
 * usage: nexxfieldd MODEL_PREFIX [DEVICE]      (DEVICE default MYRIAD)
 *        loads MODEL_PREFIX0, MODEL_PREFIX1, ... (.xml/.bin)
 * environment: NXF_DIR (default /run/nexxfield), NXF_LAYERS (default 3),
 *              NXF_LOG=1 for a rate log
 */
#define _GNU_SOURCE
#include <openvino/c/openvino.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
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

int main(int argc, char **argv) {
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
    ov_core_t *core; ov_infer_request_t *req[MAXL]; float *in[MAXL];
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

    struct { uint32_t magic; float f[NF]; } pk, last;
    double tlog = now_s(), tsum = 0, tprev = 0; int nlog = 0;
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
        hd->seq++;                                   /* odd: write in progress */
        __sync_synchronize();
        for (size_t i = 0; i < np * 2 * NL; i++) {
            float x = fminf(127.0f, fmaxf(-127.0f, acc[i] * 127.0f));
            px[i] = (uint8_t)(128 + (int)lrintf(x));
        }
        double tb = now_s();
        hd->t_ms = (uint64_t)(tb * 1000.0);
        hd->count++;
        __sync_synchronize();
        hd->seq++;                                   /* even: complete */
        tsum += tb - ta; nlog++;
        if (lograte && tb - tlog >= 10.0) {
            fprintf(stderr, "nexxfieldd: %.1f fields/s, %.1f ms each\n", nlog / (tb - tlog), 1000.0 * tsum / nlog);
            tlog = tb; tsum = 0; nlog = 0;
        }
    }
    unlink(spath);
    _exit(0);
}
