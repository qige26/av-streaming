# macOS SDK 应用开发指南（universal2 / macOS 14+）

面向基于 Catcher macOS SDK 开发自己串流客户端的工程师。SDK 已封装信令、连接、H.264/HEVC 解码、视频呈现、音频播放、键鼠/手柄回传；应用只需准备连接参数、处理事件并管理 SDK 生命周期。

交付物是单份 universal2 SDK（同时包含 `arm64` 与 `x86_64`），最低支持 macOS 14。

## 1. SDK 分层与选型

| 层 | 链接库 | 适用场景 | SDK 负责 | 应用负责 |
|---|---|---|---|---|
| 完整窗口层 | `libcatcher_ui.dylib`（自动使用 `libcatcher.dylib`） | 绝大多数串流客户端 | 创建并管理 `NSWindow`、Metal 画面、CoreAudio 播放、键鼠/手柄捕获与回传、全屏/光标/热键、统计浮层 | 填写参数、处理事件、做业务 UI（登录、主机列表、设置等） |
| 底层会话层 | `libcatcher.dylib` | 自绘界面、已有 Metal/CoreAudio 管线 | 连接、解码、事件、视频帧/PCM 回调、输入发送 API | 窗口、渲染、音频播放、输入捕获 |

- 全部为 C ABI，可从 Swift、Objective-C/C++、C/C++、Rust 等调用。
- 默认接入 `libcatcher_ui`，只有需要自己控制渲染或音频管线时才直接使用 `libcatcher`。

## 2. 交付内容与运行要求

```
dist/macOS/
├── include/
│   ├── catcher_ui.h          # 窗口层 API、事件、配置
│   ├── catcher_ui_macos.h    # macOS 主循环入口：run / pump / get_ns_view
│   └── catcher.h             # 会话层 API：配置、事件、帧/PCM、输入、统计
├── lib/
│   ├── libcatcher_ui.dylib
│   ├── libcatcher.dylib
│   └── 6 个运行期依赖 dylib
├── app/
│   ├── catcher-sample.app    # 最小骨架，演示 libcatcher_ui 七步接入
│   └── catcher-demo.app      # 完整演示，支持配置、统计浮层、命令行选项
├── config/catcher.conf.example
└── README.md
```

运行要求：

- macOS 14 或更高；可运行 Apple Silicon（`arm64`）与 Intel（`x86_64`）Mac。
- 运行时能够访问协调器以及目标主机（串流可能同时使用 TCP/UDP）。
- 应用需要以 `.app` bundle 分发，并把 `lib/` 下的 dylib 内嵌到 bundle 中。
- `config/catcher.conf.example` 是 **demo 的配置文件格式**；SDK 不解析配置文件，你的应用应把界面/设置中的值填进 `catcher_config_t`。

## 3. 先跑通示例 app

在 SDK 根目录（`dist/macOS/`）执行：

```bash
# 最小骨架：指定协调器和目标主机
./app/catcher-sample.app/Contents/MacOS/catcher-sample \
  --coordinator ws://192.168.1.10:8443 \
  --host <machine_id>

# 完整 demo：附带串流质量浮层
./app/catcher-demo.app/Contents/MacOS/catcher-demo \
  --coordinator ws://192.168.1.10:8443 \
  --host <machine_id> \
  --stats-overlay

# 也可以用 open 启动；--help 可查看全部选项
open app/catcher-demo.app --args --help
```

- `--host` 省略时，由协调器分配一台可用主机。
- `catcher-sample` 的 `--seconds N` 可在 N 秒后自动退出；省略则一直运行到关窗或退出热键。
- `catcher-demo` 可用 `--config <路径>` 读取 demo 自己的配置；运行中按 `Control+Option+Shift+S` 可开关统计浮层，`Q` 请求退出。

## 4. 集成到自己的 Xcode 工程

### 4.1 添加头文件和链接库

1. 把 `include/` 加入 Header Search Paths（Swift 工程放入 bridging header）：
   ```c
   #include "catcher_ui.h"
   #include "catcher_ui_macos.h"
   /* 只有直接调用 catcher_* 底层 API 时才需要 */
   #include "catcher.h"
   ```
