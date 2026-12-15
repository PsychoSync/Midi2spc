# Midi2spc

Midi2spc converts Standard MIDI Files and tracker modules (`.mod`, `.s3m`,
`.xm`, `.it`) into `.spc` files that play on a SNES. It fits the music into the
SNES's 64 KB audio RAM (ARAM) and the S-DSP's eight voices, and ships as a
native macOS app (`Midi2spc.app`) and a command-line tool (`midi2spc`).

The app can:

- Load a MIDI file or tracker module, preview the original next to the SNES
  conversion, and switch between them in the monitor.
- Play the converted SPC live through `snes_spc`, with a per-channel ON/OFF
  switch for each of the eight S-DSP voices. Muting a channel does not restart
  playback.
- Export the original module, the SPC conversion, or both as WAV or MP3
  (256 kbps stereo).
- Choose how far tracker samples may be downsampled to fit ARAM, and see the
  sample rate in use.

The optimizer and the file menus adapt to the format loaded. A MIDI file shows
the MIDI controls. A tracker module shows the tracker controls and labels every
view with its own format name. The optimizer stays empty until a file is loaded.

## Project layout

- `core/` contains the `midi2spc::core` library and `SongIR`.
- `cli/` contains the `midi2spc` executable.
- `tests/` contains Catch2 unit tests.
- `gui/` contains the native SwiftUI macOS application (`Midi2SpcApp.swift`),
  the Objective-C++ bridge (`Midi2SpcBridge.mm`) with the live SPC player, and
  the app icon and bundled sample resources.
- `TrackerLoader` and `TrackerUnroller` read tracker modules through libxmp and
  unroll patterns, effects, and envelopes into the same `SongIR` that MIDI uses.
  `TrackerSamplePipeline` conditions tracker samples for BRR, and
  `TrackerSampleDownsampling` holds the user-selected downsampling floor.
- `OriginalRender` renders a tracker module natively through libxmp for the
  monitor, and `AudioExport` writes WAV and MP3 files.
- `ChordMerger` detects recurring exact or pitch-shifted triads/chords,
  replaces qualifying clusters with trigger notes, and accounts for baked
  sample bytes in the SNES ARAM budget.
- `EchoOptimizer` removes redundant echo/unison MIDI notes and calculates
  S-DSP EDL, EFB, EVOL, FIR, and ARAM requirements.
- `ChannelPacker` hocket-interleaves non-overlapping monophonic tracks with
  per-note SRCN switching and an envelope-release gap.
- `VoiceAllocator` distributes optimized notes across the eight S-DSP
  channels with configurable priorities and voice stealing.
- `BrrCodec` reads mono/stereo 16-bit WAV PCM, applies pre-emphasis, and emits
  loop-aligned 16-sample BRR blocks. Its bundled GM-lite fallback synthesis
  keeps MIDI conversion self-contained when source WAVs are unavailable.
- `SpcCompiler` bakes merged chords, trims one-shot samples, applies per-track
  and per-drum-note sample-rate caps, emits the custom SPC700 score driver, and
  writes 66,048-byte ID666 `.spc` files.
- `SoundFontBank`, `Sf2SampleExtractor`, and `Sf2MidiPreviewRenderer` load SF2
  and SF3 presets with vendored TinySoundFont, resolve each note to its native
  sample span, and render the Original-SF2 A/B monitor. `SampleConditioning`
  resamples, loops, and trims those spans for BRR; `Sf2SampleExtractor` still
  bakes merged chords and renders notes that have no native zone.
- `SongSplitter` creates equal, time-based, or bar-based source slices and
  recompiles every part so the GUI reports actual per-part ARAM usage.

## Build

```sh
cmake -S . -B build -G Xcode
cmake --build build --parallel --config Release
```

On macOS, the Xcode generator builds `core`, `cli`, `tests`, and the
`Midi2spc.app` bundle. Without the Xcode generator, CMake builds the existing
command-line and test targets only. The first configure fetches and builds
libxmp 4.7.4 (`cmake/Libxmp.cmake`), so it needs network access.

The application embeds blargg's `snes_spc` 0.9.0 emulator. Preview playback runs
on a background thread and feeds `AVAudioEngine` through a ring buffer, so
muting a channel changes the sound while playback continues. Original tracker
playback and tracker rendering use libxmp.

