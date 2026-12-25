/*
 * catcher_ui.h — 配套的「帧 → 屏幕」C ABI（Windows x64 / macOS arm64）
 *   macOS 额外需要主循环入口（catcher_ui_macos.h）；Windows 由 DLL 自建窗口线程。
 *
 * 定位：把 `libcatcher` 交出来的 GPU 帧真正**显示到屏幕上**的那一整层 ——
 *   · 窗口（本 DLL 自己建、自己跑消息泵）
 *   · 画面呈现（D3D11）
 *   · 音频播放（WASAPI）
 *   · 输入捕获与回传（键盘/鼠标/手柄/触摸）
 *   · **自己注册 `libcatcher` 的三个回调**（宿主不必碰 `catcher_client_t`）
 *
 * 为什么要有它：`libcatcher` 的架构决定是「只出帧 + 回调」（SPEC §6.1）——
 * 那个决定是对的（消灭了 5 套平台相关代码），但代价是接入门槛：宿主曾经要
 * 照抄 901 行的参考渲染器才有画面（那些代码现在就在本 DLL 的
 * `src/ui_render_d3d11.cpp` 里），而那 901 行里
 * 难的不是 D3D11 样板，是攒下来的知识（NV12 的两个 SRV、cbuffer 列主序、
 * BT.601 假设、FLIP + DO_NOT_WAIT 的 Present、建管线不能压在解码线程上）。
 *
 * 🔴 **面向的宿主包括非 C/C++ 的**（JS / Electron 等）。两条设计因此不是可选项：
 *   1. **窗口由本 DLL 建** —— JS 宿主造一个 Win32 窗口本身就是件难事；
 *   2. **宿主事件默认编组到 UI 线程**（见 `catcher_ui_event_cb` 那段）——
 *      从任意线程回调进 JS 运行时是未定义行为。
 *
 * 与 `catcher.dll` 的关系：
 *   · 依赖方向**单向**：`catcher_ui.dll` → `catcher.dll`。反过来不允许（SPEC §4.3）。
 *   · 本文件 `#include "catcher.h"`，复用 `catcher_video_cb` / `catcher_pcm_t` 等类型。
 *   · 🔴 **`CATCHER_UI_SHARED` / `CATCHER_UI_BUILD` 与 `catcher.h` 的那两个宏是
 *     两套**，绝不能互相复用：本 DLL 若定义了 `CATCHER_BUILD`，`catcher.h` 里的
 *     `CATCHER_API` 会在这里展开成 `dllexport`，于是本 DLL 会**重复导出 `catcher_*`**
 *     （宿主可能链到错的那个库）；反过来若复用 `CATCHER_SHARED` 这个名字，
 *     本 DLL 自己的函数会全部变成 `dllimport` —— **编得过，导出表却是空的**。
 *     判据：`objdump -p catcher_ui.dll` 的导出名必须**全部**以 `catcher_ui_` 开头。
 */
#ifndef CATCHER_UI_H
#define CATCHER_UI_H

#include "catcher.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── 导出控制 ─────────────────────────────────────────────────────────────
 * 静态使用时展开为空；共享构建下只有带 CATCHER_UI_API 的符号进导出表
 * （与 nat_traverse 的 NT_API、libcatcher 的 CATCHER_API 同一套做法）。
 */
#if defined(_WIN32) && defined(CATCHER_UI_SHARED)
#  ifdef CATCHER_UI_BUILD
#    define CATCHER_UI_API __declspec(dllexport)
#  else
#    define CATCHER_UI_API __declspec(dllimport)
#  endif
#elif !defined(_WIN32) && defined(CATCHER_UI_SHARED)
/* Mach-O / ELF：与 CATCHER_API 同一套导出判据（-fvisibility=hidden 下只有带此属性
 * 的声明进动态符号表；配合链接期 exported_symbols_list 兜底）。 */
