# Vendored from libpo32

Upstream: https://github.com/ericlewis/libpo32
Commit:   1d0901ec0067e726657d465ae955e18067edff1b (2026-06-23)
License:  MIT (see `LICENSE`)

| here                   | upstream                       |
|------------------------|--------------------------------|
| `po32_patch_import.c`  | `core/src/po32_patch_import.c` |

Copied **unmodified**. It turns a Microtonic drum patch (`Key: Value` lines) into
libpo32's 21 normalised parameters; `src/dsp/kitfile.c` feeds it the 8 drums of
a `.mtpreset` the way FM1-TONIC's `tools/tnp_pack.c` does.

It compiles against the `po32.h` / `po32_lut.h` already vendored with the engine
(`vendor/fm1-tonic/dsp/po32/`). `po32_patch_params_zero()`, which upstream keeps
in `po32.c`, is provided by `src/dsp/kitfile.c`.

**Why this commit and not upstream HEAD.** libpo32 d92f673 ("correct normalised
attack and pitch modulation maps") changed how ModRate, ModAmt and the attack
times are normalised, in the importer *and* in the synth together. FM1-TONIC's
engine (vendored here) still decodes the older maps, so the importer must be the
one from before that change: at 1d0901e it reproduces FM1's factory kit 1
(`01_Marchiav.tnp`, packed from `Rostoma Hieroglycepha (121).mtpreset`) byte for
byte on all 8 drums; HEAD differs on ModRate / ModAmt (every drum) and NEnvAtk.
`tests/run.sh` checks that match whenever an FM1-TONIC checkout is present.

Refresh only together with the engine, and re-run that check.
