/* SPDX-License-Identifier: GPL-3.0-only */
/* Tonic for Schwung: FM1-TONIC's drum engine (tonic.c + po32_synth.c, the send FX in fxbus.c and the
 * master section in master.c, all vendored unmodified) as a plugin_api_v2 sound generator for Ableton Move.
 *
 * The glue here is FM1-TONIC's own, from firmware/src/app/engine.c and project.c, kept in the same order
 * so a hit sounds the same as on the FM-1 (tests/ref_equivalence.c links the real engine.c to check):
 *   - the kit mix: tonic_render_sends at the kit level, the kit's reverb / delay sends taken from the
 *     mono sum, then the kit pan over the dry pair, every gain gliding (10 ms one-pole);
 *   - fxbus_process_st (distortion, glue, reverb, delay, chorus), then master_process_st (compressor
 *     with the kick-keyed PUMP, filter, low cut, limiter) and the output scale (NORMAL / LOUD);
 *   - velocity: the FM-1 sequencer's normal step (64) and accent (127). Pads 1-8 (notes 36-43) play the
 *     8 voices at up to the normal level, pads 9-16 (notes 44-51) play the same voices accented;
 *   - the BD is the master PUMP's key;
 *   - kits: the 8 factory .tnp kits, unpacked as project_preset_unpack does (FX trailer or factory FX), and
 *     Load Kit: any Microtonic .mtpreset (Patternarium's downloads), packed as FM1's tools/tnp_pack.c does and
 *     then played as a kit without a trailer is.
 *
 * Realtime: every entry point but create/destroy runs on the audio callback. Nothing there allocates, locks,
 * waits or touches a file: a kit file is read and parsed by the loader thread (create_instance starts it,
 * SCHED_OTHER), and the two sides hand paths and kits over through sequence-numbered slots, never a lock. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <unistd.h>
#include <sys/stat.h>
#include "plugin_api_v1.h"
#include "tonic.h"
#include "fxbus.h"
#include "master.h"
#include "fastmath.h"
#include "tonic_kits.h"
#include "kitfile.h"

/* glibc 2.34 moved the thread calls into libc under a new version; on aarch64 the GLIBC_2.17 one is the same
 * function (same address). Asking for 2.17 keeps dsp.so loadable on a Move whose glibc predates 2.34. */
#if defined(__aarch64__) && defined(__GLIBC__)
__asm__(".symver pthread_create,pthread_create@GLIBC_2.17");
__asm__(".symver pthread_join,pthread_join@GLIBC_2.17");
__asm__(".symver sem_init,sem_init@GLIBC_2.17");
__asm__(".symver sem_destroy,sem_destroy@GLIBC_2.17");
__asm__(".symver sem_post,sem_post@GLIBC_2.17");
__asm__(".symver sem_wait,sem_wait@GLIBC_2.17");
#endif

#define NV 8
/* The delay line. The FM-1 has 2 s (88200, its RAM); fxbus only uses the length to cap the time (a time that does not fit
 * is halved, and PING needs twice the time), so a longer line plays every time that fit before exactly as before and
 * keeps the rest: 8 s holds 1/2. down to 22.5 BPM, and 1/2. ping-pong down to 45 BPM. 706 KB. */
#define DLY_LEN (8 * 44100)
/* The continuous sound parameters are 16-bit in the engine; the FM-1's knobs reach them in 128 steps (pitch: ~0.94
 * semitone a step). Here the knob has FINE steps over the same linear range (pitch: ~0.12 semitone); Schwung turns
 * 0..1000 at 5 a detent, 1 with Shift. Switches and the track / kit / FX / master pots keep the FM-1's 0..127. */
#define FINE 1000
#define NOTE_NORMAL 36                 /* pads 1-8 of a Move drum track */
#define NOTE_ACCENT 44                 /* pads 9-16: the same voices, accented */
#define ACCENT_Q7 88                   /* sequencer.c: a normal step is 88/127 of an accent */
#define PRESS_WINDOW 16                /* blocks (~46 ms) a pad-press vouch and its note may be apart */
#define NHIST 64                       /* note-ons remembered for pairing (a power of two) */
#define STATE_TAG "TN2:"
#define KF_PATH 256                    /* a kit file's path, NUL included */
#define KIT_DIR "/data/UserData/UserLibrary/Tonic Kits"

/* ---------------------------------------------------------------- keys --- */
/* per-voice knobs: tonic's 21 sound pots (its own order), then the track's pan and sends, the shelving
 * cuts, the chorus send, and the CHOKE / DUCK membership */
enum { K_PAN = TN_NPARAMS, K_REV, K_DLY, K_LO, K_HI, K_CHO, K_CHOKE, K_DUCK, NVK };
static const char *const VKEY[NVK] = {
    "wave", "pitch", "oatk", "odcy", "mmode", "mrate", "mamt", "nfmode", "nffreq", "nfq", "nemode",
    "neatk", "nedcy", "mix", "dist", "eqfreq", "eqgain", "level", "velosc", "velns", "velmod",
    "pan", "rev", "dly", "locut", "hicut", "cho", "choke", "duck"};

/* kit-wide knobs */
enum {
    G_LEVEL, G_PAN, G_REV, G_DLY, G_CHO, G_OUT, G_SCSRC, G_SCAMT,
    G_FX0,                                   /* + FX_* */
    G_MST0 = G_FX0 + FX_NPARAMS,             /* + MST_* */
    NGK = G_MST0 + MST_NPARAMS
};
static const char *const GKEY[NGK] = {
    "klevel", "kpan", "krev", "kdly", "kcho", "output", "scsrc", "scamt",
    /* FX_* */
    "vol", "fxdist", "drive", "glue", "rvdecay", "rvtone", "rvhpf", "rvlevel",
    "dltime", "dlfdbk", "dltone", "dllevel", "dlhpf", "dltype", "dlwear", "dlping",
    /* MST_* */
    "thresh", "ratio", "attack", "release", "makeup", "cmix", "pump", "pumpby",
    "fmode", "cutoff", "reso", "limit", "comp1", "djf", "ftype", "mlocut"};

/* the MIDI In page's readouts (read-only) */
enum { MK_INCH, MK_INNOTE, MK_INVEL, MK_INCOUNT, MK_TYPE, MK_CH, MK_D1, MK_D2, NMK };
static const char *const MKEY[NMK] = {"inch", "innote", "invel", "incount", "msgtype", "msgch", "msgd1", "msgd2"};
/* (readouts: drawn as big numbers, and "Last Note Number" rather than "...Note", which the grid would draw as a
 * note name, C1 = 36, when what is wanted is the number) */

/* ------------------------------------------------------------ instance --- */
typedef struct { float cur, tgt; } glide_t;
enum { GL_L, GL_R, GL_REV, GL_DLY, GL_N };

typedef struct {
    tonic_t tn;
    fxbus_t fx;
    master_t mst;
    int16_t *dly;
    uint8_t vp[NV][NVK];               /* what the per-voice knobs show */
    uint8_t g[G_FX0];                  /* the kit-wide knobs that are not fxbus / master pots */
    float level, pl, pr, rev, dlysend; /* engine.c: mix_level, mix_pl / pr, mix_rev / mix_dly of the Tonic part */
    glide_t gl[GL_N];
    float out_scale, out_lim, out_boost;
    int kit;
    int focused, hits;                 /* child_index_param, and a hit count (the focus change token) */
    uint32_t blk;                      /* blocks rendered: the clock of the pad-press window */
    uint32_t press_from, press_to;     /* blk + 1 of the first / the last vouch still to resolve (0 = none) */
    struct { uint32_t at; int8_t v; } hist[NHIST];   /* recent note-ons: blk + 1, voice (-1 = not a drum) */
    uint32_t nhist;                    /* note-ons ever recorded; hist[nhist % NHIST] is the next slot */
    /* the MIDI In page: the last note-on, and the last message that is neither a note nor aftertouch */
    int in_ch, in_note, in_vel, in_count;   /* in_ch 1..16, 0 = nothing yet */
    int msg_type, msg_ch, msg_d1, msg_d2;   /* msg_type: M_* */
    float l[TN_MAX_BLOCK], r[TN_MAX_BLOCK], rv[TN_MAX_BLOCK], dl[TN_MAX_BLOCK], ch[TN_MAX_BLOCK];
    float ol[TN_MAX_BLOCK], or_[TN_MAX_BLOCK];
    /* Load Kit */
    char kpath[KF_PATH], kname[KF_NAME];   /* the loaded .mtpreset ("" = the factory kit s->kit) */
    char want[KF_PATH];                  /* the last file asked for, shown while it loads */
    int kstat;                           /* KS_* */
    uint32_t gen, res_seen;              /* the request a result must answer; the last result taken */
    int snap_on;                         /* the browser is open: snap holds the sound from before it */
    char snap_path[KF_PATH];
    char snap[4 + 2 + NV * (TN_NPARAMS * 4 + (NVK - TN_NPARAMS) * 2) + NGK * 2 + 2 + 2 * KF_NAME + 2 * KF_PATH];
    struct loader *ld;
} inst_t;
enum { KS_OK, KS_LOADING, KS_ERROR };