#  define CATCHER_UI_API __attribute__((visibility("default")))
#else
#  define CATCHER_UI_API
#endif

/* ABI 版本：宿主应在 catcher_ui_create() 之前核对 catcher_ui_abi_version()。 */
#define CATCHER_UI_ABI_VERSION 1u

typedef struct catcher_ui catcher_ui_t;   /* opaque */

/* ── 错误码 ─────────────────────────────────────────────────────────────
 * 统一约定：0 = 成功，负值 = 失败（与 `catcher.h` 同一口径）。
 *
 * 🔴 **本层的码从 -20 起，刻意不复用 `catcher.h` 的那一段（-1 往下，现到 -13）。**
 *    两个头文件将来会各自演进，共用一个号段就是在等一次撞号 ——
 *    而那次的症状是"宿主按 A 的意思解释了 B 的错误"。
 *    `catcher_ui_strerror()` 对**不属于本层**的码**一律转发给** `catcher_strerror()`，
 *    所以宿主只需要认这一个函数。
 *    ⚠️ 这里原先写的是「落在 -1…-9 的码」（2026-10-19 订正）—— 那个范围是
 *       `catcher.h` 早期的样子，它后来加到了 **-13**（`-10` 取消 / `-11` 忙 /
 *       `-12` 无可用机器 / `-13` 机器没起来），而实现走的是 `default:` 分支，
 *       本来就全都转发。照旧话读会以为 -10…-13 不转发。
 *
 * ⚠️ 本文件只登记已经会返回的码。`-23` 尚无返回路径，留到需要时再加
 *    （"声明了却从不返回的错误码"与写-only 字段是同一类缺陷）。
 *    `-22` 仅 macOS 的 create/run/pump/destroy 返回（Windows 不会返回，但 strerror
 *    两平台统一登记，便于跨平台日志识别）。
 */
enum {
    CATCHER_UI_ERR_WINDOW         = -20,  /* 建窗 / 注册窗口类 / 窗口线程未能就绪 */
    CATCHER_UI_ERR_INTERNAL       = -21,  /* 内部分配失败等（`catcher.h` 的 -9 是库自己的，不复用） */
    CATCHER_UI_ERR_MAIN_THREAD    = -22,  /* macOS：必须在主线程调用（create/run/pump/destroy） */
    CATCHER_UI_ERR_WOULD_DEADLOCK = -24,  /* 从本库自己的线程上调了会 join 该线程的入口 */
};

/* ── 事件 ───────────────────────────────────────────────────────────────
 * 🔴 **宿主回调跑在 DLL 的 UI 线程上**（也就是窗口线程），这是契约不是实现细节：
 *    · 它是唯一一条"宿主拿到的回调总是同一条线程"的保证 ——
 *      从解码线程/音频线程回调进 JS 运行时是未定义行为，而那正是本 DLL 要支持的宿主；
 *    · 代价如实说：事件是**异步**送达的（经队列 + PostMessage），
 *      FIFO 保序，但**不是在产生的那一瞬间**。
 *    · 回调里**不得**调用 `catcher_ui_destroy` / `catcher_ui_stop` 一类会 join
 *      本线程的入口 —— 那是自我 join（挂起，且不报错）。要退出请调
 *      `catcher_ui_request_quit()`：它只投一条消息，立刻返回。
 *
 * `data` 的语义逐 kind 见下；它**只在本回调内有效**（与 `catcher.h` 的同一口径）。
 *
 * ⚠️ `1…5` 这一段**留给 `catcher_event_kind_t` 原样透传用**（P2 起接线），
 *    取值与 `catcher.h` 逐字相同 ⇒ 宿主 switch 一套枚举就够。本层自己的从 100 起。
 */
