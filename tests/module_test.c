/* SPDX-License-Identifier: GPL-3.0-only */
/* The module on its own, through the plugin API only:
 *   - nothing allocates after create_instance (malloc / calloc / realloc / free are trapped);
 *   - state round trip: every knob changed, saved, restored into a fresh instance, the same bytes back and
 *     the same audio out;
 *   - MIDI: notes 36-43 and 44-51 play, others and note-offs do not; a kit by index and by name;
 *   - the pad-press vouch moves the focus in either order, a sequenced note alone does not;
 *   - the worst block (8 voices, every effect on) in microseconds, and the contract JSON for the checker.
 *
 *   module_test <module.so> [contract.json]   (tests/run.sh) */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "plugin_api_v1.h"

/* ---- the allocation trap: the module's malloc resolves to these (the test is linked -rdynamic) ---- */
extern void *__libc_malloc(size_t), *__libc_calloc(size_t, size_t), *__libc_realloc(void *, size_t);
extern void __libc_free(void *);
static int armed, allocs;
void *malloc(size_t n) { allocs += armed; return __libc_malloc(n); }
void *calloc(size_t a, size_t b) { allocs += armed; return __libc_calloc(a, b); }
void *realloc(void *p, size_t n) { allocs += armed; return __libc_realloc(p, n); }
void free(void *p) { allocs += armed && p; __libc_free(p); }

static plugin_api_v2_t *api;
static int fails;
/* (printing allocates a stdio buffer: not the module's, so the trap looks away) */
#define CHECK(c, ...) do { if (!(c)) { int ar_ = armed; armed = 0; fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                                       printf(__VA_ARGS__); printf("\n"); armed = ar_; } } while (0)

static float tempo = 128.0f;
static float bpm(void) { return tempo; }

static void note(void *m, int n, int v)
{
    uint8_t msg[3] = {0x90, (uint8_t)n, (uint8_t)v};
    api->on_midi(m, msg, 3, 0);
}
static long energy(void *m, int blocks)
{
    int16_t b[256];
    long e = 0;
    int i, k;
    for (k = 0; k < blocks; k++) {
        api->render_block(m, b, 128);
        for (i = 0; i < 256; i++)
            e += labs((long)b[i]);
    }
    return e;
}
static int getp(void *m, const char *k, char *b, int n) { return api->get_param(m, k, b, n); }
static int geti(void *m, const char *k)
{
    char b[64];
    return getp(m, k, b, sizeof b) > 0 ? atoi(b) : -999;
}

static const char *const KNOBS[] = {
    "t1_pitch", "t2_odcy", "t3_nffreq", "t4_mix", "t5_dist", "t6_level", "t7_pan", "t8_rev", "t1_dly", "t2_locut",
    "t3_hicut", "t4_cho", "t5_choke", "t6_choke", "t2_duck", "t3_wave", "t1_eqgain", "klevel", "kpan", "krev", "kdly",
    "kcho", "scsrc", "scamt", "vol", "fxdist", "drive", "glue", "rvdecay", "rvtone", "rvhpf", "rvlevel", "dltime",
    "dlfdbk", "dltone", "dllevel", "dlhpf", "dltype", "dlwear", "dlping", "thresh", "ratio", "attack", "release",
    "makeup", "cmix", "pump", "fmode", "cutoff", "reso", "limit", "djf", "ftype", "mlocut", "output"};
#define NKNOBS ((int)(sizeof KNOBS / sizeof KNOBS[0]))