/* The loader thread's hand-off. Each direction is one writer and one reader, published by a sequence number
 * (odd while being written): the reader copies, then checks the number did not move, and retries or skips. */
typedef struct loader {
    pthread_t th;
    sem_t go;
    int running, quit;
    uint32_t req_seq, req_gen;           /* audio thread -> loader */
    char req[KF_PATH];
    uint32_t res_seq, res_gen;           /* loader -> audio thread */
    int res_err;
    uint8_t res_v[KF_VOICES];
    char res_name[KF_NAME], res_path[KF_PATH];
} loader_t;

static const host_api_v1_t *g_host;

/* ------------------------------------------------------- engine.c glue --- */
#define GLIDE_A 0.0022651f             /* 1 - exp(-1 / (10 ms * 44.1 kHz)) */
static void glide_set(glide_t *g, float t)
{
    g->tgt = t;
    if (g->cur < 0.0f)
        g->cur = t;
}
static void add_glide(float *dst, const float *src, glide_t *g, int n)
{
    int i;
    float c = g->cur, t = g->tgt;
    if (c == t) {
        if (c != 0.0f)
            for (i = 0; i < n; i++)
                dst[i] += src[i] * c;
        return;
    }
    for (i = 0; i < n; i++) {
        c += (t - c) * GLIDE_A;
        dst[i] += src[i] * c;
    }
    if (fm_fabsf(t - c) < 1e-5f)
        c = t;
    g->cur = c;
}
static void scale_glide(float *buf, glide_t *g, int n)
{
    int i;
    float c = g->cur, t = g->tgt;
    if (c == t) {
        for (i = 0; i < n; i++)
            buf[i] *= c;
        return;
    }
    for (i = 0; i < n; i++) {
        c += (t - c) * GLIDE_A;
        buf[i] *= c;
    }
    if (fm_fabsf(t - c) < 1e-5f)
        c = t;
    g->cur = c;
}

static void set_output(inst_t *s, int loud)
{
    s->g[G_OUT] = (uint8_t)(loud ? 1 : 0);
    /* engine_out_loud, with int16 for the codec: NORMAL = 2^22 of 24 bits (float 1.0 = -6 dBFS), LOUD = full
     * scale and +6 dB into the limiter (only while it is on) */
    s->out_scale = loud ? 32767.0f : 16383.5f;
    s->out_lim = loud ? 1.0f : 2.0f;
    s->out_boost = loud ? 1.9952623f : 1.0f;
}

static void apply_choke(inst_t *s)
{
    int v, m = 0;
    for (v = 0; v < NV; v++)
        m |= s->vp[v][K_CHOKE] ? 1 << v : 0;
    tonic_set_choke(&s->tn, m);
}
static void apply_sc(inst_t *s)
{
    int v, m = 0;
    for (v = 0; v < NV; v++)
        m |= s->vp[v][K_DUCK] ? 1 << v : 0;
    tonic_set_sidechain(&s->tn, s->g[G_SCSRC], s->g[G_SCAMT], m & ~(1 << s->g[G_SCSRC]));
}

static int clampi(int x, int lo, int hi) { return x < lo ? lo : x > hi ? hi : x; }

static int is_fine(int k) { return k < TN_NPARAMS && tonic_param(0, k)->max == 127; }
static int to_fine(uint16_t val) { return (int)(((uint32_t)val * FINE + 32767u) / 65535u); }
static uint16_t from_fine(int k) { return (uint16_t)(((uint32_t)k * 65535u + FINE / 2) / FINE); }   /* to_fine(from_fine(k)) == k */

/* one per-voice knob, 0..its max */
static void set_vpot(inst_t *s, int v, int k, int pot)
{
    switch (k) {
    case K_LO: pot = clampi(pot, 0, 127); tonic_set_pot(&s->tn, v, TN_POT_LOSH, pot); break;
    case K_HI: pot = clampi(pot, 0, 127); tonic_set_pot(&s->tn, v, TN_POT_HISH, pot); break;   /* 127 = open (20 kHz), as the FM-1's knob */
    case K_CHO: pot = clampi(pot, 0, 127); tonic_set_pot(&s->tn, v, TN_POT_CSND, pot); break;
    case K_CHOKE: pot = clampi(pot, 0, 1); s->vp[v][k] = (uint8_t)pot; apply_choke(s); return;
    case K_DUCK: pot = clampi(pot, 0, 1); s->vp[v][k] = (uint8_t)pot; apply_sc(s); return;
    default:
        if (is_fine(k)) {
            uint16_t val = from_fine(clampi(pot, 0, FINE));
            tonic_set(&s->tn, v, k, val);
            s->vp[v][k] = (uint8_t)tonic_val_to_pot(k, val);
            return;
        }
        pot = clampi(pot, 0, tonic_param(v, k)->max);
        tonic_set_pot(&s->tn, v, k, pot);
        break;
    }
    s->vp[v][k] = (uint8_t)pot;
}

/* the exact 16-bit value of a sound parameter (a kit, a saved state); the knob shows its nearest pot */
static void set_v16(inst_t *s, int v, int i, uint16_t val)
{
    tonic_set(&s->tn, v, i, val);
    s->vp[v][i] = (uint8_t)tonic_val_to_pot(i, val);
}

static int gmax(int k)
{
    if (k >= G_MST0) return master_param(k - G_MST0)->max;
    if (k >= G_FX0) return fxbus_param(k - G_FX0)->max;
    return k == G_OUT ? 1 : k == G_SCSRC ? NV - 1 : 127;
}
static int gget(const inst_t *s, int k)
{
    if (k >= G_MST0) return master_get(&s->mst, k - G_MST0);
    if (k >= G_FX0) return fxbus_get(&s->fx, k - G_FX0);
    return s->g[k];
}
static void set_gpot(inst_t *s, int k, int pot)
{
    pot = clampi(pot, 0, gmax(k));
    if (k >= G_MST0) { master_set(&s->mst, k - G_MST0, pot); return; }
    if (k >= G_FX0) { fxbus_set(&s->fx, k - G_FX0, pot); return; }
    s->g[k] = (uint8_t)pot;
    switch (k) {
    case G_LEVEL: s->level = (float)pot * (float)pot / (100.0f * 100.0f); break;   /* 100 = unity, square law */
    case G_PAN: x0x_pan_gains(pot, &s->pl, &s->pr); break;
    case G_REV: s->rev = (float)pot / 127.0f; break;
    case G_DLY: s->dlysend = (float)pot / 127.0f; break;
    case G_CHO: fxbus_set_chorus(&s->fx, pot); break;
    case G_OUT: set_output(s, pot); break;
    case G_SCSRC: case G_SCAMT: apply_sc(s); break;
    }
}

/* the master pots in engine_apply_sound's order: the macros first (they write the pots after them), then
 * the rest. A full set of pots therefore lands exactly as it was saved. */
static void apply_master(inst_t *s, const uint8_t *p)
{
    int i;
    master_set(&s->mst, MST_COMP1, p[MST_COMP1]);
    master_set(&s->mst, MST_FTYPE, p[MST_FTYPE]);
    master_set(&s->mst, MST_DJF, p[MST_DJF]);
    master_set(&s->mst, MST_LOCUT, p[MST_LOCUT]);
    for (i = 0; i < MST_COMP1; i++)
        master_set(&s->mst, i, p[i]);
}

/* engine_fx_defaults: the factory FX and master (and the kit's reverb / delay sends at 0) */
static void fx_defaults(inst_t *s)
{
    uint8_t m[MST_NPARAMS];
    int i;
    for (i = 0; i < FX_NPARAMS; i++)
        fxbus_set(&s->fx, i, fxbus_param(i)->def);
    fxbus_set(&s->fx, FX_DL_TYPE, 1);              /* tape delay */
    for (i = 0; i < MST_NPARAMS; i++)
        m[i] = (uint8_t)master_param(i)->def;
    m[MST_RATIO] = 4;                              /* 4:1, threshold 0 dB: nothing compressed until turned down */
    m[MST_THRESH] = 127;
    m[MST_MAKEUP] = 0;
    m[MST_ATTACK] = 105;
    m[MST_RELEASE] = 63;
    m[MST_PUMP] = 0;
    m[MST_COMP1] = 1;
    m[MST_DJF] = 0;                                /* engine_apply_sound: the one-knob filter open */
    apply_master(s, m);
    set_gpot(s, G_REV, 0);
    set_gpot(s, G_DLY, 0);
}