2. 在 **Link Binary With Libraries** 加入 `libcatcher_ui.dylib`。
   如果应用会直接调用 `catcher_*`（例如自己查询统计或底层自绘），再链接 `libcatcher.dylib`。

### 4.2 内嵌全部运行期 dylib

`lib/` 下的 **8 个 dylib 必须全部**进入应用的 `Contents/Frameworks`：

- `libcatcher_ui.dylib`、`libcatcher.dylib`
- `libavcodec.62.dylib`、`libavutil.60.dylib`、`libswscale.9.dylib`、`libcrypto.3.dylib`、`libssl.3.dylib`、`libopus.0.dylib`

在 Xcode 中把 8 个 dylib 加入 **Copy Files** phase（Destination 选 **Frameworks**，勾选 **Code Sign On Copy**；或在 **Embed Libraries** 中选择 Embed & Sign）。并设置：

```
LD_RUNPATH_SEARCH_PATHS = @executable_path/../Frameworks
```

SDK 的 dylib 安装名是 `@rpath/<名称>`，依赖之间通过 `@loader_path` 解析；保持它们并排放在 `Contents/Frameworks` 即可，不需要改写 install name，也不要依赖 Homebrew 中的同名库。

### 4.3 Info.plist 与部署目标

- Deployment Target 设为 **macOS 14.0**，`Info.plist` 中设置 `LSMinimumSystemVersion = 14.0`。
- 应用必须是带 `NSPrincipalClass = NSApplication` 的 Cocoa app bundle；建议 `NSHighResolutionCapable = true`。
- 要同时支持 Apple Silicon 和 Intel 时，Release 构建为 universal2（`arm64` + `x86_64`）。

### 4.4 权限与签名

- SDK 的窗口层只读取本应用窗口内的事件，不申请屏幕录制、辅助功能、麦克风或摄像头权限。
- 如果启用 **App Sandbox**，需要开启 **Outgoing Connections (Client)**（`com.apple.security.network.client`）entitlement。
- `dist/macOS/` 中的 dylib 与 `.app` 使用 ad-hoc 签名，适合本机开发验证。正式分发时重新用你的 Developer ID 签名，并做公证：
  ```bash
  IDENTITY="Developer ID Application: Your Name (TEAMID)"
  for f in MyApp.app/Contents/Frameworks/*.dylib; do
    codesign --force --options runtime --timestamp --sign "$IDENTITY" "$f"
  done
  codesign --force --options runtime --timestamp --sign "$IDENTITY" MyApp.app
  xcrun notarytool submit MyApp.zip --keychain-profile <profile> --wait
  xcrun stapler staple MyApp.app
  ```
  先签内嵌 dylib，再签 app bundle；下载到其他 Mac 后由 Gatekeeper 校验，未公证的包可能被拦截。

## 5. 最小接入代码（独立窗口，使用 `run`）

大多数应用只需要“打开一个串流窗口”，按下面七步即可：