MP3 export uses LAME when it is installed (`brew install lame`). CMake finds
`libmp3lame` and `libmpg123` and enables MP3 output. Without LAME the app still
builds, and the MP3 option is unavailable.

The app bundles `GeneralUser-GS.sf2` and selects it as the default Original
MIDI SoundFont. A user-selected SoundFont stored in settings takes precedence;
loading another `.sf2` does not overwrite the bundled fallback.

MIDI parser output always represents logical MIDI channels as separate tracks.
Format 0 files or Format 1 tracks containing multiple channels are expanded
into one `SongIR::Track` per channel, with notes, program changes, controller
events, sustain spans, names, and drum detection remapped consistently. Tempo
and time-signature events remain song-global.

A note-on without a note-off sounds until the end of its track, and every note
keeps at least one tick, so the allocator never silently drops a note.

TinySoundFont is vendored as the MIT-licensed single-header
`core/third_party/tsf.h`. Its implementation is isolated in
`SoundFontBank.cpp`; no public `core/` header exposes TinySoundFont state.
SF3 files (Ogg Vorbis compressed samples) are decoded with the vendored
MIT/public-domain `core/third_party/stb_vorbis.c`, which `SoundFontBank.cpp`
includes ahead of `tsf.h` so TinySoundFont compiles its SF3 decoder.

SoundFont playback follows the SoundFont 2 rules TinySoundFont implements:
sample loop modes, key and velocity zones, and tuning generators. MIDI
pitch-bend sensitivity comes from RPN 0 (default ±2 semitones), and pitch
bends are rendered with that range. Merged chords bake from the instrument of
their lowest note, including its bank, so identical shapes from different
instruments stay separate.

## macOS app

- **Monitor (top right):** for a MIDI file the two sources are **A: Original
  SF2** and **B: SNES SPC700**. For a tracker module the A source is named after
  the format, **Original XM**, **Original IT**, **Original S3M**, or
  **Original MOD**, and plays the module natively through libxmp.
- **Live SPC preview:** the **CH0–CH7** S-DSP activity panel has an ON/OFF switch
  per voice. Toggling a channel applies to the playing preview immediately.
- **Optimizer:** empty until a file is loaded, then shows the controls for that
  format. A MIDI file shows the SoundFont, drum, chord, and echo controls. A
  tracker module shows **Sample Downsampling**, which lists Off (Full Rate),
  High Quality (16 kHz min), Balanced (8 kHz min, the default), Compact
  (6 kHz min), and Maximum Fit (4 kHz min, opt-in). The panel shows the sample
  rate in use, and lower floors fit larger modules at the cost of
  high-frequency brightness.
- **File → Export to…:** writes WAV or MP3 of the original, the SPC conversion,
  or both. MP3 defaults to 256 kbps stereo.

## Core library API

Host applications can integrate the core without the CLI or macOS GUI:

```cpp
#include <midi2spc/Compiler.h>

midi2spc::OptimizerConfig config;
midi2spc::CompilationResult result =
    midi2spc::Compiler().compile(songIR, config);
```

`CompilationResult` contains the optimized song, merged samples, echo and
channel-packing reports, channel allocations, voice steals, ARAM usage, and
the compiled 66,048-byte SPC image. Public `core/` headers contain only
portable C++/standard-library dependencies and do not include AppKit,
Foundation, Swift, Objective-C, or CLI headers.

For SF2/SF3-backed conversion, set
`OptimizerConfig::soundFontPath` and explicitly enable
`OptimizerConfig::useSoundFontForSpc`. This conversion option is off by
default; loading a SoundFont alone only enables Original MIDI playback.

SoundFont voices play the bank's native sample data, not rendered notes:

- A note's preset is its bank and program. Percussion uses the GM drum preset
  (bank 128, program 0) when the font has one. When the font lacks the bank, the
  note uses bank 0 with the same program, as General MIDI synths do. If neither
  exists, or no zone covers the key and velocity, the note uses its bundled
  sample and the export reports which fallback was used. A missing preset no
  longer stops the export.