typedef enum {
    /* ── 与 `catcher_event_kind_t` **逐字同值**的透传段（1…5）──────────────
     * 本 DLL 自己注册 libcatcher 的回调，再把它们**原样**转给宿主 ——
     * 所以宿主 switch 一套枚举就能同时处理两层的消息。
     * 🔴 取值由 `catcher.h` 定义，这里只是**镜像**一份给宿主用；
     *    配套的静态断言在 `catcher_ui_api.cpp`（错了会**编译失败**而不是静默串台）。 */
    CATCHER_UI_EV_STAGE_STARTING = CATCHER_EV_STAGE_STARTING,  /* data = const char* */
    CATCHER_UI_EV_STAGE_FAILED   = CATCHER_EV_STAGE_FAILED,    /* data = const char* */
    CATCHER_UI_EV_CONNECTED      = CATCHER_EV_CONNECTED,
    CATCHER_UI_EV_DISCONNECTED   = CATCHER_EV_DISCONNECTED,    /* data = const int* */
    CATCHER_UI_EV_DEGRADED       = CATCHER_EV_DEGRADED,        /* data = const char* */

    /* ── 本层自己的（100 起，避免与上面那段撞号）──────────────────────── */
    CATCHER_UI_EV_STARTED          = 100,  /* 会话起来了（catcher_start 返回成功） */
    CATCHER_UI_EV_START_FAILED     = 101,  /* data = const int*（catcher.h 的错误码） */

    /* 窗口。`data` = `const catcher_ui_window_info_t*`（除 FULLSCREEN 外） */
    CATCHER_UI_EV_WINDOW_CREATED    = 110,
    CATCHER_UI_EV_WINDOW_RESIZED    = 111,
    CATCHER_UI_EV_WINDOW_MOVED      = 112,
    CATCHER_UI_EV_WINDOW_FULLSCREEN = 113,  /* data = const int*（1 = 已全屏） */
    CATCHER_UI_EV_WINDOW_CLOSED     = 114,  /* 用户点了关闭 / Alt+F4。
                                             * 🔴 这是**请求**，不是"窗口已经销毁"：
                                             *    窗口会一直留到宿主调
                                             *    `catcher_ui_destroy`。宿主必须处理
                                             *    本事件（stop + destroy），否则用户
                                             *    关不掉窗口。 */
    CATCHER_UI_EV_FOCUS             = 115,  /* data = const int*（1 = 获得焦点） */
    CATCHER_UI_EV_CURSOR_CAPTURE    = 116,  /* data = const int*（1 = 光标已锁进窗口） */
    CATCHER_UI_EV_MOUSE_MODE        = 117,  /* data = const int*（1 = 绝对；0 = 相对） */

    /* 音频（P3 起）。`data` = `const char*`（可读的失败原因，可直接给用户看） */
    CATCHER_UI_EV_AUDIO_FAILED      = 123,
    CATCHER_UI_EV_AUDIO_OPENED      = 124,  /* 播放设备真的打开了（自此有声音） */
    /* 输入策略回显。`data` = `const int*`。**报告的是新状态**，不是"按了这个键" */
    CATCHER_UI_EV_HOTKEY            = 118,  /* data = const int*（CATCHER_UI_HOTKEY_*） */
    CATCHER_UI_EV_QUIT_REQUESTED    = 119,  /* 用户请求退出（热键 Q / catcher_ui_request_quit()）。
                                             * ⚠️ 关窗走 WINDOW_CLOSED，不是这一条。 */
} catcher_ui_event_kind_t;

typedef struct catcher_ui_event {
    uint32_t    size;      /* 必须 = sizeof(catcher_ui_event_t) */
    int32_t     kind;      /* CATCHER_UI_EV_* */
    const void* data;      /* 语义见各 kind 的说明 */
} catcher_ui_event_t;

typedef void (*catcher_ui_event_cb)(catcher_ui_t* ui, const catcher_ui_event_t* ev, void* user);

/* 热键编号（`CATCHER_UI_EV_HOTKEY` 的载荷）。默认修饰键是 Ctrl+Alt+Shift ——
 * 之所以要三键齐按，是因为单键/双键组合几乎必然与游戏本身冲突。 */
