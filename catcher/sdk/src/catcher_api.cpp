// catcher_api.cpp — libcatcher 的 C ABI 实现
//
// 本文件只负责三件事：参数校验、状态机守卫、把调用转发给内部实现。
// 真正的协议/解码/编排在 session_cross.cpp / video_decode.cpp / audio_decode.cpp。
//
// 🔴 约定：所有导出函数都必须先校验 `size` 字段再读结构体（C ABI 的前向兼容契约，
// 与 nat_traverse `nt_channel_get_info` 同一套做法，见 SPEC §7.2 #5）。

#include "catcher_internal.h"

// 版本串。**构建期生成**，单一出处是 `catcher/sdk/CMakeLists.txt` 的
// `project(catcher-sdk VERSION …)`（模板 `cmake/catcher_version.h.in`）。
// ⚠️ 它在构建目录里（`generated/`），不在源码树里 —— 找不到它说明构建目录没配好。
#include "catcher_version.h"

#include <Limelight.h>   // 自带 extern "C" 守卫

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <chrono>
#include <ctime>
#include <mutex>
#include <new>       // std::nothrow
#include <string>
#ifdef __APPLE__
#include <csignal>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>   // MultiByteToWideChar / _wfopen —— 见下方 log_configure 的编码约定
#endif

#ifdef __ANDROID__
#include <android/log.h>
#endif

// ── 版本 ────────────────────────────────────────────────────────────────────
// 🔴 2026-10-20：**不再手写**。此前这里是字面量 `"0.1.0"`，改 CMake 里的版本号时
//    它不会跟着变 —— 构建全绿，而程序报的版本号与文件属性里的对不上。
//    现在取自构建期生成的 `catcher_version.h`（见文件头的 include 注释）。
//
// ⚠️ **同时删掉了三个宏** `CATCHER_VERSION_MAJOR / _MINOR / _PATCH`：
//    全仓 grep 只有那三行定义、**零个读取方**（只写不读）。它们上面原先那句注释
//    「三处必须一致：这里的宏、`catcher_abi_version()` 的返回值、`catcher.h` 里的
//    `CATCHER_ABI_VERSION`」**也不成立** —— `catcher_abi_version()` 返回的就是
//    `catcher.h` 的 `CATCHER_ABI_VERSION`，两者是同一个东西，凑不出"三处"。
//
// ⚠️ 而**产品版本串与 ABI 版本是两回事**，别混：前者每次发版都动（就是下面这个），
//    后者（`CATCHER_ABI_VERSION`）只在结构体布局真的变了时才动，宿主拿它判兼容性。
static const char k_VersionString[] = CATCHER_VERSION_STRING;

// ── 日志 ────────────────────────────────────────────────────────────────────
// 🔴 级别过滤与落盘文件（2026-10-08 接线）。此前 `CAT_LOG_*` 不带任何过滤，
//    日志**恒定全量**输出，`catcher_config_t.log_level` 设了也没用 ——
//    又一个"声明了却没有读取方"的字段。
//
// 级别取值刻意**不提供 1(debug)**：本库当前没有任何 debug 级的调用点，
// 提供一个到不了的级别，与"声明了却从不返回的错误码"是同一类缺陷。
static int   g_log_level = 2;        // 2 = info（默认）
static FILE* g_log_sink  = nullptr;  // 非拥有；由 catcher_create 打开、catcher_destroy 关闭

static int level_of(const char* name)
{
    if (strcmp(name, "ERROR") == 0) return 4;
    if (strcmp(name, "WARN") == 0)  return 3;
    return 2;   // INFO
}

void catcher_log_impl(const char* level, const char* fmt, ...)
{
    int lv = level_of(level);
    if (lv < g_log_level) {
        return;
    }

    // 刻意**不按构建类型置空**：库的日志是宿主排查的唯一来源，不能只在 Debug 里存在
    // （上游 moonlight-qt 的 ga_log 在这里踩过 —— 一次真机验收的判据锚点打了空）。
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    // ── SO-00（2026-10-30）：本地墙钟毫秒时间戳 ──
    // 与 pitcher 的 Boost 日志**逐字同格式**（`[YYYY-MM-DD HH:MM:SS.mmm]`）：
    // 启动耗时是跨进程、跨两端的，只有两边的时间戳同形才能直接排序相减。
    // 之前 `[catcher][INFO]` 没有时间戳，测量只能靠外部轮询日志文件，粒度受写缓冲影响。
    char stamp[32];
    {
        const auto now = std::chrono::system_clock::now();
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch()) % 1000;
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tmv{};
#ifdef _WIN32
        localtime_s(&tmv, &t);
#else
        localtime_r(&t, &tmv);
#endif
        std::snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d:%02d.%03lld",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                      static_cast<long long>(ms.count()));
    }

    fprintf(stderr, "[%s] [catcher][%s] %s\n", stamp, level, buf);
#ifdef __ANDROID__
    // Android 的 stderr 不保证进 logcat；同一行再走一次 __android_log_print。
    __android_log_print(lv == 4 ? ANDROID_LOG_ERROR
                        : lv == 3 ? ANDROID_LOG_WARN
                                  : ANDROID_LOG_INFO,
                        "catcher", "[%s] [%s] %s", stamp, level, buf);
#endif
    if (g_log_sink != nullptr) {
        // 文件**不是** stderr 的替代品，是它的副本：stderr 才是宿主实时排查的通道。
        // 每行 flush：崩在半路时盘上那份才有用（本库在 P3 因缓冲丢过一次排查线索）。
        fprintf(g_log_sink, "[%s] [catcher][%s] %s\n", stamp, level, buf);
        fflush(g_log_sink);
    }
}

// UTF-8 窄串 → 宽字符（含终止符）。失败返回空串。
//
// 🔴 为什么路径非转不可：`catcher_config_t.log_file` 的契约是 **UTF-8**（见 catcher.h），
//    而 `fopen` 的窄串走 CRT，按 **ACP** 解（本机 936/GBK）⇒ 路径含中文时
//    要么打不开、要么落一个乱码名的文件，**都不报错**。
//    ⚠️ 这里刻意**不用** `std::filesystem::path{窄串}`：**MSVC 的 fs::path 也按 ACP 解**
//       （与 MinGW/libstdc++ 相反，pitcher 侧用 fs::path 是对的，这边不是）。
#ifdef _WIN32
static std::wstring utf8_path_to_wide(const char* utf8)
{
    const int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
    if (need <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, wide.data(), need);
    wide.resize(static_cast<size_t>(need - 1));
    return wide;
}
#endif