```c
#include "catcher_ui.h"
#include "catcher_ui_macos.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void on_event(catcher_ui_t* ui, const catcher_ui_event_t* ev, void* user)
{
    (void)user;
    switch (ev->kind) {
    case CATCHER_UI_EV_STAGE_STARTING:
        printf("[catcher] connecting: %s\n", ev->data ? (const char*)ev->data : "");
        break;

    case CATCHER_UI_EV_STARTED:
        printf("[catcher] session started\n");
        break;

    case CATCHER_UI_EV_START_FAILED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        fprintf(stderr, "[catcher] start failed (%d): %s\n", code, catcher_ui_strerror(code));
        catcher_ui_stop(ui);
        catcher_ui_request_quit(ui);
        break;
    }

    case CATCHER_UI_EV_WINDOW_CLOSED:
        /* 关窗只是请求：收尾后让事件循环返回 */
        catcher_ui_stop(ui);
        catcher_ui_request_quit(ui);
        break;

    case CATCHER_UI_EV_QUIT_REQUESTED:
        /* 热键 Q / Cmd+Q / request_quit；主循环随后返回 */
        catcher_ui_stop(ui);
        break;

    case CATCHER_UI_EV_DISCONNECTED: {
        const int code = ev->data ? *(const int*)ev->data : 0;
        fprintf(stderr, "[catcher] disconnected (%d)\n", code);
        break;
    }

    case CATCHER_UI_EV_AUDIO_FAILED:
        fprintf(stderr, "[catcher] audio: %s\n",
                ev->data ? (const char*)ev->data : "open failed");
        break;

    case CATCHER_UI_EV_DEGRADED:
        fprintf(stderr, "[catcher] decode degraded: %s\n",
                ev->data ? (const char*)ev->data : "");
        break;

    default:
        break;
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s ws://<coordinator>[:port] [machine_id]\n", argv[0]);
        return 2;
    }

    if (catcher_ui_abi_version() != CATCHER_UI_ABI_VERSION) {
        fprintf(stderr, "SDK ABI mismatch\n");
        return 1;
    }

    /* 1. 会话配置 */
    catcher_config_t cc;
    memset(&cc, 0, sizeof(cc));
    cc.size = sizeof(cc);
    cc.coordinator_url = argv[1];             /* 必填 */
    cc.host_id = argc > 2 ? argv[2] : NULL;   /* NULL = 协调器分配 */
    /* cc.width = 1920; cc.height = 1080; cc.fps = 60; cc.bitrate_kbps = 4000; */
    /* cc.audio_channels = 2; */
    /* cc.log_level = 3; */
    /* cc.connection_timeout_ms = 60000; */

    /* 2. 窗口配置 */
    catcher_ui_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.size = sizeof(cfg);
    cfg.title = "My Stream";
    cfg.window_width = 1280;
    cfg.window_height = 720;
    cfg.window_x = INT32_MIN;                 /* 交给系统决定位置 */
    cfg.window_y = INT32_MIN;
    cfg.client_config = &cc;                  /* 必须非 NULL */
    /* cfg.mouse_absolute = 0; */             /* 默认相对模式；1 = 绝对模式 */
    /* cfg.start_fullscreen = 0; */
    /* cfg.audio_disabled = 0; */

    /* 3. 创建窗口和会话（必须在主线程） */
    catcher_ui_t* ui = NULL;
    int rc = catcher_ui_create(&cfg, &ui);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "catcher_ui_create failed: %s (%d)\n",
                catcher_ui_strerror(rc), rc);
        return 1;
    }

    /* 4. 挂事件回调（回调在主线程执行） */
    catcher_ui_set_event_cb(ui, on_event, NULL);

    /* 5. 启动会话：异步，结果走 STARTED / START_FAILED 事件 */
    rc = catcher_ui_start(ui);
    if (rc != CATCHER_OK) {
        fprintf(stderr, "catcher_ui_start failed: %s (%d)\n",
                catcher_ui_strerror(rc), rc);
        catcher_ui_destroy(ui);
        return 1;
    }

    /* 6. 主线程进入 AppKit 事件循环，直到收到退出请求 */
    catcher_ui_run(ui);

    /* 7. 收尾：停止会话，销毁窗口与资源（均在主线程） */
    catcher_ui_stop(ui);     /* 已停止时返回 CATCHER_ERR_NOT_STARTED，可忽略 */
    catcher_ui_destroy(ui);
    return 0;
}
```

要点：

- `catcher_ui_create` 只创建窗口和会话对象，不连接网络；`catcher_ui_start` 异步执行，立即返回，连接结果看事件。
- 事件回调全部在主线程执行。`ev->data` 只在回调期间有效；需要保存文本或数值时请当场拷贝。
- 回调可以在 `create` 之后设置；`create` 期间产生的事件会先排队，回调装好后补发。
- `WINDOW_CLOSED` 是**关窗请求**，SDK 不会自动销毁窗口；应用必须处理它并最终 `stop` + `destroy`，否则用户点关闭没有反应。`QUIT_REQUESTED` 对应热键 Q、`Cmd+Q` 或 `request_quit`，两条事件不要混淆。
- 回调中不要调用 `catcher_ui_destroy`（会返回 `CATCHER_UI_ERR_WOULD_DEADLOCK`）；用 `catcher_ui_request_quit` 结束循环，在回调外销毁。
- `run` 会在没有应用菜单时安装最小菜单，使 `Cmd+Q` 变成退出请求；返回前恢复原菜单和 delegate。

