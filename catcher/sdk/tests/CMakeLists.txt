cmake_minimum_required(VERSION 3.16)

# libcatcher 的 C ABI 契约测试。
#
# 组织方式沿用 nat_traverse/tests/：一个可执行 + 一个 add_test。
#
# 🔴 **用 C 写，不是 C++** —— 它同时验证 `catcher.h` 是 C 干净的：
#    头文件里若不慎混进 C++ 才有的东西（模板、重载、引用），这里**编不过**。
#    宿主里用 C 写的那部分才是最容易踩到 ABI 坑的那部分。
#
# ⚠️ **这个用例不需要网络、不需要协调器、不需要会话** —— 它测的是
#    "参数校验 + 契约"，不是"能不能连上"。真正需要会话才能走到的路径
#    （掩码闸门、对端不支持触摸）**不在**本文件的覆盖范围里，见下面的说明。
#
# 运行：ctest --test-dir <build>/catcher-sdk -C Release --output-on-failure

add_executable(catcher-contract-test test_api_contract.c)

target_link_libraries(catcher-contract-test PRIVATE catcher)

target_compile_definitions(catcher-contract-test PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    # /we4013 = 「隐式函数声明」当错误。沿用 nat_traverse/tests/ 的同一条处置：
    # MSVC 的 C 前端对未见过的函数按下 "assuming extern returning int" 放行，
    # 于是漏 include 的用例**照样编得过**，症状是链接失败或者段错误 ——
    # 「命令返回成功 ≠ 事情做成」在这层的又一副面孔。
    target_compile_options(catcher-contract-test PRIVATE /utf-8 /we4013)
endif()

# 产物目录与 demo 一致：运行期要找同目录下的 catcher.dll 与那批 DLL。
set_target_properties(catcher-contract-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin")

# catcher.dll + 运行期依赖的收集（与 demo 共用同一处定义，见上级 CMakeLists）。
catcher_stage_runtime(catcher-contract-test)

add_test(NAME catcher_api_contract COMMAND catcher-contract-test)

# ── 启动期取消（2026-10-19）──────────────────────────────────────────────────
#
# 复用 `nat_traverse/tests/mock_ws_server.c` 当协调器夹具：它只回 register_ack，
# 不推 session_assigned ⇒ `catcher_start()` 必然停在 `nt_channel_wait_connection`
# 的那次 socket 读上。判据：`catcher_cancel_start()` 必须把它叫醒（撤销修复 =
# 等满 60 s）。详细判据与夹具口径见 test_cancel_start.c 的文件头。
#
# 🔴 **直接链 `nat_traverse` 静态库**：mock 服务端要用 `pal_*`（线程/计时/socket），
#    而它们不是 catcher.dll 的导出符号 —— 只链 `catcher` 会链接失败。
#
# 装配抽成一个函数：2026-10-19 起有**两个**用例共用它（取消、机器列表）。
# 逐份复制那段 include/链接设置的话，下一次改一处就会漏另一处 ——
# 而漏掉的症状是"某个用例链不上/找不到头"，与本项目反复处置的"两处各存一份"同类。
function(catcher_add_nat_test name source)
    add_executable(${name} ${source}
        "${ROOT_DIR}/nat_traverse/tests/mock_ws_server.c")

    target_link_libraries(${name} PRIVATE catcher nat_traverse)

    if(WIN32)
        target_link_libraries(${name} PRIVATE ws2_32)
    endif()

    target_include_directories(${name} PRIVATE
        "${ROOT_DIR}/nat_traverse/tests"
        "${ROOT_DIR}/nat_traverse/include"
        "${ROOT_DIR}/nat_traverse/src")

    # ⚠️ 不在这里定义 WIN32_LEAN_AND_MEAN：mock_ws_server.c 自己 `#define` 了它，
    #    重复定义会报 C4005（测试不受 /WX 约束，但没必要留一条噪声）。
    target_compile_definitions(${name} PRIVATE
        NOMINMAX
        _CRT_SECURE_NO_WARNINGS)

    if(MSVC)
        target_compile_options(${name} PRIVATE /utf-8 /we4013)
    endif()

    set_target_properties(${name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin")

    catcher_stage_runtime(${name})
endfunction()

catcher_add_nat_test(catcher-cancel-test test_cancel_start.c)
add_test(NAME catcher_cancel_start COMMAND catcher-cancel-test)

# ── 机器列表 / 归还 / 平台错误码（2026-10-19）────────────────────────────────
#
# 同一个 mock 夹具，换脚本：回一条 `machine_list` / 一条 `error code=504` /
# 什么都不回。判据（逐条见 test_machine_list.c 的文件头）：
#   空池与"查不到"分开、失败不写出参、会话在飞时 BUSY、归还真的发出去、
#   504 映射成 MACHINE_NOT_READY（后者依赖 nat_traverse 的 nt_signaling_last_error）。
catcher_add_nat_test(catcher-machine-list-test test_machine_list.c)
add_test(NAME catcher_machine_list COMMAND catcher-machine-list-test)

# ── h264bitstream SPS 边界（CVE-2026-41210）────────────────────────────────────
#
# 🔴 这个目标**不链接 catcher.dll**，也不把 h264bitstream 编进交付物：
#    `catcher/moonlight-qt/h264bitstream/` 只服务遗留 Qt 参考应用，而本 SDK
#    走的是 catcher/sdk 自己的 FFmpeg 解码路径。这里单独编译那三个 C 文件，
#    只为验证 fork 基线代码的越界补丁；判据与构造方式见 test_h264_sps_bounds.c。
set(H264BITSTREAM_DIR "${MOONLIGHT_QT_DIR}/h264bitstream/h264bitstream")
add_executable(h264-sps-bounds-test
    test_h264_sps_bounds.c
    "${H264BITSTREAM_DIR}/h264_stream.c"
    "${H264BITSTREAM_DIR}/h264_nal.c"
    "${H264BITSTREAM_DIR}/h264_sei.c")

target_include_directories(h264-sps-bounds-test PRIVATE "${H264BITSTREAM_DIR}")

# h264bitstream 是第三方源码，沿用「第三方目标不适用 /W4 /WX」的口径。
if(MSVC)
    target_compile_options(h264-sps-bounds-test PRIVATE /utf-8 /W0)
endif()

set_target_properties(h264-sps-bounds-test PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin")

add_test(NAME h264_sps_bounds COMMAND h264-sps-bounds-test)

# ── N-R5 common-c 安全/稳定性守卫（2026-12-13）──────────────────────────────
#
# 直接链 moonlight-common-c 静态目标，覆盖能稳定构造的公开 API/队列/解析器
# 判据；静态函数与需要真实会话的项见 test_common_c_guards.c 文件头。
add_executable(common-c-guards-test test_common_c_guards.c)

target_link_libraries(common-c-guards-test PRIVATE moonlight-common-c nat_traverse enet)
if(WIN32)
    target_link_libraries(common-c-guards-test PRIVATE ws2_32 winmm)
endif()

target_include_directories(common-c-guards-test PRIVATE
    "${MCC_DIR}/src"
    "${MCC_DIR}/enet/include")

target_compile_definitions(common-c-guards-test PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    target_compile_options(common-c-guards-test PRIVATE /utf-8 /we4013 /experimental:c11atomics)
endif()

set_target_properties(common-c-guards-test PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin")

catcher_stage_runtime(common-c-guards-test)
add_test(NAME common_c_guards COMMAND common-c-guards-test)