- Every zone that a note resolves to (preset, key, velocity) is a layer, and
  each layer is its own S-DSP voice, as TinySoundFont plays them. A note with
  two layers takes two channels and counts twice toward polyphony and steals.
  Layers share sample data when they name the same span. Many GM fonts layer
  heavily (GeneralUser-GS: 170 of 287 presets). The app's **Play All SoundFont
  Layers** switch, or `--first-layer-only` in the CLI, plays only the first
  matching zone and uses fewer voices. Each zone names a sample span in the
  SoundFont. Notes that share a span, fine tuning, and envelope share one
  BRR sample, so a song's sample count is the number of distinct spans it uses.
  The GUI and CLI reports list each sample's rate, root key, and size.
- Pitch uses the zone root key (`overridingRootKey` or the sample's original
  pitch), coarse and fine tuning, and key tracking. Sub-semitone tuning is
  stored in the BRR tuning register; notes are pitched by the S-DSP formula.
- The stored rate is the lowest that keeps every audible source frequency. A
  note played `r` times faster than its source moves source content up to
  16 kHz / `r` into the audible band, so only that band is stored. Rates are
  capped at 32 kHz; `soundFontMelodicSampleRate` and
  `soundFontPercussionSampleRate` are the caps.
- `trackSampleRateCaps` (by track index) and `drumSampleRateCaps` (by MIDI
  note) lower the stored rate further. A voice is stored at the lower of its
  native rate and its cap, and a sample shared by voices with different caps
  uses the lowest. Absent entries are native, and a cap at or above the native
  rate changes nothing.
- Loops are stored as whole 16-sample blocks that hold exactly one source cycle.
  A loop of at least one block is stored at a lower rate so its period is kept.
  A loop shorter than one block is repeated to whole blocks at the source rate.
  Earlier builds dropped such loops, which turned a sustained note into a few
  milliseconds of sound.
- Volume envelopes map to the S-DSP ADSR. A sustain below -24 dB is a decay to
  silence: the decay phase stops at full level and the sustain rate carries the
  whole decay. Sustain levels above -24 dB hold at the nearest of the eight
  S-DSP levels. The decay phase cannot be slower than a 0.5 s time constant, so
  a long decay to a level above -24 dB still decays faster than the SoundFont.
- One-shot samples (SoundFont natives and bundled non-looping samples) are
  trimmed only when `smartSampleTrim` is on, which is off by default. Leading
  silence under about -60 dBFS (33 LSB) is removed at every level, one
  millisecond before the attack is kept. The sample then ends where its 10 ms
  RMS envelope last rises above the level's threshold below the peak, with a
  fade-out to zero at the cut. The note-needed crop then applies to the trimmed
  sample. Loops are never trimmed, and the rate is unchanged. The level is
  `smartSampleTrimLevel`, default Safe, which the app exposes and the CLI sets
  with `--smart-trim`:

  | Level      | CLI                | App level | End threshold | Fade-out | Minimum kept |
  |------------|--------------------|-----------|---------------|----------|--------------|
  | Safe       | `--smart-trim safe` | 0         | -50 dB        | 40 ms    | 10 ms        |
  | Balanced   | `--smart-trim balanced` | 1     | -40 dB        | 30 ms    | 5 ms         |
  | Aggressive | `--smart-trim aggressive` | 2   | -30 dB        | 15 ms    | 3 ms         |
- Loops are played as a block of whole 16-sample BRR blocks. The stored rate is
  chosen so the loop is an exact multiple of 16 samples, so the loop period and
  pitch are exact. Loop points come from the SoundFont, not from re-detection.
- Attack, decay and sustain map onto the S-DSP ADSR registers. Release maps to
  an S-DSP GAIN exponential decrease chosen from the zone's release time, and
  is sent at key-off. Sample attenuation is applied to the PCM.
- Pan uses the zone's pan generator with the equal-power law TinySoundFont
  applies (√(0.5 ∓ pan) per channel), written as per-voice left/right volumes.
  A centered note is therefore scaled by √½ per channel.
- Known limits: hold and delay are ignored, and key tracking other than 0 or
  100 percent is approximated to the nearest semitone.

S-DSP voices and driver timing: the sequence driver keeps every event on the
timer's 1 ms clock, including dense chords, and each noise voice's NON bit is
kept across other voices' releases and reloads. Both are covered by tests
that compare each onset to its scheduled millisecond and check the noise bit
at every noise hit.

Hardware noise: a sample that is noise (no periodicity at lags 8–512) is
replaced by the S-DSP's own noise generator (`$3D` NON bit, LFSR clocked from
FLG). The sample is stored as a silent 9-byte block, so it costs almost no
BRR space. The noise clock is chosen per song from the sample's autocorrelation,
so the level and colour match the source only approximately. Set
`OptimizerConfig::useHardwareNoise` to `false` to keep BRR noise.