## 6. 运行契约与常用 API

### 6.1 主线程规则

macOS AppKit 只能在主线程运行，以下入口必须在主线程调用：

- `catcher_ui_create`、`catcher_ui_run`、`catcher_ui_pump`、`catcher_ui_destroy`
- 非主线程调用会返回 `CATCHER_UI_ERR_MAIN_THREAD`（`-22`）。

其他入口（窗口控制、输入策略、统计查询等）可在任意线程调用，SDK 会把触碰 AppKit 的动作编组到主线程。

### 6.2 配置字段

`catcher_config_t`（会话层，首字段 `size` 必须填 `sizeof(...)`）：

| 字段 | 说明 |
|---|---|
| `coordinator_url` | **必填**，协调器地址，如 `ws://192.168.1.10:8443` |
| `host_id` | 目标主机 ID；`NULL`/空串 = 让协调器分配 |
| `client_id` | 客户端 ID；`NULL` = 自动生成（优先由硬件 UUID 派生，必要时持久化；极端失败时进程内随机）。需要固定身份时显式传入 |
| `stun_server` | 可选，STUN 服务器；`NULL` 使用默认 |
| `width` / `height` / `fps` / `bitrate_kbps` | 请求的串流参数；`0` = 默认 `1920x1080` / `60fps` / `10000kbps`。实际码率会由主机侧留出 FEC 和音频余量后决定 |
| `audio_channels` | `0` 或 `2` = 立体声；`6` = 5.1；其它值返回 `CATCHER_ERR_INVALID_ARG` |
| `log_level` | `0` 或 `2` = info，`3` = warning，`4` = error；`1` 是非法值 |
| `log_file` | 可选，UTF-8 路径；日志同时写 stderr 和该文件 |
| `connection_timeout_ms` | 建连等待上限（毫秒）；`0` = 默认 `350000`。平台模式冷启动主机可能需要几分钟；局域网/自测可设小一些，如 `60000` |

`catcher_ui_config_t`（窗口层）：

| 字段 | 说明 |
|---|---|
| `title` | 窗口标题，UTF-8；`NULL` 用默认标题 |
| `window_width` / `window_height` | 客户区初始尺寸；`0` = `1280x720` |
| `window_x` / `window_y` | 初始左上角屏幕坐标；`INT32_MIN` = 系统决定位置 |
| `start_fullscreen` | `0`/`1`，是否以全屏启动 |
| `audio_disabled` | `0` = 播放音频（默认）；`1` = 不播放 |
| `mouse_absolute` | `0` = 相对鼠标（默认，适合游戏）；`1` = 绝对鼠标（适合桌面操作） |
| `client_config` | 必填，指向上面的 `catcher_config_t`；`create` 后不需要继续持有 |

### 6.3 事件与用户操作

窗口层事件通过 `catcher_ui_event_cb` 送达，常用事件：

