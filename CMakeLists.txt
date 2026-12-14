cmake_minimum_required(VERSION 3.20)

project(midi2spc
    VERSION 0.1.0
    DESCRIPTION "MIDI to SNES SPC intermediate converter"
    LANGUAGES C CXX
)

set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

if(APPLE)
    if(CMAKE_GENERATOR MATCHES "Xcode|Ninja")
        enable_language(Swift)
        enable_language(OBJCXX)
    endif()
endif()

include(FetchContent)

set(BUILD_MIDILIBRARY_ONLY ON CACHE BOOL "Build only the midifile library" FORCE)
FetchContent_Declare(
    midifile
    GIT_REPOSITORY https://github.com/craigsapp/midifile.git
    GIT_TAG 98917df5b1bf0d6e8d4c0e5fff86d6b05343e793
)
FetchContent_MakeAvailable(midifile)

FetchContent_Declare(
    snes_spc
    GIT_REPOSITORY https://github.com/blarggs-audio-libraries/snes_spc.git
    GIT_TAG ec8ee2bbe30451614c1d02a83f7af1c97d497d45
)
FetchContent_MakeAvailable(snes_spc)

add_library(snes_spc_library STATIC
    ${snes_spc_SOURCE_DIR}/snes_spc/SNES_SPC.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/SNES_SPC_misc.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/SNES_SPC_state.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/SPC_DSP.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/SPC_Filter.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/spc.cpp
    ${snes_spc_SOURCE_DIR}/snes_spc/dsp.cpp
)
add_library(snes_spc::emulator ALIAS snes_spc_library)

# Tracker module loading (MOD, S3M, XM, IT). Loader-only use; see the file.
include(cmake/Libxmp.cmake)
target_include_directories(snes_spc_library
    PUBLIC
        ${snes_spc_SOURCE_DIR}/snes_spc
)
target_compile_features(snes_spc_library PUBLIC cxx_std_11)

enable_testing()

# The default Debug configuration (what `cmake --build build` builds with the
# Xcode generator) is -O0, which made the converter several times slower.
# Optimize the conversion pipeline in every configuration; -g stays on.
function(midi2spc_optimize target)
    if(CMAKE_GENERATOR MATCHES "Xcode")
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_GCC_OPTIMIZATION_LEVEL "2"
        )
    else()
        target_compile_options(${target} PRIVATE
            $<$<CONFIG:Debug>:-O2>
        )
    endif()
endfunction()

midi2spc_optimize(midifile)
midi2spc_optimize(snes_spc_library)
midi2spc_optimize(xmp_static)
# Third-party code: libxmp's Debug flags add -DDEBUG, which logs every loader
# probe to stderr. Cancel it, and keep the warning suppression.
target_compile_options(xmp_static PRIVATE
    -UDEBUG
    -U_DEBUG
    -Wno-shorten-64-to-32
    -Wno-tautological-compare
)

add_subdirectory(core)
add_subdirectory(cli)
add_subdirectory(tests)

if(APPLE AND CMAKE_GENERATOR MATCHES "Xcode|Ninja")
    add_subdirectory(gui)
elseif(APPLE)
    message(STATUS
        "Midi2spc.app will be built by an Xcode or Ninja CMake generator; "
        "configure with -G Xcode for the native macOS application."
    )
endif()
