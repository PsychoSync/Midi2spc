# `midi2spc` Progressive Test Suite (`midi2spc_test_suite.mid`)

A 42-bar, 82.19-second Standard MIDI File (**SMF Format 1**, **TPQN = 480**, **9 tracks / 8 active MIDI channels**, **418 notes**) designed to test `midi2spc` progressively from bare-minimum single notes up to full SNES S-DSP optimization, voice stealing, SoundFont layering, and ensemble stress testing.

Every test section is also annotated with MIDI **Marker (`0xFF 0x06`)** meta-events on Track 0 so bar boundaries and test labels appear directly in DAWs and MIDI inspectors.

- **MIDI file:** `midi2spc_test_suite.mid`
- **Generator script:** `generate_test_suite.py` (standard-library Python 3; re-run to modify/regenerate)

---

## Track & Channel Map

| Track | Track Name | MIDI Ch (1-based) | Initial GM Program | Primary Test Role |
|---:|---|---:|---|---|
| 0 | `Conductor / Markers` | — | Meta only | Tempo map (12 events), Time Signatures (4/4, 3/4, 6/8), Section Markers |
| 1 | `Acoustic Grand Piano` | 1 | `0` (Acoustic Grand Piano) | Core monophonic basics, rhythms, velocity, 5-octave span, chords, Sustain (CC 64), ChordMerger triads, Subroutines |
| 2 | `Electric Bass (Finger)` | 2 | `33` (Electric Bass Finger) | Low-register counterpoint, bass priority (`BassLowest`), waltz/6-8/rock accompaniment, Subroutines |
| 3 | `String Ensemble 1` | 3 | `48` (String Ensemble 1) | Looped sustained pads, CC 7 (Volume), CC 11 (Expression), CC 10 (Pan steps & sweep) |
| 4 | `Lead 1 (Square)` | 4 | `80` (Lead 1 Square) | CC 1 (Modulation), Pitch Bend (±2 st default & RPN 0 ±12 st), Mid-track Program/Bank Change (GM 56 Trumpet, GM 11 Vibraphone Bank 1), 125 ms Hardware Echo |
| 5 | `Hocket Flute` | 5 | `73` (Flute) | Strictly monophonic, never overlaps Track 6 (≥ 187.5 ms gap) → `ChannelPacker` hocket target |
| 6 | `Hocket Clarinet` | 6 | `71` (Clarinet) | Strictly monophonic, alternates with Track 5 → `ChannelPacker` hocket target |
| 7 | `Electric Piano 1` | 7 | `4` (Electric Piano 1) | Cross-track unison doubles at lower velocity under >8-voice load → Dynamic `EchoOptimizer` unison removal |
| 8 | `GM Percussion Kit` | 10 | Percussion (Bank 128) | 11 GM drum notes (36, 38, 39, 42, 44, 45, 46, 47, 49, 50, 51) → `DrumDetector`, Hardware Noise, `DrumBaker` |

---

## Bar-by-Bar Test Documentation