enum {
    CATCHER_UI_HOTKEY_FULLSCREEN = 1,   /* 默认 F */
    CATCHER_UI_HOTKEY_QUIT       = 2,   /* 默认 Q */
    CATCHER_UI_HOTKEY_CURSOR     = 3,   /* 默认 C —— 见 catcher_ui_set_cursor_captured */
    CATCHER_UI_HOTKEY_MOUSE_MODE = 4,   /* 默认 M —— 相对/绝对 */
    CATCHER_UI_HOTKEY_STATS      = 5,   /* 默认 S —— 串流质量浮层开关（2026-11-16） */
};

/* ── 窗口信息（事件载荷）─────────────────────────────────────────────────
 * 与其它参数字结构体同一契约：首字段 `size`。
 */
typedef struct catcher_ui_window_info {
    uint32_t size;             /* 必须 = sizeof(catcher_ui_window_info_t) */
    void*    hwnd;             /* Windows: HWND；macOS: NSWindow*；窗口重建后可能变化 */
    int32_t  client_width, client_height;   /* 客户区尺寸 */
    int32_t  screen_x, screen_y;            /* 客户区左上角的**屏幕**坐标 */
    int32_t  fullscreen;                    /* 0/1 */
    int32_t  focused;                       /* 0/1 */
} catcher_ui_window_info_t;

/* ── 配置 ───────────────────────────────────────────────────────────────
 * `size` 必须是 sizeof(catcher_ui_config_t)；库在读取任何字段之前先校验它，
 * 不满足则返回 `CATCHER_ERR_INVALID_ARG` 且**一个字段都不读**。
 * （判据口径与 `catcher_create` 一致：`size < sizeof(...)` 即拒 ——
 *   更大的 size 被接受，所以本结构体**只往后加字段**。）
 */
typedef struct catcher_ui_config {
    uint32_t    size;

    /* ── 窗口 ──
     * 🔴 这些是**初始值**，不是"设一次就锁死"：运行期随时可以改，见
     *    `catcher_ui_set_size` / `_set_position` / `_set_fullscreen` / `_set_title`。
     *    宿主保留对窗口的完整控制权 —— 本 DLL 只是替它把 Win32 那层写了。 */
    const char* title;                    /* UTF-8；NULL = 用默认标题 */
    int32_t     window_width;             /* **客户区**宽；0 = 1280 */
    int32_t     window_height;            /* **客户区**高；0 = 720  */
    int32_t     window_x;                 /* INT32_MIN = 交给系统决定（CW_USEDEFAULT） */
    int32_t     window_y;                 /* 同上 */
    int32_t     start_fullscreen;         /* 0/1，默认 0 */

    /* ── 功能开关 ──
     * 🔴 **写成 `*_disabled` 而不是 `*_enabled`** —— 因为宿主几乎总是 `memset` 零初始化
     *    这个结构体，而本项目的惯例是"0 = 默认值"（见 `catcher_config_t` 的
     *    `log_level` / `audio_channels`）。叫 `enabled` 的话，零初始化会**静默地把
     *    功能关掉** —— 2026-10-10 实测踩到过：demo 零初始化 + 我按"0 = 关"实现
     *    ⇒ 音频**一声不响地没播**，连失败事件都没有（因为压根没去开设备）。
     * ⚠️ 是**闸门**，不是声明 —— 关掉是真的不做，不是"设了不生效"。 */
    int32_t     audio_disabled;           /* 0 = 播放（默认）；1 = 不播（PCM 仍转给探针） */

    /* 鼠标**怎么发给主机**：0 = 相对（默认，发原始增量，绕过系统鼠标加速、适合游戏）；
     * 1 = 绝对（直接发光标在画面里的位置，指哪打哪，适合桌面操作）。
     * ⚠️ 与"光标有没有锁进窗口"是**两件独立的事** —— 前者决定发什么数据，
     *    后者决定宿主的光标在不在这个窗口里。热键 M 切这个，C 切那个。 */
    int32_t     mouse_absolute;

    /* ── 会话参数：**直接用 libcatcher 的那一份结构体** ──────────────────────
     * 🔴 不要在这里把 `coordinator_url` / `host_id` / `width` … 再抄一遍：
     *    那会变成第二个出处、第二套默认值，而且两处`size` 校验口径也会分家。
     *    `catcher.h` 已经定义好它们了，本 DLL 只**原样透传**给 `catcher_create`。
     * ⚠️ 必须非 NULL（没配协调器就没法建连 —— `catcher_create` 会返回
     *    `CATCHER_ERR_INVALID_ARG`）。DLL 会先校验它的 `size`。
     * ⚠️ 生命周期：`catcher_ui_create` 之后**不再引用**它（内容已被库拷走），
     *    所以调用方不需要让它活得比 create 更久。 */
    const catcher_config_t* client_config;
} catcher_ui_config_t;