| 事件 | `data` | 应用需要做什么 |
|---|---|---|
| `CATCHER_UI_EV_STAGE_STARTING` | `const char*` 阶段文本 | 显示“正在连接/等待主机” |
| `CATCHER_UI_EV_STAGE_FAILED` | `const char*` 失败描述 | 显示失败原因 |
| `CATCHER_UI_EV_STARTED` | 无 | 会话已启动，继续等待画面 |
| `CATCHER_UI_EV_START_FAILED` | `const int*` 错误码（`catcher_ui_strerror` 可取文本） | 停止并提示用户；可重新 `start` |
| `CATCHER_UI_EV_CONNECTED` | 无 | 已开始串流 |
| `CATCHER_UI_EV_DISCONNECTED` | `const int*` 原因码（`-1` 控制流断、`2` 对端断开、`3` 数据面断） | 会话已死；`stop` 后按需重连 |
| `CATCHER_UI_EV_DEGRADED` | `const char*` 原因 | 硬解降级为软解，画面仍可用，可提示用户 |
| `CATCHER_UI_EV_WINDOW_CLOSED` | 无 | 用户点了关闭：`stop` + `request_quit`，之后 `destroy` |
| `CATCHER_UI_EV_QUIT_REQUESTED` | 无 | 热键 Q、`Cmd+Q` 或 `request_quit` 触发；结束自己的循环后收尾 |
| `CATCHER_UI_EV_AUDIO_OPENED` | `const char*` 设备信息 | 可选提示 |
| `CATCHER_UI_EV_AUDIO_FAILED` | `const char*` 可读原因 | 提示用户（例如设备不支持所请求的声道数或设备不可用），画面不受影响 |
| `CATCHER_UI_EV_WINDOW_CREATED` / `_RESIZED` / `_MOVED` | `const catcher_ui_window_info_t*` | 同步自绘 UI 或布局；不要用 `CREATED` 当作事件起点 |
| `CATCHER_UI_EV_WINDOW_FULLSCREEN` | `const int*`（1 = 全屏） | 更新全屏按钮状态 |
| `CATCHER_UI_EV_FOCUS` | `const int*`（1 = 获得焦点） | 失焦时 SDK 会释放输入/光标捕获 |
| `CATCHER_UI_EV_CURSOR_CAPTURE` | `const int*`（1 = 已捕获） | 更新鼠标捕获按钮/提示 |
| `CATCHER_UI_EV_MOUSE_MODE` | `const int*`（1 = 绝对，0 = 相对） | 更新鼠标模式 UI |
| `CATCHER_UI_EV_HOTKEY` | `const int*`（`CATCHER_UI_HOTKEY_*`） | 可更新 UI；对应动作 SDK 已执行 |

`WINDOW_CLOSED` 表示用户点了关闭按钮，`QUIT_REQUESTED` 表示热键 Q、`Cmd+Q` 或 `request_quit`；所有 `data` 指针仅在回调内有效。

默认热键为 `Control+Option+Shift` 组合：

- `F`：切换全屏
- `Q`：请求退出（触发 `QUIT_REQUESTED`）
- `C`：切换光标捕获
- `M`：切换相对/绝对鼠标模式
- `S`：开关串流统计浮层

### 6.4 窗口、输入与音频

窗口控制（除 `run`/`pump` 外可在任意线程调用）：

```c
catcher_ui_set_title(ui, "中文标题");
catcher_ui_set_size(ui, 1600, 900);
catcher_ui_set_position(ui, 100, 100);
catcher_ui_set_fullscreen(ui, 1);
catcher_ui_get_client_size(ui, &w, &h);

catcher_ui_set_cursor_captured(ui, 1);   /* 1 = 锁光标进窗口并隐藏；0 = 释放 */
catcher_ui_set_mouse_mode(ui, 0);        /* 0 = 相对；1 = 绝对 */
catcher_ui_set_stats_overlay(ui, 1);     /* 打开内置统计浮层 */
```

- 窗口坐标与尺寸单位为点（points）。`screen_x/screen_y` 与 `catcher_ui_set_position(x, y)` 使用左上原点的屏幕坐标，SDK 内部转换为 AppKit 坐标。
- **键鼠/手柄**：SDK 自动捕获并回传，无需宿主注册输入回调。键盘按物理键位映射（非 US 布局遵循物理键位）；窗口失焦后停止捕获。左右修饰键分开处理。
- **鼠标相对模式**（默认）：在内容区首次点击进入光标捕获，该次点击会被吞掉；之后发送原始增量。标题栏/边框/关闭按钮的点击仍由 AppKit 处理。
- **鼠标绝对模式**：画面内位置映射到视频区域并换算成流内坐标，同时释放光标捕获；适合桌面操作。
- **手柄**：通过 `GameController` 接入，最多 16 个槽位；只上报设备实际具备的能力，不虚报 Guide/Paddle/振动。
- **触控板**：按鼠标处理，不提供触摸屏输入。
- **音频**：自动打开系统默认输出设备，按首帧实际声道/采样率打开。支持 2 声道立体声和 6 声道（FL FR FC LFE BL BR）。设备不支持请求的声道数或没有输出设备时发 `AUDIO_FAILED`，不会静默降混。播放中途默认输出设备改变或消失也会发 `AUDIO_FAILED`，SDK 不会自动重开新设备；应用可提示用户并重新 `start`。
- **视频解码**：优先 VideoToolbox 硬解（`CVPixelBuffer` 零拷贝）；硬解不可用或失败时回退软解并上报 `DEGRADED`。`catcher_get_video_info` 可查询 `1 = 硬件 / 2 = 软件 / 0 = 尚不可用`。