/* ----------------------------------------------------------------- kits --- */
static uint32_t rd16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

/* project_preset_unpack's sound half: the 8 voices (and their choke / duck flags), the trailer's FX,
 * master, sends, cuts, chorus and sidechain, or the factory FX when there is no trailer. The kit level and
 * pan and the output stay (FM-1: "Settings, MIX ... stay"). */
static void kit_set(inst_t *s, const uint8_t *voices, const uint8_t *f, int ver)
{
    int v, j;
    for (v = 0; v < NV; v++) {
        const uint8_t *o = voices + 44 * v;
        for (j = 0; j < TN_NPARAMS; j++)
            set_v16(s, v, j, (uint16_t)rd16(o + 2 * j));
        set_vpot(s, v, K_PAN, o[42] > 127 ? 127 : o[42]);
        s->vp[v][K_CHOKE] = o[43] & 1u;
        s->vp[v][K_DUCK] = (o[43] >> 1) & 1u;
        set_vpot(s, v, K_REV, ver >= 2 ? f[80 + v] : 0);
        set_vpot(s, v, K_DLY, ver >= 2 ? f[88 + v] : 0);
        set_vpot(s, v, K_LO, ver >= 3 ? f[96 + v] : 0);
        set_vpot(s, v, K_HI, ver >= 3 ? 127 - (f[104 + v] > 127 ? 127 : f[104 + v]) : 127);   /* stored as the cut */
        set_vpot(s, v, K_CHO, ver >= 4 ? f[113 + v] : 0);
    }
    if (f) {
        uint8_t m[MST_NPARAMS];
        for (j = 0; j < FX_NPARAMS; j++)
            fxbus_set(&s->fx, j, f[4 + j]);
        for (j = 0; j < MST_NPARAMS; j++)
            m[j] = f[52 + j];
        m[MST_DJF] = 0;
        apply_master(s, m);
        set_gpot(s, G_REV, f[76]);
        set_gpot(s, G_DLY, f[77]);
        s->g[G_SCAMT] = (uint8_t)(f[78] > 127 ? 127 : f[78]);
        s->g[G_SCSRC] = (uint8_t)(f[79] & 7u);
    } else {
        fx_defaults(s);
        s->g[G_SCAMT] = 0;
        s->g[G_SCSRC] = 0;
    }
    set_gpot(s, G_CHO, ver >= 4 ? f[112] : 0);
    apply_choke(s);
    apply_sc(s);
}

static void kit_apply(inst_t *s, int k)
{
    s->kit = k;
    s->kpath[0] = s->kname[0] = 0;
    s->gen++;                             /* a load still in flight is now stale */
    if (s->kstat == KS_LOADING)
        s->kstat = KS_OK;
    kit_set(s, TONIC_KITS[k].voices, TONIC_KITS[k].trailer, TONIC_KITS[k].trailer_ver);
}

/* ------------------------------------------------------------- Load Kit --- */
/* The loader thread: waits for a path, reads and parses the file (kitfile.c), publishes the 8 voice records.
 * It never touches the instance; the audio thread applies a result only if it answers the latest request. */
static void *loader_main(void *p)
{
    loader_t *ld = p;
    uint32_t done = 0;
    /* where Load Kit opens, made the first time on a device (writable by the web manager's uploads) */
    if (!access("/data/UserData/UserLibrary", F_OK) && !mkdir(KIT_DIR, 0777))
        chmod(KIT_DIR, 0777);
    for (;;) {
        char path[KF_PATH], name[KF_NAME];
        uint8_t v[KF_VOICES];
        uint32_t seq, gen, r;
        int err;
        if (sem_wait(&ld->go))
            continue;                          /* EINTR */
        if (__atomic_load_n(&ld->quit, __ATOMIC_ACQUIRE))
            break;
        for (;;) {                             /* the latest request, read whole */
            seq = __atomic_load_n(&ld->req_seq, __ATOMIC_ACQUIRE);
            if (!(seq & 1)) {
                memcpy(path, ld->req, sizeof path);
                gen = ld->req_gen;
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                if (__atomic_load_n(&ld->req_seq, __ATOMIC_RELAXED) == seq)
                    break;
            }
            sched_yield();
        }
        if (seq == done)
            continue;                          /* posted twice, asked once */
        done = seq;
        path[KF_PATH - 1] = 0;
        memset(v, 0, sizeof v);
        name[0] = 0;
        err = kitfile_load(path, v, name);
        r = ld->res_seq;
        __atomic_store_n(&ld->res_seq, r + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        ld->res_gen = gen;
        ld->res_err = err;
        memcpy(ld->res_v, v, sizeof v);
        memcpy(ld->res_name, name, sizeof name);
        memcpy(ld->res_path, path, sizeof path);
        __atomic_store_n(&ld->res_seq, r + 2, __ATOMIC_RELEASE);
    }
    return NULL;
}

static loader_t *loader_start(void)
{
    loader_t *ld = calloc(1, sizeof *ld);
    pthread_attr_t a;
    struct sched_param sp = {0};
    if (!ld || sem_init(&ld->go, 0, 0)) {
        free(ld);
        return NULL;
    }
    /* never the caller's priority: an entry point can run at the audio callback's FIFO 70 */
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_OTHER);
    pthread_attr_setschedparam(&a, &sp);
    ld->running = !pthread_create(&ld->th, &a, loader_main, ld);
    pthread_attr_destroy(&a);
    if (!ld->running) {
        sem_destroy(&ld->go);
        free(ld);
        return NULL;
    }
    return ld;
}

static void loader_stop(loader_t *ld)
{
    if (!ld)
        return;
    __atomic_store_n(&ld->quit, 1, __ATOMIC_RELEASE);
    sem_post(&ld->go);
    pthread_join(ld->th, NULL);
    sem_destroy(&ld->go);
    free(ld);
}

/* audio thread: ask for a file (a newer request makes every older one stale) */
static void kit_request(inst_t *s, const char *path)
{
    loader_t *ld = s->ld;
    uint32_t q;
    snprintf(s->want, KF_PATH, "%s", path);
    s->gen++;
    if (!ld) {
        s->kstat = KS_ERROR;
        return;
    }
    q = ld->req_seq;
    __atomic_store_n(&ld->req_seq, q + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    memcpy(ld->req, s->want, KF_PATH);
    ld->req_gen = s->gen;
    __atomic_store_n(&ld->req_seq, q + 2, __ATOMIC_RELEASE);
    s->kstat = KS_LOADING;
    sem_post(&ld->go);
}

/* audio thread, from every entry point: take a finished load if it answers the latest request. An imported
 * kit is a kit without a trailer: the factory FX and master, as the FM-1 plays a packed .mtpreset. */
static void kit_poll(inst_t *s)
{
    loader_t *ld = s->ld;
    uint8_t v[KF_VOICES];
    char name[KF_NAME], path[KF_PATH];
    uint32_t q, gen;
    int err;
    if (!ld || s->kstat != KS_LOADING)
        return;
    q = __atomic_load_n(&ld->res_seq, __ATOMIC_ACQUIRE);
    if ((q & 1) || q == s->res_seen)
        return;
    gen = ld->res_gen;
    err = ld->res_err;
    memcpy(v, ld->res_v, sizeof v);
    memcpy(name, ld->res_name, sizeof name);
    memcpy(path, ld->res_path, sizeof path);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&ld->res_seq, __ATOMIC_RELAXED) != q)
        return;                                /* being rewritten: next time */
    s->res_seen = q;
    if (gen != s->gen)
        return;                                /* an older request's answer */
    if (err) {
        s->kstat = KS_ERROR;
        return;
    }
    kit_set(s, v, NULL, 0);
    name[KF_NAME - 1] = path[KF_PATH - 1] = 0;
    memcpy(s->kname, name, KF_NAME);
    memcpy(s->kpath, path, KF_PATH);
    s->kstat = KS_OK;
}

/* what the Load Kit cell holds: the file loading, else the file loaded ("" = a factory kit) */
static const char *kit_file(const inst_t *s) { return s->kstat == KS_LOADING ? s->want : s->kpath; }

