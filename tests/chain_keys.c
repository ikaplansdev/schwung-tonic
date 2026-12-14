/* SPDX-License-Identifier: GPL-3.0-only
 * Schwung's chain host reads src/module.json, through its own code, the way it does when the module loads.
 *
 * Scenes (morph), automation lanes, p-locks and LFOs all ask find_param_by_key() whether a key is a parameter
 * and what its range is. A per-drum key ("t5_nedcy") resolves only through the rack template the chain reads
 * from module.json (parse_child_templates). This builds against a Schwung checkout's chain_params.c and checks
 * every key the module serves, as itself and as each of the 8 drums, against the expected type and range.
 *
 *   chain_keys <dir with module.json> <expectations: "key type min max options" per line>   (tests/run.sh) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "chain_internal.h"

/* The two chain symbols chain_params.c needs from the rest of the host. The refresh asks a LIVE module for its
 * chain_params; answering "no module" leaves module.json as the only source, which is the case under test. */
void chain_log(const char *msg) { (void)msg; }
int chain_mod_refresh_target_param_cache(chain_instance_t *inst, const char *target) { (void)inst; (void)target; return -1; }

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(int argc, char **argv)
{
    chain_instance_t *in;
    FILE *f;
    char key[64], type[16], probe[64];
    float mn, mx;
    int nopt, nkeys = 0, v;

    if (argc < 3) { fprintf(stderr, "usage: %s module_dir expectations\n", argv[0]); return 2; }
    in = calloc(1, sizeof *in);
    CHECK(parse_chain_params(argv[1], in->synth_params, &in->synth_param_count) == 0, "parse_chain_params");
    chain_child_keys_load(&in->synth_child_keys, argv[1]);
    {
        const chain_child_keys_t *ck = &in->synth_child_keys;
        CHECK(ck->ntmpl == 1 && !strcmp(ck->tmpl[0].tmpl, "t{index}_{key}") && ck->tmpl[0].base == 1 &&
              ck->tmpl[0].count == 8, "one rack template t{index}_{key}, drums 1..8 (got %d: %s base %d count %d)",
              ck->ntmpl, ck->tmpl[0].tmpl, ck->tmpl[0].base, ck->tmpl[0].count);
    }

    f = fopen(argv[2], "r");
    if (!f) { perror(argv[2]); return 2; }
    while (fscanf(f, "%63s %15s %f %f %d", key, type, &mn, &mx, &nopt) == 5) {
        int t = !strcmp(type, "enum") ? KNOB_TYPE_ENUM : !strcmp(type, "int") ? KNOB_TYPE_INT : KNOB_TYPE_FLOAT;
        nkeys++;
        for (v = 0; v <= 8; v++) {             /* v 0: the bare key */
            chain_param_info_t *p;
            if (v)
                snprintf(probe, sizeof probe, "t%d_%s", v, key);
            else
                snprintf(probe, sizeof probe, "%s", key);
            p = find_param_by_key(in, "synth", probe);
            CHECK(p != NULL, "%s is not a parameter to the chain", probe);
            if (!p)
                continue;
            CHECK(!strcmp(p->key, key), "%s resolved to %s", probe, p->key);
            CHECK((int)p->type == t, "%s type %d, expected %s", probe, (int)p->type, type);
            if (t == KNOB_TYPE_ENUM)
                CHECK(p->option_count == nopt, "%s: %d options, expected %d", probe, p->option_count, nopt);
            else
                CHECK(p->min_val == mn && p->max_val == mx, "%s range %g..%g, expected %g..%g", probe, p->min_val,
                      p->max_val, mn, mx);
        }
    }
    fclose(f);
    CHECK(nkeys > 0 && in->synth_param_count == nkeys, "the chain holds %d params, the module serves %d",
          in->synth_param_count, nkeys);
    if (in->synth_param_count != nkeys)
        for (int i = 0; i < in->synth_param_count; i++)
            printf("  chain param %d: %s (type %d)\n", i, in->synth_params[i].key, (int)in->synth_params[i].type);
    CHECK(!find_param_by_key(in, "synth", "t9_pitch") && !find_param_by_key(in, "synth", "t0_pitch"),
          "only drums 1..8 are instances");
    CHECK(!find_param_by_key(in, "synth", "t2_nonsense"), "an undeclared key stays unknown");
    printf("chain_keys: %d params x (bare + 8 drums) resolve through Schwung's chain lookup%s\n", nkeys,
           fails ? "" : ": ok");
    return fails ? 1 : 0;
}
