# macos/CMakeLists.txt — macOS universal2（arm64 + x86_64）对等构建（libcatcher + libcatcher_ui + tests + samples）
#
# 不修改 Windows 的 catcher/sdk/CMakeLists.txt 或 catcher/ui/CMakeLists.txt；
# 共享核心清单来自 catcher/sdk/cmake/sources.cmake。
cmake_minimum_required(VERSION 3.16)

# CMake 4 移除了 <3.5 兼容；上游 mcc/enet 的 cmake_minimum_required 仍写 3.1/2.8。
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)

project(catcher-macos VERSION 0.1.0 LANGUAGES C CXX OBJC OBJCXX)

# universal2：arm64（Apple Silicon）+ x86_64（Intel），最低 macOS 14。
# 用独立开关驱动，避免旧 build/macos 缓存里的 arm64 残留；需要单架构调试时
# 可传 -DCATCHER_MACOS_ARCHS=arm64（或 x86_64）。
set(CATCHER_MACOS_ARCHS "arm64;x86_64" CACHE STRING "Target macOS architectures")
set(CMAKE_OSX_ARCHITECTURES "${CATCHER_MACOS_ARCHS}" CACHE STRING "" FORCE)
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "" FORCE)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_STANDARD 17)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_MACOSX_RPATH ON)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(NO_SERVER ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
set(NAT_TRAVERSE_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(NAT_TRAVERSE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(NAT_TRAVERSE_SHARED OFF CACHE BOOL "" FORCE)

get_filename_component(ROOT_DIR    "${CMAKE_CURRENT_SOURCE_DIR}/.."      ABSOLUTE)
get_filename_component(CATCHER_DIR "${ROOT_DIR}/catcher"                 ABSOLUTE)
set(MCC_DIR            "${CATCHER_DIR}/moonlight-qt/moonlight-common-c/moonlight-common-c")
set(NT_DIR             "${ROOT_DIR}/nat_traverse")
set(MOONLIGHT_QT_DIR   "${CATCHER_DIR}/moonlight-qt")

if(NOT EXISTS "${MCC_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "找不到 moonlight-common-c 源码树：${MCC_DIR}")
endif()
if(NOT EXISTS "${NT_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "找不到 nat_traverse 源码树：${NT_DIR}")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/deps.cmake")

# 构建树内测试/样例可执行文件要靠 rpath 找到 libcatcher*.dylib 与预编译 dylib。
set(CMAKE_BUILD_RPATH "${CMAKE_BINARY_DIR}/lib;${MACOS_DEPS_LIB_DIR}")
find_package(Threads REQUIRED)

enable_testing()

set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

# ── 第三方静态库 ────────────────────────────────────────────────────────────
add_subdirectory("${NT_DIR}" "${CMAKE_BINARY_DIR}/nat_traverse")
add_subdirectory("${MCC_DIR}" "${CMAKE_BINARY_DIR}/moonlight-common-c")

# nat_traverse 的 ws_client.c 在 __has_include(<openssl/sha.h>) 时调用 OpenSSL SHA1。
# 显式用随包 OpenSSL 头文件并让 libcrypto 进入链接接口：否则编译结果依赖机器上是否装有
# OpenSSL 头（Intel/arm 镜像不同），链接 nat_traverse 的目标会缺 _SHA1。
target_include_directories(nat_traverse PRIVATE "${MACOS_DEPS_INCLUDE_DIR}")
target_link_libraries(nat_traverse PUBLIC "${MACOS_DEPS_CRYPTO}")

# 上游 mcc 对 Clang 也挂了 -Werror；与 Android 同处置，只对第三方目标关掉。
target_compile_options(moonlight-common-c PRIVATE -Wno-error)

# ── 版本头/导出列表 ─────────────────────────────────────────────────────────
include("${CATCHER_DIR}/sdk/cmake/version_resource.cmake")
include("${CATCHER_DIR}/sdk/cmake/sources.cmake")

# 从公开头提取 CATCHER_API / CATCHER_UI_API 声明，生成 Mach-O 导出列表。
# Mach-O 符号带前导下划线。
function(catcher_generate_exports header prefix outfile)
    file(STRINGS "${header}" lines REGEX "^${prefix}[ ]")
    set(syms "")
    foreach(line IN LISTS lines)
        if(line MATCHES "(catcher_[a-z0-9_]+)[ ]*\\(")
            list(APPEND syms "_${CMAKE_MATCH_1}")
        endif()
    endforeach()
    list(REMOVE_DUPLICATES syms)
    list(LENGTH syms n)
    if(n EQUAL 0)
        message(FATAL_ERROR "未能从 ${header} 提取 ${prefix} 导出")
    endif()
    set(content "")
    foreach(s IN LISTS syms)
        string(APPEND content "${s}\n")
    endforeach()
    file(WRITE "${outfile}" "${content}")
    message(STATUS "导出列表 ${outfile}: ${n} 个符号")
endfunction()

# ── libcatcher.dylib ────────────────────────────────────────────────────────
add_library(catcher SHARED
    ${CATCHER_SHARED_SOURCES}
    "${CATCHER_DIR}/sdk/src/video_decode_macos.mm"
)

target_compile_definitions(catcher PRIVATE CATCHER_BUILD=1)
target_compile_definitions(catcher PUBLIC CATCHER_SHARED=1)

target_include_directories(catcher
    PUBLIC  "${CATCHER_DIR}/sdk/include"
    PRIVATE "${CATCHER_DIR}/sdk/src"
            "${MCC_DIR}/src"
            "${NT_DIR}/include"
            "${MACOS_DEPS_INCLUDE_DIR}"
)

target_link_libraries(catcher PRIVATE
    moonlight-common-c
    nat_traverse
    "${MACOS_DEPS_AVCODEC}"
    "${MACOS_DEPS_AVUTIL}"
    "${MACOS_DEPS_SWSCALE}"
    "${MACOS_DEPS_OPUS}"
    "-framework CoreFoundation"
    "-framework VideoToolbox"
    "-framework CoreVideo"
    "-framework CoreMedia"
)

catcher_add_version_header(catcher)

set_target_properties(catcher PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    OBJC_VISIBILITY_PRESET hidden
    OBJCXX_VISIBILITY_PRESET hidden
    INSTALL_NAME_DIR "@rpath"
    BUILD_RPATH "${MACOS_DEPS_LIB_DIR};${CMAKE_BINARY_DIR}/lib"
    INSTALL_RPATH "@loader_path"
)

catcher_generate_exports("${CATCHER_DIR}/sdk/include/catcher.h" "CATCHER_API"
                         "${CMAKE_CURRENT_BINARY_DIR}/catcher.exports")
target_link_options(catcher PRIVATE
    "-Wl,-exported_symbols_list,${CMAKE_CURRENT_BINARY_DIR}/catcher.exports"
)
target_compile_options(catcher PRIVATE -Wall -Wextra)

# ── libcatcher_ui.dylib ─────────────────────────────────────────────────────
set(UI_MACOS_SOURCES
    "${CATCHER_DIR}/ui/src_macos/catcher_ui_api_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_window_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_render_metal.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_audio_coreaudio.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_input_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_input_gamepad_mac.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_stats_overlay_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/mac_keymap.c"
)
set_source_files_properties(
    "${CATCHER_DIR}/ui/src_macos/catcher_ui_api_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_window_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_render_metal.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_audio_coreaudio.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_input_macos.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_input_gamepad_mac.mm"
    "${CATCHER_DIR}/ui/src_macos/ui_stats_overlay_macos.mm"
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
)

add_library(catcher_ui SHARED ${UI_MACOS_SOURCES})
target_compile_definitions(catcher_ui PRIVATE CATCHER_UI_BUILD=1)
target_compile_definitions(catcher_ui PUBLIC  CATCHER_UI_SHARED=1)

target_include_directories(catcher_ui
    PUBLIC  "${CATCHER_DIR}/ui/include"
    PRIVATE "${CATCHER_DIR}/ui/src_macos"
)

target_link_libraries(catcher_ui PUBLIC catcher)
target_link_libraries(catcher_ui PRIVATE
    "-framework AppKit"
    "-framework Metal"
    "-framework QuartzCore"
    "-framework CoreVideo"
    "-framework CoreGraphics"
    "-framework CoreAudio"
    "-framework AudioToolbox"
    "-framework AudioUnit"
    "-framework CoreText"
    "-framework CoreFoundation"
    "-framework GameController"
    "-framework Foundation"
)

catcher_add_version_header(catcher_ui)

set_target_properties(catcher_ui PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    OBJC_VISIBILITY_PRESET hidden
    OBJCXX_VISIBILITY_PRESET hidden
    INSTALL_NAME_DIR "@rpath"
    BUILD_RPATH "${CMAKE_BINARY_DIR}/lib;${MACOS_DEPS_LIB_DIR}"
    INSTALL_RPATH "@loader_path"
)
target_compile_options(catcher_ui PRIVATE -Wall -Wextra)

catcher_generate_exports("${CATCHER_DIR}/ui/include/catcher_ui.h" "CATCHER_UI_API"
                         "${CMAKE_CURRENT_BINARY_DIR}/catcher_ui.exports")
catcher_generate_exports("${CATCHER_DIR}/ui/include/catcher_ui_macos.h" "CATCHER_UI_API"
                         "${CMAKE_CURRENT_BINARY_DIR}/catcher_ui_macos.exports")
set(_ui_exports "${CMAKE_CURRENT_BINARY_DIR}/catcher_ui.exports")
file(STRINGS "${CMAKE_CURRENT_BINARY_DIR}/catcher_ui_macos.exports" _extra)
file(APPEND "${_ui_exports}" "\n")
foreach(s IN LISTS _extra)
    if(NOT s STREQUAL "")
        file(APPEND "${_ui_exports}" "${s}\n")
    endif()
endforeach()
# 去重（两个头各自可能包含同一符号？不会，但保持导出列表干净）
file(STRINGS "${_ui_exports}" _all)
list(REMOVE_DUPLICATES _all)
string(REPLACE ";" "\n" _all_txt "${_all}")
file(WRITE "${_ui_exports}" "${_all_txt}\n")
target_link_options(catcher_ui PRIVATE
    "-Wl,-exported_symbols_list,${_ui_exports}"
)

# ── 测试 ────────────────────────────────────────────────────────────────────
# 现有测试 CMake 里调用 Windows 的运行期拷贝函数；macOS 不需要（rpath 找库）。
function(catcher_stage_runtime target)
endfunction()
function(catcher_stage_runtime_ui target)
endfunction()

add_subdirectory("${CATCHER_DIR}/sdk/tests" "${CMAKE_BINARY_DIR}/catcher-sdk-tests")
add_subdirectory("${CATCHER_DIR}/ui/tests"  "${CMAKE_BINARY_DIR}/catcher-ui-tests")

# macOS machine_id（链接 nat_traverse）
add_executable(mac-machine-id-test "${CATCHER_DIR}/sdk/tests/test_mac_machine_id.c")
target_link_libraries(mac-machine-id-test PRIVATE nat_traverse)
target_include_directories(mac-machine-id-test PRIVATE "${NT_DIR}/include")
add_test(NAME mac_machine_id COMMAND mac-machine-id-test)

# common-c POSIX 事件竞态门禁（与 Android 同源）
add_executable(common-c-event-race-test "${CATCHER_DIR}/sdk/tests/test_common_c_event_race.c")
target_include_directories(common-c-event-race-test PRIVATE
    "${MCC_DIR}/src"
    "${MCC_DIR}/enet/include"
    "${NT_DIR}/include")
target_link_libraries(common-c-event-race-test PRIVATE
    moonlight-common-c
    nat_traverse
    "${MACOS_DEPS_CRYPTO}"
    "${MACOS_DEPS_OPUS}")
add_test(NAME common_c_event_race COMMAND common-c-event-race-test)

# mac_keymap 纯 C 单测
add_executable(mac-keymap-test
    "${CATCHER_DIR}/ui/tests/test_mac_keymap.c"
    "${CATCHER_DIR}/ui/src_macos/mac_keymap.c")
target_include_directories(mac-keymap-test PRIVATE "${CATCHER_DIR}/ui/src_macos")
add_test(NAME mac_keymap COMMAND mac-keymap-test)

# VideoToolbox 能力探针（运行时确认 FFmpeg 编进了 videotoolbox hwaccel）
add_executable(mac-vtprobe "${CMAKE_CURRENT_SOURCE_DIR}/vtprobe.c")
target_include_directories(mac-vtprobe PRIVATE "${MACOS_DEPS_INCLUDE_DIR}")
target_link_libraries(mac-vtprobe PRIVATE "${MACOS_DEPS_AVUTIL}")
add_test(NAME mac_vtprobe COMMAND mac-vtprobe)

# ── UI 自测 / 样例 / demo ───────────────────────────────────────────────────
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/selftest"
                 "${CMAKE_BINARY_DIR}/ui-selftest-macos")

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/minimal"
                 "${CMAKE_BINARY_DIR}/catcher-sample")
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/demo"
                 "${CMAKE_BINARY_DIR}/catcher-demo")