// 由 catcher_create 调用。level 已校验过；file 可为 NULL。
static void log_configure(int level, const char* file)
{
    g_log_level = level;

    if (g_log_sink != nullptr) {
        fclose(g_log_sink);
        g_log_sink = nullptr;
    }
    if (file != nullptr && file[0] != '\0') {
#ifdef _WIN32
        const std::wstring wide = utf8_path_to_wide(file);
        if (wide.empty()) {
            // 响亮 > 静默：路径非法时**不要**退回 cwd 下的相对名（那会写到一个没人看的地方）。
            fprintf(stderr, "🔴 [catcher] log_file 不是合法 UTF-8，本次不落盘：%s\n", file);
            return;
        }
        g_log_sink = _wfopen(wide.c_str(), L"a");   // 追加：同一次验收的多次运行要能叠在一份里
#else
        // POSIX/Android：文件系统路径本来就是字节串，UTF-8 直接可用。
        g_log_sink = fopen(file, "a");
#endif
        if (g_log_sink == nullptr) {
            fprintf(stderr, "🔴 [catcher] 日志文件打不开，本次不落盘：%s\n", file);
        }
    }
}

static void log_shutdown()
{
    if (g_log_sink != nullptr) {
        fclose(g_log_sink);
        g_log_sink = nullptr;
    }
    g_log_level = 2;
}

// ── 回调派发 ────────────────────────────────────────────────────────────────
void catcher_emit_event(catcher_client* c, int kind, const void* data)
{
    if (c == nullptr || c->event_cb == nullptr) {
        return;
    }
    catcher_event_t ev;
    ev.size = sizeof(ev);
    ev.kind = kind;
    ev.data = data;
    c->event_cb(c, &ev, c->event_user);
}

void catcher_emit_video(catcher_client* c, const catcher_frame_t* f)
{
    if (c != nullptr && c->video_cb != nullptr) {
        c->video_cb(c, f, c->video_user);
    }
}

void catcher_emit_audio(catcher_client* c, const catcher_pcm_t* p)
{
    if (c != nullptr && c->audio_cb != nullptr) {
        c->audio_cb(c, p, c->audio_user);
    }
}

// ── 小工具 ──────────────────────────────────────────────────────────────────
static char* dup_or_null(const char* s)
{
    if (s == nullptr) {
        return nullptr;
    }
    size_t n = strlen(s) + 1;
    char*  p = static_cast<char*>(malloc(n));
    if (p != nullptr) {
        memcpy(p, s, n);
    }
    return p;
}

// ── 元信息 ──────────────────────────────────────────────────────────────────
const char* catcher_version(void)
{
    return k_VersionString;
}

uint32_t catcher_abi_version(void)
{
    return CATCHER_ABI_VERSION;
}

const char* catcher_strerror(int code)
{
    switch (code) {
    case CATCHER_OK:                  return "ok";
    case CATCHER_ERR_INVALID_ARG:     return "invalid argument";
    case CATCHER_ERR_ALREADY_STARTED: return "already started";
    case CATCHER_ERR_NOT_STARTED:     return "not started";
    case CATCHER_ERR_NO_DECODER:      return "no usable decoder";
    case CATCHER_ERR_COORDINATOR:     return "coordinator unavailable";
    case CATCHER_ERR_HOST_NOT_FOUND:  return "target host not found";
    case CATCHER_ERR_TIMEOUT:         return "timeout";
    case CATCHER_ERR_UNSUPPORTED:     return "unsupported";
    case CATCHER_ERR_INTERNAL:        return "internal error";
    case CATCHER_ERR_CANCELED:        return "canceled";
    case CATCHER_ERR_BUSY:            return "busy (a session or another query is in flight)";
    case CATCHER_ERR_NO_MACHINE:      return "no available machine";
    case CATCHER_ERR_MACHINE_NOT_READY: return "machine not ready (acquire failed)";
    case CATCHER_ERR_STREAM_DEAD:     return "stream dead (peer disconnected; stop then optionally restart)";
    default:                          return "unknown error";
    }
    // 注意：永远返回非 NULL。调用方不应该被迫为空指针写分支
    // （与 nt_strerror 同一约定，SPEC §7.2 #4）。
}

// ── 生命周期 ────────────────────────────────────────────────────────────────
static void apple_ignore_sigpipe_once()
{
#ifdef __APPLE__
    /* macOS: plain send() on a closed peer raises SIGPIPE. mcc's enet and
     * libjuice's Apple branches also do not set SO_NOSIGPIPE; ignoring it once
     * per process prevents the whole catcher process from being killed on a
     * normal remote disconnect. (ws_client.c additionally sets SO_NOSIGPIPE.) */
    static std::once_flag once;
    std::call_once(once, [] { std::signal(SIGPIPE, SIG_IGN); });
#endif
}

