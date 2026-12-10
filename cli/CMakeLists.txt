add_executable(midi2spc_cli src/main.cpp)
set_target_properties(midi2spc_cli PROPERTIES OUTPUT_NAME midi2spc)
target_compile_features(midi2spc_cli PRIVATE cxx_std_20)
target_link_libraries(
    midi2spc_cli
    PRIVATE
        midi2spc::core
        snes_spc::emulator
)
midi2spc_optimize(midi2spc_cli)
