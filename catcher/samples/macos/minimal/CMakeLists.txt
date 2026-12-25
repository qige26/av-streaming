set(MACOS_APP_EXECUTABLE "catcher-sample")
set(MACOS_APP_BUNDLE_ID "com.terrystudio.catcher-sample")
set(MACOS_APP_NAME "catcher-sample")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../../../macos/Info.plist.in"
               "${CMAKE_CURRENT_BINARY_DIR}/Info.plist" @ONLY)

add_executable(catcher-sample MACOSX_BUNDLE
    main.c
    "${CATCHER_DIR}/icon/catcher.icns"
)
set_source_files_properties("${CATCHER_DIR}/icon/catcher.icns" PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources")
set_target_properties(catcher-sample PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
    MACOSX_BUNDLE_BUNDLE_NAME "catcher-sample"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.terrystudio.catcher-sample"
    INSTALL_RPATH "@executable_path/../Frameworks"
)
target_link_libraries(catcher-sample PRIVATE catcher_ui Threads::Threads "-framework AppKit")