/* ── 生命周期 ───────────────────────────────────────────────────────────
 * `catcher_ui_create` 只做"本地"的事（建窗口、起窗口线程、起来消息泵），
 * **不建连、不阻塞在网络上**。窗口就绪是同步等的（上限 10 秒），
 * 这样调用方拿到的句柄一定配着一个已经建好的窗口 ——
 * 反过来的话第一帧到达时渲染器会因为拿不到 HWND 而静默丢帧（永不报错的黑窗口）。
 *
 * 事件回调可以在 create 之后随时装（`catcher_ui_set_event_cb`）：在它装好之前
 * 产生的事件**不会被丢掉**，而是留在队列里，装上之后补发。
 * （窗口刚建好那条 `CATCHER_UI_EV_WINDOW_CREATED` 就属于这一类。）
 *
 * ⚠️ **创建期间的事件顺序不是 `CREATED` 打头**（实测）：`CreateWindowEx` /
 *    `ShowWindow` 的过程里，Windows 自己就会产生 `FOCUS` / `RESIZED` / `MOVED`，
 *    而 `CREATED` 是**全都建完之后**才发的 —— 所以实际的队列顺序是
 *    `FOCUS → RESIZED → MOVED → CREATED`。
 *    ⇒ 宿主**不要**用 `CREATED` 当"开始处理窗口事件"的门闸：那样会漏掉前面三条
 *      （它们的载荷是同一个 `catcher_ui_window_info_t`，信息不丢，但顺序会反直觉）。
 *      要拿初始状态，直接调 `catcher_ui_get_client_size()`。
 *
 * 🔴 **关窗是请求，不是销毁（2026-10-19）**：用户点 X / Alt+F4 时，本 DLL
 *    **只发 `CATCHER_UI_EV_WINDOW_CLOSED`，窗口本身不动** —— 它会一直留到宿主调
 *    `catcher_ui_destroy`。这是有意的：宿主需要那几秒把标题改成"正在收尾"，
 *    并完成 `catcher_ui_stop`（要抬键、放光标、等对端超时）。
 *    ⇒ **宿主必须处理这条事件并最终 destroy**；不处理的话用户关不掉窗口。
 *    （旧行为是窗口立刻消失、事件随窗口一起丢 —— 宿主收不到，进程继续跑。）
 */
CATCHER_UI_API int  catcher_ui_create(const catcher_ui_config_t* cfg, catcher_ui_t** out);
CATCHER_UI_API int  catcher_ui_destroy(catcher_ui_t* ui);