### Phase 1: Bare-Minimum Foundations (Bars 1–6)
*Single monophonic track (Ch 1 Piano), 120 BPM, 4/4, peak polyphony = 1.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **1** | `0:00.00` | `0–1920` | 4/4, 120 | Ch 1 | **Single Notes (Quarter Pulse):** 4 quarter notes on `C4` (MIDI 60, vel 100, dur 440 ticks). | Clean MIDI parse, accurate 500 ms beat spacing, `C4` pitch accuracy (no drift/detune), clean note-on/note-off envelope. |
| **2** | `0:02.00` | `1920–3840` | 4/4, 120 | Ch 1 | **Diatonic Scale & Pitch Accuracy:** Ascending 8th-note C major scale (`C4 D4 E4 F4 G4 A4 B4 C5`, legato 240 ticks). | Semitone & whole-tone S-DSP pitch table accuracy; seamless zero-gap legato transitions without dropped notes. |
| **3** | `0:04.00` | `3840–5760` | 4/4, 120 | Ch 1 | **Rhythm Subdivisions:** Beat 1 quarter (`C4`), Beat 2 two 8ths (`D4 E4`), Beat 3 four 16ths (`F4 G4 A4 B4`, 120 ticks), Beat 4 three 8th-note triplets (`C5 B4 A4`, 160 ticks). | Accurate tick-to-ms timing across binary subdivisions and triplets (`480 / 3 = 160` ticks = 166.67 ms) without quantization jitter in lossless mode. |
| **4** | `0:06.00` | `5760–7680` | 4/4, 120 | Ch 1 | **Articulation & Edge Cases:** Beat 1 four short staccato hits (30 ticks ≈ 31 ms); pre-Beat 2 ultra-short grace note (10 ticks ≈ 10 ms, `Eb4`); Beat 2 four zero-gap same-pitch 16th retriggers (`E4`); Beats 3–4 dotted quarter (`G4`, 720 ticks) + 8th (`C5`). | Short/grace notes are preserved (never dropped); identical-pitch retriggering executes clean `KOFF`/`KON` ordering; dotted rhythm & held sustain hold full duration. |
| **5** | `0:08.00` | `7680–9600` | 4/4, 120 | Ch 1 | **Velocity / Dynamics Ladder:** 8 eighth notes on `G4` stepping velocities `20, 36, 52, 68, 84, 100, 114, 127`. | Smooth monotonic loudness ramp from *ppp* to *fff*; verifies velocity scaling and mix peak normalization (`0.92` target, zero clipping). |
| **6** | `0:10.00` | `9600–11520` | 4/4, 120 | Ch 1 | **Wide 5-Octave Pitch Range:** 8th notes leaping `C2 (36) → C3 (48) → C4 (60) → C5 (72) → C6 (84) → C5 → C4 → C3`. | S-DSP pitch stepping across 5 octaves, SF2 multi-zone key splits, sample-rate calculation, and **Dynamic Sample Octave Switching** (bundled samples). |

### Phase 2: Polyphony, Harmony & Sustain (Bars 7–12)
*Gradually introduces multi-track playback, intra-track chords, sustain pedal tails, and `ChordMerger` patterns.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **7** | `0:12.00` | `11520–13440` | 4/4, 120 | Ch 1, 2 | **Two-Voice Counterpoint:** Piano melody (`E4 D4 C4 B3`) paired with Electric Bass (`C2 G2 A2 E2`). | Multi-track / multi-channel separation, independent GM program resolution (`0` vs `33`), clean 2-voice simultaneous playback. |
| **8** | `0:14.00` | `13440–15360` | 4/4, 120 | Ch 1 | **Intra-Track Block Chords:** Quarter-note triads `C4-E4-G4`, `F4-A4-C5`, `G4-B4-D5`, and 4-note chord `C4-E4-G4-C5`. | 3–4 simultaneous voices allocated cleanly from a single MIDI track without onset stagger. |
| **9** | `0:16.00` | `15360–17280` | 4/4, 120 | Ch 1 | **Sustain Pedal (`CC 64`) Hold & Lift:** `CC 64 = 127` held over an 8-note staccato arpeggio (`C4 E4 G4 B4 C5 G4 E4 C4`), released (`CC 64 = 0`) at beat 3.85. | `MidiParser` captures `SustainSpan`; released keys keep ringing until pedal-up, then release cleanly together. |
| **10** | `0:18.00` | `17280–19200` | 4/4, 120 | Ch 1 | **Sustain Pedal Re-Catch:** `CC 64 = 127` for `F4-A4-C5-F5` arpeggio, brief pedal lift (`CC 64 = 0` at beat 1.95) and re-press (`CC 64 = 127` at beat 2.0) for `G4-B4-D5-G5`, lift at beat 3.9. | Two distinct `SustainSpan`s; F-major ringing tails clear cleanly before G-major chord accumulates (no harmonic bleed). |
| **11** | `0:20.00` | `19200–21120` | 4/4, 120 | Ch 1 | **`ChordMerger` Exact Repeats:** `C4-E4-G4` (interval signature `0,4,7`) played 4× verbatim (`>= minChordOccurrences = 3`). | Eligible exact chord-baking cluster on GM Program 0; compare `--barebones` vs chord-merging enabled. |
| **12** | `0:22.00` | `21120–23040` | 4/4, 120 | Ch 1 | **`ChordMerger` Transposed Reuse & Tick Tolerance:** `F4-A4-C5` × 2 (second hit humanized by `0/+3/+6` ticks, within `chordTickTolerance = 10`) and `G4-B4-D5` × 2. | Verifies `allowPitchShiftedChordReuse` (all share signature `0,4,7`) and onset clustering within the 10-tick window. |

