# Vendored from FM1-TONIC

Upstream: https://github.com/luigirossi-music/fm1-tonic
Commit:   1599fb95e7ab6d8e4eb69da23dad63ee8d77e160 (VERSION 1.9.10)
License:  GPL-3.0-only (see ../../LICENSE); `dsp/po32/` is libpo32 by Eric Lewis, MIT
          (`dsp/po32/LICENSE-libpo32-MIT`).

Files are copied **unmodified**:

| here                    | upstream                               |
|-------------------------|----------------------------------------|
| `dsp/*.c, dsp/*.h`      | `firmware/src/dsp/` (tonic, fxbus, master, drum909_dsp, drum_tables, fastmath, x0x_param) |
| `dsp/po32/*`            | `firmware/src/dsp/po32/`               |
| `presets/*.tnp`         | `presets/` (the 8 factory kits)        |
| `tools/gen_drum_tables.py` | `tools/gen_drum_tables.py`          |

`x0x_drum_tables.h` is generated at build time by `tools/gen_drum_tables.py`
(as upstream's own build does), into `build/gen/`.

The module never edits these files; all glue (mix, kit sends, accents, the
`.tnp` reader, output scaling) lives in `src/dsp/tonic_plugin.c` and mirrors
upstream `firmware/src/app/engine.c` / `project.c`. `tests/ref_equivalence.c`
links upstream's real `engine.c` and checks the module's output against it.

Refresh with `scripts/vendor_fm1.sh <path-to-fm1-tonic-checkout>`.
