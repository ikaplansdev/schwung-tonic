# Tonic for Schwung

[FM1-TONIC](https://github.com/luigirossi-music/fm1-tonic)'s drum machine sound, the
8-voice FM/noise drum engine with its whole effects and master section, as a
[Schwung](https://github.com/charlesvestal/schwung) sound generator for Ableton Move.

The DSP is FM1-TONIC's own code, vendored unmodified (`vendor/fm1-tonic`), and the glue
mirrors its `engine.c`. `tests/ref_equivalence.c` links upstream's real engine and checks
that the module renders the same audio for the same hits and knob moves.

## Playing it

Put it on a **drum track**.

| Pads  | Notes | What                                                            |
|-------|-------|-----------------------------------------------------------------|
| 1–8   | 36–43 | BD SD CH OH CP HT LT RS; a full press is the FM-1's normal step  |
| 9–16  | 44–51 | the same 8 voices, **accented** (the FM-1's accent: velocity 127) |

The BD keys the master **Pump** (kick-ducking compressor), as on the FM-1.
Hitting a pad brings its voice's pages up.

## Pages

* **Presets**: the 8 FM1-TONIC factory kits. Loading a kit replaces the voices and
  resets the FX to the kit's own (the factory kits have none saved, so they get FM1's
  factory FX), as the FM-1 does. Kit level, kit pan and Output stay.
* Per drum (follows the pad you hit): **Main**, **Osc**, **Noise**, **Tone** (level, pan,
  drive, EQ, low/high cut), **Sends** (reverb, delay, chorus, choke group, ducked by the
  sidechain).
* Kit-wide: **Kit** (level, pan, reverb/delay/chorus sends of the whole kit, sidechain
  source and amount, Output Normal/Loud), **Reverb**, **Delay** (tempo-synced to Move,
  digital or tape, wear, ping-pong), **Drive** (distortion character, drive, glue
  compressor, FX volume), **Comp** (threshold, ratio, attack, release, makeup, mix, pump,
  limiter), **Filter** (master filter, DJ filter and its type, master low cut).
* **MIDI In** (read-only): what reached the module, before it decides what to ignore. Top
  row: the last note-on (channel, note number, velocity) and how many have arrived. Bottom
  row: the last other message (CC, program change, channel pressure, pitch bend or system;
  its channel and two data bytes). Note-offs, aftertouch and clock are left out of the
  bottom row, since pads send pressure constantly.

Every knob, per drum and kit-wide, can be automated, p-locked on a step, driven by an LFO
and locked into a Scene for Schwung's morph.

**Resolution**: the continuous sound knobs (pitch, decays, mod, noise filter, EQ, level,
velocity amounts) run 0–1000 instead of the FM-1's 0–127, set straight into the engine's
16-bit values: 5 per detent, 1 with Shift (pitch about 0.12 semitone at the finest). The
FM-1 rounds every knob to 128 steps; here pitch no longer jumps about a semitone a step.
Switch-like knobs (wave, mod mode, filter type) and the FX keep their FM-1 ranges.

**Delay**: the line holds 8 s (the FM-1 holds 2 s, so long synced times got halved at slow
tempos). A dotted half now fits down to 22.5 BPM, ping-pong down to 45 BPM.

**Output**: *Normal* is the FM-1's own level (6 dB of headroom); *Loud* is full scale with
+6 dB into the limiter, as the FM-1's OUTPUT LOUD.

## Building

`src/module.json` carries the module's `ui_hierarchy` and `chain_params`, copied from what
the module serves. The Move UI asks the module itself, but Schwung's chain host reads a
synth's parameter types, and the rack's key template (`t{index}_{key}`), from `module.json`.
Without them a per-drum key such as `t2_pitch` is unknown to scenes, automation lanes,
p-locks and LFOs. After changing a page or a parameter:

```bash
./tests/run.sh   # fails if module.json is stale
python3 scripts/gen_module_json.py build/test/contract.json
```

```bash
./scripts/build.sh           # Docker (Ubuntu 22.04 cross toolchain) or a local aarch64-linux-gnu-gcc
```

Output: `dist/tonic/` and `dist/tonic-module.tar.gz`. `dsp.so` exports only
`move_plugin_init_v2` and needs nothing newer than GLIBC 2.17; the build refuses otherwise.

Dev install (copies over SSH and leaves the rest of Schwung alone):

```bash
./scripts/install.sh
```

## Tests

```bash
FM1_DIR=../fm1-tonic SCHWUNG_DIR=../schwung ./tests/run.sh
```

* `module_test`: no allocation on the audio thread after `create_instance`, exact state
  round trip, MIDI mapping, the MIDI In readouts, kits, pad-press focus, the 0–1000 pitch knob stepping
  through distinct values, a dotted-half delay echo at 40 BPM, CPU per block; also run on the
  aarch64 build under qemu when available.
* `ref_equivalence`: the module against upstream `engine.c`, all 8 kits, ~190 hits each
  and 30 knob moves across every section, including fine 0–1000 ones. Accented hits match to 1 LSB. Hits at a velocity
  match to a few LSB, because FM1 quantises a hit's velocity to 12 bits before the Pump
  reads it.
* `chain_keys.c`: compiled against Schwung's own `chain_params.c`, it reads
  `src/module.json` the way the chain host does and resolves every parameter, bare and as
  each of the 8 drums (`t1_`…`t8_`), checking type and range. Also checked: `module.json`
  matches what the module serves.
* `check_contract.mjs`: Schwung's own contract validator, page planner and voice
  resolver over the module's `ui_hierarchy` / `chain_params`, and its knob engine's step
  on the fine knobs (5 a detent, 1 with Shift).

## Credits and licence

* Sound engine, effects and master: **FM1-TONIC** by Luigi Rossi, GPL-3.0-only.
* Drum voice synthesis: **libpo32** by Eric Lewis, MIT (`vendor/fm1-tonic/dsp/po32`).
* Module: GPL-3.0-only (see `LICENSE`).

Not affiliated with Ableton, Teenage Engineering or Sonic Charge.
