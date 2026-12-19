/* SPDX-License-Identifier: GPL-3.0-only */
/* The module against FM1-TONIC itself: upstream's real engine.c (with its sequencer, motion and breaks
 * units, as its host simulator builds them) renders the same hits and knob moves as the module, block for
 * block, and the two outputs are compared.
 *
 *   tests/run.sh builds it (FM1_DIR = an fm1-tonic checkout): ref_equivalence <module.so> <kit.tnp>...
 *
 * Both run 128-frame blocks; every event lands at a block start in both (engine_drum / engine_set are
 * drained at the top of engine_render, the module's on_midi / set_param come before its render_block).
 * engine_render's 24-bit int is shifted to 16 bits; the module's NORMAL scale is 2^22 of 24 bits too, so
 * the two may differ by the int16 rounding (1 LSB) and nothing else (see `exact` for the one exception). */
#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/engine.h"
#include "app/tnp.h"
#include "dsp/fxbus.h"
#include "dsp/master.h"
#include "plugin_api_v1.h"

/* ---- the platform engine.c asks for: one core, no MIDI, the MASTER knob at full ---- */
uint32_t plat_master(void) { return 4096; }
int plat_cpu2_run(void (*fn)(uint32_t), uint32_t arg) { (void)fn; (void)arg; return 0; }
int plat_cpu2_wait(void) { return 0; }
uint32_t plat_cycles(void) { return 0; }
uint32_t plat_ticks24(void) { return 0; }
int plat_midi_in(uint32_t *pkt) { (void)pkt; return 0; }
void plat_midi_out(uint32_t pkt) { (void)pkt; }
uint32_t plat_midi_links(void) { return 0; }
int plat_midi_lost(void) { return 0; }
int plat_slot_zones(int k) { (void)k; return 0; }
const uint8_t *plat_slot(int k, int z, uint32_t *ns, uint32_t *rate, char name[9])
{
    (void)k; (void)z; (void)name;
    *ns = 0; *rate = 44100;
    return 0;
}

extern seq_t seq;
static pattern_t pats[NPAT];
static song_t song;
static lane_t lanes[NLANE];
static sound_t snd;

static float tempo = 120.0f;
static float host_bpm(void) { return tempo; }

static uint8_t *load_file(const char *p, long *n)
{
    FILE *f = fopen(p, "rb");
    uint8_t *b;
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    *n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)*n);
    if (fread(b, 1, (size_t)*n, f) != (size_t)*n) { fclose(f); free(b); return 0; }
    fclose(f);
    return b;
}

/* project_preset_unpack's sound half, for a kit with no trailer (the factory kits) */
static void unpack(const uint8_t *b)
{
    int v, j;
    engine_sound_defaults(&snd);
    for (v = 0; v < TN_VOICES; v++) {
        const uint8_t *o = b + TNP_HDR + (uint32_t)v * TNP_VOICE;
        for (j = 0; j < TN_NPARAMS; j++) {
            uint16_t val = (uint16_t)(o[2 * j] | o[2 * j + 1] << 8);
            snd.tn16[v][j] = val;
            snd.v[T_909][v][j] = (uint8_t)tonic_val_to_pot(j, val);
        }
        snd.v[T_909][v][TN_POT_PAN] = o[42] > 127 ? 127 : o[42];
        snd.v[T_909][v][TN_POT_RSND] = snd.v[T_909][v][TN_POT_DSND] = 0;
        snd.v[T_909][SH_LO_ROW][v] = snd.v[T_909][SH_HI_ROW][v] = snd.v[T_909][CHO_ROW][v] = 0;
    }
    engine_fx_defaults(&snd);
}