int catcher_create(const catcher_config_t* cfg, catcher_client_t** out)
{
    if (cfg == nullptr || out == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    apple_ignore_sigpipe_once();
    // 前向兼容契约：调用方必须先置 size，不满足则一个字段都不读。
    if (cfg->size < sizeof(catcher_config_t)) {
        return CATCHER_ERR_INVALID_ARG;
    }
    *out = nullptr;

    catcher_client_t* c = new (std::nothrow) catcher_client();
    if (c == nullptr) {
        return CATCHER_ERR_INTERNAL;
    }
    memset(c, 0, sizeof(*c));

    c->coordinator_url = dup_or_null(cfg->coordinator_url);
    c->host_id         = dup_or_null(cfg->host_id);
    c->client_id       = dup_or_null(cfg->client_id);
    c->stun_server     = dup_or_null(cfg->stun_server);
    c->log_file        = dup_or_null(cfg->log_file);

    // 🔴 编码参数这四项**必须拷** —— `session_cross.cpp` 构造 `STREAM_CONFIGURATION`
    //    时会**读它们**（`c->width > 0 ? c->width : 1920` 等），然后写进 SDP 的
    //    `clientViewportWd/Ht`、`maxFPS`、`x-nv-vqos[0].bw.maximumBitrateKbps`，
    //    **pitcher 会照着它们编码**。
    //    此前这里只拷了上面四个字符串指针 ⇒ 它们恒为 0（被上面那句 memset 清掉），
    //    **`catcher.h` 里"0 = 1920 / 0 = 1080 / 0 = 60 / 0 = 10000"的语义从来没生效过**：
    //    调用方设了也是白设，静默走默认值，且**没有任何报错或日志**。
    //    实测判据（2026-10-08）：向 catcher-demo 传 `--fps 30 --bitrate 4000`，
    //    pitcher 日志里仍是 `视频流：1920x1080@60` 与 `Streaming bitrate is 7500000`
    //    （= 10000 × 0.8 − 500）。拷上之后同一命令应变为 30 fps / 2700 kbps。
    //    跨网档（转发带宽常只有几 Mbps）就卡在这上面。
    c->width        = cfg->width;
    c->height       = cfg->height;
    c->fps          = cfg->fps;
    c->bitrate_kbps = cfg->bitrate_kbps;

    // ── 下面三个字段 2026-10-08 接线（此前是"声明了却从不被读"）──
    //    判据：每一个都能在别处找到读取方 ——
    //      audio_channels → session_cross.cpp 的 streamCfg.audioConfiguration
    //      log_level      → 本文件 catcher_log_impl 的级别过滤
    //      log_file       → 同一处的 g_log_sink
    //    `audio_sample_rate` 与 `config_file` **已从头文件删除**（够不着/无读取方），
    //    理由写在 catcher.h 的 catcher_config_t 注释里，那是单一出处。

    // 非法值**拒绝创建**，不静默取默认（SPEC §9.1 第 3 条）。
    // 之所以不接受任意值：这个数直接决定请求哪种 opus 布局，猜错的代价是
    // 宿主拿到的 PCM 声道数与它以为的不一致。
    if (cfg->audio_channels != 0 && cfg->audio_channels != 2 && cfg->audio_channels != 6) {
        CAT_LOG_ERROR("audio_channels=%d 不支持（只接受 0/2=立体声、6=5.1）", cfg->audio_channels);
        catcher_destroy(c);
        return CATCHER_ERR_INVALID_ARG;
    }
    // 同上：0/负 = 默认 info；只接受 2/3/4（没有 debug 级调用点，理由见 log 段）。
    if (cfg->log_level > 0 && cfg->log_level != 2 && cfg->log_level != 3 && cfg->log_level != 4) {
        CAT_LOG_ERROR("log_level=%d 不支持（只接受 0/负=默认、2=info、3=warning、4=error）",
                      cfg->log_level);
        catcher_destroy(c);
        return CATCHER_ERR_INVALID_ARG;
    }
    c->audio_channels = (cfg->audio_channels == 0) ? 2 : cfg->audio_channels;
    c->log_level      = (cfg->log_level > 0) ? cfg->log_level : 2;
    log_configure(c->log_level, c->log_file);

    // 跨网是第一期唯一的建连方式；coordinator 缺失 ⇒ 建不了，如实报错，
    // 不静默退化成"纯 LAN"（那会让宿主以为还有一条路，SPEC §9.3）。
    if (c->coordinator_url == nullptr || c->coordinator_url[0] == '\0') {
        catcher_destroy(c);
        return CATCHER_ERR_INVALID_ARG;
    }
    // 🔴 **`host_id` 不再是必填**（2026-10-19）：NULL/空串 = 交给协调器分配
    //    （非平台模式随机挑一台空闲机；平台模式的分配唯一入口是 acquire，
    //     由 `catcher_list_machines` 触发）。语义见 catcher.h 的字段注释。
    //    在此之前这里是"空 ⇒ 拒绝创建"—— 那条判断让"不想关心是哪台机器"的宿主
    //    完全无路可走，而协调器的自动分配本来就支持空 target。

    // 建连等待上限：0/负 = 用库默认（350 s）。只拒绝**明显不合理**的值，
    // 不做静默夹取（SPEC §9.1 第 3 条：非法值拒绝启动，不静默取默认）。
    // 上限 1 小时：再长就该由宿主自己管超时了，而不是让库的 socket 读挂一小时。
    if (cfg->connection_timeout_ms > 3600000) {
        CAT_LOG_ERROR("connection_timeout_ms=%d 太大（上限 3600000）", cfg->connection_timeout_ms);
        catcher_destroy(c);
        return CATCHER_ERR_INVALID_ARG;
    }
    c->connection_timeout_ms = cfg->connection_timeout_ms;

    c->stats.size = sizeof(catcher_stats_t);
    c->stats.fps = 0.0;
    c->stats.video_mbps = 0.0;
    c->stats.decode_time_ms = 0.0;

    *out = c;
    return CATCHER_OK;
}

// 实现在 session_cross.cpp（要碰通道 / 信令 / nat_traverse 的收尾顺序）。
extern "C" void catcher_destroy_coordinator_impl(catcher_client_t* c);

int catcher_destroy(catcher_client_t* c)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (c->started) {
        catcher_stop(c);
    }
    // 🔴 **可能做网络 I/O**（发一条 pairing_release 再断开）—— 这是有意的：
    //    进程退出时把占着的机器还回去，否则要等协调器 30 秒心跳超时才回收。
    //    它只做"发送 + 关闭"，**不含任何长等待**（见 catcher.h 的说明）。
    catcher_destroy_coordinator_impl(c);
#ifdef __ANDROID__
    catcher_android_release_pending_surface(c);
#endif
    free(c->coordinator_url);
    free(c->host_id);
    free(c->client_id);
    free(c->stun_server);
    free(c->log_file);   // 2026-10-08：此前漏了它（当时恒为 NULL 所以没暴露）
    log_shutdown();
    delete c;
    return CATCHER_OK;
}

int catcher_set_video_cb(catcher_client_t* c, catcher_video_cb cb, void* user)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
#ifdef __ANDROID__
    // Android 的帧由 MediaCodec 直接写 Surface，没有 catcher_frame_t 可交付。
    // 明确拒绝，而不是注册一个永不回调的槽（那会让宿主以为画面链路已接上）。
    (void)cb;
    (void)user;
    return CATCHER_ERR_UNSUPPORTED;
#else
    if (c->started) {
        return CATCHER_ERR_ALREADY_STARTED;  // 回调只能在 start 之前换
    }
    c->video_cb = cb;
    c->video_user = user;
    return CATCHER_OK;
#endif
}