int main(int argc, char **argv)
{
    static char st1[8192], st2[8192], big[65536];
    host_api_v1_t host;
    void *h, *a, *b;
    int i, k;
    if (argc < 2) { fprintf(stderr, "usage: %s module.so [contract.json]\n", argv[0]); return 2; }
    h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) { fprintf(stderr, "%s\n", dlerror()); return 2; }
    memset(&host, 0, sizeof host);
    host.api_version = 1;
    host.sample_rate = 44100;
    host.frames_per_block = 128;
    host.get_bpm = bpm;
    api = ((plugin_api_v2_t * (*)(const host_api_v1_t *)) dlsym(h, "move_plugin_init_v2"))(&host);
    CHECK(api && api->api_version == 2, "no v2 api");

    a = api->create_instance(".", "{}");
    b = api->create_instance(".", "{}");
    armed = 1;                                   /* from here on, the audio thread's world */

    /* ---- contract ---- */
    k = getp(a, "ui_hierarchy", big, sizeof big);
    CHECK(k > 0 && k < (int)sizeof big, "ui_hierarchy %d", k);
    if (argc > 2) {
        FILE *f;
        armed = 0;
        f = fopen(argv[2], "w");
        fprintf(f, "{\"hierarchy\":%s,", big);
        getp(a, "chain_params", big, sizeof big);
        fprintf(f, "\"chainParams\":%s}\n", big);
        fclose(f);
        armed = 1;
    }
    k = getp(a, "chain_params", big, sizeof big);
    CHECK(k > 0 && k < 65536, "chain_params %d bytes", k);
    CHECK(getp(a, "chain_params", big, 100) < 0, "a short buffer must be refused, not truncated");
    CHECK(geti(a, "preset_count") == 8, "8 kits");

    /* ---- MIDI ---- */
    energy(a, 50);
    CHECK(energy(a, 20) == 0, "silent at rest");
    note(a, 35, 127); note(a, 52, 127); note(a, 36, 0);
    { uint8_t off[3] = {0x80, 36, 127}; api->on_midi(a, off, 3, 0); }
    CHECK(energy(a, 20) == 0, "notes outside 36-51, note-offs and velocity 0 are silent");
    for (i = 0; i < 16; i++) {
        note(a, 36 + i, 100);
        CHECK(energy(a, 40) > 0, "note %d plays", 36 + i);
        energy(a, 400);
    }
    {   /* pads 9-16 are accents: the same voice at velocity 127 (FM1's accent) whatever the pad's velocity */
        long acc1, acc2, nrm;
        void *c;
        armed = 0;
        c = api->create_instance(".", "{}"); note(c, 44, 1); acc1 = energy(c, 60); api->destroy_instance(c);
        c = api->create_instance(".", "{}"); note(c, 44, 127); acc2 = energy(c, 60); api->destroy_instance(c);
        c = api->create_instance(".", "{}"); note(c, 36, 127); nrm = energy(c, 60); api->destroy_instance(c);
        armed = 1;
        CHECK(acc1 == acc2, "accent ignores the pad velocity");
        CHECK(acc1 != nrm, "an accent differs from a full normal hit");
    }

    {   /* the MIDI In page: what arrived, before the module ignores it (armed: no allocation on the audio thread) */
        void *c;
        uint8_t on[3] = {0x92, 70, 99}, off[3] = {0x82, 70, 0}, at[3] = {0xA2, 70, 40}, cp[2] = {0xD2, 33},
                bend[3] = {0xE2, 0x11, 0x50}, clk[1] = {0xF8}, cc[3] = {0xB2, 74, 12};
        armed = 0;
        c = api->create_instance(".", "{}");
        armed = 1;
        CHECK(geti(c, "inch") == 0 && geti(c, "msgtype") == 0, "nothing received yet");
        api->on_midi(c, bend, 3, 0);
        api->on_midi(c, on, 3, 0);
        api->on_midi(c, at, 3, 0); api->on_midi(c, off, 3, 0); api->on_midi(c, clk, 1, 0);
        CHECK(geti(c, "inch") == 3 && geti(c, "innote") == 70 && geti(c, "invel") == 99 && geti(c, "incount") == 1,
              "last note-on: ch %d note %d vel %d count %d", geti(c, "inch"), geti(c, "innote"), geti(c, "invel"),
              geti(c, "incount"));
        CHECK(geti(c, "msgtype") == 4 && geti(c, "msgch") == 3 && geti(c, "msgd1") == 0x11 && geti(c, "msgd2") == 0x50,
              "the bend stays the last message through aftertouch, note-off and clock (type %d)", geti(c, "msgtype"));
        CHECK(geti(c, "t4_innote") == 70, "a readout read through the rack template");
        CHECK(energy(c, 20) == 0, "note 70 on channel 3 is not a Tonic pad: silent");
        api->on_midi(c, cp, 2, 0);
        CHECK(geti(c, "msgtype") == 3 && geti(c, "msgd1") == 33, "a two-byte message (channel pressure)");
        api->on_midi(c, cc, 3, 0);
        CHECK(geti(c, "msgtype") == 1 && geti(c, "msgd1") == 74 && geti(c, "msgd2") == 12, "a CC");
        api->set_param(c, "innote", "5");
        CHECK(geti(c, "innote") == 70, "a readout cannot be written");
        armed = 0;
        api->destroy_instance(c);
        armed = 1;
    }

    /* ---- kits ---- */
    api->set_param(a, "preset", "3");
    CHECK(geti(a, "preset") == 3, "kit by index");
    getp(a, "preset_name", st1, sizeof st1);
    api->set_param(a, "preset", "0");
    api->set_param(a, "preset_name", st1);
    CHECK(geti(a, "preset") == 3, "kit by name (%s)", st1);
    getp(a, "preset_name_7", st2, sizeof st2);
    CHECK(strlen(st2) > 0, "preset_name_N");

    /* ---- focus: a vouch and a note, either order, inside the window ---- */
    api->set_param(a, "focused_voice", "1");
    note(a, 40, 100);                             /* a sequenced note: nothing */
    energy(a, 30);
    CHECK(geti(a, "focused_voice") == 1, "a note alone does not move the focus");
    note(a, 41, 100); api->set_param(a, "pad_press", "1");
    CHECK(geti(a, "focused_voice") == 6, "note then vouch -> voice 6 (got %d)", geti(a, "focused_voice"));
    api->set_param(a, "pad_press", "1"); energy(a, 2); note(a, 47, 100);
    CHECK(geti(a, "focused_voice") == 4, "vouch then accent note -> voice 4 (got %d)", geti(a, "focused_voice"));
    api->set_param(a, "pad_press", "1"); energy(a, 40); note(a, 36, 100);
    CHECK(geti(a, "focused_voice") == 4, "a vouch expires");
    api->set_param(a, "pitch", "77");
    CHECK(geti(a, "t4_pitch") == 77, "bare keys address the focused voice");

    /* ---- the continuous sound knobs: 0..1000 over the 16-bit value, every step its own value ---- */
    {
        int bad = 0, prev = -1;
        for (i = 0; i <= 1000; i++) {
            char v[8];
            snprintf(v, sizeof v, "%d", i);
            api->set_param(a, "t1_pitch", v);
            bad += geti(a, "t1_pitch") != i;
            getp(a, "state", st1, sizeof st1);
            st1[6 + 8] = 0;                       /* "TN2:" kit, then voice 1: wave (4 hex), pitch (4 hex) */
            k = (int)strtol(st1 + 6 + 4, 0, 16);
            bad += k <= prev;
            prev = k;
        }
        CHECK(!bad, "%d of 1001 pitch steps did not read back or did not move the 16-bit value", bad);
        CHECK(geti(a, "t1_wave") <= 2 && geti(a, "t1_pan") <= 127, "switches and pots keep their ranges");
        api->set_param(a, "t1_pitch", "5000");
        CHECK(geti(a, "t1_pitch") == 1000, "clamped to 1000");
    }

    /* ---- state round trip ---- */
    srand(7);
    for (i = 0; i < NKNOBS; i++) {
        char v[8];
        snprintf(v, sizeof v, "%d", rand() % 128);
        api->set_param(a, KNOBS[i], v);
    }
    api->set_param(a, "output", "0");
    k = getp(a, "state", st1, sizeof st1);
    CHECK(k > 0, "state %d", k);
    CHECK(getp(a, "state", st2, 64) < 0, "a short state buffer is refused");
    api->set_param(b, "preset", "5");
    api->set_param(b, "state", st1);
    getp(b, "state", st2, sizeof st2);
    CHECK(!strcmp(st1, st2), "state round trip\n  %s\n  %s", st1, st2);
    for (i = 0; i < NKNOBS; i++)
        CHECK(geti(a, KNOBS[i]) == geti(b, KNOBS[i]), "%s: %d vs %d", KNOBS[i], geti(a, KNOBS[i]), geti(b, KNOBS[i]));
    api->set_param(b, "state", "TN2:zz");          /* garbage changes nothing */
    getp(b, "state", st2, sizeof st2);
    CHECK(!strcmp(st1, st2), "a bad state is ignored");
    {
        int16_t oa[256], ob[256];
        int same = 1, blk;
        energy(a, 2000); energy(b, 2000);         /* let both tails die (same knobs, different histories) */
        for (blk = 0; blk < 300; blk++) {
            if (blk % 20 == 0) { note(a, 36 + blk / 20 % 16, 90); note(b, 36 + blk / 20 % 16, 90); }
            api->render_block(a, oa, 128);
            api->render_block(b, ob, 128);
            same &= !memcmp(oa, ob, sizeof oa);
        }
        CHECK(same, "a restored state sounds the same");
    }

    /* ---- the delay holds 1/2. at 40 BPM: the echo lands at 3 beats = 4.5 s, not halved to 2.25 s ---- */
    {
        void *wet, *dry;
        int16_t ow[256], od[256];
        int blk, onset = -1;
        armed = 0;
        tempo = 40.0f;
        wet = api->create_instance(".", "{}");
        dry = api->create_instance(".", "{}");
        armed = 1;
        api->set_param(wet, "kdly", "127");
        api->set_param(wet, "dltime", "12"); api->set_param(dry, "dltime", "12");
        api->set_param(wet, "dltype", "0"); api->set_param(dry, "dltype", "0");
        api->set_param(wet, "dlfdbk", "0"); api->set_param(dry, "dlfdbk", "0");
        energy(wet, 400); energy(dry, 400);       /* the delay time settles */
        note(wet, 44, 127); note(dry, 44, 127);
        for (blk = 0; blk < 2500 && onset < 0; blk++) {
            api->render_block(wet, ow, 128);
            api->render_block(dry, od, 128);
            for (i = 0; i < 256; i++)
                if (abs(ow[i] - od[i]) > 64) { onset = blk; break; }
        }
        {
            double sec = onset * 128 / 44100.0;
            armed = 0;
            printf("delay 1/2. at 40 BPM: echo at %.3f s (3 beats = 4.500 s)\n", sec);
            armed = 1;
            CHECK(onset > 0 && sec > 4.4 && sec < 4.6, "echo at %.3f s", sec);
        }
        armed = 0;
        api->destroy_instance(wet);
        api->destroy_instance(dry);
        tempo = 128.0f;
        armed = 1;
    }

    /* ---- the worst block ---- */
    {
        int16_t o[256];
        struct timespec t0, t1;
        static double t[3000];
        double worst = 0, sum = 0;
        int blk;
        api->set_param(a, "preset", "7");
        api->set_param(a, "krev", "100"); api->set_param(a, "kdly", "100"); api->set_param(a, "kcho", "100");
        api->set_param(a, "fxdist", "6"); api->set_param(a, "glue", "80"); api->set_param(a, "thresh", "60");
        api->set_param(a, "pump", "60"); api->set_param(a, "fmode", "2"); api->set_param(a, "mlocut", "30");
        for (blk = 0; blk < 3000; blk++) {
            double us;
            if (blk % 12 == 0)
                for (i = 0; i < 8; i++) note(a, 44 + i, 127);
            clock_gettime(CLOCK_MONOTONIC, &t0);
            api->render_block(a, o, 128);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
            sum += us;
            t[blk] = us;
            if (us > worst) worst = us;
        }
        {
            int j;
            double p99;
            armed = 0;
            for (p99 = 0, i = 0; i < 3000; i++) {
                for (j = 0, k = 0; j < 3000; j++) k += t[j] < t[i];
                if (k <= 2970 && t[i] > p99) p99 = t[i];
            }
            printf("render (8 accents every 12 blocks, every effect on): mean %.1f us, p99 %.1f us, worst %.1f us per 128-frame block "
                   "= %.2f%% of the 2902 us budget on this CPU\n", sum / 3000, p99, worst, 100.0 * sum / 3000 / 2902.0);
            armed = 1;
        }
    }

    CHECK(allocs == 0, "%d allocations on the audio thread", allocs);
    armed = 0;
    api->destroy_instance(a);
    api->destroy_instance(b);
    printf("module_test: %s\n", fails ? "FAILED" : "ok");
    return fails != 0;
}
