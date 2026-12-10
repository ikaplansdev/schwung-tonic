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
 *   - kits: the 8 factory .tnp kits, unpacked as project_preset_unpack does (FX trailer or factory FX).
 *
 * Realtime: every entry point but create/destroy runs on the audio callback. Nothing here allocates,
 * locks or touches a file after create_instance. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "plugin_api_v1.h"
#include "tonic.h"
#include "fxbus.h"
#include "master.h"
#include "fastmath.h"
#include "tonic_kits.h"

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
#define STATE_TAG "TN2:"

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
    uint32_t press_at, note_at;        /* blk + 1 when the last vouch / the last note arrived (0 = none pending) */
    int note_v;
    /* the MIDI In page: the last note-on, and the last message that is neither a note nor aftertouch */
    int in_ch, in_note, in_vel, in_count;   /* in_ch 1..16, 0 = nothing yet */
    int msg_type, msg_ch, msg_d1, msg_d2;   /* msg_type: M_* */
    float l[TN_MAX_BLOCK], r[TN_MAX_BLOCK], rv[TN_MAX_BLOCK], dl[TN_MAX_BLOCK], ch[TN_MAX_BLOCK];
    float ol[TN_MAX_BLOCK], or_[TN_MAX_BLOCK];
} inst_t;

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
static void kit_apply(inst_t *s, int k)
{
    const tonic_kit_t *kt = &TONIC_KITS[k];
    const uint8_t *f = kt->trailer;
    int v, j;
    s->kit = k;
    for (v = 0; v < NV; v++) {
        const uint8_t *o = kt->voices + 44 * v;
        for (j = 0; j < TN_NPARAMS; j++)
            set_v16(s, v, j, (uint16_t)rd16(o + 2 * j));
        set_vpot(s, v, K_PAN, o[42] > 127 ? 127 : o[42]);
        s->vp[v][K_CHOKE] = o[43] & 1u;
        s->vp[v][K_DUCK] = (o[43] >> 1) & 1u;
        set_vpot(s, v, K_REV, kt->trailer_ver >= 2 ? f[80 + v] : 0);
        set_vpot(s, v, K_DLY, kt->trailer_ver >= 2 ? f[88 + v] : 0);
        set_vpot(s, v, K_LO, kt->trailer_ver >= 3 ? f[96 + v] : 0);
        set_vpot(s, v, K_HI, kt->trailer_ver >= 3 ? 127 - (f[104 + v] > 127 ? 127 : f[104 + v]) : 127);   /* stored as the cut */
        set_vpot(s, v, K_CHO, kt->trailer_ver >= 4 ? f[113 + v] : 0);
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
    set_gpot(s, G_CHO, kt->trailer_ver >= 4 ? f[112] : 0);
    apply_choke(s);
    apply_sc(s);
}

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
    return s;
}

static void destroy_instance(void *p)
{
    inst_t *s = p;
    if (!s)
        return;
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
        return;
    /* a finger on a pad moves the focus (child_press_param): pair this note with a vouch either side */
    if (s->press_at && s->blk + 1 - s->press_at <= PRESS_WINDOW) {
        s->press_at = 0;
        focus(s, v);
    } else {
        s->note_at = s->blk + 1;
        s->note_v = v;
    }
}

/* --------------------------------------------------------------- params --- */
/* "t3_pitch" -> voice 2; "pitch" -> the focused voice. A kit-wide key may come with a voice prefix too
 * (the grid templates a child level's keys); it is the same knob either way. */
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
 * the 16 master pots, all hex. Validated whole before anything is applied. */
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
}

static int get_state(const inst_t *s, char *buf, int n)
{
    int v, i, o;
    if (n <= STATE_LEN)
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
    return o;
}

static void set_param(void *p, const char *key, const char *val)
{
    inst_t *s = p;
    int v, k, kit;
    if (!strcmp(key, "state")) { set_state(s, val); return; }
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
    if (!strcmp(key, "pad_press")) {        /* a finger hit a pad: the note is this block's or the next */
        if (s->note_at && s->blk + 1 - s->note_at <= PRESS_WINDOW) {
            s->note_at = 0;
            focus(s, s->note_v);
        } else
            s->press_at = s->blk + 1;
        return;
    }
    if (parse_key(s, key, &v, &k, &kit)) {   /* enums arrive as their option index */
        if (kit)
            set_gpot(s, k, atoi(val));
        else
            set_vpot(s, v, k, atoi(val));
    }
}

/* ---------------------------------------------------------------- UI --- */
/* The rack is root: 8 voices on notes 36..43, the per-drum pages after it, then the kit-wide pages. Each
 * graphic's knobs sit together in one row of four, and no graphic is split across pages. */
