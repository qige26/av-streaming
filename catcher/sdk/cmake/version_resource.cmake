# ─────────────────────────────────────────────────────────────────────────────
# 版本号 —— catcher 的**全部**版本信息都从这里的 PROJECT_VERSION 派生
#
# 被 `catcher/sdk/CMakeLists.txt` include（在任何 `add_subdirectory` 之前）——
# 函数与变量落在 sdk 的目录作用域里，于是 `ui/` 与 `samples/demo/` 两个子目录
# 都能直接用，**不必各自再 include 一次**（那正是"抄一份"的开始）。
#
# 本文件产出两样东西，**同一个源头**（`project(catcher-sdk VERSION …)`）：
#
#   ① 三个二进制的 Windows VERSIONINFO 资源（.rc）
#      产物是 catcher.dll / catcher_ui.dll / catcher-demo.exe。每个二进制一份资源
#      （一个 .rc 只装得下一套字符串），但**模板只有一份**：
#      `cmake/version_info.rc.in`，在 configure 期按调用点参数展开。
#
#   ② 一个头文件 `generated/catcher_version.h`
#      里面是 `CATCHER_VERSION_STRING`，即 `catcher_version()` /
#      `catcher_ui_version()` 返回的那个串。**在此之前它是两个 .cpp 里手写的
#      字面量** —— 改版本号时那两处不会跟着变，构建全绿而程序报旧版本号。
#
# 🔴 与 pitcher 的对照：pitcher 侧是两份**手写**的 .rc，本文件是模板 + 生成。
#    差别只因为 catcher 要三份。规则是一样的（见 version_info.rc.in 的文件头）。
# ─────────────────────────────────────────────────────────────────────────────

# 发布者。与 pitcher 的 `SUNSHINE_PUBLISHER_NAME`（cmake/prep/options.cmake）同值 ——
# 两个产品同一个发布者，但两边是各自独立的 CMake 工程、各有自己的构建树，
# 所以这里各写一份，**不**去跨工程读对方的变量。
set(CATCHER_PUBLISHER_NAME "Terry's Studio")

# VERSIONINFO 的固定块是 4 段**数字**；本项目第 4 段恒为 0（0.1.0 → 0.1.0.0）。
# 🔴 资源里的**字符串**字段 FileVersion/ProductVersion 用这个，而不是 PROJECT_VERSION ——
#    否则 Explorer 的"文件版本"显示 "0.1.0"，而同一份资源的固定块是 0,1,0,0，两处对不上。
#    （pitcher 为同一个理由设了 PROJECT_VERSION_RC，见 patch 0074。）
set(CATCHER_VERSION_RC
    "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}.${PROJECT_VERSION_PATCH}.0")

# ⚠️ 模板路径必须**在这里**（文件作用域）算好。
#    `CMAKE_CURRENT_LIST_DIR` 在函数体里是**调用方**那个文件的目录 —— 实测踩到：
#    写成 configure_file("${CMAKE_CURRENT_LIST_DIR}/version_info.rc.in" ...) 时，
#    ui/ 与 samples/demo/ 两个调用点各自去找 `<它们自己的目录>/version_info.rc.in`，
#    configure 直接报 "File … does not exist"。
set(CATCHER_VERSION_RC_TEMPLATE "${CMAKE_CURRENT_LIST_DIR}/version_info.rc.in")

# ── 版本串头（`catcher_version()` / `catcher_ui_version()` 的返回值）──────────
# 一次生成、两个库共用一份（不是各自生成一份 —— 那就又变成两份会漂移的副本了）。
# ⚠️ 目录在**这里**（文件作用域）算好：`CMAKE_CURRENT_BINARY_DIR` 在函数体里是
#    调用方的构建目录，而本文件是在 sdk 作用域被 include 的，这里取到的正是 sdk 的。
set(CATCHER_VERSION_HEADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file("${CMAKE_CURRENT_LIST_DIR}/catcher_version.h.in"
               "${CATCHER_VERSION_HEADER_DIR}/catcher_version.h" @ONLY)

# 把上面那个头挂进目标。**PRIVATE**：`catcher.h` 里没有 `CATCHER_VERSION_STRING`，
# 这个宏是本工程内部的事（宿主该调 `catcher_version()` / 该核对 `*_abi_version()`）。
# 两个库都要调一次 —— `catcher_ui` 不通过 `catcher` 拿到这个 include 目录，
# 因为它是 PRIVATE 的（PUBLIC 会把一个内部头暴露给每一个消费者）。
function(catcher_add_version_header target)
    target_include_directories(${target} PRIVATE "${CATCHER_VERSION_HEADER_DIR}")
endfunction()

# catcher_add_version_resource(<target> <product_name> <file_name> <filetype> [ICON <path>])
#
#   product_name —— 资源的 ProductName / FileDescription（**人读的产品名**）
#   file_name    —— 资源的 InternalName / OriginalFilename（**磁盘上的文件名**）
#   filetype     —— VFT_DLL / VFT_APP
#   ICON         —— 可选。给了才嵌图标（只给 exe，理由见 version_info.rc.in）
function(catcher_add_version_resource target product_name file_name filetype)
    cmake_parse_arguments(_rc "" "ICON" "" ${ARGN})

    # 图标行。没有图标时展开成空 —— 模板里那行于是变成空行，.rc 语法上无害。
    set(CATCHER_RC_ICON_LINE "")
    if(_rc_ICON)
        if(NOT EXISTS "${_rc_ICON}")
            message(FATAL_ERROR
                "缺图标文件：${_rc_ICON}\n"
                "（catcher-demo.exe 的应用图标；不要静默降级成一个没有图标的 exe）")
        endif()
        # ⚠️ 资源 ID 必须是**最小**的那个 RT_GROUP_ICON —— Windows 取最低序号的那一组
        #    当应用图标（任务栏 / 资源管理器 / Alt+Tab）。写成 1 就是钉死这一点。
        set(CATCHER_RC_ICON_LINE
"// 应用图标（只有 exe 有）。序号 1 = Windows 取作应用图标的那一组。
1 ICON DISCARDABLE \"${_rc_ICON}\"")
    endif()

    set(CATCHER_RC_PRODUCT_NAME "${product_name}")
    set(CATCHER_RC_FILE_NAME    "${file_name}")
    set(CATCHER_RC_FILETYPE     "${filetype}")

    # 落到**调用方目录**的构建目录里（函数不新开目录作用域，所以
    # CMAKE_CURRENT_BINARY_DIR 就是调用点的那个 —— 三个目标的产物互不覆盖）。
    set(_out "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
    configure_file("${CATCHER_VERSION_RC_TEMPLATE}" "${_out}" @ONLY)

    # 🔴 **`target_sources`，不是 `target_link_libraries`。**
    #    source 天然不进链接接口 ⇒ 消费者不会跟着拿到本目标的资源。
    #    pitcher 在这上面踩过一次：它用的是 plain（= PUBLIC）签名的
    #    `target_link_libraries(pitcher $<TARGET_OBJECTS:pitcher_rc_object>)`，
    #    资源于是进了 pitcher 的链接接口，pitcher.exe 拿到**两份** VERSION
    #    （自己的 VFT_APP 那份 + DLL 的 VFT_DLL 那份），ld 报
    #    `.rsrc merge failure: duplicate leaf: type: 10 (VERSION) name: 1 lang: 409`，
    #    而"哪一份活下来"由 ld 决定。修法与判据见 patch 0079。
    #    本文件从一开始就用 target_sources，那条路走不通。
    target_sources(${target} PRIVATE "${_out}")
endfunction()
