include(FetchContent)

FetchContent_Declare(
    catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.8.1
)
FetchContent_MakeAvailable(Catch2)

add_executable(midi2spc_tests
    MidiParserTests.cpp
    ChordMergerTests.cpp
    VoiceAllocatorTests.cpp
    EchoOptimizerTests.cpp
    ChannelPackerTests.cpp
    BrrCodecTests.cpp
    SequenceCompactorTests.cpp
    SpcCompilerTests.cpp
    CompilerTests.cpp
    Stage7Tests.cpp
    DrumDetectorTests.cpp
    SoundFontTests.cpp
    DrumBakerTests.cpp
    ProceduralSynthTests.cpp
    TrackerLoaderTests.cpp
    TrackerSamplePipelineTests.cpp
    TrackerUnrollerTests.cpp
    TrackerEndToEndTests.cpp
    AudioExportTests.cpp
)

target_compile_definitions(midi2spc_tests
    PRIVATE
        MIDI2SPC_SAMPLE_PACK="${CMAKE_SOURCE_DIR}/gui/Resources/BRR_samples_pack"
)

target_compile_features(midi2spc_tests PRIVATE cxx_std_20)
target_link_libraries(midi2spc_tests
    PRIVATE
        midi2spc::core
        Catch2::Catch2WithMain
        snes_spc::emulator
)

add_test(NAME midi2spc_tests COMMAND midi2spc_tests)
