# macos 构建说明

- 目标：universal2（`arm64` Apple Silicon + `x86_64` Intel），最低 macOS 14。
- 构建入口：`macos/CMakeLists.txt`（不改 Windows 的 `catcher/sdk/CMakeLists.txt`）；
  默认 `CATCHER_MACOS_ARCHS=arm64;x86_64`，单架构调试可传 `-DCATCHER_MACOS_ARCHS=arm64`（或 `x86_64`）。
- 依赖：`moonlight-qt-deps` v8 `macOS-universal.zip`
  - URL：https://github.com/moonlight-stream/moonlight-qt-deps/releases/download/v8/macOS-universal.zip
  - SHA-256：`a671b212d7fa7b73eaa7be2b8f50e69009f2a6c9fcc14439910682a6e56a6501`
  - 取用：`libavcodec.62.dylib`、`libavutil.60.dylib`、`libswscale.9.dylib`、
    `libcrypto.3.dylib`、`libssl.3.dylib`、`libopus.0.dylib` 及对应头文件。
  - 实测：dylib 为 universal（arm64+x86_64）、`minos 13.0`、libavcodec 含
    `videotoolbox`/`h264_videotoolbox`/`hevc_videotoolbox` 字符串。
  - 校验：`scripts/fetch-macos-deps` 要求 6 个 dylib 同时含 `arm64` 与 `x86_64`（缓存命中路径也校验），
    并按 slice 打印 `vtool -show-build`。
  - 许可证沿用上游 FFmpeg（LGPL/GPL，按发行构建）、OpenSSL（Apache-2.0）、Opus（BSD）、
    moonlight-common-c（GPL-3.0）；交付包保留对应声明。
- 运行 `bash scripts/fetch-macos-deps` 获取并改写 install_name 到 `@rpath/<name>`；
  禁止从 Homebrew 静默找系统库。
- 构建/打包：`bash scripts/build-macos.sh` 校验关键产物同时含两 slice、ctest、逐 slice 导出闸、
  无头 smoke；`bash scripts/dist-macos.sh` 产出单份 universal2 `dist/macOS/`，逐 slice 编辑/复核
  ID、依赖与 rpath 并做 ad-hoc 签名。
