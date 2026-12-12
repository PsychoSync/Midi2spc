#pragma once

namespace midi2spc {

// The lowest stored rate a tracker sample may be downsampled to, for ARAM fit
// and for band limiting. Off keeps every sample at its full rate. The S-DSP
// pitch ceiling still lowers a sample that would play too high.
enum class TrackerSampleDownsampling {
    Off,
    High,
    Balanced,
    Compact,
    Maximum,
};

// Lowest stored rate in Hz for a mode. Off returns the S-DSP's 32 kHz base
// rate, which leaves no room for downsampling.
[[nodiscard]] constexpr int trackerSampleFloorHz(TrackerSampleDownsampling mode) {
    switch (mode) {
        case TrackerSampleDownsampling::Off: return 32'000;
        case TrackerSampleDownsampling::High: return 16'000;
        case TrackerSampleDownsampling::Balanced: return 8'000;
        case TrackerSampleDownsampling::Compact: return 6'000;
        case TrackerSampleDownsampling::Maximum: return 4'000;
    }
    return 8'000;
}

} // namespace midi2spc