The noise voice's volume carries the source level: the sample's RMS divided by
the full-scale S-DSP noise RMS (never above 1). Without this, a quiet SoundFont
hi-hat would play at full-scale noise level. The track row in the app shows
"S-DSP hardware noise" in place of the sample name when a track uses it.

BRR encoding uses the S-DSP predictor filters 0-3 with a closed-loop search
over every filter and range, mirroring `snes_spc`'s decoder, so it reproduces
the decoded waveform rather than just the nearest 4-bit values. Looping
samples are encoded in up to three passes so the loop-start block resumes from
the state the loop end leaves behind.

Over-budget SoundFont samples are reduced by re-conditioning them from the
source at a lower rate, which keeps loop alignment; PCM is never averaged
after encoding. Universal placeholder mode still takes precedence over
SoundFont extraction and shares one 18-byte BRR sample.

Mix normalization: before export, the compiler simulates the S-DSP mix sample by
sample (envelopes, pitch stepping, loops, noise, per-voice volumes; echo and
pitch modulation are not modeled) and scales all velocities by
`mixPeakTarget / simulatedPeak` (default target 0.92 of full scale). The
measured peak of exported SPCs is slightly lower than the target (0.87 for the
test songs), and nothing clipped. Set `OptimizerConfig::normalizeMixPeak` to
`false` for the older per-voice headroom (velocity divided by the peak voice
count), which is quieter.

SoundFont sample table: each MIDI track and drum piece that plays a native
sample has a row with its preset (`Bank b · Program p · name`, or
`Percussion · name` for the drum preset), the number of distinct samples, their
exact BRR bytes (`9 * ceil(frames / 16)`), the stored rate and root key, the
loop points, and a 160-point peak waveform of its longest sample. Analysis
sizes every sample from its frame count without BRR-encoding it or running the
mix normalization, so it does not encode; the export still normalizes. The
sample pool matches the export exactly. The sequence can differ by a few bytes
(14 and 28 bytes in the songs tested), because the normalization gain scales
the note velocities. The SPC image is built on the first export or preview.

**Convert SoundFont to BRR** encodes a song's SoundFont samples into the cache
(`OptimizerConfig::soundFontCacheDirectory`), one encode per distinct sample
with progress per row, so the next export reuses them. A sample is cached by
its span, tuning, envelope, stored rate, and the number of source frames kept.
A one-shot cropped to its notes has its own entry, and full-length entries keep
the same key as the whole-font converter writes. The converter takes a trim
level (`SoundFontConversionOptions::smartTrim`, set by the CLI's
`--smart-trim`): with a level it stores each one-shot trimmed at that level and
every other sample whole; without one it stores every sample whole. Entries are
keyed by level, so an export reuses only entries made at its own setting.

## Bundled AddmusicK samples

`Midi2spc.app` bundles 651 BRR samples under
`Contents/Resources/BRR_samples_pack`. AddmusicK files are read without
re-encoding: the two-byte little-endian loop offset is removed from the SPC
payload, while ADSR1, ADSR2, GAIN, tuning, and subtuning are imported from the
folder's `!patterns.txt`. The MIDI Tracks Inspector preserves the original
category hierarchy in nested sample menus. Selecting multiple tracks and
choosing one sample assigns that sample to the whole selection, sharing one
SRCN directory/data entry in ARAM.

Drum tracks do not show a melodic-track sample picker. Percussion uses the
sample selector beside each GM drum piece, including multi-piece assignment.
The MIDI Track Inspector's multi-track menu can also merge selected tracks;
pitch-bend, sustain, and continuous-controller conflicts require an explicit
warning confirmation.

## Procedural synth