### 6.5 统计、诊断与重连

- 内置浮层：`catcher_ui_set_stats_overlay(ui, 1)`，或默认热键 `Control+Option+Shift+S`。浮层显示分辨率、硬/软解、收发帧率、码率、丢帧、RTT、解码耗时等。
- 自定义统计 UI：通过逃生门拿会话对象，但只做查询/发送，不要改动 SDK 的回调或生命周期：
  ```c
  catcher_client_t* c = catcher_ui_get_client(ui);
  catcher_stats_t st;
  memset(&st, 0, sizeof(st));
  st.size = sizeof(st);
  catcher_get_stats(c, &st);

  catcher_stream_stats_t ss;
  memset(&ss, 0, sizeof(ss));
  ss.size = sizeof(ss);
  catcher_get_stream_stats(c, &ss);

  catcher_video_info_t vi;
  memset(&vi, 0, sizeof(vi));
  vi.size = sizeof(vi);
  catcher_get_video_info(c, &vi);
  ```
  `st.rtt_ms == 0` 表示该值尚不可用；`catcher_get_stream_stats` 的累计字节数和解码耗时可用于计算窗口码率/解码耗时。
- 黑屏/无画面排查：先看 `catcher_ui_get_render_info(ui, &info)`（`pipeline_state`：`0` 未开始、`1` 构建中、`2` 就绪、`3` 失败；`frames_rendered`、`have_last_frame`、`last_frame_gpu`），再结合 `catcher_get_video_info` 和 stderr/`log_file` 日志判断是会话没收到帧还是呈现失败。
- 断线重连：`DISCONNECTED` 后会话对象还在但已死亡，`catcher_send_*` 会返回 `CATCHER_ERR_STREAM_DEAD`。应用应调用 `catcher_ui_stop(ui)`，等待/退避后再次 `catcher_ui_start(ui)`（同一个 `ui` 支持 `start → stop → start`）；SDK 不自动重连。
- 查询可连接主机：如需做机器选择列表，可在 `catcher_ui_start` 之前、会话未运行时通过 `catcher_list_machines` 查询（传 `catcher_ui_get_client(ui)` 得到的 client）。该调用会在协调器上占用一台机器；退出前通过 `catcher_ui_destroy`（或 `catcher_release_machine`）归还。启动中或串流中调用会返回 `CATCHER_ERR_BUSY`。
- 取消慢启动：平台模式冷启动主机可能等待较久。用户取消时调用 `catcher_ui_stop(ui)`，它会取消正在进行的 `start`；随后可能收到 `START_FAILED` + `CATCHER_ERR_CANCELED`，不要把取消当成故障提示。

## 7. 已有 AppKit / SwiftUI 应用：用 `pump`，不要用 `run`

如果应用已经有自己的 `NSApplication` 事件循环（例如标准 AppKit、SwiftUI `@main App`），不要调用 `catcher_ui_run`：它会阻塞并临时接管 `NSApp` 的 delegate/菜单。

集成方式：

1. 在主线程调用 `catcher_ui_create`；保持 SDK 自己创建的 `NSWindow`，通过 `cfg` 或 `catcher_ui_set_title/set_size/set_position/set_fullscreen` 控制它。
2. 主线程安装 `catcher_ui_set_event_cb` 并调用 `catcher_ui_start`。
3. 在主线程的 RunLoop 中周期调用 `catcher_ui_pump(ui, 0)`（`0` 表示非阻塞）。例如每 8–16 ms 调用一次，可由 `NSTimer` / `Timer` 驱动：
   ```objc
   self.pumpTimer = [NSTimer scheduledTimerWithTimeInterval:0.008
                                                     repeats:YES
                                                       block:^(NSTimer *t) {
       if (self.ui) catcher_ui_pump(self.ui, 0);
   }];
   ```
   `pump` 也会派发已入队的 SDK 事件并驱动渲染节拍，必须在主线程调用；`timeout_ms < 0` 返回 `CATCHER_ERR_INVALID_ARG`。
