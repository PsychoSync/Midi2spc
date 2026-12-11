#include "midi2spc/BrrCodec.h"
#include "midi2spc/SDspModel.h"
#include "midi2spc/SpcCompiler.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/VoiceAllocator.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <numeric>
#include <vector>

namespace {

namespace ir = midi2spc::ir;
using midi2spc::tracker::Cell;
using midi2spc::tracker::Pattern;
using midi2spc::tracker::TrackerModule;
using midi2spc::tracker::TrackerSamplePlan;

constexpr int kEffectOffset = 0x09;

ir::Sample makeSample(
    std::vector<std::int16_t> pcm,
    int rate,
    ir::LoopMode loop = ir::LoopMode::None,
    std::uint32_t loopStart = 0,
    std::uint32_t loopEnd = 0
) {
    ir::Sample sample;
    sample.pcm = std::move(pcm);
    sample.c5Speed = rate;
    sample.loop = loop;
    sample.loopStart = loopStart;
    sample.loopEnd = loopEnd;
    sample.isOneShot = loop == ir::LoopMode::None;
    return sample;
}

std::vector<std::int16_t> ramp(std::size_t frames) {
    std::vector<std::int16_t> pcm(frames);
    for (std::size_t index = 0; index < frames; ++index) {
        pcm[index] = static_cast<std::int16_t>(index * 37 % 30'000);
    }
    return pcm;
}

// One channel, one pattern. Sample i (0-based) plays through instrument i+1,
// which maps every key to that sample.
TrackerModule makeModule(
    const std::vector<ir::Sample>& samples,
    const std::vector<Cell>& rows
) {
    TrackerModule module;
    module.channelCount = 1;
    module.song.samples = samples;
    for (std::size_t index = 0; index < samples.size(); ++index) {
        ir::Instrument instrument;
        instrument.keymap.assign(121, ir::KeyMapEntry{});
        ir::SubInstrument sub;
        sub.sampleIndex = static_cast<int>(index);
        instrument.subs.push_back(sub);
        module.song.instruments.push_back(instrument);
    }
    Pattern pattern;
    pattern.rows = static_cast<int>(rows.size());
    pattern.cells = rows;
    module.patterns.push_back(pattern);
    module.orders = {0};
    return module;
}

// A note on MIDI key `key` (libxmp code key + 1) with instrument `instrument`
// (1-based).
Cell note(int instrument, int key, int effect = 0, int param = 0) {
    Cell cell;
    cell.note = static_cast<std::uint8_t>(key + 1);
    cell.instrument = static_cast<std::uint8_t>(instrument);
    cell.effect = static_cast<std::uint8_t>(effect);
    cell.effectParam = static_cast<std::uint8_t>(param);
    return cell;
}

std::uint16_t word(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return static_cast<std::uint16_t>(
        bytes[offset] | (bytes[offset + 1] << 8)
    );
}

} // namespace

TEST_CASE("Identical tracker samples share one embedded entry",
          "[tracker][pipeline]") {
    const std::vector<std::int16_t> pcm = ramp(64);
    const ir::Sample first = makeSample(pcm, 8363);
    const ir::Sample second = makeSample(pcm, 8363);
    const ir::Sample other = makeSample(ramp(96), 8363);
    const TrackerModule module = makeModule(
        {first, second, other},
        {note(1, 60), note(2, 60), note(3, 60)}
    );

    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);

    CHECK(plan.stats.usedSamples == 3);
    CHECK(plan.stats.uniqueSamples == 2);
    REQUIRE(plan.entries.size() == 2);
    CHECK(plan.slots[0].entry == plan.slots[1].entry);
    CHECK(plan.slots[0].entry != plan.slots[2].entry);
    CHECK(plan.samplePath(0) == plan.samplePath(1));
}

TEST_CASE("Ping-pong loops unroll to a forward cycle without doubled frames",
          "[tracker][pipeline]") {
    // Loop frames 4..23 (20 frames). The forward cycle is the loop plus its
    // interior reversed: 20 + 18 = 38 frames, with frames 22 down to 5 added.
    // Nothing doubles at the turnarounds.
    const ir::Sample sample = makeSample(
        ramp(40),
        8363,
        ir::LoopMode::PingPong,
        4,
        24
    );
    const TrackerModule module = makeModule({sample}, {note(1, 60)});

    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);

    REQUIRE(plan.entries.size() == 1);
    const midi2spc::EmbeddedSample& entry = plan.entries.front();
    CHECK(plan.stats.pingPongUnrolled == 1);
    CHECK(entry.loop);
    // 38 frames round to two blocks of 16 frames; the loop stretches by 32/38.
    CHECK(entry.loopEnd - entry.loopStart == 32);
    CHECK(entry.fineCents ==
          Catch::Approx(1200.0 * std::log2(32.0 / 38.0)).margin(1e-6));
}