/* ── 会话 ───────────────────────────────────────────────────────────────
 * 🔴 **`catcher_ui_start` 是异步的**：它立刻返回，结果走事件
 *    （`CATCHER_UI_EV_STARTED` / `CATCHER_UI_EV_START_FAILED`）。
 *    为什么不让它阻塞：`catcher_start` 内部等对端申请通道的上限是 **60 秒**
 *    （`session_cross.cpp` 的 `kWaitConnectionTimeoutMs`）。把它藏进任何一个
 *    同步入口，JS/Electron 宿主的主线程就会莫名其妙卡一分钟，而失败时用户看到的
 *    只是"没反应"。
 *
 * `catcher_ui_stop` **不销毁窗口** —— 所以 `start / stop / start` 是支持的
 * （`catcher-demo --rounds` 靠的就是这个）。
 *
 * **"还在连"时 stop 也很快返回**（2026-10-19）：它先调 `catcher_cancel_start()`
 * 叫醒那条卡在等对端的 start 线程，再 join；否则 join 会等满 `catcher_start`
 * 的 60 秒窗口。被取消的 start 会以 `CATCHER_UI_EV_START_FAILED` 报
 * `CATCHER_ERR_CANCELED`（这是"用户主动退出"，不是故障）。`catcher_ui_destroy`
 * 走同一条路径（窗口/渲染的拆除之前也会先取消）。
 *
 * ⚠️ 这种情况下 `catcher_ui_stop` **仍返回 `CATCHER_ERR_NOT_STARTED`**：它只回答
 *    "有没有会话被停"，而那次连接尝试从未形成会话。"被取消"这件事看事件载荷
 *    （`START_FAILED` + `CATCHER_ERR_CANCELED`），不要靠 stop 的返回码判断。
 */
CATCHER_UI_API int  catcher_ui_start(catcher_ui_t* ui);
CATCHER_UI_API int  catcher_ui_stop(catcher_ui_t* ui);
CATCHER_UI_API int  catcher_ui_is_running(const catcher_ui_t* ui);   /* 1 / 0 */

/* 请求退出：**只投一条消息**，立刻返回。
 * 🔴 这是**唯一**可以从本库的回调里安全调用的"退出"入口 ——
 *    `catcher_ui_destroy` 会 join UI 线程，而回调正在 UI 线程上跑（自我 join）。
 *    宿主收到 `CATCHER_UI_EV_QUIT_REQUESTED`（或自己决定要退）之后，
 *    在**回调之外**再调 `catcher_ui_destroy`。 */
CATCHER_UI_API int  catcher_ui_request_quit(catcher_ui_t* ui);

CATCHER_UI_API int  catcher_ui_set_event_cb(catcher_ui_t* ui, catcher_ui_event_cb cb, void* user);

/* ── 宿主自己的帧 / PCM 探针（**可选**）─────────────────────────────────
 * 本 DLL 自己已经画了 / 播了；这两个只是**额外的转发**，给那些还想拿到原始数据
 * 的宿主（统计、录制、二次处理）。
 *
 * 🔴 **它们跑在库自己的线程上**（视频在解码线程、音频在 mcc 音频线程），
 *    契约与 `catcher.h` 里那段**逐字相同**：回调里**不得**做慢活，否则顶爆 mcc 的
 *    接收队列，而症状**看起来像网络问题**。帧指针出了回调即失效（要留就自己拷）。
 *    ⇒ **非 C 宿主（JS 等）不要用它们** —— 从任意线程回调进 JS 运行时是未定义行为。
 *      要线程安全的事件请用 `catcher_ui_set_event_cb`（那条编组到 UI 线程）。
 *
 * 顺序：DLL **先**自己画/播，**再**调探针 ⇒ 探针慢只会拖后一帧的呈现，
 * 不会拖画面（但会拖解码线程本身，见上面那条）。
 */
CATCHER_UI_API int  catcher_ui_set_video_cb(catcher_ui_t* ui, catcher_video_cb cb, void* user);
CATCHER_UI_API int  catcher_ui_set_audio_cb(catcher_ui_t* ui, catcher_audio_cb cb, void* user);

