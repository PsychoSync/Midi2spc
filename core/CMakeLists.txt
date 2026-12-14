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
    src/AudioExport.cpp
    src/OriginalRender.cpp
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

# MP3 export uses LAME when it is installed (brew install lame). Without it the
# build still works and MP3 export reports that the encoder is missing.
find_path(MIDI2SPC_LAME_INCLUDE_DIR lame/lame.h
    PATHS /opt/homebrew/include /usr/local/include
)
find_library(MIDI2SPC_LAME_LIBRARY NAMES libmp3lame.a mp3lame
    PATHS /opt/homebrew/lib /usr/local/lib
)
if(MIDI2SPC_LAME_INCLUDE_DIR AND MIDI2SPC_LAME_LIBRARY)
    # LAME's static archive carries its MP3 decoder helper, which needs mpg123.
    find_library(MIDI2SPC_MPG123_LIBRARY NAMES libmpg123.a mpg123
        PATHS /opt/homebrew/lib /usr/local/lib
    )
    message(STATUS "MP3 export: LAME found at ${MIDI2SPC_LAME_LIBRARY}")
    target_compile_definitions(midi2spc_core PRIVATE MIDI2SPC_HAS_LAME=1)
    target_include_directories(midi2spc_core PRIVATE ${MIDI2SPC_LAME_INCLUDE_DIR})
    target_link_libraries(midi2spc_core PRIVATE ${MIDI2SPC_LAME_LIBRARY})
    if(MIDI2SPC_MPG123_LIBRARY)
        target_link_libraries(midi2spc_core PRIVATE ${MIDI2SPC_MPG123_LIBRARY})
    endif()
else()
    message(STATUS "MP3 export: LAME not found; install it with brew install lame")
    target_compile_definitions(midi2spc_core PRIVATE MIDI2SPC_HAS_LAME=0)
endif()
midi2spc_optimize(midi2spc_core)
