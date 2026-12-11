# libxmp loads MOD, S3M, XM and IT modules. midi2spc never plays them: the
# tracker loader reads the module structures only. The library is pinned to
# the libxmp-4.7.4 release and built statically from its own CMake project,
# without documentation, shared or lite builds, unit tests, or the ProWizard
# converters. The depackers stay on: MMCMP-packed IT and MOD files are
# common and are unpacked by them.

set(BUILD_STATIC ON CACHE BOOL "" FORCE)
set(BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(BUILD_LITE OFF CACHE BOOL "" FORCE)
set(LIBXMP_DOCS OFF CACHE BOOL "" FORCE)
set(LIBXMP_DISABLE_DEPACKERS OFF CACHE BOOL "" FORCE)
set(LIBXMP_DISABLE_PROWIZARD ON CACHE BOOL "" FORCE)
set(WITH_UNIT_TESTS OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
    libxmp
    GIT_REPOSITORY https://github.com/libxmp/libxmp.git
    GIT_TAG 5d4f6aa2c7dcdf8e9cd8129fe579d45b36a302da  # libxmp-4.7.4
)
FetchContent_MakeAvailable(libxmp)