/* one scripted change, applied to both sides at a block */
typedef struct { int blk; const char *key; int val; int t, v, i; } ev_t;
#define S(b, k, val, t, v, i) {b, k, val, t, v, i}
enum { T_CHORUS = 100, T_CHOKE, T_SC, T_FINE };   /* T_FINE: a 0..1000 sound knob = engine_tonic_set16 of the same 16-bit value */
static const ev_t EVS[] = {
    S(40, "krev", 50, T_MIX, PART_909, MX_REV),
    S(60, "kdly", 70, T_MIX, PART_909, MX_DLY),
    S(80, "t2_rev", 90, T_909, 1, TN_POT_RSND),
    S(90, "t3_dly", 60, T_909, 2, TN_POT_DSND),
    S(100, "kpan", 30, T_MIX, PART_909, MX_PAN),
    S(120, "pump", 80, T_MST, 0, MST_PUMP),
    S(130, "thresh", 70, T_MST, 0, MST_THRESH),
    S(140, "makeup", 30, T_MST, 0, MST_MAKEUP),
    S(150, "kcho", 90, T_CHORUS, 0, 0),
    S(160, "t4_cho", 100, T_909, 3, TN_POT_CSND),
    S(170, "fxdist", 3, T_FX, 0, FX_DIST),
    S(175, "glue", 60, T_FX, 0, FX_COMP),
    S(180, "fmode", 1, T_MST, 0, MST_MODE),
    S(181, "cutoff", 70, T_MST, 0, MST_CUTOFF),
    S(200, "dltype", 0, T_FX, 0, FX_DL_TYPE),
    S(210, "dlping", 1, T_FX, 0, FX_DL_PING),
    S(220, "t1_locut", 40, T_909, 0, TN_POT_LOSH),
    S(230, "t3_hicut", 60, T_909, 2, TN_POT_HISH),
    S(240, "klevel", 80, T_MIX, PART_909, MX_LEVEL),
    S(250, "mlocut", 50, T_MST, 0, MST_LOCUT),
    S(260, "t2_pitch", 712, T_FINE, 1, TNP_OSCFREQ),
    S(265, "t5_nedcy", 333, T_FINE, 4, TNP_NENVDCY),
    S(266, "t1_mamt", 901, T_FINE, 0, TNP_MODAMT),
    S(270, "t3_choke", 1, T_CHOKE, 0, 0),
    S(270, "t4_choke", 1, T_CHOKE, 0, 0),
    S(280, "scamt", 100, T_SC, 0, 0),
    S(280, "t2_duck", 1, T_SC, 0, 0),
    S(300, "limit", 0, T_MST, 0, MST_LIMIT),
    S(320, "rvdecay", 110, T_FX, 0, FX_RV_DECAY),
};
#define NEVS ((int)(sizeof EVS / sizeof EVS[0]))
static int nevs = NEVS, only = -1;
/* exact = 1: every hit an accent (velocity 1.0 on both sides). FM1 queues a hit's velocity at 12 bits
 * (engine_drum: vel * 4095), the module does not, and the PUMP's depth follows that velocity: with normal
 * hits and the pump on the two differ by a few LSB, so that pass gets a looser bound. */
static int exact;

/* A knob the module serves in a real unit (chain_params "unit") is set in that unit: the scripted position
 * becomes the value the module shows for it, and the reference gets the position the module lands on (an int
 * percentage over a 0..127 pot skips a few positions). Returns the position, *val the text to send. */
static int to_unit(plugin_api_v2_t *api, void *m, const ev_t *e, char *val, int n)
{
    static char cp[65536];
    char pat[48];
    const char *k = e->key[0] == 't' && e->key[2] == '_' ? e->key + 3 : e->key, *p, *end;
    int npos = e->t == T_FINE ? 1000 : 127, pos = e->val;
    double lo, hi, x;
    snprintf(val, n, "%d", e->val);
    if (!cp[0] && api->get_param(m, "chain_params", cp, sizeof cp) < 0) return pos;
    snprintf(pat, sizeof pat, "{\"key\":\"%s\"", k);
    if (!(p = strstr(cp, pat)) || !(end = strchr(p, '}'))) return pos;
    if (!strstr(p, "\"unit\"") || strstr(p, "\"unit\"") > end) return pos;
    lo = atof(strstr(p, "\"min\":") + 6);
    hi = atof(strstr(p, "\"max\":") + 6);
    x = lo + (hi - lo) * pos / npos;
    if (strstr(p, "\"type\":\"int\"") && strstr(p, "\"type\":\"int\"") < end) {
        x = floor(x + 0.5);
        pos = (int)floor((x - lo) * npos / (hi - lo) + 0.5);
        snprintf(val, n, "%d", (int)x);
    } else
        snprintf(val, n, "%.6f", x);
    return pos;
}

static uint32_t rng = 12345;
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