General MIDI programs 16-23, 38-39 and 80-103 can play a single-cycle waveform
synthesized by the converter instead of a SoundFont or AddmusicK sample
(`core/src/ProceduralSynth.cpp`). Fifteen waves (sine, triangle, saw, soft saw,
square, two pulses, organ, bell, hollow, bass, fifths) are bandlimited additive
cycles of 16, 32 or 64 samples with S-DSP Gaussian pre-emphasis, DC removed and
peaked at 13500. They are BRR-encoded greedily; each candidate must not
overflow and must settle over four decoded loops. Programs that share a wave
share one BRR copy and one directory entry, and each keeps its own sample-table
row for ADSR, GAIN, release, echo and vibrato, so the 34 programs need about 270
bytes of BRR. Measured fidelity of the encoded waves is 17-39 dB SNR against the
synthesized target. The spec's rule that block 0 must use filter 1-3 was relaxed
(filter 0 is also tried, and the block 0 seed is refined to the cycle's end
state), because the stricter search gave 3-6 dB on several waves.

Two ways to use them:

- **Per track:** the track sample menu's **Procedural Synth** submenu assigns
  `procedural:<gm>`. The track's notes are played with the program's envelope,
  octave, release, echo and vibrato.
- **Automatic:** **Use When ARAM Is Full** in the same menu, or
  `OptimizerConfig::proceduralFallback` (CLI `--procedural-fallback`). When the
  first conversion does not fit ARAM, it runs again with the SoundFont melodic
  notes of those programs replaced by their procedural sample.

Driver support: a program with a release gain sends that GAIN code at key-off
instead of KOFF. A program flagged for echo sets its voice's EON bit; a song
without its own echo gets a 2 KB echo buffer (EDL 1) only when such a program is
used, and its other voices stay dry. Vibrato runs a triangle LFO per channel,
updated every four milliseconds, that moves the pitch by up to about ±27 cents
around the note. Pitch slides on a vibrato voice are overwritten by the LFO
until its next note. Drums and percussion are not procedural.

## Sequence compression

The SPC sequence is a compact bytecode run by a small SPC700 interpreter in the
driver (`core/src/SpcSequenceEncoder.cpp`). Single operations are an opcode and
operands: `Wait` (128 to 255 ms), `SetVoice` (hardware-noise samples),
`Call`/`Return` for subroutines, `Patch` for transposed calls, and `Jump` for
loops. Opcodes `0x40`-`0x7F` are channel families, `0x40 | kind << 3 | channel`,
so the channel costs no operand byte: `NoteOff` (no operands), `NoteOn` (pitch,
left and right volume), `NoteOnMono` (pitch and one volume byte, when both
channels match), `NoteOnSameVol` (pitch only, when the channel's volume registers
already hold the note's volume), `PitchSet`, `VolumeSet`, `SetSample` (the sample
index; the driver reads the sample's SRCN, ADSR and GAIN from a per-sample table
placed after the code: 4 bytes per sample, or 8 when the song has procedural
vibrato or a per-voice echo send, which adds the flags and the vibrato step), and
`Release` (the GAIN decay code). Opcodes `0x80`-`0xFF` are one-byte waits of 1 to
127 ms. A note costs 3 to 5 bytes plus its waits.

The encoder tracks what each channel's volume registers hold. It forgets that at
subroutine calls, returns and loop targets, where the driver's registers are no
longer known, so the next note or volume change sends its volume in full.

Compression is lossless first. Bars whose events, relative millisecond timing,
and sample identities match exactly are stored once as a subroutine and called
where they repeat, and this is only used when the call form is smaller.
Transposed matches reuse one subroutine and patch its pitch bytes before the
call. If the lossless sequence plus the sample pool, directory, and echo exceed
the 64 KB budget, the compiler retries with the configured quantization
(`targetPpq`) and controller thinning, and keeps whichever result is smaller.
Songs that already fit are therefore never quantized or thinned.

The sample directory starts at `$0200`, and the driver follows the populated
directory entries, so neither uses the SPC700 hardware stack in page 1.
ARAM reporting and the GUI use the actual compiled sequence size, and
diagnostics keep the raw-to-compressed comparison.

Limits: folding only merges whole-bar repeats across all channels together.
Repetition confined to one track is not folded yet, and neither is a
whole-song loop that is repeated verbatim without bar alignment. Those need
per-channel sequence streams.

Experimental: `--per-voice` (tracker songs) encodes one sequence stream per
S-DSP voice, so the voice costs no opcode bytes and identical bars on different
voices share one routine. It is off by default. The encoder keeps it only when
it is smaller than the single stream. On the 17-module sweep it saves about 3%
of sequence bytes, and it does not yet meet the driver's timing target (a few
milliseconds of lag, with occasional larger steps), so the default stays on the
single stream.

## Dense-MIDI workflow