### Phase 3: MIDI Controllers, Pitch Bend & Program/Bank Changes (Bars 13–20)
*Exercises every controller, RPN, pitch bend, and mid-track program/bank feature parsed by `MidiParser`.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **13** | `0:24.00` | `23040–24960` | 4/4, 120 | Ch 3 | **`CC 7` Channel Volume Swell:** Sustained `String Ensemble 1` chord (`C4-E4-G4`) with 16-step `CC 7` ramp `20 → 127 → 25`. | Smooth S-DSP `VOL(L/R)` crescendo/decrescendo on a looped sample; exercises controller thinning if lossy compression activates. |
| **14** | `0:26.00` | `24960–26880` | 4/4, 120 | Ch 3 | **`CC 11` Expression Swell:** `CC 7` restored to `100`; sustained chord with 16-step `CC 11` ramp `25 → 127 → 30` (reset to `127` at end). | Parsed as `Expression` in `TrackEffect` (toggleable in Track Inspector); audible in SF2 preview for A/B comparison with SPC output. |
| **15** | `0:28.00` | `26880–28800` | 4/4, 120 | Ch 3 | **`CC 10` Stereo Pan (Discrete Steps):** Sustained `C4-G4` stepping per beat: Hard Left (`0`) → Center (`64`) → Hard Right (`127`) → Center (`64`). | Distinct stereo image jump L → C → R → C; immediately catches inverted L/R pan polarity or mono collapse. |
| **16** | `0:30.00` | `28800–30720` | 4/4, 120 | Ch 3 | **`CC 10` Stereo Pan (Continuous Sweep):** 16-step smooth sweep `0 → 127 → 64`. | Smooth continuous stereo panning across the field without zipper noise or stuck pan state. |
| **17** | `0:32.00` | `30720–32640` | 4/4, 120 | Ch 4 | **`CC 1` Modulation (Vibrato):** `Lead 1 (Square)` holds `A4` then `E5` while `CC 1` ramps `0 → 110 → 0`. | Parsed as `Modulation` in `TrackEffect`; verify vibrato in SF2 A/B monitor and toggle behavior in Track Inspector. |
| **18** | `0:34.00` | `32640–34560` | 4/4, 120 | Ch 4 | **Pitch Bend (Default ±2 Semitones):** `C5` bends smoothly up `+2 st` (`8192 → 16383`, reaching `D5`) and back, then down `-2 st` (`8192 → 0`, reaching `Bb4`) and back. | Verifies default ±2 semitone bend scaling and smooth S-DSP `PitchSlide` register updates without pitch sticking. |
| **19** | `0:36.00` | `34560–36480` | 4/4, 120 | Ch 4 | **`RPN 0` Pitch Bend Sensitivity (±12 Semitones):** Sends `CC 101=0, CC 100=0, CC 6=12, CC 38=0` (then RPN null), bends `C5 → C6 → C5` and `C5 → C4 → C5`, then restores ±2 st. | Verifies `MidiParser` RPN 0 coarse/fine sensitivity parsing and full-octave S-DSP pitch slides. |
| **20** | `0:38.00` | `36480–38400` | 4/4, 120 | Ch 4 | **Mid-Track Program Change & Bank Select (`CC 0`/`CC 32`):** Switches Ch 4 to **Trumpet (GM 56, Bank 0)** on Beat 1 (`C5-E5-G5`), then **Vibraphone (GM 11, Bank 1 MSB)** on Beat 3 (`G5-E5-C5`), then restores Square Lead (GM 80, Bank 0). | Verifies mid-track `SetVoice`/SRCN switching, Bank Select metadata, and graceful Bank 1 → Bank 0 fallback when a SoundFont lacks Bank 1. |