TEST_CASE("Looped samples align to 16-frame blocks with pitch within 1 cent",
          "[tracker][pipeline]") {
    // A 200 Hz sine at 8000 Hz: 40 frames per cycle, five cycles in the loop.
    std::vector<std::int16_t> pcm(200);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = static_cast<std::int16_t>(
            std::lround(10'000.0 * std::sin(2.0 * std::numbers::pi * 200.0 *
                                            static_cast<double>(index) /
                                            8000.0))
        );
    }
    const ir::Sample sample = makeSample(
        pcm,
        8000,
        ir::LoopMode::Forward,
        0,
        200
    );
    const TrackerModule module = makeModule({sample}, {note(1, 60)});

    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);

    REQUIRE(plan.entries.size() == 1);
    const midi2spc::EmbeddedSample& entry = plan.entries.front();
    const std::uint32_t loopLength = entry.loopEnd - entry.loopStart;
    CHECK(entry.loopStart % 16 == 0);
    CHECK(loopLength % 16 == 0);
    CHECK(entry.pcm.size() % 16 == 0);

    // Played at the stored rate, the loop holds five cycles in `loopLength`
    // frames. The fine tuning stretches the playback back to 200 Hz.
    const double frequency =
        entry.sampleRate * std::pow(2.0, entry.fineCents / 1200.0) * 5.0 /
        loopLength;
    const double errorCents = 1200.0 * std::log2(frequency / 200.0);
    CHECK(std::abs(errorCents) < 1.0);
}