The optimizer can disable individual MIDI tracks interactively and reports
SNES sample/ARAM overages as structured warnings and blockers without aborting
analysis. Enable **Universal Placeholder BRR** for low-cost preview playback,
or use the **Compromises** controls to share GM-family samples and cap SRCN
usage. SPC export is enabled only when both the 256-sample and 64 KB ARAM
hardware limits are satisfied.

Over-budget songs can be divided into exact equal, time, or bar-based parts.
Empty boundary definitions use equal parts. Each part is passed through the
full compiler, so its displayed ARAM and sample count are actual results, not
an estimate. Once every part fits, **Export Parts** writes one valid SPC per
part.

For a MIDI file, the monitor transport switches between **A: Original SF2** and
**B: SNES SPC700** while retaining the playback position. For a tracker module
the A side is **Original XM/IT/S3M/MOD**. Each track row can
also solo-preview its original notes through the loaded SoundFont. Every split
part has its own SPC play button; **Isolate** opens the exact tick range in an
independent project window. **File > New Project** always creates empty,
independent window state.

The MIDI Tracks Inspector exposes detected MIDI controllers, pitch bend, and
sustain as nested per-effect On/Off menus. Disabling an effect removes its
events from compilation and Original preview so its sequence/voice impact can
be evaluated immediately.

## Functional MIDI exercise

Run the complete optimizer/validation matrix on one or more MIDI files:

```sh
./build/cli/Debug/midi2spc --exercise song1.mid song2.mid
```

The matrix checks parsing, chord/echo processing, channel packing, 8-voice
allocation, sequential versus parallel conversion, universal BRR collapse,
sample-count reduction, track muting, drum auto-detection, essential-drum
filtering, export validity, and soft ARAM/SRCN reporting. Each row also
reports per-pass timings
(`chord/echo/packing/voices/SPC`) and exits non-zero on a failed invariant.

Run the stricter musical-fidelity matrix with:

```sh
./build/cli/Debug/midi2spc --audit-fidelity song1.mid song2.mid
```

This audit inspects the first 32 bars by source track and 1-based MIDI channel,
then compares the source pitch multiset with allocated and emitted SPC700
note-ons. It exercises dynamic, no-steal, chord, echo, hocket, compression,
placeholder-BRR, and sample-reduction cases and verifies the 8-voice ceiling.

Dynamic voice allocation is enabled by default. It keeps each source note-on
in the sequence, truncates a victim tail only when the local S-DSP pool is
actually overloaded, and reserves stable channel pools by MIDI track while a
section fits. It preserves source MIDI-channel identity separately from routed
S-DSP channels so sustain, controller, and hocket operations cannot be
accidentally detached by channel remapping.

When a song already fits, Dynamic mode keeps the original PPQ and the
continuous-controller stream, and the sequence is encoded losslessly. Lossy
reductions (quantization, controller thinning) are only applied when the
lossless sequence exceeds the ARAM budget.
**Use All Available Voices** additionally enables maximum sustain-tail use and
round-robin distribution across the eight hardware channels. A sustain tail is
only a note whose key is released and whose sound the pedal holds; a note whose
key is still down is never cut to make room. Steals are reported as
`soundingCuts` (held notes cut short, which only happens when more than eight
notes sound at once) and `truncated` (tails cut short).

The fidelity audit also renders each S-DSP channel through `snes_spc` and
checks every expected note window for actual non-silent PCM. This catches
wrong KOFF/KON ordering, timer-scale drift, stereo preview truncation, and
driver stalls that note-count-only checks cannot detect.

## Reset, bare conversion, and blocked-preview playback

- **Reset All Settings** clears the current MIDI, SPC image, playback engine,
  SoundFont, sample assignments, split state, preview caches, optimizer state,
  and cached extraction/render contexts. A newly opened project starts empty.
- **Disable All Optimizations** keeps dynamic hardware-safe allocation but
  disables chord baking, echo extraction, hocketing, sequence compression,
  controller thinning, sample reduction, sample trimming, sample-rate caps,
  SoundFont SPC samples, and automatic bundled-sample assignment.
- If a whole project cannot export, SPC preview is still available. The bridge
  recursively subdivides the song until each playback segment fits 64 KB,
  renders every segment through `snes_spc`, and stitches the stereo PCM.
  Preview-only segments do not enable export.