### Phase 4: Tempo, Time Signatures & Percussion (Bars 21–30)
*Exercises variable tempo maps, non-4/4 meters, GM drum detection, hardware noise, and `DrumBaker`.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **21** | `0:40.00` | `38400–40320` | 4/4, 90 → 150 | Ch 1, 2 | **Abrupt Tempo Jumps:** Tempo drops to `90 BPM` on Beat 1, then snaps to `150 BPM` on Beat 3 over Piano + Bass 8th-note groove. | Instant slowdown and speedup with exact millisecond conversion and zero drift between tracks. |
| **22** | `0:42.13` | `40320–42240` | 4/4, 150 → 90 | Ch 1, 2 | **Continuous Ritardando:** 8 progressive tempo events (`150, 141, 132, 124, 116, 108, 99, 90 BPM`) across the bar; resets to `120 BPM` at Bar 23. | Smooth deceleration across 8 tempo steps; post-bar timing stays locked in sync. |
| **23–24** | `0:44.19` | `42240–45120` | **3/4**, 120 | Ch 1, 2 | **Time Signature `3/4` (Waltz):** Two 3-beat bars (`1440` ticks each) — Bass on Beat 1, Piano triads on Beats 2 & 3. | Verifies `TimeSignatureEvent` (`3/4`) parsing and 3-beat bar feel. |
| **25–26** | `0:47.19` | `45120–48000` | **6/8**, 120 | Ch 1, 2 | **Time Signature `6/8` (Compound Duple):** Two 6-eighth bars (`1440` ticks each, accented beats 1 & 4). Note: `4 × 1440 = 5760 = 3 × 1920`, landing Bar 27 back on an exact `4 × PPQ` boundary (`48000` ticks). | Verifies non-4 denominator (`2^3 = 8`) parsing and exact bar realignment upon returning to 4/4. |
| **27** | `0:50.19` | `48000–49920` | 4/4, 120 | Ch 10 | **GM Percussion Roll Call:** 8 distinct Ch 10 drum pieces in sequence: Kick (`36`), Snare (`38`), Closed HH (`42`), Pedal HH (`44`), Open HH (`46`), Low Tom (`45`), Mid Tom (`47`), High Tom (`50`). | `DrumDetector` flags Track 8 as percussion; tests fixed drum pitch, bundled auto-drum assignment (`Hat Pedal`, `Hat Open 1`, etc.), and S-DSP hardware noise detection (`$3D` NON bit) on noise-like percussion. |
| **28–30** | `0:52.19` | `49920–55680` | 4/4, 120 | Ch 2, 10 | **Rock Groove (`DrumBaker` + Additional Cymbals/Clap):** Adds Crash (`49`), Ride (`51`), Hand Clap (`39`), plus 6+ exact simultaneous Kick+Closed HH (`36+42`) and 6+ Snare+Closed HH (`38+42`) hits at consistent velocities. | Exceeds `drumBakeMinHits = 5` within 0 ticks → `--drum-bake-report` bakes `C1 + F#1` and `D1 + F#1` combos, eliminating 20 S-DSP key-ons across the song. |

### Phase 5: `midi2spc` Optimizers & Sequence Compression (Bars 31–38)
*Targeted patterns engineered to exercise `ChannelPacker`, `EchoOptimizer`, and `SequenceCompactor`.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **31–32** | `0:58.19` | `55680–59520` | 4/4, 120 | Ch 5, 6 | **Hocket Channel Packing (`ChannelPacker`):** `Hocket Flute` (Ch 5, Beats 1 & 3) and `Hocket Clarinet` (Ch 6, Beats 2 & 4) strictly alternate (300-tick notes, 180-tick / 187.5 ms gaps `>> minHocketGapMs = 15 ms`). | Both tracks remain strictly monophonic and non-overlapping song-wide → packed onto 1 S-DSP voice with clean per-note SRCN switching (`channelsFreed >= 1`). |
| **33–34** | `1:02.19` | `59520–63360` | 4/4, 120 | Ch 4 | **Hardware Echo Extraction (`EchoOptimizer`):** 6 crisp Lead notes (`C5 E5 G5 B5 A5 G5`, dur 120 ticks, vel 116) each followed **exactly 120 ticks (125 ms → `EDL = 8`)** later by an identical-pitch/duration echo note at vel 54. | Triggers `EchoOptimizer` delay detection (`EDL = 8`, `EFB`, `EVOL`, FIR, echo ARAM buffer) and removes redundant MIDI echo notes. |
| **35** | `1:06.19` | `63360–65280` | 4/4, 120 | Ch 1, 2 | **Subroutine Pattern A (C Major):** Self-contained 4/4 melodic bar (8 Piano + 4 Bass notes, all ending at offset `1860 < 1920`, aligned to exact `4 × PPQ` boundary). | Baseline routine body stored once by `SequenceCompactor` / `SpcSequenceEncoder`. |
| **36** | `1:08.19` | `65280–67200` | 4/4, 120 | Ch 1, 2 | **Exact Whole-Bar Subroutine Repeat:** Verbatim copy of Bar 35. | Folded into a compact `Call`/`Return` subroutine invocation (`subs >= 1`). |
| **37** | `1:10.19` | `67200–69120` | 4/4, 120 | Ch 1, 2 | **Transposed Whole-Bar Subroutine Repeat:** Exact copy of Bar 35 with all Piano & Bass pitches shifted `+2` semitones (D major). | Reuses the same subroutine via `Patch` + `Call` transposed folding (`enableTransposedSubroutines`). |
| **38** | `1:12.19` | `69120–71040` | 4/4, 120 | Ch 1, 2 | **Multi-Call Exact Subroutine Repeat:** Verbatim copy of Bar 35 again. | Confirms multiple calls to the folded subroutine return cleanly to the main sequence. |