int catcher_set_audio_cb(catcher_client_t* c, catcher_audio_cb cb, void* user)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (c->started) {
        return CATCHER_ERR_ALREADY_STARTED;
    }
    c->audio_cb = cb;
    c->audio_user = user;
    return CATCHER_OK;
}

int catcher_set_event_cb(catcher_client_t* c, catcher_event_cb cb, void* user)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    // 🔴 **这一条守卫是 2026-10-10 补的，属行为变更**：在此之前只有视频/音频两个
    //    回调有它。缺了它的后果是**静默的** —— 宿主在 start 之后调一次本函数，
    //    就把库里正在用的回调换掉了（`catcher_emit_event` 只判 `event_cb != nullptr`），
    //    于是 DISCONNECTED / DEGRADED 全丢，而返回值是 `CATCHER_OK`。
    //    三个 setter 现在一致：**回调只能在 start 之前换**。
    if (c->started) {
        return CATCHER_ERR_ALREADY_STARTED;
    }
    c->event_cb = cb;
    c->event_user = user;
    return CATCHER_OK;
}

int catcher_set_input(catcher_client_t* c, uint32_t mask)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    c->input_mask = mask;
    return CATCHER_OK;
}

int catcher_get_stats(catcher_client_t* c, catcher_stats_t* out)
{
    if (c == nullptr || out == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (out->size < sizeof(catcher_stats_t)) {
        return CATCHER_ERR_INVALID_ARG;   // 同上：不满足就一个字段都不写
    }
    *out = c->stats;
    out->size = sizeof(catcher_stats_t);

    // RTT：**必须**取自 mcc 的 ENet 控制流统计，不能取 `nt_channel_info_t.rtt_ms`
    // （那个字段 nat_traverse 从不写入、恒 0 —— 判据见 nat_traverse/include/channel.h）。
    // `LiGetEstimatedRttInfo` 只在 ENet peer 处于 CONNECTED 时才写值并返回 true；
    // 拿不到时保持 0 —— 按 catcher.h 的约定，**0 = 尚不可用**，不是一个延迟读数。
    // 刻意不在这里做插值或保留上一次的值：那会把"现在取不到"伪装成"现在很好"。
    out->rtt_ms = 0;
    out->rtt_variance_ms = 0;
    if (c->started) {
        LiGetEstimatedRttInfo(&out->rtt_ms, &out->rtt_variance_ms);
    }

    // `fps` 是**算出来的**，不是累加出来的：交付帧数 ÷ 自 catcher_start 起的秒数。
    // 上一版这里恒为 0（只在 catcher_create 里被赋过一次 0.0），而验收项 A1 的判据是
    // 「catcher 交付帧率与 pitcher 的编码帧率一致（±5%）」—— 一个恒为 0 的统计项
    // 会让那条判据永远"不成立"，且看起来像功能坏了。
    if (c->stats_epoch != std::chrono::steady_clock::time_point {}) {
        double elapsed = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - c->stats_epoch).count();
        if (elapsed > 0.0) {
            out->fps = static_cast<double>(c->stats.delivered_frames) / elapsed;

            // `video_mbps` / `decode_time_ms` 同属上面那一类：它们原先也只在
            // catcher_create 里被赋过一次 0.0，此后无人更新。原始量由解码层
            // 直接累计进 client（video_decode.cpp），这里只做换算。
            out->video_mbps = static_cast<double>(c->video_bytes) * 8.0 / elapsed / 1e6;
        }
    }
    if (c->stats.decoded_frames > 0) {
        out->decode_time_ms = c->video_decode_seconds * 1000.0 /
                              static_cast<double>(c->stats.decoded_frames);
    }
    return CATCHER_OK;
}

int catcher_get_stream_stats(catcher_client_t* c, catcher_stream_stats_t* out)
{
    if (c == nullptr || out == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (out->size < sizeof(catcher_stream_stats_t)) {
        return CATCHER_ERR_INVALID_ARG;   // 与 get_stats 同口径：不满足就一个字段都不写
    }

    // 协商参数由 `dr_setup` 写入（session_cross.cpp）。未 start / 正在建连时是 0，
    // 按头文件约定那是"尚未协商"，宿主不要把它当成 0x0@0。
    out->width        = c->stream_width;
    out->height       = c->stream_height;
    out->fps          = c->stream_fps;
    out->video_format = c->video_format;

    // 原始累计量：解码线程在累加，这里只是拷贝。与 get_stats 同一竞争画像
    // （x64 上对齐的 8 字节读不会撕裂；头文件的契约里已经写明"不要拿它做同步"）。
    out->video_bytes    = c->video_bytes;
    out->decode_seconds = c->video_decode_seconds;

    out->size = sizeof(catcher_stream_stats_t);
    return CATCHER_OK;
}

// ── 输入回传 ────────────────────────────────────────────────────────────────
// 库只做"回传"；捕获（读键盘/鼠标/手柄）属于宿主。
// LiSend* 在未建立连接时返回非 0，这里原样透传成错误码，不假装成功。
//
// 🔴 `need` 是 `catcher_set_input` 那个掩码里对应的一项 —— **它是闸门，不是声明**
//    （2026-10-08 定案）。此前 `input_mask` 全库没人读，宿主设了
//    `CATCHER_INPUT_NONE` 之后包照样发；分不清"被闸住了"与"发出去对方没理"。
static int check_can_send(catcher_client_t* c, uint32_t need)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (!c->started) {
        return CATCHER_ERR_NOT_STARTED;
    }
    // 🔴 会话已死（2026-11-02）：快速失败，不把包塞进死的 mcc 发送队列。
    //    （不锁存的话，宿主输入钩子在断开后每次鼠标移动都会推进一次队列，
    //    换来一行 `Input: sendInputPacketOnControlStream() failed` —— 刷屏。）
    if (c->conn_dead) {
        return CATCHER_ERR_STREAM_DEAD;
    }
    if ((c->input_mask & need) == 0) {
        return CATCHER_ERR_UNSUPPORTED;
    }
    return CATCHER_OK;
}

