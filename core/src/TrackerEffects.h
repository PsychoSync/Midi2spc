#pragma once

#include <cstdint>

// Effect and note codes as libxmp reports them in xmp_event. Values are from
// src/effects.h and include/xmp.h at the pinned libxmp-4.7.4 tag. Only the
// codes the unroller and its tests use are mirrored, so libxmp headers stay
// out of the public API. Re-check these if the pinned libxmp version changes.
namespace midi2spc::tracker::fx {

// Note column codes (Cell::note).
inline constexpr std::uint8_t kNoteOff = 0x81;   // XMP_KEY_OFF
inline constexpr std::uint8_t kNoteCut = 0x82;   // XMP_KEY_CUT
inline constexpr std::uint8_t kNoteFade = 0x83;  // XMP_KEY_FADE

// Effect codes (Cell::effect and Cell::volumeEffect).
inline constexpr std::uint8_t kArpeggio = 0x00;
inline constexpr std::uint8_t kPortaUp = 0x01;
inline constexpr std::uint8_t kPortaDown = 0x02;
inline constexpr std::uint8_t kTonePorta = 0x03;
inline constexpr std::uint8_t kVibrato = 0x04;
inline constexpr std::uint8_t kToneVolSlide = 0x05;
inline constexpr std::uint8_t kVibratoVolSlide = 0x06;
inline constexpr std::uint8_t kTremolo = 0x07;
inline constexpr std::uint8_t kSetPan = 0x08;
inline constexpr std::uint8_t kOffset = 0x09;
inline constexpr std::uint8_t kVolSlide = 0x0A;
inline constexpr std::uint8_t kJump = 0x0B;
inline constexpr std::uint8_t kVolSet = 0x0C;
inline constexpr std::uint8_t kBreak = 0x0D;
inline constexpr std::uint8_t kExtended = 0x0E;
inline constexpr std::uint8_t kSpeed = 0x0F;
inline constexpr std::uint8_t kGlobalVol = 0x10;
inline constexpr std::uint8_t kGlobalVolSlide = 0x11;
inline constexpr std::uint8_t kKeyOff = 0x14;
inline constexpr std::uint8_t kPanSlide = 0x19;
inline constexpr std::uint8_t kMultiRetrig = 0x1B;
inline constexpr std::uint8_t kTremor = 0x1D;
inline constexpr std::uint8_t kTrkVol = 0x80;     // IT Mxx: channel volume
inline constexpr std::uint8_t kTrkVSlide = 0x81;  // IT Nxx: channel volume slide
inline constexpr std::uint8_t kItBpm = 0x87;
inline constexpr std::uint8_t kItRowDelay = 0x88; // IT SEx: pattern row delay
inline constexpr std::uint8_t kItBreak = 0x8E;
inline constexpr std::uint8_t kItPanSlide = 0x89;
inline constexpr std::uint8_t kFineVibrato = 0xAC;
inline constexpr std::uint8_t kS3mSpeed = 0xA3;
inline constexpr std::uint8_t kVolSlide2 = 0xA4;
inline constexpr std::uint8_t kS3mBpm = 0xAB;
inline constexpr std::uint8_t kFineVolSlideUp = 0xAD;
inline constexpr std::uint8_t kFineVolSlideDown = 0xAE;
inline constexpr std::uint8_t kFinePortaUp = 0xAF;
inline constexpr std::uint8_t kFinePortaDown = 0xB0;
inline constexpr std::uint8_t kPattDelay = 0xB3;
inline constexpr std::uint8_t kS3mArpeggio = 0xB4;
inline constexpr std::uint8_t kPanSlideNoMemory = 0xB5;
inline constexpr std::uint8_t kVolSlideUp2 = 0xC0;
inline constexpr std::uint8_t kVolSlideDown2 = 0xC1;
inline constexpr std::uint8_t kFineVolSlideUp2 = 0xC2;
inline constexpr std::uint8_t kFineVolSlideDown2 = 0xC3;

// Extended effects (kExtended), in the high nibble of the parameter.
inline constexpr std::uint8_t kExFinePortaUp = 0x1;
inline constexpr std::uint8_t kExFinePortaDown = 0x2;
inline constexpr std::uint8_t kExVibratoWave = 0x4;
inline constexpr std::uint8_t kExSetFinetune = 0x5;
inline constexpr std::uint8_t kExPatternLoop = 0x6;
inline constexpr std::uint8_t kExTremoloWave = 0x7;
inline constexpr std::uint8_t kExSetPan = 0x8;
inline constexpr std::uint8_t kExRetrig = 0x9;
inline constexpr std::uint8_t kExFineVolUp = 0xA;
inline constexpr std::uint8_t kExFineVolDown = 0xB;
inline constexpr std::uint8_t kExCut = 0xC;
inline constexpr std::uint8_t kExDelay = 0xD;
inline constexpr std::uint8_t kExPattDelay = 0xE;

} // namespace midi2spc::tracker::fx
