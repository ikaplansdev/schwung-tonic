/* SPDX-License-Identifier: GPL-3.0-only */
/* kitfile.c against FM1-TONIC's own packing.
 *   kitfile_test KIT.mtpreset KIT.tnp      the 8 voices must match the .tnp's byte for byte (FM1 packed the .tnp
 *                                          from that .mtpreset with tools/tnp_pack.c); flags byte excepted
 *   kitfile_test KIT.mtpreset              just parse it and print the name and the voice records
 *   kitfile_test                           the rejections: what must not load */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kitfile.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static int parse_str(const char *s, uint8_t *v, char *name)
{
    char *t = strdup(s);
    int e = kitfile_parse(t, v, name);
    free(t);
    return e;
}

static void rejections(void)
{
    static const char drum[] =
        "\t\t%d: {\n\t\t\tOscWave = Sine\n\t\t\tOscFreq = 60\n\t\t\tOscDcy = 300\n\t\t\tLevel = 0\n\t\t\tPan = %d\n\t\t}\n";
    char good[4096], buf[4096], name[KF_NAME];
    uint8_t v[KF_VOICES];
    int d, o;
    o = snprintf(good, sizeof good, "MicroTonicPresetV3: {\n\tName = \"Made Up (120)\"\n\tDrumPatches: {\n");
    for (d = 1; d <= 8; d++)
        o += snprintf(good + o, sizeof good - o, drum, d, d == 2 ? -100 : d == 3 ? 100 : 0);
    snprintf(good + o, sizeof good - o, "\t}\n}\n");

    CHECK(parse_str(good, v, name) == KF_OK, "a minimal kit parses");
    CHECK(!strcmp(name, "Made Up"), "name '%s': the tempo suffix comes off", name);
    CHECK(v[42] == 64 && v[44 + 42] == 0 && v[88 + 42] == 127, "pan pots %d %d %d", v[42], v[44 + 42], v[88 + 42]);
    CHECK(v[43] == 0, "no choke / duck flags");

    CHECK(parse_str("MicroTonicPresetV2: {\n}\n", v, name) == KF_E_FORMAT, "another format is refused");
    CHECK(parse_str("", v, name) == KF_E_FORMAT, "an empty file is refused");
    strcpy(buf, good);
    *strstr(buf, "\t\t8: {") = 0;                              /* drums 1-7 only */
    strcat(buf, "\t}\n}\n");
    CHECK(parse_str(buf, v, name) == KF_E_DRUM1 + 7, "a missing drum 8 is refused");
    strcpy(buf, good);
    memcpy(strstr(buf, "OscFreq = 60"), "OscFreq = xx", 12);   /* drum 1's pitch is not a number */
    CHECK(parse_str(buf, v, name) == KF_E_DRUM1, "a value that does not parse refuses the kit");
    CHECK(kitfile_load("/nonexistent/x.mtpreset", v, name) == KF_E_OPEN, "a missing file");
}

int main(int argc, char **argv)
{
    uint8_t v[KF_VOICES];
    char name[KF_NAME];
    int e, d, i;
    if (argc < 2) {
        rejections();
        printf("kitfile rejections: %s\n", fails ? "FAILED" : "ok");
        return fails != 0;
    }
    e = kitfile_load(argv[1], v, name);
    if (e) {
        printf("FAIL %s: error %d\n", argv[1], e);
        return 1;
    }
    if (argc < 3) {
        printf("%s\n", name);
        for (d = 0; d < 8; d++) {
            for (i = 0; i < KF_VOICE; i++)
                printf("%02x", v[KF_VOICE * d + i]);
            printf("\n");
        }
        return 0;
    }
    {
        FILE *f = fopen(argv[2], "rb");
        uint8_t t[40 + KF_VOICES];
        if (!f || fread(t, 1, sizeof t, f) != sizeof t || memcmp(t, "TNP1", 4)) {
            printf("FAIL %s: not a TNP1 file\n", argv[2]);
            return 1;
        }
        fclose(f);
        for (d = 0; d < 8; d++)
            for (i = 0; i < KF_VOICE - 1; i++)
                CHECK(v[KF_VOICE * d + i] == t[40 + KF_VOICE * d + i], "drum %d byte %d: %02x, FM1 packed %02x", d + 1, i,
                      v[KF_VOICE * d + i], t[40 + KF_VOICE * d + i]);
        printf("kitfile: \"%s\" = %s, 8 drums: %s\n", name, argv[2], fails ? "FAILED" : "byte-identical");
    }
    return fails != 0;
}