static int emit_hierarchy(char *b, int n)
{
    return snprintf(b, n,
        "{\"pad_layout\":\"drums\",\"levels\":{"
        "\"root\":{\"name\":\"Tonic\",\"list_param\":\"preset\",\"count_param\":\"preset_count\",\"name_param\":\"preset_name\","
        "\"child_count\":8,\"child_label\":\"Drum\",\"child_key_template\":\"t{index}_{key}\",\"child_index_base\":1,"
        "\"child_index_param\":\"focused_voice\",\"child_press_param\":\"pad_press\",\"child_note_base\":36,"
        "\"child_names\":[\"BD\",\"SD\",\"CH\",\"OH\",\"CP\",\"HT\",\"LT\",\"RS\"],"
        "\"params\":[{\"level\":\"osc\",\"label\":\"Osc\"},{\"level\":\"noise\",\"label\":\"Noise\"},"
        "{\"level\":\"tone\",\"label\":\"Tone\"},{\"level\":\"sends\",\"label\":\"Sends\"},"
        "{\"level\":\"kit\",\"label\":\"Kit\"},{\"level\":\"reverb\",\"label\":\"Reverb\"},{\"level\":\"delay\",\"label\":\"Delay\"},"
        "{\"level\":\"drive\",\"label\":\"Drive\"},{\"level\":\"comp\",\"label\":\"Comp\"},{\"level\":\"filter\",\"label\":\"Filter\"},"
        "{\"level\":\"midi\",\"label\":\"MIDI In\"}],"
        "\"knobs\":[\"wave\",\"pitch\",\"odcy\",\"mamt\",\"mix\",\"dist\",\"level\",\"pan\"]},"
        "\"osc\":{\"name\":\"Osc\",\"knobs\":[\"wave\",\"pitch\",\"oatk\",\"odcy\",\"mmode\",\"mrate\",\"mamt\",\"velmod\"]},"
        "\"noise\":{\"name\":\"Noise\",\"knobs\":[\"nfmode\",\"nffreq\",\"nfq\",\"mix\",\"nemode\",\"neatk\",\"nedcy\",\"velns\"]},"
        "\"tone\":{\"name\":\"Tone\",\"knobs\":[\"level\",\"pan\",\"dist\",\"velosc\",\"eqfreq\",\"eqgain\",\"locut\",\"hicut\"]},"
        "\"sends\":{\"name\":\"Sends\",\"knobs\":[\"rev\",\"dly\",\"cho\",\"choke\",\"duck\"]},"
        "\"kit\":{\"name\":\"Kit\",\"knobs\":[\"klevel\",\"kpan\",\"krev\",\"kdly\",\"kcho\",\"scsrc\",\"scamt\",\"output\"]},"
        "\"reverb\":{\"name\":\"Reverb\",\"knobs\":[\"rvdecay\",\"rvtone\",\"rvhpf\",\"rvlevel\"]},"
        "\"delay\":{\"name\":\"Delay\",\"knobs\":[\"dltime\",\"dlfdbk\",\"dltone\",\"dllevel\",\"dlhpf\",\"dltype\",\"dlwear\",\"dlping\"]},"
        "\"drive\":{\"name\":\"Drive\",\"knobs\":[\"fxdist\",\"drive\",\"glue\",\"vol\"]},"
        "\"comp\":{\"name\":\"Comp\",\"knobs\":[\"thresh\",\"ratio\",\"attack\",\"release\",\"makeup\",\"cmix\",\"pump\",\"limit\"]},"
        "\"filter\":{\"name\":\"Filter\",\"knobs\":[\"fmode\",\"cutoff\",\"reso\",\"mlocut\",\"djf\",\"ftype\"]},"
        "\"midi\":{\"name\":\"MIDI In\",\"knobs\":[\"inch\",\"innote\",\"invel\",\"incount\",\"msgtype\",\"msgch\",\"msgd1\",\"msgd2\"]}"
        "}}");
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
    {"Osc Attack", "Atk", 0, 0, 0},
    {"Osc Decay", "Decay", 0, 0, 0},
    {"Mod Mode", "Mod", 0, E(O_MOD)},
    {"Mod Rate", "Rate", 0, 0, 0},
    {"Mod Amount", "Bend", 0, 0, 0},
    {"Noise Filter", "NFilt", "{\"group\":\"nfil\",\"role\":\"mode\"}", E(O_NFIL)},
    {"Noise Freq", "NFreq", "{\"group\":\"nfil\",\"role\":\"cutoff\"}", 0, 0},
    {"Noise Q", "NQ", "{\"group\":\"nfil\",\"role\":\"resonance\"}", 0, 0},
    {"Noise Env", "NEnv", "{\"group\":\"nenv\",\"role\":\"mode\",\"span\":false}", E(O_NENV)},
    {"Noise Attack", "NAtk", "{\"group\":\"nenv\",\"role\":\"attack\"}", 0, 0},
    {"Noise Decay", "NDcy", "{\"group\":\"nenv\",\"role\":\"decay\"}", 0, 0},
    {"Osc/Noise Mix", "Mix", 0, 0, 0},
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
    {"Attack", "Atk", 0, 0, 0},
    {"Release", "Rel", 0, 0, 0},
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

static int emit_one(char *b, int n, int first, const char *key, const meta_t *m, int max, int def)
{
    int i, o = snprintf(b, n, "%s{\"key\":\"%s\",\"name\":\"%s\",\"short_name\":\"%s\"", first ? "" : ",", key, m->name, m->sn);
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
        o += emit_one(b + o, n - o, i == 0, VKEY[i], &VMETA[i], max, def);
    }
    for (i = 0; i < NGK && o < n; i++) {
        int def = i >= G_MST0 ? master_param(i - G_MST0)->def : i >= G_FX0 ? fxbus_param(i - G_FX0)->def
                : i == G_LEVEL ? 100 : i == G_PAN ? 64 : 0;
        if (i == G_MST0 + MST_PUMPSRC || i == G_MST0 + MST_COMP1)
            continue;                      /* the 808 is gone; the one-knob COMP has no knob on the FM-1 either */
        o += emit_one(b + o, n - o, 0, GKEY[i], &GMETA[i], gmax(i), def);
    }
    for (i = 0; i < NMK && o < n; i++) {
        static const char *const nm[NMK][2] = {{"Last Note Ch", "Ch"}, {"Last Note Number", "Note"}, {"Last Velocity", "Vel"},
                                               {"Notes Received", "Notes"}, {"Last Message", "Msg"}, {"Message Ch", "Ch"},
                                               {"Message Data 1", "D1"}, {"Message Data 2", "D2"}};
        static const int mx[NMK] = {16, 127, 127, 999, 0, 16, 127, 127};
        o += snprintf(b + o, n - o, ",{\"key\":\"%s\",\"name\":\"%s\",\"short_name\":\"%s\",", MKEY[i], nm[i][0], nm[i][1]);
        if (i == MK_TYPE)
            o += snprintf(b + o, n - o, "\"type\":\"enum\",\"options\":[\"-\",\"CC\",\"Prog\",\"ChPres\",\"Bend\",\"Sys\"]");
        else
            o += snprintf(b + o, n - o, "\"type\":\"int\",\"min\":0,\"max\":%d,\"step\":1", mx[i]);
        if (o < n)
            o += snprintf(b + o, n - o, ",\"default\":0,\"access\":\"read\",\"display\":\"big\"}");
    }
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
    if (!strcmp(key, "ui_hierarchy")) { int o = emit_hierarchy(buf, n); return o < n ? o : -1; }
    if (!strcmp(key, "chain_params")) return emit_chain_params(buf, n);
    if (!strcmp(key, "state")) return get_state(s, buf, n);
    if (!strcmp(key, "preset")) return snprintf(buf, n, "%d", s->kit);
    if (!strcmp(key, "preset_count")) return snprintf(buf, n, "%d", TONIC_NKITS);
    if (!strcmp(key, "preset_name")) return snprintf(buf, n, "%s", TONIC_KITS[s->kit].name);
    if (!strncmp(key, "preset_name_", 12)) {
        k = atoi(key + 12);
        return k >= 0 && k < TONIC_NKITS ? snprintf(buf, n, "%s", TONIC_KITS[k].name) : -1;
    }
    if (!strcmp(key, "focused_voice")) return snprintf(buf, n, "%d", s->focused + 1);
    if (!strcmp(key, "pad_press")) return snprintf(buf, n, "0");
    if ((k = monitor_get(s, key)) >= 0)
        return snprintf(buf, n, "%d", k);
    if (parse_key(s, key, &v, &k, &kit))
        return snprintf(buf, n, "%d", kit ? gget(s, k) : is_fine(k) ? to_fine(s->tn.p[v][k]) : s->vp[v][k]);
    return -1;
}

/* --------------------------------------------------------------- render --- */
static void render_block(void *p, int16_t *out, int frames)
{
    inst_t *s = p;
    int i;
    if (g_host && g_host->get_bpm) {
        float b = g_host->get_bpm();
        if (b > 20.0f && b < 400.0f)
            fxbus_set_bpm(&s->fx, b);
    }
    s->blk++;
    if (s->press_at && s->blk - s->press_at > PRESS_WINDOW) s->press_at = 0;   /* an unpaired vouch / note expires */
    if (s->note_at && s->blk - s->note_at > PRESS_WINDOW) s->note_at = 0;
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