int main(int argc, char **argv)
{
    void *h;
    plugin_api_v2_t *(*init)(const host_api_v1_t *);
    plugin_api_v2_t *api;
    host_api_v1_t host;
    int a, fails = 0;
    if (argc < 3) {
        fprintf(stderr, "usage: %s module.so kit.tnp...\n", argv[0]);
        return 2;
    }
    h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    init = (plugin_api_v2_t * (*)(const host_api_v1_t *)) dlsym(h, "move_plugin_init_v2");
    memset(&host, 0, sizeof host);
    host.api_version = 1;
    host.sample_rate = 44100;
    host.frames_per_block = 128;
    host.get_bpm = host_bpm;
    api = init(&host);
    if (getenv("REF_ONLY")) only = atoi(getenv("REF_ONLY"));
    if (getenv("REF_EVENTS")) nevs = atoi(getenv("REF_EVENTS"));   /* bisecting: only the first N events */

    for (a = 2; a < 2 * argc - 2; a++) {
        const char *path = argv[a < argc ? a : a - argc + 2];
        long n;
        uint8_t *b = load_file(path, &n);
        void *m;
        int blk, e, choke = 0, duck = 0, kit = (a < argc ? a : a - argc + 2) - 2, lim;
        double se = 0, ss = 0;
        int maxd = 0, first = -1;
        long hits = 0;
        char kv[8];
        pid_t pid;
        int st;
        if (!b) { fprintf(stderr, "%s: unreadable\n", path); return 2; }
        exact = a < argc;
        lim = exact ? 1 : 8;
        fflush(stdout);
        pid = fork();                        /* engine.c is all statics (glides, mix): one kit per process */
        if (pid > 0) {
            waitpid(pid, &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
            free(b);
            continue;
        }
        unpack(b);
        engine_init(pats, &song, lanes, &snd);
        seq.bpm = tempo;
        engine_apply_sound(&snd);
        engine_set_chorus(0);
        engine_tonic_choke(0);
        engine_tonic_sidechain(0, 0, 0);
        engine_out_loud(0);
        m = api->create_instance(".", "");
        snprintf(kv, sizeof kv, "%d", kit);
        api->set_param(m, "preset", kv);
        rng = 12345u + (uint32_t)kit;
        for (blk = 0; blk < 600; blk++) {    /* ~1.7 s */
            int32_t ref[256];
            int16_t mod[256];
            int i;
            for (e = 0; e < nevs; e++) {
                char val[32];
                ev_t ev;
                if (EVS[e].blk != blk || (only >= 0 && e != only)) continue;
                ev = EVS[e];
                ev.val = to_unit(api, m, &EVS[e], val, sizeof val);
                api->set_param(m, ev.key, val);
                if (ev.t == T_CHORUS) engine_set_chorus(ev.val);
                else if (ev.t == T_FINE) engine_tonic_set16(ev.v, ev.i, (uint16_t)((ev.val * 65535u + 500u) / 1000u));
                else if (ev.t == T_CHOKE) { choke |= 1 << (ev.key[1] - '1'); engine_tonic_choke(choke); }
                else if (ev.t == T_SC) {
                    if (ev.key[0] == 't') duck |= 1 << (ev.key[1] - '1');
                    engine_tonic_sidechain(0, ev.key[0] == 't' ? 100 : ev.val, duck & ~1);
                } else engine_set(ev.t, ev.v, ev.i, ev.val);
            }
            if (blk % 7 == 0 || rnd() % 5 == 0) {   /* a hit: pads 1-8 at a velocity, or 9-16 */
                int v = blk % 28 == 0 ? 0 : (int)(rnd() % 8), acc = exact || rnd() % 3 == 0, vel = 20 + (int)(rnd() % 108);
                uint8_t msg[3] = {0x90, (uint8_t)((acc ? 44 : 36) + v), (uint8_t)(acc ? 100 : vel)};
                api->on_midi(m, msg, 3, 0);
                engine_drum(0, v, acc ? 1.0f : (float)vel / 127.0f * (88.0f / 127.0f));
                hits++;
            }
            engine_render(ref, 128);
            api->render_block(m, mod, 128);
            for (i = 0; i < 256; i++) {
                int r = (int)lrint((double)ref[i] / 256.0), d = abs(r - mod[i]);
                if (d > maxd) maxd = d;
                if (d > lim && first < 0) first = blk;
                se += (double)(r - mod[i]) * (r - mod[i]);
                ss += (double)r * r;
            }
        }
        api->destroy_instance(m);
        {
            const char *nm = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
            double db = ss > 0 ? 10.0 * log10(se / ss + 1e-30) : 0.0;
            int ok = maxd <= lim && ss > 0 && db < -55.0;
            printf("%-6s %-26s hits %3ld  max |diff| %d LSB (limit %d)  diff/signal %6.1f dB  %s\n", exact ? "accent" : "mixed",
                   nm, hits, maxd, lim, db, ok ? "ok" : "FAIL");
            fflush(stdout);
            _exit(!ok);
        }

    }
    return fails ? 1 : 0;
}