/* 逃生门：拿到底层的 `catcher_client_t*`，自己调 `catcher_*`。
 *
 * ✅ **允许**：`catcher_send_*`（自己发输入）、`catcher_set_input`（自己开闸）、
 *             `catcher_get_stats` / `catcher_get_video_info`（自己查）。
 * 🔴 **禁止**：`catcher_set_video_cb` / `_audio_cb` / `_event_cb` —— 会把本 DLL
 *             刚装好的回调**替换掉**（画面或事件全丢）；以及 `catcher_start` /
 *             `catcher_stop` / `catcher_destroy` —— 会把状态机从 DLL 脚下抽走。
 *             这几个**都返回 0、都不报错**，所以只有写在这里才拦得住。 */
CATCHER_UI_API catcher_client_t* catcher_ui_get_client(catcher_ui_t* ui);

/* ── 窗口控制（运行期，随时可调）────────────────────────────────────────
 * 与 `catcher_ui_config_t` 里那几个初值的关系是：「创建时给初值，跑起来之后
 * 用这些改」。窗口尺寸你改完**不用**通知渲染器 —— 它每帧自己量客户区。
 */
CATCHER_UI_API int  catcher_ui_set_title(catcher_ui_t* ui, const char* utf8_title);
CATCHER_UI_API int  catcher_ui_set_size(catcher_ui_t* ui, int32_t client_width, int32_t client_height);
CATCHER_UI_API int  catcher_ui_set_position(catcher_ui_t* ui, int32_t x, int32_t y);
CATCHER_UI_API int  catcher_ui_set_fullscreen(catcher_ui_t* ui, int32_t on);
CATCHER_UI_API int  catcher_ui_get_fullscreen(const catcher_ui_t* ui, int32_t* out_on);
CATCHER_UI_API int  catcher_ui_get_client_size(const catcher_ui_t* ui, int32_t* out_w, int32_t* out_h);

/* 窗口句柄。逃生门：想把画面**嵌进自己的 UI**（Electron 的 BrowserWindow、
 * Qt 的 widget、WPF 的 HwndHost）的宿主拿它去 SetParent。
 * Windows 返回 HWND；macOS 返回 NSWindow*（需要 NSView* 用 catcher_ui_get_ns_view）。
 * ⚠️ 拿到之后**不要**自己去 DestroyWindow / close —— 那会让本 DLL 的窗口生命周期
 * 与它在销毁顺序上打架；要关就调 `catcher_ui_destroy`。 */
CATCHER_UI_API int  catcher_ui_get_hwnd(const catcher_ui_t* ui, void** out_hwnd);

/* ── 输入策略（P4）──────────────────────────────────────────────────────
 * 捕获本身**不需要宿主做任何事**（DLL 自己读键鼠/手柄/触摸并回传）。
 * 这三个是"宿主想改变默认行为"时才用的。 */
/// 1 = 把光标锁进窗口并隐藏（此后鼠标动作全部发给主机）；0 = 放出来。
/// 🔴 **`ClipCursor` 是进程级副作用** —— DLL 会在失焦、stop、destroy 三处**自动**
///    配对解除，所以宿主不必自己兜底（但也**不要**在别处调 `ClipCursor`）。
CATCHER_UI_API int  catcher_ui_set_cursor_captured(catcher_ui_t* ui, int32_t on);
CATCHER_UI_API int  catcher_ui_get_cursor_captured(const catcher_ui_t* ui, int32_t* out_on);
/// 鼠标模式见 `mouse_absolute` 的说明。1 = 绝对。
CATCHER_UI_API int  catcher_ui_set_mouse_mode(catcher_ui_t* ui, int32_t absolute);
CATCHER_UI_API int  catcher_ui_get_mouse_mode(const catcher_ui_t* ui, int32_t* out_absolute);

