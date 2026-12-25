set(MACOS_APP_EXECUTABLE "catcher-demo")
set(MACOS_APP_BUNDLE_ID "com.terrystudio.catcher-demo")
set(MACOS_APP_NAME "catcher-demo")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../../../macos/Info.plist.in"
               "${CMAKE_CURRENT_BINARY_DIR}/Info.plist" @ONLY)

add_executable(catcher-demo MACOSX_BUNDLE
    main.cpp
    demo_config.cpp
    "${CATCHER_DIR}/icon/catcher.icns"
)
set_source_files_properties("${CATCHER_DIR}/icon/catcher.icns" PROPERTIES
    MACOSX_PACKAGE_LOCATION "Resources")
set_target_properties(catcher-demo PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_BINARY_DIR}/Info.plist"
    MACOSX_BUNDLE_BUNDLE_NAME "catcher-demo"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.terrystudio.catcher-demo"
    INSTALL_RPATH "@executable_path/../Frameworks"
)
target_link_libraries(catcher-demo PRIVATE catcher_ui Threads::Threads
    "-framework CoreVideo" "-framework AppKit")