// 公开头里的 CATCHER_BUTTON_* 声称"有意与协议相同"。它是**编译期**可校验的
// —— 不校验的话，上游 mcc 哪天改了 BUTTON_* 的取值，这边会静默错位。
static_assert(CATCHER_BUTTON_LEFT  == BUTTON_LEFT   &&
              CATCHER_BUTTON_MIDDLE == BUTTON_MIDDLE &&
              CATCHER_BUTTON_RIGHT == BUTTON_RIGHT  &&
              CATCHER_BUTTON_X1    == BUTTON_X1     &&
              CATCHER_BUTTON_X2    == BUTTON_X2,
              "CATCHER_BUTTON_* 必须与协议的 BUTTON_* 一致（见 catcher.h）");

// 同上：修饰键位掩码也是**有意**与协议相同的（catcher.h 里写明了理由）。
static_assert(CATCHER_MODIFIER_SHIFT == MODIFIER_SHIFT &&
              CATCHER_MODIFIER_CTRL  == MODIFIER_CTRL  &&
              CATCHER_MODIFIER_ALT   == MODIFIER_ALT   &&
              CATCHER_MODIFIER_META  == MODIFIER_META,
              "CATCHER_MODIFIER_* 必须与协议的 MODIFIER_* 一致（见 catcher.h）");

static char to_key_action(uint8_t action)
{
    // 库自己的 CATCHER_ACTION_* → 协议侧 KEY_ACTION_*
    switch (action) {
    case CATCHER_ACTION_PRESS:
    case CATCHER_ACTION_REPEAT: return KEY_ACTION_DOWN;
    default:                    return KEY_ACTION_UP;
    }
}

int catcher_send_key(catcher_client_t* c, int32_t vk, uint8_t action, uint8_t modifiers)
{
    int rc = check_can_send(c, CATCHER_INPUT_KEYBOARD);
    if (rc != CATCHER_OK) {
        return rc;
    }
    if (vk <= 0 || vk > 0xFFFF) {
        return CATCHER_ERR_INVALID_ARG;
    }
    int err = LiSendKeyboardEvent(static_cast<short>(vk), to_key_action(action), static_cast<char>(modifiers));
    return err == 0 ? CATCHER_OK : CATCHER_ERR_INTERNAL;
}

int catcher_send_mouse_move(catcher_client_t* c, int32_t dx, int32_t dy)
{
    int rc = check_can_send(c, CATCHER_INPUT_MOUSE);
    if (rc != CATCHER_OK) {
        return rc;
    }
    int err = LiSendMouseMoveEvent(static_cast<short>(dx), static_cast<short>(dy));
    return err == 0 ? CATCHER_OK : CATCHER_ERR_INTERNAL;
}

int catcher_send_mouse_button(catcher_client_t* c, int32_t button, uint8_t action)
{
    int rc = check_can_send(c, CATCHER_INPUT_MOUSE);
    if (rc != CATCHER_OK) {
        return rc;
    }
    if (button < BUTTON_LEFT || button > BUTTON_X2) {
        return CATCHER_ERR_INVALID_ARG;
    }
    char proto_action = (action == CATCHER_ACTION_PRESS) ? BUTTON_ACTION_PRESS
                                                         : BUTTON_ACTION_RELEASE;
    int err = LiSendMouseButtonEvent(proto_action, button);
    return err == 0 ? CATCHER_OK : CATCHER_ERR_INTERNAL;
}

int catcher_send_mouse_position(catcher_client_t* c, int32_t x, int32_t y)
{
    int rc = check_can_send(c, CATCHER_INPUT_MOUSE);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 参考尺寸取**协商后**的流分辨率（`dr_setup` 写入），不是请求值 ——
    // 请求值可能为 0，也可能被 pitcher 调整过。还没协商出来就不能算坐标。
    if (c->stream_width <= 0 || c->stream_height <= 0) {
        return CATCHER_ERR_NOT_STARTED;
    }

    // 越界**夹到边界**而不是报错：与上游 moonlight-qt 一致（它的绝对模式
    // 也是先夹到视频区域再发）。宿主在窗口缩放时很容易算出一两个像素的越界，
    // 那不是需要它处理的错误。
    if (x < 0) x = 0;
    else if (x >= c->stream_width) x = c->stream_width - 1;
    if (y < 0) y = 0;
    else if (y >= c->stream_height) y = c->stream_height - 1;

    // `LiSendMousePositionEvent` 的 referenceWidth/Height 就是"x,y 所在的坐标系有多大"
    // ⇒ 直接用流尺寸，宿主只需给帧内坐标（见 catcher.h 的说明）。
    int err = LiSendMousePositionEvent(static_cast<short>(x), static_cast<short>(y),
                                       static_cast<short>(c->stream_width),
                                       static_cast<short>(c->stream_height));
    return err == 0 ? CATCHER_OK : CATCHER_ERR_INTERNAL;
}

int catcher_send_scroll(catcher_client_t* c, int32_t vertical, int32_t horizontal)
{
    int rc = check_can_send(c, CATCHER_INPUT_MOUSE);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 用 HighRes 那两个：普通版接受的是"格数"（内部 ×120），而宿主拿到的是
    // Win32 的 WHEEL_DELTA 值，直接透传才是无损的（触控板/精密滚轮会有
    // 小于 120 的增量，用普通版会被压成一个整格）。
    int err = 0;
    if (vertical != 0) {
        err |= LiSendHighResScrollEvent(static_cast<short>(vertical));
    }
    if (horizontal != 0) {
        err |= LiSendHighResHScrollEvent(static_cast<short>(horizontal));
    }
    return err == 0 ? CATCHER_OK : CATCHER_ERR_INTERNAL;
}

