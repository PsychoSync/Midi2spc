add_executable(Midi2SpcApp MACOSX_BUNDLE
    Midi2SpcApp.swift
    BRRPreviewExchange.swift
    SessionLog.swift
    Midi2SpcBridge.h
    Midi2SpcBridge.mm
    Info.plist
    Resources/AppIcon.icns
)

set_source_files_properties(Resources/AppIcon.icns PROPERTIES
    MACOSX_PACKAGE_LOCATION Resources
)

set_target_properties(Midi2SpcApp PROPERTIES
    BUNDLE TRUE
    MACOSX_BUNDLE TRUE
    OUTPUT_NAME "Midi2spc"
    MACOSX_BUNDLE_BUNDLE_NAME "Midi2spc"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.psychosync.midi2spc"
    MACOSX_BUNDLE_ICON_FILE "AppIcon"
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    SWIFT_VERSION "5"
    XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER
        "${CMAKE_CURRENT_SOURCE_DIR}/Midi2SpcBridge.h"
    XCODE_ATTRIBUTE_SWIFT_VERSION "5"
    XCODE_ATTRIBUTE_CLANG_ENABLE_MODULES "YES"
    XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "13.0"
)

midi2spc_optimize(Midi2SpcApp)

set_source_files_properties(Midi2SpcApp.swift PROPERTIES LANGUAGE SWIFT)
set_source_files_properties(BRRPreviewExchange.swift PROPERTIES LANGUAGE SWIFT)
set_source_files_properties(Midi2SpcBridge.mm PROPERTIES LANGUAGE OBJCXX)

target_compile_features(Midi2SpcApp PRIVATE cxx_std_20)
target_link_libraries(
    Midi2SpcApp
    PRIVATE
        midi2spc::core
        snes_spc::emulator
        "-framework AVFoundation"
)

add_custom_command(TARGET Midi2SpcApp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/Resources/BRR_samples_pack"
        "$<TARGET_BUNDLE_CONTENT_DIR:Midi2SpcApp>/Resources/BRR_samples_pack"
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/Resources/SoundFonts"
        "$<TARGET_BUNDLE_CONTENT_DIR:Midi2SpcApp>/Resources/SoundFonts"
)