/* ------------------------------------------------------------ lifecycle --- */
static void *create_instance(const char *dir, const char *defaults)
{
    inst_t *s = calloc(1, sizeof *s);   /* create runs on the slot loader (SCHED_OTHER): allocating is allowed */
    int i;
    (void)dir; (void)defaults;
    if (!s)
        return NULL;
    memset(s, 0, sizeof *s);           /* touch every page now, not on the audio thread's first block */
    s->dly = calloc(DLY_LEN, sizeof(int16_t));
    if (!s->dly) {
        free(s);
        return NULL;
    }
    tonic_init(&s->tn, 44100);
    fxbus_init(&s->fx, s->dly, DLY_LEN);
    master_init(&s->mst);
    for (i = 0; i < GL_N; i++)
        s->gl[i].cur = -1.0f;              /* unset: the first block takes its target at once */
    set_gpot(s, G_LEVEL, 100);
    set_gpot(s, G_PAN, 64);
    set_output(s, 0);
    kit_apply(s, 0);
    s->ld = loader_start();             /* NULL: no Load Kit (a load then reports an error), the rest works */
    return s;
}

static void destroy_instance(void *p)
{
    inst_t *s = p;
    if (!s)
        return;
    loader_stop(s->ld);
    free(s->dly);
    free(s);
}

/* ----------------------------------------------------------------- MIDI --- */
static void focus(inst_t *s, int v)
{
    s->focused = v;
    s->hits++;
}

/* engine.c s_drum for the Tonic kit: vel 0..1, 1 = accent; a normal step is ACCENT_Q7 / 127 */
static void drum(inst_t *s, int v, float vel)
{
    int tv = vel >= 0.999f ? TN_VEL_ACCENT : (int)(vel * 127.0f * ((float)TN_VEL_NORMAL / 88.0f) + 0.5f);
    if (v == 0)
        master_key(&s->mst, 0, vel);   /* the BD keys the master PUMP */
    tonic_trigger_note(&s->tn, v, tv, 0);
}

/* ---- the MIDI In page: what reached the module, before anything here decides to ignore it. Note-offs and
 * aftertouch are left out of the second row (pads send pressure all the time), and so are clock and the other
 * one-byte real-time messages. */
enum { M_NONE, M_CC, M_PROG, M_CHPRES, M_BEND, M_SYS };
static void monitor(inst_t *s, const uint8_t *msg, int len)
{
    int st = msg[0] & 0xF0, d1 = len > 1 ? msg[1] & 0x7F : 0, d2 = len > 2 ? msg[2] & 0x7F : 0, type;
    if (msg[0] >= 0xF8 || st == 0x80 || st == 0xA0)
        return;
    if (st == 0x90) {
        if (len < 3 || d2 == 0)
            return;                    /* a note-off */
        s->in_ch = (msg[0] & 0x0F) + 1;
        s->in_note = d1;
        s->in_vel = d2;
        s->in_count = (s->in_count + 1) % 1000;
        return;
    }
    type = st == 0xB0 ? M_CC : st == 0xC0 ? M_PROG : st == 0xD0 ? M_CHPRES : st == 0xE0 ? M_BEND : M_SYS;
    if (type == M_SYS)
        d1 = msg[0], d2 = len > 1 ? msg[1] & 0x7F : 0;    /* the status byte, then the first data byte */
    s->msg_type = type;
    s->msg_ch = type == M_SYS ? 0 : (msg[0] & 0x0F) + 1;
    s->msg_d1 = type == M_SYS ? d1 & 0x7F : d1;
    s->msg_d2 = d2;
}

static void on_midi(void *p, const uint8_t *msg, int len, int source)
{
    inst_t *s = p;
    int st, n, v;
    (void)source;
    if (len < 1)
        return;
    kit_poll(s);                               /* a hit right after a load plays the new kit */
    monitor(s, msg, len);
    if (len < 3)
        return;
    st = msg[0] & 0xF0;
    if (st == 0xB0 && (msg[1] == 120 || msg[1] == 123)) {   /* all sound / all notes off */
        tonic_kill_all(&s->tn);
        return;
    }
    if (st != 0x90 || msg[2] == 0)     /* one-shot drums: note-offs mean nothing */
        return;
    n = msg[1];
    if (n >= NOTE_NORMAL && n < NOTE_NORMAL + NV) {
        v = n - NOTE_NORMAL;
        drum(s, v, (float)msg[2] / 127.0f * ((float)ACCENT_Q7 / 127.0f));   /* full press = the FM-1's normal step */
    } else if (n >= NOTE_ACCENT && n < NOTE_ACCENT + NV) {
        v = n - NOTE_ACCENT;
        drum(s, v, 1.0f);
    } else
        v = -1;                        /* a pad with no drum on it: it still answers a vouch (see resolve_press) */
    s->hist[s->nhist % NHIST].at = s->blk + 1;
    s->hist[s->nhist % NHIST].v = (int8_t)v;
    s->nhist++;
}

/* A finger on a pad moves the focus (child_press_param). The vouch says a finger hit SOME pad, never which, and
 * reaches us a few ms before or after that pad's note. While a pattern plays, sequenced notes land inside the
 * same window, and they are the same bytes as the finger's (Schwung docs/MODULES.md, "Live presses"). Taking the
 * first note in the window is what made the focus jump to a sequenced drum mid-tweak. So a vouch is resolved
 * once its window has closed, against every note-on inside it, and moves the focus only when they all name one
 * drum. Two different drums (the finger's and the sequencer's, or two fingers) is a guess: the focus stays. A
 * sequenced hit on the drum you pressed agrees with it, and moves you there as asked. */
static void resolve_press(inst_t *s)
{
    uint32_t lo = s->press_from > PRESS_WINDOW ? s->press_from - PRESS_WINDOW : 1, hi = s->press_to + PRESS_WINDOW;
    uint32_t i, n = s->nhist < NHIST ? s->nhist : NHIST;
    int v = -2;                        /* -2 = no note yet */
    s->press_from = s->press_to = 0;
    for (i = 1; i <= n; i++) {
        uint32_t at = s->hist[(s->nhist - i) % NHIST].at;
        int hv = s->hist[(s->nhist - i) % NHIST].v;
        if (at > hi)
            continue;
        if (at < lo)
            break;                     /* newest first: the rest are older still */
        if (i == NHIST)
            return;                    /* the window holds more notes than we kept: too busy to tell */
        if (v != -2 && hv != v)
            return;                    /* two different pads: ambiguous */
        v = hv;
    }
    if (v >= 0)
        focus(s, v);
}

/* --------------------------------------------------------------- params --- */
/* "t3_pitch" -> voice 2; "pitch" -> the focused voice. A kit-wide key may come with a voice prefix too
 * (the grid templates a child level's keys); it is the same knob either way. */
/* a kit-wide key may arrive with the rack's "tN_" in front */
static const char *unrack(const char *key)
{
    return key[0] == 't' && key[1] >= '1' && key[1] <= '8' && key[2] == '_' ? key + 3 : key;
}

static int parse_key(const inst_t *s, const char *key, int *v, int *k, int *kit)
{
    int i;
    *v = s->focused;
    if (key[0] == 't' && key[1] >= '1' && key[1] <= '8' && key[2] == '_') {
        *v = key[1] - '1';
        key += 3;
    }
    for (i = 0; i < NVK; i++)
        if (!strcmp(key, VKEY[i])) { *k = i; *kit = 0; return 1; }
    for (i = 0; i < NGK; i++)
        if (!strcmp(key, GKEY[i])) { *k = i; *kit = 1; return 1; }
    return 0;
}

