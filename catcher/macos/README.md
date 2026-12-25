# catcher/macos 构建说明

- 目标：arm64（Apple Silicon），最低 macOS 14。
- 构建入口：`catcher/macos/CMakeLists.txt`（不改 Windows 的 `catcher/sdk/CMakeLists.txt`）。
- 依赖：`moonlight-qt-deps` v8 `macOS-universal.zip`
  - URL：https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v8/macOS-universal.zip
  - SHA-256：`a671b212d7fa7b73eaa7be2b8f50e69009f2a6c9fcc14439910682a6e56a6501`
  - 取用：`libavcodec.62.dylib`、`libavutil.60.dylib`、`libswscale.9.dylib`、
    `libcrypto.3.dylib`、`libssl.3.dylib`、`libopus.0.dylib` 及对应头文件。
  - 实测：dylib 为 universal（arm64+x86_64）、`minos 13.0`、libavcodec 含
    `videotoolbox`/`h264_videotoolbox`/`hevc_videotoolbox` 字符串。
  - 许可证沿用上游 FFmpeg（LGPL/GPL，按发行构建）、OpenSSL（Apache-2.0）、Opus（BSD）、
    moonlight-common-c（GPL-3.0）；交付包保留对应声明。
- 运行 `bash scripts/fetch-macos-deps` 获取并改写 install_name 到 `@rpath/<name>`；
  禁止从 Homebrew 静默找系统库。