4. 在退出流程（例如 `applicationWillTerminate:` 或业务退出回调）中先停止 timer，再 `catcher_ui_stop(ui)`、`catcher_ui_destroy(ui)`，顺序都在主线程。
5. `pump` 模式不会覆盖应用自己的菜单和 delegate，`Cmd+Q` 由你的应用自己处理；收到 `QUIT_REQUESTED` 时停止 timer 并走应用退出流程。

窗口归属注意：

- SDK 的输入捕获绑定在自己创建的 `NSWindow` 上，推荐保留该窗口，用 `pump` 驱动，不要自行关闭/销毁它。
- `catcher_ui_get_hwnd(ui, &win)` 返回 `NSWindow*`，`catcher_ui_get_ns_view(ui, &view)` 返回内容 `NSView*`；可用于读取引用或叠加附属视图。不要把内容视图移出 SDK 窗口，否则窗口内输入和尺寸同步不会跟随新窗口；也不要自行关闭或销毁 SDK 窗口。

## 8. 自绘/自播：直接使用 `libcatcher`

只有需要完全控制渲染/音频时才走这一层。应用自己负责窗口、Metal 渲染、CoreAudio 播放和输入采集；`libcatcher` 只提供会话、解码和回调。

基本流程：

```c
catcher_config_t cc;
memset(&cc, 0, sizeof(cc));
cc.size = sizeof(cc);
cc.coordinator_url = "ws://192.168.1.10:8443";
cc.host_id = "machine_id";       /* 可为 NULL */

catcher_client_t* c = NULL;
catcher_create(&cc, &c);
catcher_set_event_cb(c, my_event_cb, ctx);
catcher_set_video_cb(c, my_video_cb, ctx);   /* 解码线程回调 */
catcher_set_audio_cb(c, my_audio_cb, ctx);   /* 音频线程回调 */
catcher_set_input(c, CATCHER_INPUT_KEYBOARD | CATCHER_INPUT_MOUSE | CATCHER_INPUT_GAMEPAD);

/* catcher_start 会阻塞，放到工作线程执行；主线程保持响应，可随时 catcher_cancel_start */
catcher_start(c);
/* ... 运行 ... */
catcher_stop(c);
catcher_destroy(c);
```

视频帧：

- 硬解成功交付 `CATCHER_FMT_CVPIXELBUFFER`：`gpu_handle` 是 `CVPixelBufferRef`（NV12 双平面 8-bit，`420v` 或 `420f`），`planes[]` 为空。可用 `CVMetalTextureCache` 按 `CVPixelBufferGetWidthOfPlane` / `CVPixelBufferGetHeightOfPlane` 创建 Metal 纹理实现零拷贝；`frame->width/height` 是可见画面尺寸，`CVPixelBuffer` 可能因对齐填充而更大，贴图/裁剪时要按可见区处理。
- 硬解不可用或失败时回退到 `CATCHER_FMT_NV12_CPU`，并上报 `CATCHER_EV_DEGRADED`；此时 `planes[0..1]` 和 `strides[0..1]` 有效，只在回调期间有效。
- 需要跨回调保留 `CVPixelBufferRef` 时调用 `frame->add_ref(frame->gpu_handle)`（成功返回 0），用完调用 `frame->release(...)`；只保证对象存活，不保证内容不被解码器复用，不要攒帧。CPU 帧不支持保留，只能自己拷贝。
- 视频回调在解码线程、音频回调在音频线程执行，禁止在回调里做慢操作（建纹理管线、开设备、阻塞锁、磁盘 I/O 等）；初始化应放在其他线程，回调只做常数时间的拷贝/提交。音频 `catcher_pcm_t` 是交错 `float32` 样本，`frames` 为每声道采样数，`channels` / `sample_rate` 以回调为准。
- 输入层不会自动采集：应用自己监听窗口事件，调用 `catcher_send_key` / `catcher_send_mouse_move` / `catcher_send_mouse_button` / `catcher_send_mouse_position` / `catcher_send_scroll` / `catcher_send_gamepad` 等发送；必须先通过 `catcher_set_input` 打开对应类别，否则发送 API 返回 `CATCHER_ERR_UNSUPPORTED`。退出/失焦时要发送抬键和按键释放，避免主机侧卡键。