TEST_CASE("Usage-based downsampling keeps the peak pitch within the S-DSP range",
          "[tracker][pipeline]") {
    const ir::Sample sample = makeSample(ramp(4096), 44'100);

    SECTION("played at its own pitch, a 44.1 kHz sample is stored at 32 kHz") {
        const TrackerModule module = makeModule({sample}, {note(1, 60)});
        const TrackerSamplePlan plan =
            midi2spc::tracker::buildTrackerSamplePlan(module);
        REQUIRE(plan.entries.size() == 1);
        CHECK(plan.entries.front().sampleRate == 32'000);
        CHECK(plan.stats.downsampled == 1);
    }

    SECTION("a high note stores the sample lower, within the pitch limit") {
        // Key 96 is three octaves above the reference: a ratio of 8.
        const TrackerModule module = makeModule({sample}, {note(1, 96)});
        const TrackerSamplePlan plan =
            midi2spc::tracker::buildTrackerSamplePlan(module);
        REQUIRE(plan.entries.size() == 1);
        const int stored = plan.entries.front().sampleRate;
        CHECK(stored < 32'000);
        CHECK(4'096.0 * (stored / 32'000.0) * 8.0 <= 16'383.0);
    }
}

TEST_CASE("9xx offsets map to BRR block aliases", "[tracker][pipeline]") {
    // Offset byte 1 is 256 frames, which is block 16 at the stored rate.
    const ir::Sample sample = makeSample(ramp(1024), 8363);
    const TrackerModule module = makeModule(
        {sample},
        {note(1, 60, kEffectOffset, 1), note(1, 62, kEffectOffset, 5)}
    );

    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);

    REQUIRE(plan.offsetAliases.contains({0, 1}));
    CHECK(plan.offsetAliases.at({0, 1}).block == 16);
    CHECK(plan.offsetPath(0, 1) == std::optional<std::string>{"embedded:0@16"});
    CHECK(plan.samplePath(0) == std::optional<std::string>{"embedded:0"});
    // Offset byte 5 is 1280 frames, past the 1024-frame sample.
    CHECK_FALSE(plan.offsetPath(0, 5).has_value());
    CHECK(plan.stats.offsetsPastEnd == 1);
}

TEST_CASE("Embedded paths format and parse", "[tracker][pipeline]") {
    CHECK(midi2spc::formatEmbeddedPath(3, 16, -12.5) ==
          "embedded:3@16:-12.500");
    CHECK(midi2spc::formatEmbeddedPath(4, -1, 0.0) == "embedded:4");

    const auto parsed = midi2spc::parseEmbeddedPath("embedded:3@16:-12.5");
    REQUIRE(parsed.has_value());
    CHECK(parsed->sample == 3);
    CHECK(parsed->block == 16);
    CHECK(parsed->cents == Catch::Approx(-12.5));

    CHECK_FALSE(midi2spc::parseEmbeddedPath("embedded:").has_value());
    CHECK_FALSE(midi2spc::parseEmbeddedPath("soundfont:1").has_value());
}

TEST_CASE("An alias compiles into the store's BRR with no duplicate bytes",
          "[tracker][pipeline][spc]") {
    const ir::Sample sample = makeSample(ramp(1024), 8363);
    const TrackerModule module = makeModule(
        {sample},
        {note(1, 60), note(1, 60, kEffectOffset, 1)}
    );
    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);
    REQUIRE(plan.entries.size() == 1);

    midi2spc::AllocatedScore score;
    score.song.source_format = ir::SourceFormat::Mod;
    score.song.ticks_per_quarter_note = 24;
    score.song.duration_ticks = 200;
    score.song.embedded_samples = plan.entries;

    midi2spc::AllocatedVoice plain;
    plain.channel = 0;
    plain.startTick = 0;
    plain.durationTicks = 40;
    plain.pitch = 60;
    plain.velocity = 100;
    plain.bundledSamplePath = *plan.samplePath(0);
    score.allocations.push_back(plain);

    midi2spc::AllocatedVoice offset = plain;
    offset.channel = 1;
    offset.startTick = 100;
    offset.bundledSamplePath = *plan.offsetPath(0, 1);
    score.allocations.push_back(offset);

    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler().compile(score);
    REQUIRE(result.blockers.empty());
    REQUIRE(result.validSpcImage);

    // Three directory entries: the plain voice, the offset voice, and the
    // store. The plain voice and the store start at the same address, and
    // the offset voice starts 16 blocks (144 bytes) later.
    REQUIRE(result.sampleCount == 3);
    const std::size_t directory = 0x100 + 0x200;
    std::vector<std::uint16_t> starts;
    for (std::size_t entry = 0; entry < result.sampleCount; ++entry) {
        starts.push_back(word(result.data, directory + entry * 4));
    }
    const std::uint16_t storeStart = *std::min_element(starts.begin(), starts.end());
    CHECK(std::count(starts.begin(), starts.end(), storeStart) == 2);
    CHECK(std::count(starts.begin(), starts.end(),
                     static_cast<std::uint16_t>(storeStart + 16 * 9)) == 1);

    // BRR bytes are uploaded once, for the store.
    const std::size_t brrBytes = std::accumulate(
        result.sampleSummaries.begin(),
        result.sampleSummaries.end(),
        std::size_t{0},
        [](std::size_t total, const midi2spc::SpcSampleSummary& summary) {
            return total + summary.brrBytes;
        }
    );
    CHECK(brrBytes == 64 * 9);
}

TEST_CASE("The largest-first budget lowers the largest sample and keeps small ones",
          "[tracker][pipeline][budget]") {
    const ir::Sample small = makeSample(ramp(1'024), 16'000);
    const ir::Sample large = makeSample(ramp(32'768), 32'000);
    const TrackerModule module =
        makeModule({small, large}, {note(1, 60), note(2, 60)});

    midi2spc::tracker::SamplePipelineOptions options;
    // Room for the small sample at its own 16 kHz and not much more.
    options.brrByteLevel = 1'200;
    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module, options);
    REQUIRE(plan.slots.size() == 2);
    const int smallRate =
        plan.entries[static_cast<std::size_t>(plan.slots[0].entry)].sampleRate;
    const int largeRate =
        plan.entries[static_cast<std::size_t>(plan.slots[1].entry)].sampleRate;
    CHECK(smallRate == 16'000);
    CHECK(largeRate < 32'000);
    CHECK(largeRate >= options.minBudgetRate);
    CHECK(plan.stats.lowestRateCap == largeRate);

    SECTION("a budget below the floor holds every entry at the floor") {
        options.brrByteLevel = 1;
        const TrackerSamplePlan floored =
            midi2spc::tracker::buildTrackerSamplePlan(module, options);
        for (const midi2spc::tracker::SampleSlot& slot : floored.slots) {
            CHECK(floored.entries[static_cast<std::size_t>(slot.entry)].sampleRate ==
                  options.minBudgetRate);
        }
    }
}

TEST_CASE("Full-scale tracker PCM decodes from BRR without 16-bit saturation",
          "[tracker][pipeline][brr]") {
    // A full-scale square wave: its BRR round trip overshoots the 16-bit rails
    // unless the entry keeps headroom before encoding.
    std::vector<std::int16_t> pcm(4'096);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = (index / 8) % 2 == 0 ? 32'767 : -32'768;
    }
    const TrackerModule module =
        makeModule({makeSample(pcm, 32'000)}, {note(1, 60)});
    const TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);
    REQUIRE(!plan.entries.empty());
    for (const midi2spc::EmbeddedSample& entry : plan.entries) {
        midi2spc::PcmSample sample;
        sample.samples = entry.pcm;
        sample.loop = entry.loop;
        const int loopStart = entry.loop ? static_cast<int>(entry.loopStart) : -1;
        const midi2spc::BrrSample encoded =
            midi2spc::BrrEncoder::encode(sample, loopStart);
        const std::vector<std::int16_t> decoded =
            midi2spc::decodeBrrSamples(encoded.bytes);
        const auto rails = std::count_if(
            decoded.begin(),
            decoded.end(),
            [](std::int16_t value) { return value >= 32'767 || value <= -32'768; }
        );
        CHECK(rails == 0);
    }
}
