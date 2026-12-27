# deps.cmake — macOS 预编译依赖（moonlight-qt-deps v8 macOS-universal.zip）
#
# 由 scripts/fetch-macos-deps 下载/校验/解包到 <repo>/.deps/macos，并把 dylib 的
# LC_ID_DYLIB / 依赖改写成 @rpath/<name>。本文件只做路径与存在性检查，不悄悄找 Homebrew。
set(MACOS_DEPS_DIR "${ROOT_DIR}/.deps/macos" CACHE PATH "macOS prebuilt deps root")
set(MACOS_DEPS_INCLUDE_DIR "${MACOS_DEPS_DIR}/include")
set(MACOS_DEPS_LIB_DIR     "${MACOS_DEPS_DIR}/lib")

set(MACOS_DEPS_DYLIB_NAMES
    libavcodec.62.dylib
    libavutil.60.dylib
    libswscale.9.dylib
    libcrypto.3.dylib
    libssl.3.dylib
    libopus.0.dylib
)

foreach(_name IN LISTS MACOS_DEPS_DYLIB_NAMES)
    if(NOT EXISTS "${MACOS_DEPS_LIB_DIR}/${_name}")
        message(FATAL_ERROR
            "缺少 macOS 依赖：${MACOS_DEPS_LIB_DIR}/${_name}\n"
            "请先运行：bash scripts/fetch-macos-deps\n"
            "（不要从 Homebrew 静默找库；版本/来源见 docs/macOS-SDK-改造方案.md §7.2）")
    endif()
endforeach()
if(NOT EXISTS "${MACOS_DEPS_INCLUDE_DIR}/libavcodec/avcodec.h" OR
   NOT EXISTS "${MACOS_DEPS_INCLUDE_DIR}/openssl/ssl.h" OR
   NOT EXISTS "${MACOS_DEPS_INCLUDE_DIR}/opus.h")
    message(FATAL_ERROR "macOS 依赖头文件不完整：${MACOS_DEPS_INCLUDE_DIR}")
endif()

set(MACOS_DEPS_AVCODEC   "${MACOS_DEPS_LIB_DIR}/libavcodec.62.dylib")
set(MACOS_DEPS_AVUTIL    "${MACOS_DEPS_LIB_DIR}/libavutil.60.dylib")
set(MACOS_DEPS_SWSCALE   "${MACOS_DEPS_LIB_DIR}/libswscale.9.dylib")
set(MACOS_DEPS_CRYPTO    "${MACOS_DEPS_LIB_DIR}/libcrypto.3.dylib")
set(MACOS_DEPS_SSL       "${MACOS_DEPS_LIB_DIR}/libssl.3.dylib")
set(MACOS_DEPS_OPUS      "${MACOS_DEPS_LIB_DIR}/libopus.0.dylib")

# mcc 的 CMakeLists 用 find_package(OpenSSL)；把路径钉死到预编译包。
set(OPENSSL_INCLUDE_DIR    "${MACOS_DEPS_INCLUDE_DIR}"      CACHE PATH     "" FORCE)
set(OPENSSL_CRYPTO_LIBRARY "${MACOS_DEPS_CRYPTO}"           CACHE FILEPATH "" FORCE)
set(OPENSSL_SSL_LIBRARY    "${MACOS_DEPS_SSL}"              CACHE FILEPATH "" FORCE)
set(OPENSSL_LIBRARIES      "${MACOS_DEPS_CRYPTO};${MACOS_DEPS_SSL}")
