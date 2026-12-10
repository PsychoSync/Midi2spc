#!/usr/bin/env python3
"""
Generate a progressive 42-bar Standard MIDI File (Format 1, TPQN=480)
designed to systematically test midi2spc from bare-minimum notes up to
full SNES S-DSP optimization, voice stealing, and ensemble stress tests.
"""

from __future__ import annotations

import os
import struct
from dataclasses import dataclass, field
from typing import List, Tuple

TPQN = 480


def vlq(value: int) -> bytes:
    if value < 0:
        raise ValueError(f"VLQ value must be >= 0, got {value}")
    out = [value & 0x7F]
    value >>= 7
    while value:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    return bytes(reversed(out))


@dataclass
class TrackBuilder:
    name: str
    channel: int | None = None
    # (abs_tick, order, seq_idx, raw_bytes)
    events: List[Tuple[int, int, int, bytes]] = field(default_factory=list)
    notes_log: List[Tuple[int, int, int, int]] = field(default_factory=list)
    _seq: int = 0

    def __post_init__(self) -> None:
        self.add_meta(0, 0x03, self.name.encode("ascii"), order=0)

    def _push(self, tick: int, order: int, data: bytes) -> None:
        self.events.append((int(tick), order, self._seq, data))
        self._seq += 1

    def add_meta(self, tick: int, meta_type: int, payload: bytes, order: int = 1) -> None:
        self._push(tick, order, bytes([0xFF, meta_type]) + vlq(len(payload)) + payload)

    def set_tempo(self, tick: int, bpm: float) -> None:
        us_per_qn = int(round(60_000_000.0 / bpm))
        self.add_meta(tick, 0x51, us_per_qn.to_bytes(3, "big"), order=1)

    def set_time_sig(self, tick: int, num: int, den: int, clocks: int = 24, thirty_seconds: int = 8) -> None:
        den_pow = {1: 0, 2: 1, 4: 2, 8: 3, 16: 4}[den]
        self.add_meta(tick, 0x58, bytes([num, den_pow, clocks, thirty_seconds]), order=1)

    def add_marker(self, tick: int, text: str) -> None:
        self.add_meta(tick, 0x06, text.encode("ascii"), order=1)

    def program_change(self, tick: int, program: int, bank_msb: int | None = None, bank_lsb: int | None = None) -> None:
        assert self.channel is not None
        if bank_msb is not None:
            self.cc(tick, 0, bank_msb, order=2)
        if bank_lsb is not None:
            self.cc(tick, 32, bank_lsb, order=2)
        self._push(tick, 3, bytes([0xC0 | self.channel, program & 0x7F]))

    def cc(self, tick: int, controller: int, value: int, order: int = 5) -> None:
        assert self.channel is not None
        self._push(tick, order, bytes([0xB0 | self.channel, controller & 0x7F, max(0, min(127, value))]))

    def pitch_bend(self, tick: int, value14: int) -> None:
        assert self.channel is not None
        v = max(0, min(16383, int(value14)))
        self._push(tick, 5, bytes([0xE0 | self.channel, v & 0x7F, (v >> 7) & 0x7F]))

    def set_rpn_pitch_bend_range(self, tick: int, semitones: int, cents: int = 0) -> None:
        self.cc(tick, 101, 0, order=2)
        self.cc(tick, 100, 0, order=2)
        self.cc(tick, 6, semitones, order=2)
        self.cc(tick, 38, cents, order=2)
        # RPN null
        self.cc(tick, 101, 127, order=2)
        self.cc(tick, 100, 127, order=2)

    def note(self, start_tick: int, duration_ticks: int, pitch: int, velocity: int = 100) -> None:
        assert self.channel is not None
        end_tick = start_tick + duration_ticks
        self._push(start_tick, 6, bytes([0x90 | self.channel, pitch & 0x7F, max(1, min(127, velocity))]))
        self._push(end_tick, 4, bytes([0x80 | self.channel, pitch & 0x7F, 0]))
        self.notes_log.append((start_tick, end_tick, pitch, velocity))

    def chord(self, start_tick: int, duration_ticks: int, pitches: List[int], velocity: int = 96, offsets: List[int] | None = None) -> None:
        for i, p in enumerate(pitches):
            off = offsets[i] if offsets else 0
            self.note(start_tick + off, duration_ticks, p, velocity)

    def to_chunk(self, end_tick: int) -> bytes:
        sorted_events = sorted(self.events, key=lambda e: (e[0], e[1], e[2]))
        final_tick = max(end_tick, sorted_events[-1][0] if sorted_events else 0)
        sorted_events.append((final_tick, 9, self._seq, b"\xFF\x2F\x00"))
        body = bytearray()
        prev_tick = 0
        for tick, _order, _seq, data in sorted_events:
            delta = tick - prev_tick
            if delta < 0:
                raise RuntimeError(f"Negative delta {delta} in track {self.name}")
            body.extend(vlq(delta))
            body.extend(data)
            prev_tick = tick
        return b"MTrk" + struct.pack(">I", len(body)) + bytes(body)


