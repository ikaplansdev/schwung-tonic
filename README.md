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
Hitting a pad brings its voice's pages up. Sequenced notes never move it: if a pattern plays a different
drum within ~46 ms of your press, the page stays where it is rather than guess, so a knob never lands on
the wrong drum. Press again to select.

## Pages

* **Presets**: the 8 FM1-TONIC factory kits. Loading a kit replaces the voices and
  resets the FX to the kit's own (the factory kits have none saved, so they get FM1's
  factory FX), as the FM-1 does. Kit level, kit pan and Output stay.
* **Load Kit**: any Microtonic kit file (`.mtpreset`), such as the ones
  [Patternarium](https://soniccharge.com/patternarium) lets you download. See below.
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
velocity amounts) have 1000 steps instead of the FM-1's 128, set straight into the engine's
16-bit values: 5 per detent, 1 with Shift (pitch about 0.12 semitone at the finest). The
FM-1 rounds every knob to 128 steps; here pitch no longer jumps about a semitone a step.
Switch-like knobs (wave, mod mode, filter type) and the FX keep their FM-1 ranges.

**Units**: a knob whose sound follows a straight line in a real unit shows that unit, by
the same law the engine uses:

| Knobs | Shown as |
|-------|----------|
| Mod Amount | −96 … +96 st |
| EQ Gain | −40 … +40 dB |
| Noise Mix (0 % = oscillator only, 100 % = noise only), Distortion | 0 … 100 % |
| Osc / Noise / Mod Velocity | 0 … 200 % (Microtonic's own scale) |
| Reverb, Delay and Chorus sends (per drum and kit), FX Volume, Glue, Reverb and Delay Tone, Tape Wear, Comp Mix | 0 … 100 % |
| Reverb and Delay Level | 0 … 120 % |
| Delay Feedback | 0 … 85 % |
| Threshold | −48 … 0 dB |
| Makeup, Pump | 0 … 24 dB |

The rest (pitch, attacks and decays, filter and EQ frequencies, Q, levels, pan, low/high
cut, reverb decay, drive, cutoff, attack/release, sidechain amount) follow curves, and
Schwung can only print a unit for a straight line, so they still show their knob position
(0–1000 or 0–127).

**Delay**: the line holds 8 s (the FM-1 holds 2 s, so long synced times got halved at slow
tempos). A dotted half now fits down to 22.5 BPM, ping-pong down to 45 BPM.

**Output**: *Normal* is the FM-1's own level (6 dB of headroom); *Loud* is full scale with
+6 dB into the limiter, as the FM-1's OUTPUT LOUD.

## Loading kits from Patternarium

Patternarium breeds Microtonic patterns; every one it shows can be downloaded as a
`.mtpreset`. Tonic plays the kit in it, its 8 drums converted exactly as FM1-TONIC packs
its own factory kits (FM1's factory kit 1 was packed from a Microtonic preset, and loading
that preset here gives back the same 8 drums, bit for bit).

1. Download kits (`.mtpreset` files) from Patternarium on your computer.
2. Copy the `.mtpreset` files onto the Move: open Schwung's web manager
   (`http://move.local:7700`), **Files**, and upload them into
   `UserLibrary/Tonic Kits` (Tonic makes that folder the first time it loads). Any folder
   under `UserData` works; the browser just opens there.
3. On Move, open **Load Kit** and click the cell. Turning the jog moves through the files
   and **each kit is heard as soon as it is highlighted**: play the pads to audition it.
   Click keeps the kit; **Back puts everything back** as it was before the browser opened,
   knob edits included.

What is taken from the file: the 8 drums (all 21 sound parameters each, and pan). What is
not: patterns, tempo, swing and mutes (Move's sequencer plays the drums), and FX, which
Microtonic files do not have, so the kit gets FM1's factory FX, as a factory kit does. Kit
level, kit pan and Output stay. The kit's name shows as the preset name and is saved with
the set, along with its sound; the file is read once, when it is chosen, and is not needed
afterwards.

A file that is not a Microtonic preset, or is missing a drum, is refused and the kit
playing stays. The file is read and converted off the audio thread, so browsing does not
glitch the sound.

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
  through distinct values, a dotted-half delay echo at 40 BPM, CPU per block; Load Kit
  (loading off the audio thread, Back restoring the sound exactly with Back's two writes in
  either order and with a load still running, a commit while loading, bad files changing
  nothing, a factory kit winning over a load, the imported kit's name and file in the
  state, and FM1's source of factory kit 1 giving that kit's drums); also run on the
  aarch64 build under qemu when available.
* `kitfile_test`: `.mtpreset` parsing on its own: FM1's factory kit 1 against its source
  file byte for byte, and the files it must refuse.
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
* Drum voice synthesis and the Microtonic patch importer: **libpo32** by Eric Lewis, MIT
  (`vendor/fm1-tonic/dsp/po32`, `vendor/libpo32`).
* Module: GPL-3.0-only (see `LICENSE`).

Not affiliated with Ableton, Teenage Engineering or Sonic Charge. Microtonic and
Patternarium are Sonic Charge's; no Sonic Charge content is included here.