如果使用 `libcatcher_ui`，不要再通过 `catcher_ui_get_client` 替换 `catcher_set_video_cb` / `_audio_cb` / `_event_cb`，也不要直接调用 `catcher_start` / `catcher_stop` / `catcher_destroy`；只使用查询、统计和发送类入口。

## 9. 常见问题排查

| 现象 | 排查/处理 |
|---|---|
| `catcher_ui_create` 返回 `-22` | 在非主线程调用了 `create`/`run`/`pump`/`destroy`；切回主线程 |
| 点击窗口关闭无反应 | 应用未处理 `CATCHER_UI_EV_WINDOW_CLOSED`；收到后 `stop` + `request_quit`，循环外 `destroy` |
| 一直连不上、界面像卡住 | 检查 `coordinator_url` 可达性、`host_id` 是否存在；监听 `STAGE_STARTING`/`START_FAILED`；平台冷启动可能等待较久，用户取消时 `stop` |
| `catcher_ui_stop` 返回 `-3` | 没有正在运行的会话（可能 `start` 正在被取消）；以事件里的 `START_FAILED` 为准判断连接尝试结果 |
| 有声音但没有画面 / 黑屏 | 看 `catcher_ui_get_render_info` 的 `pipeline_state` 与 `have_last_frame`；再看 `catcher_get_video_info` 和日志；确认使用 `run` 或定时 `pump` 驱动 |
| 没有声音 | 看 `AUDIO_FAILED` 文本；检查系统输出设备与声道数是否满足请求；中途切换输出设备需要重新启动会话 |
| 鼠标不能控制主机 | 窗口需处于焦点；相对模式首次点击用于捕获且会被吞掉；检查当前是相对还是绝对模式 |
| 启动报 dyld / 找不到 dylib | 检查 `Contents/Frameworks` 是否含全部 8 个 dylib、`LD_RUNPATH_SEARCH_PATHS` 是否为 `@executable_path/../Frameworks`，可用 `otool -L MyApp.app/Contents/MacOS/MyApp` 检查依赖 |
| 窗口能开但按钮/输入无反应 | 确认事件循环在跑（独立应用用 `run`；已有 AppKit/SwiftUI 应用周期 `pump`），且回调中未做阻塞操作 |
| 回调里崩溃 | 不要在回调中 `catcher_ui_destroy`；不要保存 `ev->data` 指针到回调之后；字符串请立即拷贝 |

## 10. 已知边界与第三方许可

行为边界：

- 最低 macOS 14；同时支持 Apple Silicon 和 Intel，建议发布前在目标真机上验收音视频、硬/软解、外接键鼠、手柄、全屏和默认音频设备切换。
- 不全局捕获窗口失焦后的键鼠；非 US 键盘布局按物理键位映射；触控板作为鼠标，不提供触屏输入。
- 播放中默认输出设备变化不会自动重开，应用需处理 `AUDIO_FAILED` 后重新启动会话。
- 每进程一个串流会话；同一 `ui` 支持 `start → stop → start`，但 `destroy` 后不能复用。
- 交付包内的 `.app` 和 dylib 是本机可用的 ad-hoc 签名；对外发布必须换成开发者签名并公证。

第三方许可：

- 交付包含 FFmpeg（按发行构建为 LGPL/GPL）、OpenSSL（Apache-2.0）、Opus（BSD-3-Clause）、`moonlight-common-c`（GPL-3.0）相关库。分发应用前请按你的分发方式核对并随应用附带相应许可和声明。
