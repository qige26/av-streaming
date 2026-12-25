add_executable(ui-selftest-macos main.mm)
set_source_files_properties(main.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
target_link_libraries(ui-selftest-macos PRIVATE catcher_ui "-framework AppKit")
add_test(NAME ui_selftest_macos COMMAND ui-selftest-macos --duration 12)