static int hexv(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int rdhex(const char **x, int nd)
{
    int r = 0;
    while (nd--) {
        int h = hexv(*(*x)++);
        if (h < 0)
            return -1;
        r = r << 4 | h;
    }
    return r;
}

/* state: "TN2:" kit, then per voice 21 x u16 (exact) + 8 x u8 knobs, then the 8 kit knobs, the 16 FX and
 * the 16 master pots, all hex. Validated whole before anything is applied. An imported kit appends "N" and its
 * name, "P" and its file, both hex: a reader that predates them stops at the fixed part and plays the sound. */
/* hex pairs into a string, up to n - 1 bytes or the first non-pair */
static const char *rdstr(const char *x, char *d, int n)
{
    int o = 0, a, b;
    while ((a = hexv(x[0])) >= 0 && (b = hexv(x[1])) >= 0) {
        if (o < n - 1)
            d[o++] = (char)(a << 4 | b);
        x += 2;
    }
    d[o] = 0;
    return x;
}

#define STATE_LEN (4 + 2 + NV * (TN_NPARAMS * 4 + (NVK - TN_NPARAMS) * 2) + NGK * 2)
static void set_state(inst_t *s, const char *x)
{
    uint16_t w[NV][TN_NPARAMS];
    uint8_t vb[NV][NVK - TN_NPARAMS], gb[NGK];
    int v, i, kit;
    if (strncmp(x, STATE_TAG, 4) || strlen(x) < STATE_LEN)
        return;
    x += 4;
    if ((kit = rdhex(&x, 2)) < 0)
        return;
    for (v = 0; v < NV; v++) {
        for (i = 0; i < TN_NPARAMS; i++) {
            int a = rdhex(&x, 4);
            if (a < 0)
                return;
            w[v][i] = (uint16_t)a;
        }
        for (i = 0; i < NVK - TN_NPARAMS; i++) {
            int a = rdhex(&x, 2);
            if (a < 0)
                return;
            vb[v][i] = (uint8_t)a;
        }
    }
    for (i = 0; i < NGK; i++) {
        int a = rdhex(&x, 2);
        if (a < 0)
            return;
        gb[i] = (uint8_t)a;
    }
    s->kit = kit < TONIC_NKITS ? kit : 0;
    for (v = 0; v < NV; v++) {
        for (i = 0; i < TN_NPARAMS; i++)
            set_v16(s, v, i, w[v][i]);
        for (i = TN_NPARAMS; i < NVK; i++)
            set_vpot(s, v, i, vb[v][i - TN_NPARAMS]);
    }
    for (i = 0; i < G_MST0; i++)
        set_gpot(s, i, gb[i]);
    apply_master(s, gb + G_MST0);
    s->kname[0] = s->kpath[0] = 0;
    if (*x == 'N')
        x = rdstr(x + 1, s->kname, KF_NAME);
    if (*x == 'P')
        x = rdstr(x + 1, s->kpath, KF_PATH);
    s->gen++;                                  /* this sound replaces whatever was loading */
    s->kstat = KS_OK;
}

static int get_state(const inst_t *s, char *buf, int n)
{
    int v, i, o;
    const char *c;
    if (n <= STATE_LEN + (s->kpath[0] ? 2 + 2 * (int)(strlen(s->kname) + strlen(s->kpath)) : 0))
        return -1;
    o = snprintf(buf, n, STATE_TAG "%02x", s->kit);
    for (v = 0; v < NV; v++) {
        for (i = 0; i < TN_NPARAMS; i++)
            o += snprintf(buf + o, n - o, "%04x", s->tn.p[v][i]);
        for (i = TN_NPARAMS; i < NVK; i++)
            o += snprintf(buf + o, n - o, "%02x", s->vp[v][i]);
    }
    for (i = 0; i < NGK; i++)
        o += snprintf(buf + o, n - o, "%02x", gget(s, i));
    if (s->kpath[0]) {
        buf[o++] = 'N';
        for (c = s->kname; *c; c++)
            o += snprintf(buf + o, n - o, "%02x", (unsigned char)*c);
        buf[o++] = 'P';
        for (c = s->kpath; *c; c++)
            o += snprintf(buf + o, n - o, "%02x", (unsigned char)*c);
        buf[o] = 0;
    }
    return o;
}

/* Load Kit, as Schwung's file browser drives it (live preview: every highlighted file is set as it is passed;
 * Back sets the value it opened with again, a click sets the chosen one). Its hooks bracket the visit:
 *   kitbrowse=open    keep the sound as it is now
 *   kitfile=<file>    load it; the file the browser opened on (or "") brings the kept sound back, unloaded
 *   kitbrowse=commit  the chosen kit stays (a load still running finishes)
 *   kitbrowse=cancel  the kept sound comes back
 * so passing over ten kits and pressing Back leaves every knob as it was, whichever of Back's two writes comes
 * first. The file already playing (or loading) is never loaded again; with no visit open (a knob-grid door)
 * any other file simply loads. */
static void kit_browse(inst_t *s, const char *op)
{
    if (!strcmp(op, "open")) {
        if (get_state(s, s->snap, sizeof s->snap) > 0) {
            snprintf(s->snap_path, KF_PATH, "%s", kit_file(s));
            s->snap_on = 1;
        }
    } else if (!strcmp(op, "commit")) {
        s->snap_on = 0;
    } else if (!strcmp(op, "cancel") && s->snap_on) {
        set_state(s, s->snap);
        s->snap_on = 0;
    }
}

static void kit_file_set(inst_t *s, const char *path)
{
    if (s->snap_on && (!path[0] || !strcmp(path, s->snap_path))) {
        set_state(s, s->snap);                 /* back on the kit it opened with: the sound from then */
        return;
    }
    if (!path[0] || strlen(path) >= KF_PATH || !strcmp(path, kit_file(s)))
        return;                                /* the kit playing or on its way (a commit's own write, say) */
    kit_request(s, path);
}

/* Real units. Schwung's formatter (param_format.mjs) prints a unit only when the value IS that unit on a straight
 * line, so the knobs whose engine law is a straight line in a unit carry their value in it: the knob's positions
 * (FINE for the sound knobs, 0..127 for the pots) spread evenly over lo..hi. An int unit (the percentages of a
 * 0..127 pot) is rounded: 100 values over 127 positions, so each value reads back as itself (|err| < 0.4).
 * The curved ones (pitch, the attacks and decays, the filter and EQ frequencies, Q, the levels) stay positions:
 * Schwung has no way to show a value on a curve. Laws: po32_synth.c (libpo32_patch_import.c is the inverse, in
 * Microtonic's own units), fxbus.c fx_p, master.c. */
typedef struct { const char *unit, *fmt; float lo, hi; int integer; } unit_t;
static const unit_t U_ST = {"st", "%.1f", -96.0f, 96.0f, 0};          /* ModAmt: (u - 0.5) * 192 semitones */
static const unit_t U_EQDB = {"dB", "%.1f", -40.0f, 40.0f, 0};        /* EQGain: (u - 0.5) * 80 dB */
static const unit_t U_PCT = {"%", 0, 0.0f, 100.0f, 0};                /* DistAmt, the Osc/Noise mix */
static const unit_t U_VEL = {"%", 0, 0.0f, 200.0f, 0};                /* the velocity amounts: Microtonic's 0..200 % */
static const unit_t U_POT = {"%", 0, 0.0f, 100.0f, 1};                /* a send, a tone, a mix: pot / 127 */
static const unit_t U_LVL = {"%", 0, 0.0f, 120.0f, 1};                /* reverb / delay return: 0 .. 1.2 */
static const unit_t U_FDBK = {"%", 0, 0.0f, 85.0f, 1};                /* delay feedback: 0 .. 0.85 */
static const unit_t U_THR = {"dB", "%.1f", -48.0f, 0.0f, 0};          /* master threshold */
static const unit_t U_GAIN = {"dB", "%.1f", 0.0f, 24.0f, 0};          /* makeup, pump depth */
static const unit_t *const VUNIT[NVK] = {
    [TNP_MODAMT] = &U_ST, [TNP_MIX] = &U_PCT, [TNP_DIST] = &U_PCT, [TNP_EQGAIN] = &U_EQDB,
    [TNP_OSCVEL] = &U_VEL, [TNP_NVEL] = &U_VEL, [TNP_MODVEL] = &U_VEL,
    [K_REV] = &U_POT, [K_DLY] = &U_POT, [K_CHO] = &U_POT};
static const unit_t *const GUNIT[NGK] = {
    [G_REV] = &U_POT, [G_DLY] = &U_POT, [G_CHO] = &U_POT,
    [G_FX0 + FX_VOLUME] = &U_POT, [G_FX0 + FX_COMP] = &U_POT, [G_FX0 + FX_RV_TONE] = &U_POT,
    [G_FX0 + FX_RV_LEVEL] = &U_LVL, [G_FX0 + FX_DL_FDBK] = &U_FDBK, [G_FX0 + FX_DL_TONE] = &U_POT,
    [G_FX0 + FX_DL_LEVEL] = &U_LVL, [G_FX0 + FX_DL_WEAR] = &U_POT,
    [G_MST0 + MST_THRESH] = &U_THR, [G_MST0 + MST_MAKEUP] = &U_GAIN, [G_MST0 + MST_MIX] = &U_POT,
    [G_MST0 + MST_PUMP] = &U_GAIN};
static const unit_t *unit_of(int k, int kit) { return kit ? GUNIT[k] : VUNIT[k]; }
static int unit_positions(int k, int kit) { return !kit && is_fine(k) ? FINE : 127; }

/* a knob position in its unit, and back (clamped to the positions) */
static float unit_value(const unit_t *u, int pos, int npos)
{
    float x = u->lo + (u->hi - u->lo) * (float)pos / (float)npos;
    return u->integer ? (float)(int)(x + (x < 0.0f ? -0.5f : 0.5f)) : x;
}
static int unit_pos(const unit_t *u, const char *val, int npos)
{
    float x = (float)((strtod(val, 0) - u->lo) * npos / (u->hi - u->lo));
    return clampi((int)(x + (x < 0.0f ? -0.5f : 0.5f)), 0, npos);
}
static int unit_print(char *b, int n, const unit_t *u, int pos, int npos)
{
    float x = unit_value(u, pos, npos);
    return u->integer ? snprintf(b, n, "%d", (int)x) : snprintf(b, n, "%.4f", x);
}

static void set_param(void *p, const char *key, const char *val)
{
    inst_t *s = p;
    int v, k, kit;
    kit_poll(s);
    if (!strcmp(key, "state")) { set_state(s, val); return; }
    if (!strcmp(unrack(key), "kitfile")) { kit_file_set(s, val); return; }
    if (!strcmp(unrack(key), "kitbrowse")) { kit_browse(s, val); return; }
    if (!strcmp(key, "preset")) {
        k = atoi(val);
        if (k >= 0 && k < TONIC_NKITS)
            kit_apply(s, k);
        return;
    }
    if (!strcmp(key, "preset_name")) {      /* a factory kit by name (chain patches name presets) */
        for (k = 0; k < TONIC_NKITS; k++)
            if (!strcmp(val, TONIC_KITS[k].name)) { kit_apply(s, k); return; }
        return;
    }
    if (!strcmp(key, "focused_voice")) {
        v = atoi(val) - 1;
        if (v >= 0 && v < NV)
            s->focused = v;
        return;
    }
    if (!strcmp(key, "pad_press")) {        /* a finger hit a pad: resolve_press, once the window closes */
        s->press_to = s->blk + 1;
        if (!s->press_from)
            s->press_from = s->press_to;
        return;
    }
    if (parse_key(s, key, &v, &k, &kit)) {   /* enums arrive as their option index, a unit knob in its unit */
        const unit_t *u = unit_of(k, kit);
        int pos = u ? unit_pos(u, val, unit_positions(k, kit)) : atoi(val);
        if (kit)
            set_gpot(s, k, pos);
        else
            set_vpot(s, v, k, pos);
    }
}

/* ---------------------------------------------------------------- UI --- */
/* The rack is root: 8 voices on notes 36..43, the per-drum pages after it, then the kit-wide pages. Each
 * graphic's knobs sit together in one row of four, and no graphic is split across pages. Load Kit has a page of
 * its own, first after the drum's: its file is kit-wide, so its key is not templated per drum.
 * One layout everywhere, so a knob is in the same slot on every page that has it:
 *   an envelope (attack/decay, or attack/release) is the right half of a row, always drawn as its curve;
 *   a filter (mode, cutoff, resonance) is the left three slots of a row;
 *   Level and Pan are slots 7-8; the Rev, Delay and Chorus sends 1-3;
 *   on the FX pages HPF is 2, Tone 3 and Level 4; a Low Cut is 4.
 * Main repeats Osc's top row and Tone's bottom row (Mix as on Noise). */
static int emit_monitor(char *b, int n, int first);
static int emit_hierarchy(char *b, int n)
{
    int o = snprintf(b, n,
        "{\"pad_layout\":\"drums\",\"levels\":{"
        "\"root\":{\"name\":\"Tonic\",\"list_param\":\"preset\",\"count_param\":\"preset_count\",\"name_param\":\"preset_name\","
        "\"child_count\":8,\"child_label\":\"Drum\",\"child_key_template\":\"t{index}_{key}\",\"child_index_base\":1,"
        "\"child_index_param\":\"focused_voice\",\"child_press_param\":\"pad_press\",\"child_note_base\":36,"
        "\"child_names\":[\"BD\",\"SD\",\"CH\",\"OH\",\"CP\",\"HT\",\"LT\",\"RS\"],"
        "\"child_key_overrides\":{\"kitfile\":\"kitfile\"},"
        "\"params\":[{\"level\":\"load\",\"label\":\"Load Kit\"},{\"level\":\"osc\",\"label\":\"Osc\"},{\"level\":\"noise\",\"label\":\"Noise\"},"
        "{\"level\":\"tone\",\"label\":\"Tone\"},{\"level\":\"sends\",\"label\":\"Sends\"},"
        "{\"level\":\"kit\",\"label\":\"Kit\"},{\"level\":\"reverb\",\"label\":\"Reverb\"},{\"level\":\"delay\",\"label\":\"Delay\"},"
        "{\"level\":\"drive\",\"label\":\"Drive\"},{\"level\":\"comp\",\"label\":\"Comp\"},{\"level\":\"filter\",\"label\":\"Filter\"},"
        "{\"level\":\"midi\",\"label\":\"MIDI In\"}],"
        "\"knobs\":[\"wave\",\"pitch\",\"oatk\",\"odcy\",\"mix\",\"dist\",\"level\",\"pan\"]},"
        "\"load\":{\"name\":\"Load Kit\",\"knobs\":[\"kitfile\"]},"
        "\"osc\":{\"name\":\"Osc\",\"knobs\":[\"wave\",\"pitch\",\"oatk\",\"odcy\",\"mmode\",\"mrate\",\"mamt\",\"velmod\"]},"
        "\"noise\":{\"name\":\"Noise\",\"knobs\":[\"nfmode\",\"nffreq\",\"nfq\",\"velns\",\"mix\",\"nemode\",\"neatk\",\"nedcy\"]},"
        "\"tone\":{\"name\":\"Tone\",\"knobs\":[\"eqfreq\",\"eqgain\",\"hicut\",\"locut\",\"velosc\",\"dist\",\"level\",\"pan\"]},"
        "\"sends\":{\"name\":\"Sends\",\"knobs\":[\"rev\",\"dly\",\"cho\",\"choke\",\"duck\"]},"
        "\"kit\":{\"name\":\"Kit\",\"knobs\":[\"krev\",\"kdly\",\"kcho\",\"output\",\"scsrc\",\"scamt\",\"klevel\",\"kpan\"]},"
        "\"reverb\":{\"name\":\"Reverb\",\"knobs\":[\"rvdecay\",\"rvhpf\",\"rvtone\",\"rvlevel\"]},"
        "\"delay\":{\"name\":\"Delay\",\"knobs\":[\"dltime\",\"dlhpf\",\"dltone\",\"dllevel\",\"dlfdbk\",\"dltype\",\"dlwear\",\"dlping\"]},"
        "\"drive\":{\"name\":\"Drive\",\"knobs\":[\"fxdist\",\"drive\",\"glue\",\"vol\"]},"
        "\"comp\":{\"name\":\"Comp\",\"knobs\":[\"thresh\",\"ratio\",\"attack\",\"release\",\"makeup\",\"cmix\",\"pump\",\"limit\"]},"
        "\"filter\":{\"name\":\"Filter\",\"knobs\":[\"fmode\",\"cutoff\",\"reso\",\"mlocut\",\"djf\",\"ftype\"]},"
        "\"midi\":{\"name\":\"MIDI In\",\"knobs\":[\"inch\",\"innote\",\"invel\",\"incount\",\"msgtype\",\"msgch\",\"msgd1\",\"msgd2\"],"
        "\"params\":[");
    if (o < n)
        o += emit_monitor(b + o, n - o, 1);
    if (o < n)
        o += snprintf(b + o, n - o, "]}}}");
    return o;
}

/* the MIDI In readouts' definitions, comma-separated (first: no leading comma). They are served twice, in
 * chain_params and inline on their page: an inline definition is what makes Schwung's chain host read
 * chain_params with its brace-aware parser, the one that skips the Load Kit file browser (a filepath is no
 * knob) and its hooks; the flat legacy scan it falls back to otherwise would type the file a float knob and
 * each hook a parameter of its own. */
static int emit_monitor(char *b, int n, int first)
{
    static const char *const nm[NMK][2] = {{"Last Note Ch", "Ch"}, {"Last Note Number", "Note"}, {"Last Velocity", "Vel"},
                                           {"Notes Received", "Notes"}, {"Last Message", "Msg"}, {"Message Ch", "Ch"},
                                           {"Message Data 1", "D1"}, {"Message Data 2", "D2"}};
    static const int mx[NMK] = {16, 127, 127, 999, 0, 16, 127, 127};
    int i, o = 0;
    for (i = 0; i < NMK && o < n; i++) {
        o += snprintf(b + o, n - o, "%s{\"key\":\"%s\",\"name\":\"%s\",\"short_name\":\"%s\",", first && !i ? "" : ",",
                      MKEY[i], nm[i][0], nm[i][1]);
        if (o < n && i == MK_TYPE)
            o += snprintf(b + o, n - o, "\"type\":\"enum\",\"options\":[\"-\",\"CC\",\"Prog\",\"ChPres\",\"Bend\",\"Sys\"]");
        else if (o < n)
            o += snprintf(b + o, n - o, "\"type\":\"int\",\"min\":0,\"max\":%d,\"step\":1", mx[i]);
        if (o < n)
            o += snprintf(b + o, n - o, ",\"default\":0,\"access\":\"read\",\"display\":\"big\"}");
    }
    return o;
}

typedef struct { const char *name, *sn, *viz; const char *const *opt; int nopt; } meta_t;
static const char *const O_WAVE[] = {"Sine", "Tri", "Saw"}, *const O_MOD[] = {"Decay", "Sine", "Rand"},
                         *const O_NFIL[] = {"LP", "BP", "HP"}, *const O_NENV[] = {"Exp", "Lin", "Clap"},
                         *const O_OFFON[] = {"Off", "On"}, *const O_VOICE[] = {"BD", "SD", "CH", "OH", "CP", "HT", "LT", "RS"},
                         *const O_OUT[] = {"Normal", "Loud"},
                         *const O_DIST[] = {"Off", "Diode", "Clip", "Sat", "BFZ", "PDist", "Fold", "Crush"},
                         *const O_DIV[] = {"1/32", "1/16T", "1/16", "1/8T", "1/16.", "1/8", "1/4T", "1/8.", "1/4", "1/2T", "1/4.", "1/2", "1/2."},
                         *const O_DTYPE[] = {"Digi", "Tape"},
                         *const O_RATIO[] = {"1:1", "1.5:1", "2:1", "3:1", "4:1", "6:1", "8:1", "12:1", "20:1", "Inf"},
                         *const O_SRC[] = {"Tonic", "808", "Both"}, *const O_FMODE[] = {"Off", "LP", "BP", "HP"},
                         *const O_FTYPE[] = {"HPF", "BP", "LPF"};
#define E(a) a, (int)(sizeof a / sizeof a[0])
static const meta_t VMETA[NVK] = {
    {"Wave", "Wave", "{\"kind\":\"waveform\"}", E(O_WAVE)},
    {"Pitch", "Pitch", 0, 0, 0},
    {"Osc Attack", "Atk", "{\"group\":\"oenv\",\"role\":\"attack\"}", 0, 0},
    {"Osc Decay", "Decay", "{\"group\":\"oenv\",\"role\":\"decay\"}", 0, 0},
    {"Mod Mode", "Mod", 0, E(O_MOD)},
    {"Mod Rate", "Rate", 0, 0, 0},
    {"Mod Amount", "Bend", 0, 0, 0},
    {"Noise Filter", "NFilt", "{\"group\":\"nfil\",\"role\":\"mode\"}", E(O_NFIL)},
    {"Noise Freq", "NFreq", "{\"group\":\"nfil\",\"role\":\"cutoff\"}", 0, 0},
    {"Noise Q", "NQ", "{\"group\":\"nfil\",\"role\":\"resonance\"}", 0, 0},
    {"Noise Env", "NEnv", "{\"group\":\"nenv\",\"role\":\"mode\",\"span\":false}", E(O_NENV)},
    {"Noise Attack", "NAtk", "{\"group\":\"nenv\",\"role\":\"attack\"}", 0, 0},
    {"Noise Decay", "NDcy", "{\"group\":\"nenv\",\"role\":\"decay\"}", 0, 0},
    {"Noise Mix", "Mix", 0, 0, 0},
    {"Distortion", "Dist", 0, 0, 0},
    {"EQ Freq", "EQ Hz", 0, 0, 0},
    {"EQ Gain", "EQ dB", 0, 0, 0},
    {"Level", "Level", "{\"kind\":\"fader\"}", 0, 0},
    {"Osc Velocity", "VOsc", 0, 0, 0},
    {"Noise Velocity", "VNse", 0, 0, 0},
    {"Mod Velocity", "VMod", 0, 0, 0},
    {"Pan", "Pan", 0, 0, 0},
    {"Reverb Send", "Rev", 0, 0, 0},
    {"Delay Send", "Delay", 0, 0, 0},
    {"Low Cut", "LoCut", 0, 0, 0},
    {"High Cut", "HiCut", 0, 0, 0},
    {"Chorus Send", "Chor", 0, 0, 0},
    {"Choke Group", "Choke", 0, E(O_OFFON)},
    {"Ducked by SC", "Duck", 0, E(O_OFFON)}};
static const meta_t GMETA[NGK] = {
    {"Kit Level", "Level", "{\"kind\":\"fader\"}", 0, 0},
    {"Kit Pan", "Pan", 0, 0, 0},
    {"Kit Reverb", "Rev", 0, 0, 0},
    {"Kit Delay", "Delay", 0, 0, 0},
    {"Chorus", "Chor", 0, 0, 0},
    {"Output", "Out", 0, E(O_OUT)},
    {"Sidechain Source", "SCSrc", 0, E(O_VOICE)},
    {"Sidechain Amount", "SCAmt", 0, 0, 0},
    /* FX_* */
    {"FX Volume", "Vol", 0, 0, 0},
    {"Distortion", "Dist", 0, E(O_DIST)},
    {"Drive", "Drive", 0, 0, 0},
    {"Glue Comp", "Glue", 0, 0, 0},
    {"Reverb Decay", "Decay", 0, 0, 0},
    {"Reverb Tone", "Tone", 0, 0, 0},
    {"Reverb HPF", "HPF", 0, 0, 0},
    {"Reverb Level", "Level", 0, 0, 0},
    {"Delay Time", "Time", 0, E(O_DIV)},
    {"Delay Feedback", "Fdbk", 0, 0, 0},
    {"Delay Tone", "Tone", 0, 0, 0},
    {"Delay Level", "Level", 0, 0, 0},
    {"Delay HPF", "HPF", 0, 0, 0},
    {"Delay Type", "Type", 0, E(O_DTYPE)},
    {"Tape Wear", "Wear", 0, 0, 0},
    {"Ping-Pong", "Ping", 0, E(O_OFFON)},
    /* MST_* */
    {"Threshold", "Thrsh", 0, 0, 0},
    {"Ratio", "Ratio", 0, E(O_RATIO)},
    {"Attack", "Atk", "{\"group\":\"cenv\",\"role\":\"attack\"}", 0, 0},
    {"Release", "Rel", "{\"group\":\"cenv\",\"role\":\"release\"}", 0, 0},
    {"Makeup", "Makeup", 0, 0, 0},
    {"Comp Mix", "Mix", 0, 0, 0},
    {"Pump", "Pump", 0, 0, 0},
    {"Pump By", "PumpBy", 0, E(O_SRC)},
    {"Filter", "Filt", "{\"group\":\"mfil\",\"role\":\"mode\"}", E(O_FMODE)},
    {"Cutoff", "Cutoff", "{\"group\":\"mfil\",\"role\":\"cutoff\"}", 0, 0},
    {"Resonance", "Reso", "{\"group\":\"mfil\",\"role\":\"resonance\"}", 0, 0},
    {"Limiter", "Limit", 0, E(O_OFFON)},
    {"One-Knob Comp", "Comp", 0, 0, 0},
    {"DJ Filter", "DJFlt", 0, 0, 0},
    {"DJ Filter Type", "DJTyp", 0, E(O_FTYPE)},
    {"Master Low Cut", "LoCut", 0, 0, 0}};

static int emit_one(char *b, int n, int first, const char *key, const meta_t *m, int max, int def, const unit_t *u)
{
    int i, o = snprintf(b, n, "%s{\"key\":\"%s\",\"name\":\"%s\",\"short_name\":\"%s\"", first ? "" : ",", key, m->name, m->sn);
    if (u) {
        char d[32];
        unit_print(d, sizeof d, u, def, max);
        if (u->integer)
            o += snprintf(b + o, n - o, ",\"type\":\"int\",\"min\":%d,\"max\":%d,\"step\":1", (int)u->lo, (int)u->hi);
        else
            o += snprintf(b + o, n - o, ",\"type\":\"float\",\"min\":%g,\"max\":%g,\"step\":%g", u->lo, u->hi,
                          (u->hi - u->lo) / (float)max);
        o += snprintf(b + o, n - o, ",\"unit\":\"%s\"", u->unit);
        if (u->fmt)
            o += snprintf(b + o, n - o, ",\"display_format\":\"%s\"", u->fmt);
        o += snprintf(b + o, n - o, ",\"default\":%s,\"viz\":%s}", d, m->viz ? m->viz : "false");
        return o;
    }
    if (m->opt) {
        o += snprintf(b + o, n - o, ",\"type\":\"enum\",\"options\":[");
        for (i = 0; i < m->nopt; i++)
            o += snprintf(b + o, n - o, "%s\"%s\"", i ? "," : "", m->opt[i]);
        o += snprintf(b + o, n - o, "]");
    } else
        o += snprintf(b + o, n - o, ",\"type\":\"int\",\"min\":0,\"max\":%d,\"step\":1", max);
    o += snprintf(b + o, n - o, ",\"default\":%d,\"viz\":%s}", def, m->viz ? m->viz : "false");
    return o;
}

static int emit_chain_params(char *b, int n)
{
    int i, o = snprintf(b, n, "[");
    for (i = 0; i < NVK && o < n; i++) {
        int max = is_fine(i) ? FINE : i < TN_NPARAMS ? tonic_param(0, i)->max : i >= K_CHOKE ? 1 : 127;
        int def = is_fine(i) ? to_fine(tonic_init_val(i)) : i < TN_NPARAMS ? tonic_param(0, i)->def
                : i == K_PAN ? 64 : i == K_HI ? 127 : 0;
        o += emit_one(b + o, n - o, i == 0, VKEY[i], &VMETA[i], max, def, VUNIT[i]);
    }
    for (i = 0; i < NGK && o < n; i++) {
        int def = i >= G_MST0 ? master_param(i - G_MST0)->def : i >= G_FX0 ? fxbus_param(i - G_FX0)->def
                : i == G_LEVEL ? 100 : i == G_PAN ? 64 : 0;
        if (i == G_MST0 + MST_PUMPSRC || i == G_MST0 + MST_COMP1)
            continue;                      /* the 808 is gone; the one-knob COMP has no knob on the FM-1 either */
        o += emit_one(b + o, n - o, 0, GKEY[i], &GMETA[i], gmax(i), def, GUNIT[i]);
    }
    if (o < n)                             /* Load Kit: a file browser, auditioning each kit as it is passed */
        o += snprintf(b + o, n - o,
            ",{\"key\":\"kitfile\",\"name\":\"Load Kit\",\"short_name\":\"Load\",\"type\":\"filepath\","
            "\"root\":\"/data/UserData\",\"start_path\":\"" KIT_DIR "\",\"filter\":\".mtpreset\",\"live_preview\":true,"
            "\"browser_hooks\":{\"on_open\":[{\"key\":\"kitbrowse\",\"value\":\"open\"}],"
            "\"on_commit\":[{\"key\":\"kitbrowse\",\"value\":\"commit\"}],"
            "\"on_cancel\":[{\"key\":\"kitbrowse\",\"value\":\"cancel\"}]},\"default\":\"\",\"viz\":false}");
    o += emit_monitor(b + o, n - o, 0);
    if (o < n)
        o += snprintf(b + o, n - o, "]");
    return o < n ? o : -1;
}

/* a MIDI In readout, by key (with or without the rack's "tN_" prefix); -1 if the key is not one */
static int monitor_get(const inst_t *s, const char *key)
{
    int i;
    if (key[0] == 't' && key[1] >= '1' && key[1] <= '8' && key[2] == '_')
        key += 3;
    for (i = 0; i < NMK; i++)
        if (!strcmp(key, MKEY[i])) {
            const int val[NMK] = {s->in_ch, s->in_note, s->in_vel, s->in_count, s->msg_type, s->msg_ch, s->msg_d1, s->msg_d2};
            return val[i];
        }
    return -1;
}

static int get_param(void *p, const char *key, char *buf, int n)
{
    inst_t *s = p;
    int v, k, kit;
    kit_poll(s);
    if (!strcmp(key, "ui_hierarchy")) { int o = emit_hierarchy(buf, n); return o < n ? o : -1; }
    if (!strcmp(key, "chain_params")) return emit_chain_params(buf, n);
    if (!strcmp(key, "state")) return get_state(s, buf, n);
    if (!strcmp(key, "preset")) return snprintf(buf, n, "%d", s->kit);
    if (!strcmp(key, "preset_count")) return snprintf(buf, n, "%d", TONIC_NKITS);
    if (!strcmp(key, "preset_name")) return snprintf(buf, n, "%s", s->kpath[0] ? s->kname : TONIC_KITS[s->kit].name);
    if (!strcmp(unrack(key), "kitfile")) return snprintf(buf, n, "%s", kit_file(s));
    if (!strcmp(key, "kit_status"))            /* diagnostics / tests */
        return snprintf(buf, n, "%s", s->kstat == KS_LOADING ? "loading" : s->kstat == KS_ERROR ? "error" : "ok");
    if (!strncmp(key, "preset_name_", 12)) {
        k = atoi(key + 12);
        return k >= 0 && k < TONIC_NKITS ? snprintf(buf, n, "%s", TONIC_KITS[k].name) : -1;
    }
    if (!strcmp(key, "focused_voice")) return snprintf(buf, n, "%d", s->focused + 1);
    if (!strcmp(key, "pad_press")) return snprintf(buf, n, "0");
    if ((k = monitor_get(s, key)) >= 0)
        return snprintf(buf, n, "%d", k);
    if (parse_key(s, key, &v, &k, &kit)) {
        int pos = kit ? gget(s, k) : is_fine(k) ? to_fine(s->tn.p[v][k]) : s->vp[v][k];
        const unit_t *u = unit_of(k, kit);
        return u ? unit_print(buf, n, u, pos, unit_positions(k, kit)) : snprintf(buf, n, "%d", pos);
    }
    return -1;
}

/* --------------------------------------------------------------- render --- */
static void render_block(void *p, int16_t *out, int frames)
{
    inst_t *s = p;
    int i;
    kit_poll(s);
    if (g_host && g_host->get_bpm) {
        float b = g_host->get_bpm();
        if (b > 20.0f && b < 400.0f)
            fxbus_set_bpm(&s->fx, b);
    }
    s->blk++;
    if (s->press_from && s->blk + 1 - s->press_to > PRESS_WINDOW)   /* no later note can fall in the window */
        resolve_press(s);
    while (frames > 0) {
        int m = frames > TN_MAX_BLOCK ? TN_MAX_BLOCK : frames;
        float vol;
        for (i = 0; i < m; i++)
            s->l[i] = s->r[i] = s->rv[i] = s->dl[i] = s->ch[i] = 0.0f;
        if (tonic_active(&s->tn)) {         /* engine.c render_sub, the Tonic part */
            tonic_render_sends(&s->tn, s->l, s->r, s->rv, s->dl, s->ch, s->level, m);
            glide_set(&s->gl[GL_L], s->level * s->pl);
            glide_set(&s->gl[GL_R], s->level * s->pr);
            glide_set(&s->gl[GL_REV], s->level * s->rev);
            glide_set(&s->gl[GL_DLY], s->level * s->dlysend);
            for (i = 0; i < m; i++)          /* the kit send: the whole machine, both sides */
                s->or_[i] = (s->l[i] + s->r[i]) * 0.5f;
            scale_glide(s->l, &s->gl[GL_L], m);
            scale_glide(s->r, &s->gl[GL_R], m);
            add_glide(s->rv, s->or_, &s->gl[GL_REV], m);
            add_glide(s->dl, s->or_, &s->gl[GL_DLY], m);
        }
        fxbus_process_st(&s->fx, s->l, s->r, s->rv, s->dl, s->ch, s->ol, s->or_, m);
        vol = s->mst.pot[MST_LIMIT] ? s->out_boost : 1.0f;
        master_process_st(&s->mst, s->ol, s->or_, m, vol);
        for (i = 0; i < m; i++) {
            float l = s->ol[i], r = s->or_[i];
            l = l > s->out_lim ? s->out_lim : l < -s->out_lim ? -s->out_lim : l;
            r = r > s->out_lim ? s->out_lim : r < -s->out_lim ? -s->out_lim : r;
            l *= s->out_scale;
            r *= s->out_scale;
            out[2 * i] = (int16_t)(l > 32767.f ? 32767 : l < -32768.f ? -32768 : l);
            out[2 * i + 1] = (int16_t)(r > 32767.f ? 32767 : r < -32768.f ? -32768 : r);
        }
        out += 2 * m;
        frames -= m;
    }
}

static plugin_api_v2_t api = {
    .api_version = 2,
    .create_instance = create_instance,
    .destroy_instance = destroy_instance,
    .on_midi = on_midi,
    .set_param = set_param,
    .get_param = get_param,
    .render_block = render_block,
};

__attribute__((visibility("default"))) plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host)
{
    g_host = host;
    return &api;
}