- Explicit split-part rows use the same adaptive preview behavior even when
  the named part itself is not exportable.
- **Auto-Assign Bundled BRR Samples** matches track names and GM program
  families to the bundled category tree. Manual track assignments override
  automatic matches, and drum samples remain per-piece.
- Each melodic MIDI track has an octave transpose stepper. The
  **Dynamic Sample Octave Switching** option switches AddmusicK variants such
  as `Acoustic Piano C2/C3/C4/C5` per note, while drum-note numbers are never
  transposed. AddmusicK tuning/subtuning bytes are interpreted as fractional
  16-bit tuning rather than whole-semitone offsets, preventing C4 samples from
  unexpectedly clamping higher melody notes.
- MIDI Tracks and Drums & Percussion provide Select All/None, Original MIDI
  Note audition, and BRR Note audition controls. Drum sample menus are rooted
  at `Drum Kit`; percussion notes always use the sample's fixed AddmusicK pitch
  multiplier and exact ADSR/GAIN metadata.
- **Auto-Assign Drum Samples** maps each detected GM percussion note to a named
  bundled Drum Kit BRR and displays the selected path. Pedal Hi-Hat maps to
  `Hat Pedal`, Open Hi-Hat maps to `Hat Open 1`, and similar kick/snare/tom/
  cymbal defaults are deterministic rather than generic family matches.
- Split boundary mode defaults to **Maximum Capacity**, recursively creating as
  many exportable parts as required. Manual bar/time steppers update estimates
  immediately.

The repeatable `--preview-search` mode exercises placeholder, bundled-sample,
no-drum, chord, echo, and hocket strategies across 2–64 equal parts. Cinema
Show's current project measured:

- Placeholder BRR, no drums: 48/48 valid, 59,328-byte worst part.
- Auto-matched bundled BRR, no drums: 64/64 valid, 63,622-byte worst part.
- Placeholder BRR, full instrumentation: 64/64 valid, 57,585-byte worst part.

These searches also render each valid segment and report active-PCM ratio;
they are not treated as a replacement for loading a SoundFont and performing
an A/B listening comparison in the app.

Parallel conversion uses available CPU worker threads for independent BRR
encoding. The channel timeline uses SwiftUI `Canvas`, avoiding thousands of
separate view nodes and allowing the system rendering stack to composite it
efficiently. Direct GPU conversion is intentionally avoided because the
optimization graph and SPC sequencing are serial by dependency; the expensive
independent PCM work is parallelized on the CPU instead.

## Drum/percussion filtering

`DrumDetector` combines Channel 10, Roland/Yamaha bank metadata, track-name
keywords, and short repeating pitch heuristics. Parsed tracks expose their
reason and can be manually forced to Auto, Drum, or Melodic in the app. The
GM/GM2 lookup covers MIDI notes 27–87; disabling a detected drum piece removes
its notes before chord merging, voice allocation, sample reduction, and SPC
sequence generation.

## Run

```sh
./build/cli/midi2spc song.mid
./build/cli/midi2spc --stats --budget song.mid
./build/cli/midi2spc --spc-report --soundfont font.sf2 song.mid
./build/cli/midi2spc --render-wav out/song --soundfont font.sf2 song.mid
```

