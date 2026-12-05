#!/usr/bin/env python3
"""Add the push field from the compute stick (iField, iFieldOn) to nexxvis.c.

nexxvis sends twelve audio values per frame to the helper nexxfieldd
(nexxhub/ncs2) and reads the helper's framebuffer as a texture. Without the
helper nothing changes: iFieldOn stays 0. Idempotent; aborts when an anchor
is missing or ambiguous."""
import sys
p = sys.argv[1]; s = open(p).read()
if "iFieldOn" in s:
    print("already patched"); sys.exit(0)
def rep(a, b, n=1):
    global s
    c = s.count(a)
    assert c == n, f"anchor count {c} != {n}: {a[:60]!r}"
    s = s.replace(a, b)

rep("#include <sys/stat.h>\n",
    "#include <sys/stat.h>\n#include <sys/mman.h>\n#include <sys/socket.h>\n#include <sys/un.h>\n")
rep('    "uniform vec4 iBar; /* bar phase, phrase phase, beats mod 1024, beat source live */\\n"\n',
    '    "uniform vec4 iBar; /* bar phase, phrase phase, beats mod 1024, beat source live */\\n"\n'
    '    "uniform sampler2D iField; /* push field from the compute stick: rg, 0.5 = no push */\\n"\n'
    '    "uniform float iFieldOn; /* 0..1, 0 while there is no fresh field */\\n"\n')
rep("uStereo, uBar, ", "uStereo, uBar, uField, uFieldOn, ")
rep('        v->uBar = glGetUniformLocation(p, "iBar");\n',
    '        v->uBar = glGetUniformLocation(p, "iBar");\n'
    '        v->uField = glGetUniformLocation(p, "iField");\n'
    '        v->uFieldOn = glGetUniformLocation(p, "iFieldOn");\n')