// 严格 UTF-8 校验（RFC 3629，拒绝截断/过长编码/代理项/U+10FFFF 以上/孤立续字节）。
// 只校验、不拆包：拆包由 mcc 发送线程按码点完成（那正是 `CATCHER_TEXT_MAX_BYTES`
// 存在的理由）。不导出，避免污染 C ABI 导出集。
static bool valid_utf8(const char* s, uint32_t len)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s);
    uint32_t i = 0;
    while (i < len) {
        const uint8_t b0 = p[i];
        if (b0 <= 0x7F) {
            i += 1;
        }
        else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= len || (p[i + 1] & 0xC0) != 0x80) {
                return false;
            }
            i += 2;
        }
        else if (b0 == 0xE0) {
            if (i + 2 >= len || p[i + 1] < 0xA0 || p[i + 1] > 0xBF ||
                (p[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            i += 3;
        }
        else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
            if (i + 2 >= len || (p[i + 1] & 0xC0) != 0x80 ||
                (p[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            i += 3;
        }
        else if (b0 == 0xED) {
            // 代理项（U+D800..U+DFFF）：第二字节 0xA0..0xBF 一律拒绝
            if (i + 2 >= len || p[i + 1] < 0x80 || p[i + 1] > 0x9F ||
                (p[i + 2] & 0xC0) != 0x80) {
                return false;
            }
            i += 3;
        }
        else if (b0 == 0xF0) {
            if (i + 3 >= len || p[i + 1] < 0x90 || p[i + 1] > 0xBF ||
                (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            i += 4;
        }
        else if (b0 >= 0xF1 && b0 <= 0xF3) {
            if (i + 3 >= len || (p[i + 1] & 0xC0) != 0x80 ||
                (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            i += 4;
        }
        else if (b0 == 0xF4) {
            // U+10FFFF 是上限：第二字节只能 0x80..0x8F
            if (i + 3 >= len || p[i + 1] < 0x80 || p[i + 1] > 0x8F ||
                (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            i += 4;
        }
        else {
            // 孤立续字节（0x80..0xBF）、过长编码首字节（0xC0/0xC1）与 0xF5..0xFF
            return false;
        }
    }
    return true;
}

int catcher_send_text(catcher_client_t* c, const char* utf8, uint32_t len)
{
    // 参数校验先于门控：越界/非法是宿主编程错误，且契约测试不想建会话。
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (len > CATCHER_TEXT_MAX_BYTES) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (len > 0 && utf8 == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (len > 0 && !valid_utf8(utf8, len)) {
        return CATCHER_ERR_INVALID_ARG;
    }

    // 文本与按键共用键盘门控；门控在空串判定之前（未 start 时 null/0 也报 NOT_STARTED）。
    int rc = check_can_send(c, CATCHER_INPUT_KEYBOARD);
    if (rc != CATCHER_OK) {
        return rc;
    }
    if (len == 0) {
        return CATCHER_OK;
    }

    // 不直接复用 map_send_err：它把 -3（NULL/超长）也归成 INTERNAL，
    // 而这里 -3 属于参数错误。mcc 的 -2 = 尚未初始化。
    const int err = LiSendUtf8TextEvent(utf8, len);
    if (err == 0) {
        return CATCHER_OK;
    }
    if (err == -2) {
        return CATCHER_ERR_NOT_STARTED;
    }
    if (err == -3) {
        return CATCHER_ERR_INVALID_ARG;
    }
    return CATCHER_ERR_INTERNAL;
}

// mcc 的返回码 → 本库的错误码。三处 `LiSend*` 的**非零**返回值语义一致：
//     -2 = 控制流尚未初始化（会话不在了）⇒ 说成 NOT_STARTED，别折叠成 INTERNAL
//     -1 = 包分配失败 / 队列满
//  0（LBQ_SUCCESS）= 成功
// ⚠️ 上面三个键鼠函数**没有**改走这个映射：`check_can_send` 已经在它们之前
//    挡住了"没 start"这条路，-2 在那里实际够不着，改它属于无关的行为变更。
//    新加的两个类别直接用它。
static int map_send_err(int err)
{
    if (err == 0) {
        return CATCHER_OK;
    }
    if (err == -2) {
        return CATCHER_ERR_NOT_STARTED;
    }
    return CATCHER_ERR_INTERNAL;
}

// ── 手柄回传 ────────────────────────────────────────────────────────────────
// 公开头声称这一串位**有意**与协议相同（同 CATCHER_BUTTON_* 的处置）——
// 在这里编译期钉死，别等哪天上游改了取值才发现（那时发出去的是**别的按键**，
// 没有报错、没有日志，只有对端手柄行为不对）。取值来源与口径见
// moonlight-qt `app/streaming/input/gamepad.cpp` 的 `k_ButtonMap`
// （Xbox START→PLAY_FLAG、BACK→BACK_FLAG、GUIDE→SPECIAL_FLAG）。
static_assert(CATCHER_GAMEPAD_A  == A_FLAG && CATCHER_GAMEPAD_B == B_FLAG &&
              CATCHER_GAMEPAD_X  == X_FLAG && CATCHER_GAMEPAD_Y == Y_FLAG &&
              CATCHER_GAMEPAD_DPAD_UP    == UP_FLAG    &&
              CATCHER_GAMEPAD_DPAD_DOWN  == DOWN_FLAG  &&
              CATCHER_GAMEPAD_DPAD_LEFT  == LEFT_FLAG  &&
              CATCHER_GAMEPAD_DPAD_RIGHT == RIGHT_FLAG &&
              CATCHER_GAMEPAD_START          == PLAY_FLAG    &&
              CATCHER_GAMEPAD_BACK           == BACK_FLAG    &&
              CATCHER_GAMEPAD_LEFT_THUMB     == LS_CLK_FLAG  &&
              CATCHER_GAMEPAD_RIGHT_THUMB    == RS_CLK_FLAG  &&
              CATCHER_GAMEPAD_LEFT_SHOULDER  == LB_FLAG      &&
              CATCHER_GAMEPAD_RIGHT_SHOULDER == RB_FLAG      &&
              CATCHER_GAMEPAD_GUIDE          == SPECIAL_FLAG &&
              CATCHER_GAMEPAD_PADDLE1     == PADDLE1_FLAG &&
              CATCHER_GAMEPAD_PADDLE2     == PADDLE2_FLAG &&
              CATCHER_GAMEPAD_PADDLE3     == PADDLE3_FLAG &&
              CATCHER_GAMEPAD_PADDLE4     == PADDLE4_FLAG &&
              CATCHER_GAMEPAD_TOUCHPAD    == TOUCHPAD_FLAG &&
              CATCHER_GAMEPAD_MISC        == MISC_FLAG,
              "CATCHER_GAMEPAD_* 必须与协议的 *_FLAG 一致（见 catcher.h）");

static bool gamepad_index_ok(int32_t i)
{
    return i >= 0 && i <= CATCHER_GAMEPAD_MAX_INDEX;
}

// 🔴 **新加的四个函数先校验参数、后过闸门**，与上面那几个键鼠函数**有意不同**：
//    参数越界是宿主的**编程错误**，与"会话在不在 / 类别开没开"无关 ——
//    顺序反过来的话，一个把 `controller_index` 传成 99 的宿主会收到
//    `NOT_STARTED`，于是去查会话状态，而问题在它自己那侧，
//    且这条错**永远报不出来**。
//    附带（同等重要）的好处：这些校验**不需要会话就能测** ——
//    `catcher/sdk/tests/` 的契约测试跑在没有任何网络的环境里。
//    ⚠️ 闸门本身（掩码未置位 ⇒ UNSUPPORTED）仍然需要会话才能走到，
//       那一条由真机端到端覆盖，不在契约测试的范围里 —— 如实记在测试文件里。
static int check_client_and_index(catcher_client_t* c, int32_t index)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (!gamepad_index_ok(index)) {
        return CATCHER_ERR_INVALID_ARG;
    }
    return CATCHER_OK;
}

int catcher_send_gamepad(catcher_client_t* c, int32_t controller_index, uint32_t buttons,
                         uint8_t left_trigger, uint8_t right_trigger,
                         int16_t left_stick_x, int16_t left_stick_y,
                         int16_t right_stick_x, int16_t right_stick_y)
{
    int rc = check_client_and_index(c, controller_index);
    if (rc != CATCHER_OK) {
        return rc;
    }
    rc = check_can_send(c, CATCHER_INPUT_GAMEPAD);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 触发器的 0–255 与摇杆的 -32768–32767 **就是这两个参数的原生范围**
    // （宿主多半直接来自 XInput），所以这里不做任何换算 —— 少一层换算就少
    // 一处会静默偏掉的地方。死区同理：它是设备侧概念，库不替宿主决定。
    return map_send_err(LiSendMultiControllerEvent(
        static_cast<short>(controller_index),
        static_cast<short>(c->active_gamepad_mask),
        static_cast<int>(buttons),
        left_trigger, right_trigger,
        left_stick_x, left_stick_y, right_stick_x, right_stick_y));
}

int catcher_send_gamepad_arrival(catcher_client_t* c, int32_t controller_index,
                                 int32_t type, uint32_t supported_buttons, uint32_t capabilities)
{
    int rc = check_client_and_index(c, controller_index);
    if (rc != CATCHER_OK) {
        return rc;
    }
    switch (type) {
    case CATCHER_GAMEPAD_TYPE_UNKNOWN:
    case CATCHER_GAMEPAD_TYPE_XBOX:
    case CATCHER_GAMEPAD_TYPE_PS:
    case CATCHER_GAMEPAD_TYPE_NINTENDO:
        break;
    default:
        return CATCHER_ERR_INVALID_ARG;
    }
    rc = check_can_send(c, CATCHER_INPUT_GAMEPAD);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 先置位再上报：掩码的语义是"这一步之后，哪几个槽位是活的"。
    c->active_gamepad_mask |= static_cast<uint16_t>(1u << controller_index);

    // capabilities 的协议宽度是 16 位（mcc 的形参就是 uint16_t），照宽裁掉高位 ——
    // 不拒绝未知位：那会让"上游新增一个能力位"变成这边的兼容性问题。
    return map_send_err(LiSendControllerArrivalEvent(
        static_cast<uint8_t>(controller_index),
        c->active_gamepad_mask,
        static_cast<uint8_t>(type),
        supported_buttons,
        static_cast<uint16_t>(capabilities)));
}

int catcher_send_gamepad_departure(catcher_client_t* c, int32_t controller_index)
{
    int rc = check_client_and_index(c, controller_index);
    if (rc != CATCHER_OK) {
        return rc;
    }
    rc = check_can_send(c, CATCHER_INPUT_GAMEPAD);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 顺序不能反：协议里"手柄被拔掉"这个事实是靠**掩码位被清掉**的那个空状态包
    // 表达的（`LiSendMultiControllerEvent` 的文档）。所以先清位、再发空包。
    // 🔴 空包不能省 —— 只清掩码的话，主机侧的虚拟手柄会**停在最后一个按下的键上**
    //    （与键盘卡键同一类现象，而且用户这边看不出来）。
    c->active_gamepad_mask &= static_cast<uint16_t>(~(1u << controller_index));

    return map_send_err(LiSendMultiControllerEvent(
        static_cast<short>(controller_index),
        static_cast<short>(c->active_gamepad_mask),
        0, 0, 0, 0, 0, 0, 0));
}

// ── 触摸回传 ────────────────────────────────────────────────────────────────
// 把一个"应当是 0.0–1.0"的归一化量夹进范围。NaN 到不了这里（调用方先拒了），
// 但 ±inf 会 —— 它们**夹得住**（inf > 1 ⇒ 1），所以不需要单独处理。
static float unit_or_zero(float v)
{
    if (v < 0.0f) {
        return 0.0f;
    }
    if (v > 1.0f) {
        return 1.0f;
    }
    return v;
}

int catcher_send_touch(catcher_client_t* c, const catcher_touch_t* t)
{
    if (c == nullptr || t == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    // 🔴 `size` 校验**排在闸门之前**，与**键鼠那三个** send 的顺序有意不同
    //    （本轮新加的四个函数一律"先校验参数、后过闸门"，理由见
    //     `check_client_and_index` 上方那段）。
    //    它是 ABI 契约（"我们说的是同一个结构体布局"）：契约破了就不该再往下走。
    //    反过来排的话，一个 size 写错的宿主会收到"not started / unsupported"，
    //    于是去查会话状态 —— 而真正的问题在它自己那侧的编译期。
    //    附带的好处：这条校验**不需要会话就能测**（见 catcher/sdk/tests/）。
    if (t->size < sizeof(catcher_touch_t)) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (t->event_type < CATCHER_TOUCH_HOVER || t->event_type > CATCHER_TOUCH_CANCEL_ALL) {
        return CATCHER_ERR_INVALID_ARG;
    }

    // CANCEL / CANCEL_ALL 的协议语义是"除 pointer_id 外，所有字段都被忽略"
    // （见 catcher.h）。⇒ 这里也**不校验**它们的坐标：取消是**收尾**动作，
    // 让它因为一个本来就不会被读的坐标值而失败，只会把"取消不掉"变成
    // 一个更难查的问题（主机侧留着一个永远按着的触点，而本地报了个参数错）。
    const bool coords_ignored = (t->event_type == CATCHER_TOUCH_CANCEL ||
                                 t->event_type == CATCHER_TOUCH_CANCEL_ALL);

    // NaN 也是**参数**问题（同上：先校验、后过闸门）。
    // ⚠️ 夹不住 NaN（两个比较都是 false），放过去的话主机侧会收到一个 NaN 坐标，
    //    症状是触点行为无法解释、且**没有任何报错**。
    if (!coords_ignored && (t->x != t->x || t->y != t->y)) {
        return CATCHER_ERR_INVALID_ARG;
    }

    const int rc = check_can_send(c, CATCHER_INPUT_TOUCH);
    if (rc != CATCHER_OK) {
        return rc;
    }

    // 归一化量一律**夹到 [0,1]**，与 `catcher_send_mouse_position` 同一口径：
    // 宿主把窗口里的画面矩形归一化时算出一两个像素的越界，不是需要它处理的错误。
    //
    // ⚠️ 压力**也要夹**，而且这一条有实测来由：Windows 的
    //    `POINTER_TOUCH_INFO.pressure` **不保证**是 0–1024（微软自己那份触摸注入
    //    样例里填的就是 32000）。不夹的话，一个按 _1024 归一化的宿主会把 31.25
    //    发给主机 —— 一个语义上不存在的值，而链路上不会有任何报错。
    float x = 0.0f;
    float y = 0.0f;
    float pressure = 0.0f;
    float contact_major = 0.0f;
    float contact_minor = 0.0f;
    if (!coords_ignored) {
        x = unit_or_zero(t->x);
        y = unit_or_zero(t->y);
        pressure      = unit_or_zero(t->pressure);
        contact_major = unit_or_zero(t->contact_major);
        contact_minor = unit_or_zero(t->contact_minor);
    }

    // 🔴 `LI_ERR_UNSUPPORTED` 必须**原样透出来**，不能折叠成 INTERNAL：
    //    它的含义是"主机没宣告 LI_FF_PEN_TOUCH_EVENTS"，即"这条路对端不存在"，
    //    是一个**可判定的**信号，宿主据此回退到鼠标。说成 INTERNAL 会让宿主
    //    以为自己发错了参数，去翻自己的代码（`InputStream.c` 的 LiSendTouchEvent
    //    在主机不支持时直接返回它，不丢包）。
    int err = LiSendTouchEvent(static_cast<uint8_t>(t->event_type), t->pointer_id,
                               x, y, pressure,
                               contact_major, contact_minor, t->rotation);
    if (err == LI_ERR_UNSUPPORTED) {
        return CATCHER_ERR_UNSUPPORTED;
    }
    return map_send_err(err);
}

// ── 建连 / 断开 ─────────────────────────────────────────────────────────────
// 实现见 session_cross.cpp。这里保留声明，等那一步落地后接上。
extern "C" int catcher_start_impl(catcher_client_t* c);
extern "C" int catcher_stop_impl(catcher_client_t* c);
extern "C" int catcher_cancel_start_impl(catcher_client_t* c);

int catcher_start(catcher_client_t* c)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (c->started) {
        return CATCHER_ERR_ALREADY_STARTED;
    }

    // 🔴 计数清零 + 记起点，必须在 catcher_start_impl **之前**：
    //    `catcher_stats_t` 的口径是"自最近一次 catcher_start() 起的累计值"
    //    （catcher.h），而原先这些计数只在 catcher_create 里清过一次
    //    ⇒ 同进程第二次 start 之后，统计会把上一轮的帧也算进来。
    uint32_t keep_size = c->stats.size;
    memset(&c->stats, 0, sizeof(c->stats));
    c->stats.size = keep_size;
    c->video_bytes = 0;
    c->video_decode_seconds = 0.0;
    c->stats_epoch = std::chrono::steady_clock::now();
    // 协商参数也属于"本会话"：新会话在 `dr_setup` 之前一概是 0（尚未协商）。
    // 不清的话 `catcher_get_stream_stats` 会把上一场的编码/分辨率当成新的。
    c->stream_width = 0;
    c->stream_height = 0;
    c->stream_fps = 0;
    c->video_format = 0;

    // 🔴 新会话从"活着"开始（2026-11-02）：清掉上一场的死亡锁存，否则
    //    异常断开 → stop → start 之后，第一批 catcher_send_* 仍会被
    //    CATCHER_ERR_STREAM_DEAD 闸住。
    c->conn_dead = 0;

    int rc = catcher_start_impl(c);
    if (rc == CATCHER_OK) {
        c->started = 1;
    }
    else {
        // 没起来就不算"自 start 起"—— 把起点收回，免得 get_stats 拿一个
        // 从未开始过的会话去算帧率。
        c->stats_epoch = std::chrono::steady_clock::time_point {};
    }
    return rc;
}

int catcher_stop(catcher_client_t* c)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (!c->started) {
        return CATCHER_ERR_NOT_STARTED;
    }
    int rc = catcher_stop_impl(c);
    c->started = 0;
    return rc;
}

// ── 机器列表 / 协调器状态 / 归还 ────────────────────────────────────────────
// 实现在 session_cross.cpp（要碰协调器面状态与单读者互斥）。
extern "C" int catcher_list_machines_impl(catcher_client_t* c, catcher_machine_entry_t* out,
                                          uint32_t max_entries, uint32_t* out_count,
                                          uint32_t timeout_ms);
extern "C" int catcher_get_coordinator_state_impl(catcher_client_t* c,
                                                  catcher_coordinator_info_t* out);
extern "C" int catcher_release_machine_impl(catcher_client_t* c);

int catcher_list_machines(catcher_client_t* c, catcher_machine_entry_t* out,
                          uint32_t max_entries, uint32_t* out_count, uint32_t timeout_ms)
{
    // 参数校验在 impl 里（它才是能给出**具体**错误码的地方）；这里只兜 NULL。
    return catcher_list_machines_impl(c, out, max_entries, out_count, timeout_ms);
}

int catcher_get_coordinator_state(catcher_client_t* c, catcher_coordinator_info_t* out)
{
    return catcher_get_coordinator_state_impl(c, out);
}

int catcher_release_machine(catcher_client_t* c)
{
    return catcher_release_machine_impl(c);
}

int catcher_cancel_start(catcher_client_t* c)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    // 🔴 **刻意不读 `c->started`**：它只在 start 真正返回之后才被赋值，而本入口
    //    存在的意义正是"start 还没返回、另一个线程要叫醒它"。是否有在飞的 start
    //    由 session_cross.cpp 的启动控制块判定（那是唯一能看到它的地方）。
    return catcher_cancel_start_impl(c);
}