`--spc-report` compiles once and prints ARAM usage, the voice allocation counts
(input, allocated, steals, dropped, emitted NoteOns), one line per BRR sample,
and one `row` line per track or drum piece that plays a SoundFont sample (its
sample count, BRR bytes, whether the cache has every sample, and its loop).
`--defer-encode` runs the same compile the app's analysis uses, which sizes
samples without encoding them.
Optimizer switches for testing one feature at a time: `--barebones` (every
optional optimization off, as the app's auto-fit does for songs that fit),
`--all-voices`, `--no-hardware-noise`, `--smart-trim <safe|balanced|aggressive>`
(trims one-shots at that level; off by default), `--no-normalize`,
`--first-layer-only`, `--auto-bundled-samples` (assign bundled samples to
melodic tracks as the app's automatic assignment does), and
`--procedural-fallback` (when the conversion does not fit ARAM, rerun it with
SoundFont melodic notes of the procedural GM programs replaced by their
procedural sample).
`--drum-bake-report` compiles each song with drum baking on and prints the
baked combos (pieces, dB levels, hits, voices saved, BRR bytes), the drum piece
samples and lengths, the ARAM used against the budget, and onset polyphony
before and after. `--bake-drums` turns baking on for `--spc-report`, using
the drum samples the automatic drum assignment would pick. Those bundled drum
samples are loaded for every drum piece, so compare against
`--bake-drums --drum-bake-budget 0` (the same kit, no baked combos) to isolate
what baking itself adds to the sample pool.
In the app, SoundFont drum notes bake too: each piece plays its SoundFont zone's
PCM, with the zone's playback ratio, so baked combos match what the zone plays.
Assigned BRR drum samples bake the same way. Baked combos share the budget. The
inspector's per-row byte sum may count shared samples more than once.
`--render-wav` writes `out/song_spc.wav` (the emulated exported SPC, with its
peak and clipped-sample count printed) and `out/song.spc`. With `--soundfont` it
also writes `out/song_sf2.wav` (the SoundFont preview) so the two can be
compared. It works without a SoundFont too.
`--audit-pitch --soundfont font.sf2 song.mid` prints, for each SoundFont sample
the song uses, how far the S-DSP playback of its voices is from the ratio the
SF2 zone asks for (mean and max absolute cents, melodic and drum voices), then
a summary. `--drum-octave <midi key|all>:<octaves>` applies a drum octave
offset (repeatable) to `--spc-report` and `--audit-pitch`.

## Tracker modules

`midi2spc` also converts `.mod`, `.s3m`, `.xm`, and `.it` modules. libxmp only
loads the module structures. The tracker unroller then plays patterns, effects,
and volume envelopes into the same IR that MIDI uses, and the sample conditioner
and ARAM fitter produce the SPC.

- Samples are BRR-encoded at up to 32 kHz. When the module does not fit 64 KB,
  the largest samples are downsampled first, and never below the lowest rate you
  choose. The default is 8 kHz (Balanced). Maximum Fit (4 kHz) is opt-in only.
  Off keeps every sample at full rate, so an oversized module is reported as
  overflowing instead of being fitted. The S-DSP pitch ceiling still lowers a
  sample that would play too high.
- Previews follow the same floor: a preview piece lowers its samples only down
  to that rate, then splits into shorter pieces, and uses placeholder BRR only
  as a last resort.
- Bars are cut at tracker pattern starts and every 16 rows, so repeated sections
  fold into subroutines regardless of the module's speed setting.
- When a sample has no main loop, its IT sustain loop becomes the playback loop.
- Modules always compile. The output defaults to the input path with a `.spc`
  extension.

```sh
./build/cli/midi2spc song.it
./build/cli/midi2spc -o out/song.spc --detect-echo-channels song.xm
./build/cli/midi2spc --dump-tracker song.s3m
./build/cli/midi2spc --dump-tracker-samples song.it
./build/cli/midi2spc --dump-tracker-ir song.mod
```

- `-o` sets the output path.
- `--tracker-min-rate <off|16000|8000|6000|4000>` sets the lowest rate a tracker
  sample may be downsampled to (default 8000). `off` keeps full rate. `4000` is
  the opt-in Maximum Fit floor. The app's Sample Downsampling menu sets the same
  value.
- `--detect-echo-channels` merges echo channels into one hardware echo. The
  merged build is kept only if it fits where the plain build does not, or uses
  no more ARAM. Otherwise the merge is reverted and the CLI prints a warning.
- `--dump-tracker` prints the module as libxmp loaded it. `--dump-tracker-samples`
  prints how each sample is conditioned for BRR, including the `9xx` offset
  aliases. `--dump-tracker-ir` prints the unrolled playback: duration, loop point,
  voice channels, note counts, and effects the unroller does not model. The dump
  modes do not write an SPC.
- `--render-preview-wav <out.wav> <song>` renders the SNES playback of a module
  through `snes_spc` to a WAV file, for A/B listening against the original.

In the macOS app, choose **File → Load MIDI / Module…** (⌘O) or drop a file on
the window. The open panel accepts `.mid`, `.midi`, `.mod`, `.s3m`, `.xm`, and
`.it`. **File → Export to…** writes the original module (rendered by libxmp, up
to its first loop), the SPC conversion, or both, as WAV or MP3.

## Test

```sh
ctest --test-dir build -C Release --output-on-failure
```

Open the app directly from Xcode or launch:

```sh
open build/gui/Release/Midi2spc.app
```
