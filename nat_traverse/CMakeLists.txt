cmake_minimum_required(VERSION 3.16)

# av-streaming: this library is C11 (ice_agent.c uses _Static_assert), but MSVC compiles
# .c files in its legacy C mode (C89 + extensions) unless a standard is requested. Without
# this, the MSVC build fails with C2059/C2143 on _Static_assert in ice_agent.c, while the
# GCC build (pitcher) never showed it — GCC/Clang default to gnu11 or later.
# Set before add_subdirectory() so libjuice and kcp get the same standard.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# libjuice integration (static library, no server, no tests)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(NO_SERVER ON CACHE BOOL "" FORCE)
set(NO_TESTS ON CACHE BOOL "" FORCE)
add_subdirectory(third_party/libjuice)

# KCP reliable UDP library
add_library(kcp STATIC third_party/kcp/ikcp.c)
target_include_directories(kcp PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kcp)
if(MSVC)
    target_compile_options(kcp PRIVATE /W0)
endif()

# nat_traverse static library
set(NAT_TRAVERSE_SOURCES
    src/nat_core.c
    src/candidate.c
    src/priority.c
    src/ice_agent.c
    src/ws_client.c
    src/signaling_client.c
    src/rtsp_over_udp.c
    src/channel.c
    src/stream.c
    src/heartbeat.c
    src/machine_id.c
)

if(WIN32)
    list(APPEND NAT_TRAVERSE_SOURCES src/pal/pal_win.c)
else()
    list(APPEND NAT_TRAVERSE_SOURCES src/pal/pal_posix.c)
endif()

# Export control (SPEC 7.2 #9).
#
# The in-tree consumers (pitcher, catcher) link a STATIC archive, where there is
# no export set to control -- but a shared build is a supported configuration,
# and there the default is wrong in two different ways depending on the platform:
# GCC/ELF exports every symbol (internals, libjuice, kcp included), MSVC exports
# nothing at all. Both are silent until something else fails.
#
# So: NAT_TRAVERSE_SHARED=ON builds a shared library with hidden default
# visibility, and only the declarations carrying NT_API (see include/nt_export.h)
# are exported. Default OFF keeps every existing build byte-identical.
option(NAT_TRAVERSE_SHARED "Build nat_traverse as a shared library with an explicit export set" OFF)

if(NAT_TRAVERSE_SHARED)
    add_library(nat_traverse SHARED ${NAT_TRAVERSE_SOURCES})
    target_compile_definitions(nat_traverse PUBLIC NT_SHARED PRIVATE NT_BUILDING_LIBRARY)
    set_target_properties(nat_traverse PROPERTIES
        C_VISIBILITY_PRESET hidden
        POSITION_INDEPENDENT_CODE ON
    )
    message(STATUS "nat_traverse: SHARED build, export set = NT_API-annotated symbols only")
else()
    add_library(nat_traverse STATIC ${NAT_TRAVERSE_SOURCES})
endif()

target_include_directories(nat_traverse
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Platform-specific linking
if(WIN32)
    target_link_libraries(nat_traverse PRIVATE ws2_32 iphlpapi bcrypt ncrypt)
    target_compile_definitions(nat_traverse PRIVATE
        WIN32_LEAN_AND_MEAN
        _CRT_SECURE_NO_WARNINGS
        NOMINMAX
        _WINSOCK_DEPRECATED_NO_WARNINGS
    )
    # MSVC-specific options
    if(MSVC)
        # av-streaming: /W4 /WX is a deliberate gate, not a style preference.
        #
        # Why it exists: this library's MSVC branch was never compiled until 2026-09-29,
        # when ice_agent.c's _Static_assert (C11) failed against MSVC's legacy C mode.
        # That was a *loud* failure. The dangerous class is the *quiet* one — MSVC/GCC
        # divergences that compile on both and behave differently. Raising the warning
        # level and failing on it is the cheapest way to make those surface here instead
        # of at runtime on a customer's machine.
        #
        # Scope is deliberately just this target: nat_traverse's own 13 .c files are
        # warning-clean at /W4 (measured 2026-09-29: 0 warnings). The third-party
        # targets are NOT held to this bar — libjuice alone emits 117 warnings at /W4,
        # and kcp is pinned at /W0. Leave them alone.
        target_compile_options(nat_traverse PRIVATE /utf-8 /W4 /WX /guard:ehcont)
        target_compile_options(juice-static PRIVATE /guard:ehcont)
        target_compile_options(kcp PRIVATE /guard:ehcont)
    endif()
else()
    find_package(Threads REQUIRED)
    target_link_libraries(nat_traverse PRIVATE Threads::Threads)
    if(APPLE)
        # machine_id.c: IOPlatformUUID via IOKit + CoreFoundation string decode.
        target_link_libraries(nat_traverse PRIVATE "-framework IOKit" "-framework CoreFoundation")
    endif()
endif()

# Link libjuice and KCP
target_link_libraries(nat_traverse PRIVATE juice-static kcp)

# Tests
#
# enable_testing() must be called before add_test() anywhere below, and it must be
# in a directory that is at or above the one CTest is run from. Putting it
# here covers both shapes this tree is built in: standalone
# (cmake -S nat_traverse -B ...) and as a subdirectory of sunshine.
#
# Android SDK builds set this OFF: the tests target the POSIX host (mock sockets,
# exit(), etc.) and are not part of libcatcher.so; building them under the NDK
# only adds failures that have nothing to do with the library.
option(NAT_TRAVERSE_BUILD_TESTS "Build nat_traverse tests" ON)
if(NAT_TRAVERSE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# CLI 联调工具（P1.5 从 game-anywhere/tools/nat_test 搬回；Windows-only）。
# 默认 ON：它是"这条链到底能不能跑起来"的唯一直接判据 —— 见该目录 CMakeLists 的说明。
option(NAT_TRAVERSE_BUILD_TOOLS "Build nat_traverse's CLI test tools" ON)
if(NAT_TRAVERSE_BUILD_TOOLS)
    add_subdirectory(tools/nat_test)
endif()
