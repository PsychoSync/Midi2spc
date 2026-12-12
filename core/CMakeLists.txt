add_library(midi2spc_core
    src/MidiParser.cpp
    src/Polyphony.cpp
    src/ChordMerger.cpp
    src/DrumBaker.cpp
    src/VoiceAllocator.cpp
    src/EchoOptimizer.cpp
    src/ChannelPacker.cpp
    src/BrrCodec.cpp
    src/ProceduralSynth.cpp
    src/SpcCompiler.cpp
    src/Compiler.cpp
    src/GmInstruments.cpp
    src/SampleCountReducer.cpp
    src/DrumDetector.cpp
    src/SequenceCompactor.cpp
    src/SpcSequenceEncoder.cpp
    src/PerVoiceSpcEncoder.cpp
    src/SoundFontBank.cpp
    src/SoundFontCache.cpp
    src/SampleConditioning.cpp
    src/SDspModel.cpp
    src/SongSplitter.cpp
    src/PreviewSegments.cpp
    src/TrackerLoader.cpp
    src/TrackerSamplePipeline.cpp
    src/TrackerUnroller.cpp
    src/TrackerEchoDetector.cpp
    src/IrLowering.cpp
    src/SongLoader.cpp
    src/TrackerCompile.cpp
    src/EmbeddedSample.cpp
)

add_library(midi2spc::core ALIAS midi2spc_core)

target_include_directories(midi2spc_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${midifile_SOURCE_DIR}/include>
)

target_compile_features(midi2spc_core PUBLIC cxx_std_20)
target_link_libraries(midi2spc_core
    PUBLIC midifile
    PRIVATE libxmp::xmp_static
)
midi2spc_optimize(midi2spc_core)
