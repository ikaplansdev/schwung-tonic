/* SPDX-License-Identifier: GPL-3.0-only */
/* A Microtonic .mtpreset (as Patternarium serves them) -> the 8 TNP voice records the engine plays.
 *
 * This is the sound half of FM1-TONIC's tools/tnp_pack.c, line for line: the same block walk, each drum's 21
 * parameters handed to libpo32's importer as "Key: Value" lines, every normalised float rounded to 16 bits,
 * and the pan pot from Microtonic's -100..100. The patterns, tempo, swing and mutes are not read: Move's own
 * sequencer plays the drums. Runs on the module's loader thread, never on the audio thread. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kitfile.h"
#include "po32.h"

/* libpo32 keeps this in po32.c, which the module does not otherwise need */
void po32_patch_params_zero(po32_patch_params_t *p)
{
    if (p)
        memset(p, 0, sizeof *p);
}

static const char *const KEYS[21] = {"OscWave", "OscFreq", "OscAtk", "OscDcy", "ModMode", "ModRate", "ModAmt",
                                     "NFilMod", "NFilFrq", "NFilQ", "NEnvMod", "NEnvAtk", "NEnvDcy", "Mix",
                                     "DistAmt", "EQFreq", "EQGain", "Level", "OscVel", "NVel", "ModVel"};

#define DTXT 2048          /* one drum's 21 "Key: Value" lines (~600 bytes in practice) */

/* the kit name for a screen: printable ASCII, no quote or backslash, and Patternarium's " (tempo)" suffix off */
static void tidy_name(char *d, int n, const char *s, size_t len)
{
    int o = 0, k;
    size_t i;
    for (i = 0; i < len && o < n - 1; i++) {
        unsigned char c = (unsigned char)s[i];
        d[o++] = c < 0x20 || c > 0x7e || c == '"' || c == '\\' ? '_' : (char)c;
    }
    d[o] = 0;
    k = o;
    if (k >= 4 && d[k - 1] == ')') {
        int j = k - 2;
        while (j >= 0 && d[j] >= '0' && d[j] <= '9')
            j--;
        if (j >= 1 && j < k - 2 && d[j] == '(' && d[j - 1] == ' ')
            d[j - 1] = 0;
    }
    while (*d && d[strlen(d) - 1] == ' ')
        d[strlen(d) - 1] = 0;
}

int kitfile_parse(char *text, uint8_t voices[KF_VOICES], char name[KF_NAME])
{
    static const size_t keylen = 48;
    char (*dt)[DTXT] = calloc(8, DTXT);
    char path[8][48], *save = 0, *line;
    double pan[8] = {0};
    int depth = 0, d, i, err = KF_OK;
    name[0] = 0;
    if (!dt)
        return KF_E_MEM;
    if (strncmp(text, "MicroTonicPresetV3", 18)) {
        free(dt);
        return KF_E_FORMAT;
    }
    for (line = strtok_r(text, "\r\n", &save); line; line = strtok_r(0, "\r\n", &save)) {
        char *s = line, *eq;
        size_t l, kl;
        while (*s == ' ' || *s == '\t') s++;
        l = strlen(s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = 0;
        if (!l) continue;
        if (s[0] == '}') { if (depth > 0) depth--; continue; }
        if (l >= 2 && s[l - 1] == '{') {                       /* "name: {" opens a block */
            char *c = strchr(s, ':');
            size_t k = c ? (size_t)(c - s) : l - 1;
            if (k >= sizeof path[0]) k = sizeof path[0] - 1;
            if (depth < 8) { memcpy(path[depth], s, k); path[depth][k] = 0; }
            depth++;
            continue;
        }
        if (!(eq = strstr(s, " = ")) || (kl = (size_t)(eq - s)) >= keylen)
            continue;
        *eq = 0;                                               /* s: the key, eq + 3: the value */
        if (depth == 1 && !strcmp(s, "Name")) {
            const char *v = eq + 3 + (eq[3] == '"');
            tidy_name(name, KF_NAME, v, strcspn(v, "\""));
        } else if (depth == 3 && !strcmp(path[1], "DrumPatches")) {   /* [0] preset, [1] DrumPatches, [2] drum */
            d = atoi(path[2]) - 1;
            if (d < 0 || d > 7) continue;
            if (!strcmp(s, "Pan")) pan[d] = strtod(eq + 3, 0);
            for (i = 0; i < 21; i++)
                if (!strcmp(s, KEYS[i])) {
                    size_t o = strlen(dt[d]);
                    int w = snprintf(dt[d] + o, DTXT - o, "%s: %s\n", s, eq + 3);
                    if (w < 0 || (size_t)w >= DTXT - o) { err = KF_E_FORMAT; goto out; }
                }
        }
    }
    for (d = 0; d < 8; d++) {
        po32_patch_params_t pp;
        const float *fp = &pp.OscWave;
        uint8_t *o = voices + KF_VOICE * d;
        int p;
        if (po32_patch_parse_mtdrum_text(dt[d], strlen(dt[d]), &pp) != PO32_OK) { err = KF_E_DRUM1 + d; goto out; }
        for (i = 0; i < 21; i++) {
            uint32_t u = (uint32_t)(fp[i] * 65535.0f + 0.5f);
            o[2 * i] = (uint8_t)u;
            o[2 * i + 1] = (uint8_t)(u >> 8);
        }
        p = (int)(64 + pan[d] * 0.63 + (pan[d] < 0 ? -0.5 : 0.5));
        o[42] = (uint8_t)(p < 0 ? 0 : p > 127 ? 127 : p);
        o[43] = 0;                                             /* no choke / duck: Microtonic has neither */
    }
out:
    free(dt);
    return err;
}

int kitfile_load(const char *file, uint8_t voices[KF_VOICES], char name[KF_NAME])
{
    FILE *f = fopen(file, "rb");
    char *buf;
    size_t n;
    int err;
    if (!f)
        return KF_E_OPEN;
    if (!(buf = malloc(KF_MAX_BYTES + 1))) {
        fclose(f);
        return KF_E_MEM;
    }
    n = fread(buf, 1, KF_MAX_BYTES + 1, f);
    fclose(f);
    if (n > KF_MAX_BYTES) {
        free(buf);
        return KF_E_SIZE;
    }
    buf[n] = 0;
    err = kitfile_parse(buf, voices, name);
    free(buf);
    if (!err && !name[0]) {                                    /* no Name line: the file's own name */
        const char *b = strrchr(file, '/'), *e;
        b = b ? b + 1 : file;
        e = strrchr(b, '.');
        tidy_name(name, KF_NAME, b, e && e > b ? (size_t)(e - b) : strlen(b));
    }
    return err;
}