/* ── 串流质量浮层（2026-11-16）────────────────────────────────────────────
 * 在画面右下角叠一块**每秒刷新**的统计（20% 黑底）：第一行是实时值 —— 编码格式 /
 * 分辨率 / 硬解、收/解/交 FPS、窗口码率、丢帧率、RTT、窗口解码耗时；第二行是
 * 自本次 start 起的累计帧数。给测试与服务现场定位用。
 *
 * 数据全部来自**只读查询**（`catcher_get_stream_stats` + `catcher_get_stats` +
 * `catcher_get_video_info`），不改变串流行为、不额外发包、不调码率。
 *
 * 默认**关**。关着的时候每帧只多一次原子读；开启后每帧多一个 textured quad，
 * 每秒一次"查询 + 文本光栅化 + 纹理上传"（详见 ui_stats_overlay.cpp 与
 * ui_render_d3d11.cpp 里的成本说明）。
 *
 * 线程：任意线程可调。实际的光栅化/绘制被编组到本库自己的线程上。
 * 资源创建失败只会关掉浮层并记一条日志，**不影响画面**。
 *
 * 运行期也可以按默认热键 Ctrl+Alt+Shift+S 切换；切换会发一条
 * `CATCHER_UI_EV_HOTKEY`（载荷 = `CATCHER_UI_HOTKEY_STATS`）。
 */
CATCHER_UI_API int  catcher_ui_set_stats_overlay(catcher_ui_t* ui, int32_t on);
CATCHER_UI_API int  catcher_ui_get_stats_overlay(const catcher_ui_t* ui, int32_t* out_on);

/* ── 呈现取证 ───────────────────────────────────────────────────────────
 * 回答「为什么黑屏」这一组问题。存在的理由是一类**完全静默的黑屏**：
 * 管线建失败之后**不重试**（原来只在 stderr 上留一段），而"建好之前丢了多少帧"
 * 原来只在**首次 Present 之后**才打印 —— 「永远到不了 Ready」那种情况恰恰
 * 永远等不到那一次 Present。JS 宿主连 stderr 都看不到，于是它只能观察到一个
 * 「连上了、没有画面、没有报错」的窗口。
 *
 * 🔴 判读顺序（这是本节最有用的一行）：
 *   · `pipeline_state == 3`（Failed） ⇒ 交换链/着色器建失败了，**去看 stderr**；
 *   · `pipeline_state != 2` 且 `frames_dropped_before_ready` 一直在涨 ⇒ 还在建，等；
 *   · `pipeline_state == 2` 且 `frames_rendered == 0` ⇒ **画了但没出去**
 *     （窗口被最小化、或 Present 一直拿不到后备缓冲）；
 *   · `have_last_frame == 0` ⇒ **根本没收到帧**，那是会话/网络的问题，不是呈现的。
 */
typedef struct catcher_ui_render_info {
    uint32_t size;                   /* 必须 = sizeof(catcher_ui_render_info_t) */
    int32_t  pipeline_state;         /* 0=未开始 1=建管线中 2=就绪 3=失败（**不重试**） */
    uint64_t frames_rendered;        /* **真的 Present 出去**了的帧数（不是"尝试次数"） */
    uint64_t frames_dropped_before_ready;   /* 管线就绪前丢掉的（属预期，不该太大） */
    int32_t  have_last_frame;        /* 1 = 收到过帧（**不代表**画出来了） */
    int32_t  last_frame_width;
    int32_t  last_frame_height;
    int32_t  last_frame_gpu;         /* 1 = 上一帧走零拷贝（D3D11 纹理 / CVPixelBuffer）；0 = CPU 上传 */
} catcher_ui_render_info_t;

CATCHER_UI_API int catcher_ui_get_render_info(const catcher_ui_t* ui,
                                              catcher_ui_render_info_t* out);

/* ── 版本 / 错误串 ──────────────────────────────────────────────────────── */
CATCHER_UI_API const char* catcher_ui_strerror(int code);
CATCHER_UI_API const char* catcher_ui_version(void);
CATCHER_UI_API uint32_t    catcher_ui_abi_version(void);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* CATCHER_UI_H */