rep("typedef struct { char name[256]; GLuint prog;", r'''/* ---- push field from the compute stick (helper nexxfieldd) ----
   The helper owns the stick. nexxvis sends it twelve audio values per frame
   on a datagram socket, without waiting, and maps the helper's framebuffer
   file (header, then width*height*2 bytes). Nothing here can block or stop
   the renderer: a missing helper only means that `on` fades to 0. */
#define NXF_NF 12
#define NXF_MAXPX (512 * 512)
typedef struct {
    int sk; struct sockaddr_un to;
    const unsigned char *map; size_t mapsz; ino_t ino;
    unsigned w, h, seq; double t_try; float on; int fresh_px, lit;
    unsigned char *px;
} FieldIn;

static void field_init(FieldIn *f) {
    memset(f, 0, sizeof *f);
    const char *dir = getenv("NV_FIELD_DIR") ? getenv("NV_FIELD_DIR") : "/run/nexxfield";
    f->sk = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    f->to.sun_family = AF_UNIX;
    snprintf(f->to.sun_path, sizeof f->to.sun_path, "%s/feat.sock", dir);
    f->px = malloc(NXF_MAXPX * 2);
    f->t_try = -10.0;
}

static void field_map(FieldIn *f) {
    char path[128];
    size_t n = strlen(f->to.sun_path) - strlen("feat.sock");
    if (n + 3 > sizeof path) return;
    memcpy(path, f->to.sun_path, n); memcpy(path + n, "fb", 3);
    struct stat st;
    if (stat(path, &st) < 0) return;                 /* keep an old mapping: it only gets stale */
    if (f->map && st.st_ino == f->ino) return;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    if (fstat(fd, &st) == 0 && st.st_size >= 32) {
        const unsigned char *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
            uint32_t hd[3]; memcpy(hd, m, sizeof hd);
            if (hd[0] == 0x4246584eu && hd[1] > 0 && hd[2] > 0 && (size_t)hd[1] * hd[2] <= NXF_MAXPX
                && (size_t)st.st_size >= 32 + (size_t)hd[1] * hd[2] * 2) {
                if (f->map) munmap((void *)f->map, f->mapsz);
                f->map = m; f->mapsz = (size_t)st.st_size; f->ino = st.st_ino;
                f->w = hd[1]; f->h = hd[2]; f->seq = 0xffffffffu;
                fprintf(stderr, "nexxvis: field %ux%u from the compute stick\n", f->w, f->h);
            } else munmap((void *)m, (size_t)st.st_size);
        }
    }
    close(fd);
}

/* once per frame; sets fresh_px when f->px holds a new field to upload */
static void field_poll(FieldIn *f, double t, float dt, const float *feat) {
    struct { uint32_t magic; float v[NXF_NF]; } pk;
    pk.magic = 0x4546584eu; memcpy(pk.v, feat, sizeof pk.v);
    if (f->sk >= 0)
        sendto(f->sk, &pk, sizeof pk, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)&f->to, sizeof f->to);
    if (t - f->t_try > 2.0) { f->t_try = t; field_map(f); }
    int fresh = 0;
    f->fresh_px = 0;
    if (f->map && f->px) {
        uint32_t s1, s2; uint64_t tms;
        memcpy(&s1, f->map + 12, 4); memcpy(&tms, f->map + 16, 8);
        fresh = tms != 0 && t * 1000.0 - (double)tms < 500.0;
        if (!(s1 & 1) && s1 != f->seq) {
            memcpy(f->px, f->map + 32, (size_t)f->w * f->h * 2);
            __sync_synchronize();
            memcpy(&s2, f->map + 12, 4);
            if (s2 == s1) { f->seq = s1; f->fresh_px = 1; }   /* else: torn, take the next one */
        }
    }
    float k = 1.0f - expf(-dt / 0.6f);
    f->on += ((fresh ? 1.0f : 0.0f) - f->on) * k;
    if (f->on < 0.002f && !fresh) f->on = 0.0f;
    if ((f->on > 0.5f) != f->lit) {
        f->lit = f->on > 0.5f;
        fprintf(stderr, "nexxvis: field bend %s\n", f->lit ? "on" : "off");
    }
}

typedef struct { char name[256]; GLuint prog;''')
rep("    double bc_beats = 0.0, bc_n = 0.0, bc_prev = 0.0, bc_bpm = 120.0; int bc_live = 0;\n",
    "    double bc_beats = 0.0, bc_n = 0.0, bc_prev = 0.0, bc_bpm = 120.0; int bc_live = 0;\n" + r'''    /* push field from the compute stick: a small RG texture on unit 10 */
    FieldIn fld; field_init(&fld);
    GLuint fieldtex; unsigned field_tw = 1, field_th = 1; GLint max_units = 0;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &max_units);
    glGenTextures(1, &fieldtex); glBindTexture(GL_TEXTURE_2D, fieldtex);
    { static const unsigned char none[2] = { 128, 128 };
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, 1, 1, 0, GL_RG, GL_UNSIGNED_BYTE, none);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4); }
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
''')
rep("            glActiveTexture(GL_TEXTURE8); glBindTexture(GL_TEXTURE_2D, dyntex[3]);\n", r'''            if (max_units > 10) {
                const float T2 = 6.2831853f;
                float bph = (float)(fmod(bc_beats, 4.0) / 4.0), pph = (float)(fmod(bc_beats, 32.0) / 32.0);
                float ff[NXF_NF] = {
                    S.level[0], S.level[1], S.level[2], (float)beat_pulse,
                    0.5f * sinf(T2 * bph), 0.5f * cosf(T2 * bph), sinf(T2 * pph), cosf(T2 * pph),
                    S.stereo[1] - S.stereo[0], S.stereo[3] - S.stereo[2],
                    sinf(T2 * (float)fmod(bc_beats, 64.0) / 64.0f), cosf(T2 * (float)fmod(bc_beats, 128.0) / 128.0f) };
                field_poll(&fld, t, (float)dt, ff);
                glActiveTexture(GL_TEXTURE10); glBindTexture(GL_TEXTURE_2D, fieldtex);
                if (fld.fresh_px) {
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                    if (fld.w != field_tw || fld.h != field_th) {
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, (GLsizei)fld.w, (GLsizei)fld.h, 0, GL_RG, GL_UNSIGNED_BYTE, fld.px);
                        field_tw = fld.w; field_th = fld.h;
                    } else
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)fld.w, (GLsizei)fld.h, GL_RG, GL_UNSIGNED_BYTE, fld.px);
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                }
                glUniform1i(v->uField, 10);
                glUniform1f(v->uFieldOn, fld.on);
            }
            glActiveTexture(GL_TEXTURE8); glBindTexture(GL_TEXTURE_2D, dyntex[3]);
''')
open(p, "w").write(s)
print("patched: iField, iFieldOn")
