cmake_minimum_required(VERSION 3.16)

# catcher_ui 的 C ABI 契约测试。
# 组织方式与 `catcher/sdk/tests/` 逐条一致（一个可执行 + 一个 add_test）。
#
# 🔴 **用 C 写** —— 它同时验证 `catcher_ui.h` 是 C 干净的：头文件里若不慎混进
#    C++ 才有的东西，这里编不过。非 C/C++ 宿主（JS/FFI）走的正是这条路径。
#
# ⚠️ 本用例**不建窗口**（要能在无显示器的会话里跑）。真窗口那一路
#    由 `catcher/ui/tools/ui-selftest/` 覆盖，见那个目录的说明。

add_executable(catcher-ui-contract-test test_ui_contract.c)

target_link_libraries(catcher-ui-contract-test PRIVATE catcher_ui)

target_compile_definitions(catcher-ui-contract-test PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    # /we4013 = 「隐式函数声明」当错误。沿用 nat_traverse/tests 与 catcher/sdk/tests
    # 的同一条处置：MSVC 的 C 前端对未见过的函数按下 "assuming extern returning int"
    # 放行，于是漏 include 的用例**照样编得过**，症状是链接失败或段错误 ——
    # 「命令返回成功 ≠ 事情做成」在这层的又一副面孔。
    target_compile_options(catcher-ui-contract-test PRIVATE /utf-8 /we4013)
endif()

# 产物目录与 demo / 契约测试一致：运行期要找同目录下的 DLL。
set_target_properties(catcher-ui-contract-test PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/bin"
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/bin")

# catcher.dll + 6 个运行期 DLL + **catcher_ui.dll 自己**（后者由包装函数补上，
# 那份 6 个 DLL 的清单仍是单一出处，见 catcher/sdk/CMakeLists.txt）。
catcher_stage_runtime_ui(catcher-ui-contract-test)

add_test(NAME catcher_ui_api_contract COMMAND catcher-ui-contract-test)