def write_smf(path: str, tracks: List[TrackBuilder], end_tick: int) -> None:
    header = b"MThd" + struct.pack(">IHHH", 6, 1, len(tracks), TPQN)
    chunks = [header] + [t.to_chunk(end_tick) for t in tracks]
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        for c in chunks:
            f.write(c)


def build_test_suite(output_path: str) -> None:
    meta = TrackBuilder("Conductor / Markers")
    piano = TrackBuilder("Acoustic Grand Piano", channel=0)      # Ch 1
    bass = TrackBuilder("Electric Bass (Finger)", channel=1)     # Ch 2
    strings = TrackBuilder("String Ensemble 1", channel=2)       # Ch 3
    lead = TrackBuilder("Lead 1 (Square)", channel=3)            # Ch 4
    flute = TrackBuilder("Hocket Flute", channel=4)              # Ch 5 (monophonic, non-overlapping w/ Ch 6)
    clarinet = TrackBuilder("Hocket Clarinet", channel=5)        # Ch 6 (monophonic, non-overlapping w/ Ch 5)
    epiano = TrackBuilder("Electric Piano 1", channel=6)         # Ch 7
    drums = TrackBuilder("GM Percussion Kit", channel=9)         # Ch 10

    tracks = [meta, piano, bass, strings, lead, flute, clarinet, epiano, drums]

    # Initial global setup at tick 0
    meta.set_time_sig(0, 4, 4)
    meta.set_tempo(0, 120.0)

    # Initial instrument setup (Bank 0, neutral CC7=100, CC10=64, CC11=127, CC1=0, PB=8192)
    init_programs = [
        (piano, 0),
        (bass, 33),
        (strings, 48),
        (lead, 80),
        (flute, 73),
        (clarinet, 71),
        (epiano, 4),
    ]
    for tr, prog in init_programs:
        tr.program_change(0, prog, bank_msb=0, bank_lsb=0)
        tr.cc(0, 7, 100)
        tr.cc(0, 10, 64)
        tr.cc(0, 11, 127)
        tr.cc(0, 1, 0)
        tr.pitch_bend(0, 8192)

    # Precompute bar start ticks (42 bars total)
    # Bars 1-22: 4/4 (1920 ticks each)
    # Bars 23-24: 3/4 (1440 ticks each)
    # Bars 25-26: 6/8 (1440 ticks each)  -> 4 * 1440 = 5760 = 3 * 1920 (lands on exact 4*PPQ boundary!)
    # Bars 27-42: 4/4 (1920 ticks each)
    bar_lengths = {}
    bar_starts = {}
    cur = 0
    for b in range(1, 43):
        bar_starts[b] = cur
        if b in (23, 24, 25, 26):
            length = 1440
        else:
            length = 1920
        bar_lengths[b] = length
        cur += length
    total_ticks = cur

    def B(bar: int, beat_offset_qn: float = 0.0) -> int:
        return bar_starts[bar] + int(round(beat_offset_qn * TPQN))

    # Tempo event log for timestamp calculation
    tempo_changes: List[Tuple[int, float]] = [(0, 120.0)]

    def set_tempo_logged(tick: int, bpm: float) -> None:
        meta.set_tempo(tick, bpm)
        tempo_changes.append((tick, bpm))

    # =========================================================================
    # PHASE 1: BARE-MINIMUM FOUNDATIONS (Bars 1-6)
    # =========================================================================

    # Bar 1: Single monophonic quarter notes (C4)
    meta.add_marker(B(1), "Bar 01: Single Notes (Quarter Pulse)")
    for i in range(4):
        piano.note(B(1, i), 440, 60, 100)

    # Bar 2: Diatonic C major scale (8th notes, legato)
    meta.add_marker(B(2), "Bar 02: Diatonic Scale & Pitch Accuracy")
    c_scale = [60, 62, 64, 65, 67, 69, 71, 72]
    for i, pitch in enumerate(c_scale):
        piano.note(B(2, i * 0.5), 240, pitch, 100)

    # Bar 3: Rhythm subdivisions (quarter, 8ths, 16ths, 8th triplets)
    meta.add_marker(B(3), "Bar 03: Rhythm Subdivisions (1/4, 1/8, 1/16, Triplets)")
    piano.note(B(3, 0.0), 460, 60, 100)                     # Quarter
    piano.note(B(3, 1.0), 230, 62, 100)                     # 8th
    piano.note(B(3, 1.5), 230, 64, 100)                     # 8th
    for i, p in enumerate([65, 67, 69, 71]):                # Four 16ths (120 ticks each)
        piano.note(B(3, 2.0) + i * 120, 115, p, 100)
    for i, p in enumerate([72, 71, 69]):                    # Three 8th-note triplets (160 ticks each)
        piano.note(B(3, 3.0) + i * 160, 155, p, 100)

    # Bar 4: Articulation - staccato, ultra-short hit, zero-gap same-pitch retrigger, dotted note
    meta.add_marker(B(4), "Bar 04: Staccato, Ultra-Short, Same-Pitch Retrigger, Dotted")
    # Beat 1: four short staccato pulses (30 ticks ~ 31 ms)
    for i in range(4):
        piano.note(B(4, 0.0) + i * 120, 30, 60, 100)
    # Beat 2: ultra-short 10-tick grace note (just before beat 2) + four zero-gap same-pitch 16th retriggers on E4
    piano.note(B(4, 1.0) - 15, 10, 63, 95)
    for i in range(4):
        piano.note(B(4, 1.0) + i * 120, 120, 64, 100)
    # Beats 3-4: dotted quarter (720 ticks) + eighth (240 ticks)
    piano.note(B(4, 2.0), 720, 67, 100)
    piano.note(B(4, 3.5), 220, 72, 100)

    # Bar 5: Velocity / Dynamics ladder (ppp -> fff)
    meta.add_marker(B(5), "Bar 05: Velocity Ladder (20 to 127)")
    vels = [20, 36, 52, 68, 84, 100, 114, 127]
    for i, v in enumerate(vels):
        piano.note(B(5, i * 0.5), 220, 67, v)

    # Bar 6: Wide 5-octave pitch span (C2 -> C6 -> C2)
    meta.add_marker(B(6), "Bar 06: Wide Pitch Range (C2 to C6)")
    octaves = [36, 48, 60, 72, 84, 72, 60, 48]
    for i, p in enumerate(octaves):
        piano.note(B(6, i * 0.5), 220, p, 100)

    # =========================================================================
    # PHASE 2: POLYPHONY, HARMONY & SUSTAIN (Bars 7-12)
    # =========================================================================

    # Bar 7: Two-voice counterpoint (Piano + Electric Bass)
    meta.add_marker(B(7), "Bar 07: Two-Voice Counterpoint (Piano + Bass)")
    mel7 = [64, 62, 60, 59]
    bas7 = [36, 43, 45, 40]
    for i in range(4):
        piano.note(B(7, i), 460, mel7[i], 100)
        bass.note(B(7, i), 460, bas7[i], 105)

    # Bar 8: Intra-track block chords (triads + 4-note chord)
    meta.add_marker(B(8), "Bar 08: Block Chords (Triads & 4-Note Chord)")
    piano.chord(B(8, 0), 460, [60, 64, 67], 94)
    piano.chord(B(8, 1), 460, [65, 69, 72], 94)
    piano.chord(B(8, 2), 460, [67, 71, 74], 94)
    piano.chord(B(8, 3), 460, [60, 64, 67, 72], 96)

    # Bar 9-10: Sustain Pedal (CC 64) arpeggio build-up & half-bar re-pedaling
    meta.add_marker(B(9), "Bar 09: Sustain Pedal (CC64) Arpeggio Hold & Lift")
    piano.cc(B(9, 0.0), 64, 127)
    arp9 = [60, 64, 67, 71, 72, 67, 64, 60]
    for i, p in enumerate(arp9):
        piano.note(B(9, i * 0.5), 140, p, 92)
    piano.cc(B(9, 3.85), 64, 0)

    meta.add_marker(B(10), "Bar 10: Sustain Pedal Re-Catch (F maj -> G maj)")
    piano.cc(B(10, 0.0), 64, 127)
    for i, p in enumerate([65, 69, 72, 77]):
        piano.note(B(10, i * 0.5), 140, p, 92)
    piano.cc(B(10, 1.95), 64, 0)
    piano.cc(B(10, 2.0), 64, 127)
    for i, p in enumerate([67, 71, 74, 79]):
        piano.note(B(10, 2.0 + i * 0.5), 140, p, 92)
    piano.cc(B(10, 3.9), 64, 0)

    # Bar 11-12: ChordMerger candidates (exact repeats + transposed 0,4,7 + tick tolerance)
    meta.add_marker(B(11), "Bar 11: ChordMerger Exact Repeats (C maj x4)")
    for i in range(4):
        piano.chord(B(11, i), 420, [60, 64, 67], 96)

    meta.add_marker(B(12), "Bar 12: ChordMerger Transposed Triads & Tick Tolerance")
    piano.chord(B(12, 0), 420, [65, 69, 72], 96)
    # Slight +3 / +6 tick humanization within chordTickTolerance (10 ticks)
    piano.chord(B(12, 1), 420, [65, 69, 72], 96, offsets=[0, 3, 6])
    piano.chord(B(12, 2), 420, [67, 71, 74], 96)
    piano.chord(B(12, 3), 420, [67, 71, 74], 96)

    # =========================================================================
    # PHASE 3: MIDI CONTROLLERS, PITCH BEND & PROGRAM/BANK (Bars 13-20)
    # =========================================================================

    # Bar 13: CC 7 (Channel Volume) swell on sustained Strings
    meta.add_marker(B(13), "Bar 13: CC7 Volume Swell (Strings)")
    strings.chord(B(13, 0.0), 1900, [60, 64, 67], 100)
    cc7_curve = [20, 34, 48, 62, 76, 92, 108, 122, 127, 114, 98, 82, 66, 50, 36, 25]
    for i, val in enumerate(cc7_curve):
        strings.cc(B(13, i * 0.25), 7, val)

    # Bar 14: CC 11 (Expression) swell on sustained Strings (CC7 restored to 100)
    meta.add_marker(B(14), "Bar 14: CC11 Expression Swell (Strings)")
    strings.cc(B(14, 0.0), 7, 100)
    strings.chord(B(14, 0.0), 1900, [60, 64, 67], 100)
    cc11_curve = [25, 40, 56, 72, 88, 104, 118, 127, 127, 112, 96, 80, 64, 48, 36, 30]
    for i, val in enumerate(cc11_curve):
        strings.cc(B(14, i * 0.25), 11, val)
    strings.cc(B(14, 3.95), 11, 127)

    # Bar 15: CC 10 (Stereo Pan) discrete Left -> Center -> Right -> Center
    meta.add_marker(B(15), "Bar 15: CC10 Stereo Pan Steps (L -> C -> R -> C)")
    strings.chord(B(15, 0.0), 1900, [60, 67], 100)
    strings.cc(B(15, 0.0), 10, 0)    # Hard Left
    strings.cc(B(15, 1.0), 10, 64)   # Center
    strings.cc(B(15, 2.0), 10, 127)  # Hard Right
    strings.cc(B(15, 3.0), 10, 64)   # Center

    # Bar 16: CC 10 (Stereo Pan) continuous sweep L -> R -> C
    meta.add_marker(B(16), "Bar 16: CC10 Continuous Pan Sweep")
    strings.chord(B(16, 0.0), 1900, [60, 67], 100)
    pan_sweep = [0, 16, 32, 48, 64, 80, 96, 112, 127, 116, 104, 92, 80, 72, 68, 64]
    for i, val in enumerate(pan_sweep):
        strings.cc(B(16, i * 0.25), 10, val)

    # Bar 17: CC 1 (Modulation / Vibrato) on Square Lead
    meta.add_marker(B(17), "Bar 17: CC1 Modulation / Vibrato (Lead)")
    lead.note(B(17, 0.0), 940, 69, 104)  # A4
    lead.note(B(17, 2.0), 940, 76, 104)  # E5
    mod_curve = [0, 16, 32, 48, 64, 80, 96, 110, 110, 96, 80, 64, 48, 32, 16, 0]
    for i, val in enumerate(mod_curve):
        lead.cc(B(17, i * 0.25), 1, val)

    # Bar 18: Pitch Bend (default +/-2 semitones: up +2, center, down -2, center)
    meta.add_marker(B(18), "Bar 18: Pitch Bend (+/-2 Semitones Default)")
    lead.note(B(18, 0.0), 940, 72, 104)  # C5 -> bends up to D5 and back
    up_bend = [8192, 10240, 12288, 14336, 16383, 14336, 12288, 8192]
    for i, pb in enumerate(up_bend):
        lead.pitch_bend(B(18, i * 0.25), pb)
    lead.note(B(18, 2.0), 940, 72, 104)  # C5 -> bends down to Bb4 and back
    down_bend = [8192, 6144, 4096, 2048, 0, 2048, 4096, 8192]
    for i, pb in enumerate(down_bend):
        lead.pitch_bend(B(18, 2.0 + i * 0.25), pb)

    # Bar 19: RPN 0 Pitch Bend Range (+/-12 semitones octave bend)
    meta.add_marker(B(19), "Bar 19: RPN 0 Pitch Bend Range (+/-12 Semitones)")
    lead.set_rpn_pitch_bend_range(B(19, 0.0), 12, 0)
    lead.note(B(19, 0.0), 940, 72, 104)  # C5 -> bends up to C6 and back
    for i, pb in enumerate(up_bend):
        lead.pitch_bend(B(19, i * 0.25), pb)
    lead.note(B(19, 2.0), 940, 72, 104)  # C5 -> bends down to C4 and back
    for i, pb in enumerate(down_bend):
        lead.pitch_bend(B(19, 2.0 + i * 0.25), pb)
    # Reset pitch bend sensitivity back to +/-2 semitones
    lead.set_rpn_pitch_bend_range(B(19, 3.95), 2, 0)

    # Bar 20: Mid-Track Program Change & Bank Select (CC0/CC32)
    meta.add_marker(B(20), "Bar 20: Mid-Track Program Change & Bank Select")
    # Switch Lead channel to Trumpet (GM 56, Bank 0)
    lead.program_change(B(20, 0.0), 56, bank_msb=0, bank_lsb=0)
    lead.note(B(20, 0.0), 220, 72, 106)
    lead.note(B(20, 0.5), 220, 76, 106)
    lead.note(B(20, 1.0), 440, 79, 108)
    # Switch Lead channel to Vibraphone (GM 11, Bank 1 MSB -> tests bank select & bank fallback)
    lead.program_change(B(20, 2.0), 11, bank_msb=1, bank_lsb=0)
    lead.note(B(20, 2.0), 220, 79, 104)
    lead.note(B(20, 2.5), 220, 76, 104)
    lead.note(B(20, 3.0), 440, 72, 104)
    # Restore Square Lead (GM 80, Bank 0)
    lead.program_change(B(20, 3.95), 80, bank_msb=0, bank_lsb=0)

    # =========================================================================
    # PHASE 4: TEMPO, TIME SIGNATURES & PERCUSSION (Bars 21-30)
    # =========================================================================

    # Bar 21: Abrupt Tempo Changes (90 BPM -> 150 BPM)
    meta.add_marker(B(21), "Bar 21: Abrupt Tempo Jump (90 BPM -> 150 BPM)")
    set_tempo_logged(B(21, 0.0), 90.0)
    set_tempo_logged(B(21, 2.0), 150.0)
    mel21 = [60, 62, 64, 67, 69, 67, 64, 62]
    for i, p in enumerate(mel21):
        piano.note(B(21, i * 0.5), 220, p, 98)
    for i, p in enumerate([36, 43, 45, 43]):
        bass.note(B(21, i), 450, p, 102)

    # Bar 22: Continuous Ritardando (150 BPM -> 90 BPM across 8 eighth notes)
    meta.add_marker(B(22), "Bar 22: Continuous Ritardando (150 -> 90 BPM)")
    rit_tempos = [150.0, 141.0, 132.0, 124.0, 116.0, 108.0, 99.0, 90.0]
    mel22 = [72, 71, 69, 67, 65, 64, 62, 60]
    for i, (bpm_v, p) in enumerate(zip(rit_tempos, mel22)):
        set_tempo_logged(B(22, i * 0.5), bpm_v)
        piano.note(B(22, i * 0.5), 220, p, 98)
    for i, p in enumerate([36, 40, 41, 43]):
        bass.note(B(22, i), 450, p, 102)

    # Bar 23-24: Time Signature 3/4 (Waltz, back to 120 BPM)
    meta.add_marker(B(23), "Bar 23-24: Time Signature 3/4 (Waltz)")
    meta.set_time_sig(B(23, 0.0), 3, 4, clocks=24)
    set_tempo_logged(B(23, 0.0), 120.0)
    # Bar 23 (3 beats = 1440 ticks)
    bass.note(B(23, 0.0), 460, 36, 105)
    piano.chord(B(23, 1.0), 420, [60, 64, 67], 90)
    piano.chord(B(23, 2.0), 420, [60, 64, 67], 84)
    # Bar 24 (3 beats = 1440 ticks)
    bass.note(B(24, 0.0), 460, 43, 105)
    piano.chord(B(24, 1.0), 420, [59, 62, 67], 90)
    piano.chord(B(24, 2.0), 420, [59, 62, 67], 84)

    # Bar 25-26: Time Signature 6/8 (Compound Duple, 6 eighth notes = 1440 ticks each)
    meta.add_marker(B(25), "Bar 25-26: Time Signature 6/8 (Compound Duple)")
    meta.set_time_sig(B(25, 0.0), 6, 8, clocks=36)
    arp25 = [60, 64, 67, 72, 67, 64]
    arp26 = [65, 69, 72, 74, 71, 67]
    for i, p in enumerate(arp25):
        v = 106 if i in (0, 3) else 82
        piano.note(B(25, i * 0.5), 220, p, v)
    bass.note(B(25, 0.0), 700, 36, 104)
    bass.note(B(25, 1.5), 700, 43, 100)
    for i, p in enumerate(arp26):
        v = 106 if i in (0, 3) else 82
        piano.note(B(26, i * 0.5), 220, p, v)
    bass.note(B(26, 0.0), 700, 41, 104)
    bass.note(B(26, 1.5), 700, 43, 100)

    # Bar 27: Return to 4/4 (exact 48,000 tick boundary!) — GM Percussion Roll Call
    meta.add_marker(B(27), "Bar 27: Return to 4/4 + GM Percussion Roll Call")
    meta.set_time_sig(B(27, 0.0), 4, 4, clocks=24)
    # 8 distinct GM drum pieces (Kick, Snare, Closed HH, Pedal HH, Open HH, Low/Mid/High Tom)
    drum_roll = [
        (36, 112),  # Acoustic Bass Drum (Kick)
        (38, 108),  # Acoustic Snare
        (42, 88),   # Closed Hi-Hat (hardware noise candidate)
        (44, 88),   # Pedal Hi-Hat
        (46, 94),   # Open Hi-Hat (hardware noise candidate)
        (45, 102),  # Low Tom
        (47, 102),  # Low-Mid Tom
        (50, 102),  # High Tom
    ]
    for i, (note_num, vel) in enumerate(drum_roll):
        drums.note(B(27, i * 0.5), 200, note_num, vel)

    # Bars 28-30: Rock Drum Groove + Bass (triggers DrumBaker >= 5 Kick+HH & Snare+HH combos!)
    meta.add_marker(B(28), "Bar 28-30: Rock Drum Groove (DrumBaker & Hardware Noise)")
    bass_groove = [
        [36, 36, 43, 40],  # Bar 28
        [41, 41, 43, 45],  # Bar 29
        [43, 43, 41, 40],  # Bar 30
    ]
    for idx, bar_num in enumerate([28, 29, 30]):
        # Crash on Bar 28 beat 1
        if bar_num == 28:
            drums.note(B(bar_num, 0.0), 480, 49, 106)
        # 8th-note Closed Hi-Hat (Open HH on Bar 29 beat 4.5, Ride on Bar 30 beat 3-4)
        for step in range(8):
            t = B(bar_num, step * 0.5)
            if bar_num == 29 and step == 7:
                drums.note(t, 220, 46, 92)  # Open Hi-Hat
            elif bar_num == 30 and step >= 5:
                drums.note(t, 200, 51, 90)  # Ride Cymbal
            else:
                drums.note(t, 180, 42, 84)  # Closed Hi-Hat (consistent vel 84 for DrumBaker!)
        # Simultaneous Kick (36) + HH on Beats 1 and 3 (6 exact Kick+HH hits across Bars 28-30!)
        drums.note(B(bar_num, 0.0), 200, 36, 112)
        drums.note(B(bar_num, 2.0), 200, 36, 112)
        # Syncopated extra Kick on Beat 2.5
        drums.note(B(bar_num, 2.5), 200, 36, 108)
        # Simultaneous Snare (38) + HH on Beats 2 and 4 (6 exact Snare+HH hits across Bars 28-30!)
        drums.note(B(bar_num, 1.0), 200, 38, 108)
        drums.note(B(bar_num, 3.0), 200, 38, 108)
        # Hand Clap accent on Bar 30 beat 4
        if bar_num == 30:
            drums.note(B(bar_num, 3.0), 200, 39, 98)
        # Bass accompaniment
        for beat_i, bp in enumerate(bass_groove[idx]):
            bass.note(B(bar_num, beat_i), 440, bp, 102)

    # =========================================================================
    # PHASE 5: MIDI2SPC OPTIMIZERS & COMPRESSION (Bars 31-38)
    # =========================================================================

    # Bars 31-32: Hocket Channel Packing (Flute Ch 5 & Clarinet Ch 6 strictly alternating!)
    # Each note is 300 ticks (312.5 ms), leaving 180 ticks (187.5 ms) gap >> minHocketGapMs (15 ms)
    meta.add_marker(B(31), "Bar 31-32: Hocket Channel Packing (Flute <-> Clarinet)")
    hocket_bars = [
        (31, [72, 76], [64, 67]),
        (32, [74, 79], [65, 67]),
    ]
    for bar_num, flute_notes, clar_notes in hocket_bars:
        flute.note(B(bar_num, 0.0), 300, flute_notes[0], 98)
        clarinet.note(B(bar_num, 1.0), 300, clar_notes[0], 96)
        flute.note(B(bar_num, 2.0), 300, flute_notes[1], 98)
        clarinet.note(B(bar_num, 3.0), 300, clar_notes[1], 96)

    # Bars 33-34: Hardware Echo Extraction (Lead Ch 4 + 120-tick / 125 ms quiet echo -> EDL=8)
    meta.add_marker(B(33), "Bar 33-34: Hardware Echo Extraction (125 ms / EDL 8)")
    echo_hits = [
        (33, 0.0, 72),
        (33, 1.5, 76),
        (33, 3.0, 79),
        (34, 0.0, 81),
        (34, 1.5, 79),
        (34, 3.0, 76),
    ]
    ECHO_DELAY_TICKS = 120  # 125 ms at 120 BPM -> EDL = ceil(125 / 15.625) = 8
    for bar_num, beat_pos, pitch in echo_hits:
        t0 = B(bar_num, beat_pos)
        lead.note(t0, 120, pitch, 116)                       # Dry hit
        lead.note(t0 + ECHO_DELAY_TICKS, 120, pitch, 54)     # Delayed echo (-6.6 dB, same dur)

    # Bars 35-38: Sequence Compression (Exact & Transposed Whole-Bar Subroutines)
    # Purely melodic (Piano + Bass), strictly contained within each 1920-tick bar!
    meta.add_marker(B(35), "Bar 35: Subroutine Pattern A (C Major)")
    meta.add_marker(B(36), "Bar 36: Exact Subroutine Repeat (Pattern A)")
    meta.add_marker(B(37), "Bar 37: Transposed Subroutine Repeat (Pattern A +2 st)")
    meta.add_marker(B(38), "Bar 38: Exact Subroutine Repeat (Pattern A)")

    sub_piano = [
        (0, 200, 60, 96),
        (240, 200, 64, 92),
        (480, 200, 67, 96),
        (720, 200, 72, 100),
        (960, 200, 71, 94),
        (1200, 200, 67, 92),
        (1440, 200, 64, 94),
        (1680, 180, 62, 92),  # ends at 1860 < 1920
    ]
    sub_bass = [
        (0, 440, 36, 104),
        (480, 440, 40, 100),
        (960, 440, 43, 102),
        (1440, 420, 40, 100),  # ends at 1860 < 1920
    ]
    for bar_num, shift in [(35, 0), (36, 0), (37, 2), (38, 0)]:
        base_t = bar_starts[bar_num]
        for off, dur, pitch, vel in sub_piano:
            piano.note(base_t + off, dur, pitch + shift, vel)
        for off, dur, pitch, vel in sub_bass:
            bass.note(base_t + off, dur, pitch + shift, vel)

    # =========================================================================
    # PHASE 6: STRESS TEST, VOICE STEALING & FINALE (Bars 39-42)
    # =========================================================================

    # Bars 39-40: >8-Voice Overload & Smart Voice Stealing (12-14 simultaneous voices!)
    # Exercises: VoiceAllocator stealing, sustain-tail truncation, inner-chord drop,
    # Dynamic ChordMerger (0,4,7 triad under >8 voices), Dynamic EchoOptimizer
    # (unison double on Ch 7 + 125 ms delayed echo on Ch 4 under >8 voices), and DrumBaker!
    meta.add_marker(B(39), "Bar 39-40: >8-Voice Overload & Smart Voice Stealing")
    for bar_num in (39, 40):
        # 1. Bass root (1 voice)
        bass.note(B(bar_num, 0.0), 940, 36 if bar_num == 39 else 41, 108)
        bass.note(B(bar_num, 2.0), 940, 43 if bar_num == 39 else 43, 108)

        # 2. Strings 3-note sustained pad (3 voices)
        pad = [60, 64, 67] if bar_num == 39 else [65, 69, 72]
        strings.chord(B(bar_num, 0.0), 1880, pad, 86)

        # 3. Piano recurring 0,4,7 triads + Sustain Pedal tails (3 held + 3 sustain tails = 6 voices!)
        piano.cc(B(bar_num, 0.0), 64, 127)
        triad_a = [60, 64, 67] if bar_num == 39 else [65, 69, 72]
        triad_b = [65, 69, 72] if bar_num == 39 else [67, 71, 74]
        piano.chord(B(bar_num, 0.0), 420, triad_a, 100)
        piano.chord(B(bar_num, 1.0), 420, triad_b, 98)
        piano.chord(B(bar_num, 2.0), 420, triad_a, 100)
        piano.chord(B(bar_num, 3.0), 420, triad_b, 98)
        piano.cc(B(bar_num, 3.9), 64, 0)

        # 4. Electric Piano unison doubles at lower velocity + inner tones (triggers EchoOptimizer unison!)
        epiano.chord(B(bar_num, 0.0), 880, triad_a, 58)  # Unison double of Piano at vel 58 < 100
        epiano.chord(B(bar_num, 2.0), 880, triad_a, 58)

        # 5. High Lead melody + 120-tick delayed echo (triggers Dynamic EchoOptimizer & MelodyHighest priority!)
        lead_p1 = 84 if bar_num == 39 else 86
        lead_p2 = 81 if bar_num == 39 else 83
        lead.note(B(bar_num, 0.0), 120, lead_p1, 118)
        lead.note(B(bar_num, 0.0) + ECHO_DELAY_TICKS, 120, lead_p1, 56)
        lead.note(B(bar_num, 2.0), 120, lead_p2, 118)
        lead.note(B(bar_num, 2.0) + ECHO_DELAY_TICKS, 120, lead_p2, 56)

        # 6. Drums (Kick + Snare + Closed HH = 2 voices simultaneously)
        for step in range(8):
            drums.note(B(bar_num, step * 0.5), 180, 42, 84)
        drums.note(B(bar_num, 0.0), 200, 36, 112)
        drums.note(B(bar_num, 1.0), 200, 38, 108)
        drums.note(B(bar_num, 2.0), 200, 36, 112)
        drums.note(B(bar_num, 3.0), 200, 38, 108)

    # Bar 41: Balanced Full Ensemble Finale (fits <= 8 voices, includes Hocket Flute/Clarinet!)
    meta.add_marker(B(41), "Bar 41: Balanced 8-Voice Full Ensemble Finale")
    bass.note(B(41, 0.0), 940, 41, 104)
    bass.note(B(41, 2.0), 940, 43, 106)
    piano.chord(B(41, 0.0), 920, [65, 69], 92)
    piano.chord(B(41, 2.0), 920, [67, 71], 94)
    strings.cc(B(41, 0.0), 10, 48)
    strings.note(B(41, 0.0), 1880, 72, 84)
    # Non-overlapping Hocket Flute & Clarinet fill (187.5 ms gaps preserved!)
    flute.note(B(41, 0.0), 300, 77, 98)
    clarinet.note(B(41, 1.0), 300, 74, 96)
    flute.note(B(41, 2.0), 300, 79, 100)
    clarinet.note(B(41, 3.0), 300, 76, 98)
    # Lead cadence with subtle pitch bend scoop
    lead.note(B(41, 2.5), 680, 83, 108)
    lead.pitch_bend(B(41, 2.5), 6144)
    lead.pitch_bend(B(41, 2.75), 8192)
    # Drum fill
    drums.note(B(41, 0.0), 200, 36, 112)
    drums.note(B(41, 1.0), 200, 38, 108)
    drums.note(B(41, 2.0), 180, 50, 104)
    drums.note(B(41, 2.5), 180, 47, 104)
    drums.note(B(41, 3.0), 180, 45, 106)
    drums.note(B(41, 3.5), 180, 38, 110)

    # Bar 42: Final Resolved Cadence & Clean Fadeout
    meta.add_marker(B(42), "Bar 42: Final Cadence & Clean Decay")
    bass.note(B(42, 0.0), 1440, 36, 104)
    piano.cc(B(42, 0.0), 64, 127)
    piano.chord(B(42, 0.0), 960, [60, 64, 67], 98)
    piano.cc(B(42, 3.0), 64, 0)
    strings.cc(B(42, 0.0), 10, 64)
    strings.note(B(42, 0.0), 1440, 72, 92)
    for i, v in enumerate([100, 84, 68, 52, 36, 20]):
        strings.cc(B(42, i * 0.5), 7, v)
    strings.cc(B(42, 3.5), 7, 100)
    drums.note(B(42, 0.0), 960, 49, 106)  # Final Crash Cymbal
    drums.note(B(42, 0.0), 240, 36, 112)  # Final Kick

    # -------------------------------------------------------------------------
    # Sanity checks: verify Hocket tracks are strictly monophonic & non-overlapping
    # -------------------------------------------------------------------------
    def assert_monophonic(tr: TrackBuilder) -> None:
        sorted_n = sorted(tr.notes_log)
        for a, b in zip(sorted_n, sorted_n[1:]):
            assert b[0] >= a[1], f"Overlap inside {tr.name}: {a} vs {b}"

    assert_monophonic(flute)
    assert_monophonic(clarinet)
    for a in flute.notes_log:
        for b in clarinet.notes_log:
            gap = max(b[0] - a[1], a[0] - b[1])
            assert gap >= 120, f"Hocket overlap/too-close gap ({gap} ticks): flute={a}, clarinet={b}"

    write_smf(output_path, tracks, total_ticks)

    # Compute exact timestamps and per-bar polyphony statistics for documentation
    tempo_changes.sort(key=lambda x: x[0])

    def tick_to_sec(target_tick: int) -> float:
        sec = 0.0
        cur_tick = 0
        cur_bpm = 120.0
        for t, bpm in tempo_changes:
            if t >= target_tick:
                break
            if t > cur_tick:
                sec += (t - cur_tick) * 60.0 / (cur_bpm * TPQN)
                cur_tick = t
            cur_bpm = bpm
        sec += (target_tick - cur_tick) * 60.0 / (cur_bpm * TPQN)
        return sec

    all_notes = []
    for tr in tracks[1:]:
        for st, en, p, v in tr.notes_log:
            all_notes.append((st, en, tr.name, p, v))

    print(f"Wrote {output_path}")
    print(f"Total ticks: {total_ticks}, Total duration: {tick_to_sec(total_ticks):.2f}s, Total notes: {len(all_notes)}")
    print("\nBar summary:")
    for b in range(1, 43):
        bs = bar_starts[b]
        be = bs + bar_lengths[b]
        t_start = tick_to_sec(bs)
        # Peak polyphony inside bar
        pts = set([bs])
        for st, en, _, _, _ in all_notes:
            if st < be and en > bs:
                pts.add(max(bs, st))
        peak = 0
        for pt in pts:
            cnt = sum(1 for st, en, _, _, _ in all_notes if st <= pt < en)
            if cnt > peak:
                peak = cnt
        print(f"  Bar {b:02d} | ticks {bs:6d}-{be:6d} | {t_start:6.2f}s | peak_notes={peak:2d}")


if __name__ == "__main__":
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "midi2spc_test_suite.mid")
    build_test_suite(out)