### Phase 6: Overload Stress Test, Voice Stealing & Finale (Bars 39–42)
*Pushes past the SNES S-DSP 8-voice hardware ceiling, then resolves cleanly.*

| Bar | Time | Ticks | Meter / BPM | Active Ch | What Is Tested | Expected Result / What to Check |
|---:|---:|---:|---|---|---|
| **39–40** | `1:14.19` | `71040–74880` | 4/4, 120 | Ch 1, 2, 3, 4, 7, 10 | **>8-Voice Overload & Smart Voice Stealing (Peak = 13 simultaneous notes + Sustain tails):** Bass (`1`) + Strings pad (`3`) + Piano `0,4,7` triads with Sustain Pedal (`3` held + `3` ringing tails) + Electric Piano unison doubles at vel 58 (`3`) + High Lead melody + 125 ms echo (`1–2`) + Drums (`2`). | **Barebones (`--barebones`):** triggers ~20 voice steals/truncations while keeping 0 dropped notes and preserving melody/bass priority.<br>**Default Optimized:** triggers Dynamic-mode `ChordMerger` + `EchoOptimizer` (unison & delayed echo) + `ChannelPacker`, collapsing polyphony back within 8 voices (0 steals in GM-lite; 5 steals with multi-layer SoundFont). |
| **41** | `1:18.19` | `74880–76800` | 4/4, 120 | Ch 1, 2, 3, 4, 5, 6, 10 | **Balanced 8-Voice Full Ensemble Finale:** Peak 7 simultaneous voices combining Bass, Piano, panned Strings, alternating Hocket Flute/Clarinet fills, Lead pitch-bend scoop, and Tom/Snare drum fill. | Full-band musical test right at the S-DSP sweet spot without voice stealing; verifies mix balance and all tracks playing together cleanly. |
| **42** | `1:20.19` | `76800–78720` | 4/4, 120 | Ch 1, 2, 3, 10 | **Final Cadence & Clean Decay:** Resolved C-major chord (Bass `C2`, Piano `C4-E4-G4` with Sustain pedal lift on Beat 3, Strings `C5` fading out via `CC 7` `100 → 20`, Crash `49` + Kick `36`) followed by 1 beat of decay tail. | Clean ending with no stuck notes, no abrupt clip at EOF, and `sequenceEnded=yes`. |

---

## Suggested CLI Validation Commands

Run from the `MIDI2SPC Compactor` repository root:

```sh
# 1. Basic parse & polyphony stats
./build/cli/Debug/midi2spc --stats --budget tests/fixtures/midi2spc_test_suite.mid

# 2. Default optimized vs. barebones (compare note counts, subroutines, and steals: 0 vs 20)
./build/cli/Debug/midi2spc --spc-report tests/fixtures/midi2spc_test_suite.mid
./build/cli/Debug/midi2spc --spc-report --barebones tests/fixtures/midi2spc_test_suite.mid

# 3. Drum baking verification (verifies C1+F#1 and D1+F#1 baked combos)
./build/cli/Debug/midi2spc --drum-bake-report tests/fixtures/midi2spc_test_suite.mid

# 4. Musical fidelity & emulated S-DSP audio audit (first 32 bars)
./build/cli/Debug/midi2spc --audit-fidelity tests/fixtures/midi2spc_test_suite.mid

# 5. SoundFont extraction, multi-layer voices, hardware noise & pitch accuracy audit
./build/cli/Debug/midi2spc --spc-report --soundfont gui/Resources/SoundFonts/GeneralUser-GS.sf2 tests/fixtures/midi2spc_test_suite.mid
./build/cli/Debug/midi2spc --audit-pitch --soundfont gui/Resources/SoundFonts/GeneralUser-GS.sf2 tests/fixtures/midi2spc_test_suite.mid

# 6. Full optimizer/validation exercise matrix
./build/cli/Debug/midi2spc --exercise tests/fixtures/midi2spc_test_suite.mid
```
