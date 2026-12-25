// session_cross.cpp — 跨网会话编排 + mcc 回调接线
//
// 覆盖范围：**只有跨网一条链**——
//   信令 → ICE 候选 → channel(Phase 1) → stream → KCP/RTSP → LiStartConnection
//   → Phase 2（audio + control ICE）→ 解码/音频回调
//
// 刻意**不做**（这些是 moonlight-qt 的 session.cpp 里 P3 用不到的部分）：
//   LAN/mDNS 发现、nvhttp（serverinfo/applist/launch）、PIN 配对、窗口与全屏、
//   overlay、音频输出设备、CLI 参数解析。
//
// 📌 本文件的行序与守卫条件参照 `catcher/moonlight-qt/app/streaming/session.cpp`
//    的 `startRemoteConnection()`（那是**唯一**已知能跑通这条链的实现）。
//    只搬**调用序列**，不搬它的 Qt 结构。

#include "catcher_internal.h"
#include "audio_decode.h"
#include "video_decode.h"

// 这些头都自带 extern "C" 守卫，不要再包一层（理由见 video_decode.cpp 的注释）。
#include <Limelight.h>

#include <nat_traverse.h>
#include <channel.h>
#include <heartbeat.h>
#include <machine_id.h>
#include <nt_stream.h>
#include <signaling_client.h>

#include <openssl/rand.h>

#ifdef _WIN32
#include <windows.h>   // GetTickCount64（仅 Windows 兜底用；Android/Linux 用 monotonic_ms）
#endif

#ifdef __ANDROID__
#include <android/native_window.h>
#endif

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace {

// 可移植的单调毫秒。原实现直接用 GetTickCount64()（Windows-only）；
// Android/Linux 与 Windows 共用同一条兜底路径（client_id 硬件指纹失败时）。
static unsigned long long monotonic_ms()
{
    using namespace std::chrono;
    return static_cast<unsigned long long>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// 会话阶段等待上限的默认值（毫秒）。宿主可用 `catcher_config_t.connection_timeout_ms`
// 覆盖（CI / 验收脚本压到 60 s 用）。
//
// 🔴 **2026-10-19 订正：这里原来是 60000，并配着这样一句注释** ——
//    「那边的 350s 是为了等平台把一台关机机器冷启起来（实测全链路 128–130 秒），
//      **那是 pitcher/协调器平台模式才有的场景**，客户端不需要等」。
//    **那句是错的，而且是读起来很有道理的那种错**：平台模式下**客户端恰恰必须等** ——
//    协调器在源 IP 对齐完成前**刻意不下发** `session_assigned`
//    （`coordinator/signaling.go` 的 `requestSessionViaAcquire`，注释里的 D9），
//    它要的就是"让 catcher 在会话阶段等着"。冷启实测 128–130 s、平台终态上界
//    ≈315 s（cold_boot_timeout 300 s + 检查器 ≤15 s）、协调器预算 330 s。
//    ⇒ 用 60 s，用户点「正在开机」的条目**必然**在第 60 秒超时 —— 确定性失败。
//    真实的失败由协调器提前发 `error` 中断（404/504 的映射见 start 里那段），
//    所以 350 s 只是兜底，不是常态等待。
constexpr uint32_t kDefaultWaitConnectionTimeoutMs = 350000;

// 生效的等待上限：宿主给了正数就用它，否则用默认。
uint32_t wait_timeout_ms(const catcher_client* c)
{
    return (c->connection_timeout_ms > 0)
               ? static_cast<uint32_t>(c->connection_timeout_ms)
               : kDefaultWaitConnectionTimeoutMs;
}

// ── 单读者互斥（2026-10-19）──────────────────────────────────────────────────
// 信令 WebSocket **只有一个读线程**（`signaling_client.h` 的头号契约；
// `nat_traverse/tests/test_ws_single_reader.c` 是这条不变量在运行期的探针）。
// `catcher_start()` 与 `catcher_list_machines()` 都要读那条连接，两者并发 =
// 互相吃报文 + 双方各自等满超时，**而日志一片空白**。
//
// ⇒ 查询类入口用 **try_lock**：拿不到就立刻返回 `CATCHER_ERR_BUSY`，**不排队** ——
//    start 最长会在锁里待 350 秒（等平台冷启），让"刷新列表"排队五分钟去等一个
//    它不需要的东西，比直接拒绝更糟（宿主 UI 会毫无理由地冻住）。
//
// ⚠️ 与 `g_sessionActive` / `g_start` 一样是**文件级**静态量：`catcher_create`
//    对 `catcher_client` 做 memset，放进结构体里会被抹掉（见 catcher_internal.h）。
std::mutex g_io_mutex;

// 保活间隔。⚠️ 这**不是库内默认值**：`channel.c` 只是原样读这个字段，传 0 即禁用。
// 15 与 moonlight-qt / pitcher 两侧硬编码值保持一致 —— 改了会让对端判死超时。
constexpr int kKeepaliveIntervalSec = 15;

std::atomic<bool> g_sessionActive{false};

// ── 启动期的取消控制（2026-10-19）────────────────────────────────────────────
// `catcher_cancel_start()` 与 `catcher_start()` 跑在**不同线程**上：前者由宿主的
// 退出路径调用，后者可能停在 `nt_channel_wait_connection(…, 最长 350 s)` 里。
//
// 为什么是**文件级**静态量、不塞进 `catcher_client`：
//   · `catcher_create` 在 `new` 之后对整个对象 `memset` —— 里面放 mutex/atomic
//     会先把锁初始化好、再被 memset 抹掉（UB）；
//   · 本库本来就靠 `g_sessionActive` 约束「每进程一个会话」，启动期同样只有一个。
//
// 🔴 **将来做多实例时必须一起改的三处**（写在这里是因为它们分散在三处，
//    而且第 2 条**不会报错**、只会变成难查的 UB）：
//   1. **本控制块搬进 per-client**：`catcher_client` 加一个指向控制块的指针，
//      `catcher_create` 里 `new`、`catcher_destroy` 里 `delete`；本文件的
//      `start_ctl_*` 从 `g_start` 改成 `c->start_ctl`。
//   2. **`catcher_create` 的 `memset(c, 0, sizeof(*c))` 换成逐字段初始化** ——
//      否则任何加进 `catcher_client` 的 mutex/atomic 都会被 memset 抹掉。
//   3. **`g_sessionActive` / `g_current` 一起改**：mcc 的 `LiStartConnection`
//      回调不带 user data（`g_current` 就是为此存在的），多实例要先让 mcc 侧能
//      区分会话 —— 它是**阻塞项**，不是顺手活。
//    判据（多实例落地时）：两个 `catcher_client_t` 各自 start 一个连不通的会话，
//    对 A 调 `catcher_cancel_start()` 不得影响 B 的 `catcher_start()`。
//
// 🔴 锁序：本锁只保护下面几个字段，**不跨任何阻塞调用**。`nt_channel_abort()`
//    在锁内调用（它不阻塞）；`nt_channel_destroy()` 在锁**外**执行，但执行前
//    已经用 `start_ctl_unpublish()` 把指针摘掉 ⇒ cancel 读到的指针不会在它用完
//    之前被 free（A5 同族的 UAF）。
struct start_control {
    std::mutex      mutex;
    catcher_client* client = nullptr;          // 正在 start 的客户端（in_flight 期间）
    bool            in_flight = false;
    bool            cancel_requested = false;
    nt_channel_t*   channel = nullptr;         // 已发布的通道；teardown 负责摘
};

start_control g_start;

void start_ctl_begin(catcher_client* c)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);
    g_start.client = c;
    g_start.in_flight = true;
    g_start.cancel_requested = false;
    g_start.channel = nullptr;
}

// 通道建好之后立刻发布。返回 false = 取消**已经**到了（通道还没交给别人用），
// 调用方自己 abort 它并走失败收尾。
bool start_ctl_publish(catcher_client* c, nt_channel_t* ch)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);
    if (g_start.client == c && g_start.cancel_requested) {
        return false;
    }
    g_start.channel = ch;
    return true;
}

// `teardown()` 在 `nt_channel_destroy()` **之前**调：摘掉发布指针，之后的 cancel
// 只会看到 nullptr（它也就不再去碰这个通道）。
void start_ctl_unpublish(catcher_client* c, nt_channel_t* ch)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);
    if (g_start.client == c && g_start.channel == ch) {
        g_start.channel = nullptr;
    }
}

bool start_ctl_cancel_requested(catcher_client* c)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);
    return g_start.client == c && g_start.cancel_requested;
}

// start 的单一出口：之后再来的 cancel 一律"没有在飞的 start"。
void start_ctl_end(catcher_client* c)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);
    if (g_start.client == c) {
        g_start.in_flight = false;
        g_start.client = nullptr;
        g_start.channel = nullptr;
    }
}

}  // namespace

// ── 会话状态 ────────────────────────────────────────────────────────────────
struct catcher_session {
    catcher_client* owner = nullptr;

    nt_signaling_t* signaling = nullptr;
    nt_channel_t*   channel = nullptr;
    nt_stream_t*    stream = nullptr;

    std::string clientId;
    std::string sessionId;   // 用于 pairing_release

    VideoDecoder* decoder = nullptr;
    /* Phase 2（audio + control ICE）是否**真的**成功。
     * 语义（2026-10-29 SB-12 订正）：初值 false = "尚未成功"，
     * 由 `on_rtsp_handshake_done` 在成功时置 true —— **不得**在握手之前预置 true，
     * 否则"从没跑过"与"成功"分不开。 */
    bool          phase2Ok = false;
    bool          liStarted = false;

    // ── 串流期轮询线程（2026-10-19）──────────────────────────────────────
    // `channel.h` 的 `nt_channel_poll` 文档明写「Call this periodically during
    // streaming (e.g. every 500ms from the worker thread's polling loop)」；
    // pitcher 侧就是这么做的（`nat_server.cpp` 的 worker 循环）。
    // 在此之前 libcatcher **一个观察者都没有**：协调器推的
    // `peer_disconnected` / `session_stop_notify` 与数据面的死亡，都要等到
    // 传输层自己超时才被发现。
    std::thread       poller;
    std::atomic<bool> poller_stop {false};
    int               last_signaling_connected = 0;   // 用于判定 UP/DOWN 的迁移
    // 🔴 数据面死亡只报一次的锁存（2026-11-02）。`nt_channel_poll` 的
    //    NT_POLL_TRANSPORT_DEAD 是**电平**判据（consent 过期后持续为真），不锁存
    //    的话每 500 ms 重复发一次 DISCONNECTED（宿主日志里 errorCode=3 刷屏的出处）。
    //    只有轮询线程读写它；atomic 只是为了别让"顺手在别的线程读一眼"变 UB。
    std::atomic<bool> transport_dead_emitted {false};
};

// 🔴 mcc 的连接监听回调**不带用户数据**（LiStartConnection 没有 user 参数），
//    所以当前会话必须是进程级的。这与 mcc 自身的设计一致（它内部也大量用全局量），
//    也与 pitcher 侧「每进程一个实例」的约束同源（SPEC §5.1）。
static catcher_session* g_current = nullptr;

#ifdef __ANDROID__
// Surface 的保存/热切换。client 上始终持有一份引用（跨 stop/start 保留），
// decoder 自己再持有一份；两处各自 release，不共享所有权。
//
// 🔴 不能在 start 转交后把 client 的引用清掉：stop 会销毁 decoder 并释放它的
//    那份引用，而宿主通常不会在每次 start 前重新 setSurface。清掉的话第二次
//    start 会以“未设置 Surface”失败。
static std::mutex g_android_surface_mutex;

int catcher_android_set_surface_impl(catcher_client* c, ANativeWindow* window)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (window != nullptr) {
        ANativeWindow_acquire(window);
    }

    std::lock_guard<std::mutex> lk(g_android_surface_mutex);
    catcher_session* s = c->sess;
    int rc = CATCHER_OK;
    if (s != nullptr && s->decoder != nullptr) {
        rc = s->decoder->setSurface(window);
    }

    ANativeWindow* old = static_cast<ANativeWindow*>(c->android_pending_surface);
    c->android_pending_surface = window;
    if (old != nullptr) {
        ANativeWindow_release(old);
    }
    return rc;
}

void catcher_android_release_pending_surface(catcher_client* c)
{
    if (c == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_android_surface_mutex);
    if (c->android_pending_surface != nullptr) {
        ANativeWindow_release(static_cast<ANativeWindow*>(c->android_pending_surface));
        c->android_pending_surface = nullptr;
    }
}
#endif

namespace {

// ── 心跳状态回调 ────────────────────────────────────────────────────────────
// 🔴 `heartbeat.h` 把 `get_status` 标为 **required**（不是 optional）。
//    传 NULL 是静默降级：协调器收到的就是缺字段的注册包，而本地什么都不报。
//    客户端只要不在串流就是 idle —— 与 moonlight-qt 的口径一致。
const char* hb_get_status(void* userData)
{
    (void)userData;
    return "idle";
}

// ── mcc 的连接监听回调 ──────────────────────────────────────────────────────
void cl_stage_starting(int stage)
{
    const char* name = LiGetStageName(stage);
    CAT_LOG_INFO("阶段：%s", name != nullptr ? name : "(unknown)");
    catcher_emit_event(g_current ? g_current->owner : nullptr,
                       CATCHER_EV_STAGE_STARTING, name);
}

void cl_stage_failed(int stage, int errorCode)
{
    const char* name = LiGetStageName(stage);
    char buf[256];
    snprintf(buf, sizeof(buf), "%s 失败（%d）", name != nullptr ? name : "(unknown)", errorCode);
    CAT_LOG_ERROR("%s", buf);
    catcher_emit_event(g_current ? g_current->owner : nullptr,
                       CATCHER_EV_STAGE_FAILED, buf);
}

void cl_stage_complete(int stage)
{
    const char* name = LiGetStageName(stage);
    CAT_LOG_INFO("阶段完成：%s", name != nullptr ? name : "(unknown)");
}

void cl_connection_started(void)
{
    CAT_LOG_INFO("已进入串流");

    // 🔴 **把对端宣告的能力打出来，就一行。** 这一条是 2026-10-09 那次验收补上的：
    //    当时触摸整条路都没通，而**唯一的线索**是"发触摸时返回 UNSUPPORTED" ——
    //    要判到底是"对端没开"还是"我们发错了"，得回头翻两端的 SDP 与源码。
    //    这一行的作用是把它变成**连接时就一眼可见**。
    //
    //    `LiGetHostFeatureFlags()` 读的是 mcc 在 RTSP DESCRIBE 响应里解析出来的
    //    `a=x-ss-general.featureFlags`（`RtspConnection.c`）—— 也就是**对端自报**，
    //    不是我们的猜测。
    //    ⚠️ 只打日志、**不加查询 API**：加了它就得定义一套能力位进 C ABI，
    //    而宿主要的行为（发不了就回退）靠 `catcher_send_*` 的返回码已经能表达。
    {
        const uint32_t ff = LiGetHostFeatureFlags();
        CAT_LOG_INFO("对端能力标志 = 0x%X（触摸 %s；手柄触摸板 %s）", ff,
                     (ff & LI_FF_PEN_TOUCH_EVENTS) ? "支持" : "不支持 —— 触摸回传会返回 UNSUPPORTED",
                     (ff & LI_FF_CONTROLLER_TOUCH_EVENTS) ? "支持" : "不支持");
    }

    catcher_emit_event(g_current ? g_current->owner : nullptr, CATCHER_EV_CONNECTED, nullptr);
}

void cl_connection_terminated(int errorCode)
{
    CAT_LOG_WARN("连接终止（errorCode=%d）", errorCode);
    if (g_current != nullptr && g_current->owner != nullptr) {
        // 🔴 锁存"会话已死"（2026-11-02）：此后的 `catcher_send_*` 一律快速失败
        //    （CATCHER_ERR_STREAM_DEAD），不再把包塞进死的 mcc 发送队列 ——
        //    那是断开后 `Input: sendInputPacketOnControlStream() failed` 刷屏的源头。
        g_current->owner->conn_dead = 1;
        catcher_emit_event(g_current->owner, CATCHER_EV_DISCONNECTED, &errorCode);
    }
}

void cl_log_message(const char* format, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    CAT_LOG_INFO("mcc: %s", buf);
}

void cl_connection_status_update(int connectionStatus)
{
    (void)connectionStatus;
}

// 手柄震动 / LED / 自适应扳机：**SDK 不替宿主做外设 I/O**，只把事件留给将来转发。
void cl_rumble(unsigned short a, unsigned short b, unsigned short c) { (void)a; (void)b; (void)c; }
void cl_set_hdr_mode(bool enabled) { (void)enabled; }
void cl_set_motion_event_state(uint16_t a, uint8_t b, uint16_t c) { (void)a; (void)b; (void)c; }
void cl_set_controller_led(uint16_t a, uint8_t b, uint8_t c, uint8_t d)
{ (void)a; (void)b; (void)c; (void)d; }
void cl_rumble_triggers(uint16_t a, uint16_t b, uint16_t c) { (void)a; (void)b; (void)c; }
void cl_set_adaptive_triggers(uint16_t a, uint8_t b, uint8_t c, uint8_t d, uint8_t* e, uint8_t* f)
{ (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; }

CONNECTION_LISTENER_CALLBACKS make_conn_callbacks()
{
    CONNECTION_LISTENER_CALLBACKS cbs;
    LiInitializeConnectionCallbacks(&cbs);
    cbs.stageStarting = cl_stage_starting;
    cbs.stageComplete = cl_stage_complete;
    cbs.stageFailed = cl_stage_failed;
    cbs.connectionStarted = cl_connection_started;
    cbs.connectionTerminated = cl_connection_terminated;
    cbs.logMessage = cl_log_message;
    cbs.rumble = cl_rumble;
    cbs.connectionStatusUpdate = cl_connection_status_update;
    cbs.setHdrMode = cl_set_hdr_mode;
    cbs.rumbleTriggers = cl_rumble_triggers;
    cbs.setMotionEventState = cl_set_motion_event_state;
    cbs.setControllerLED = cl_set_controller_led;
    cbs.setAdaptiveTriggers = cl_set_adaptive_triggers;
    return cbs;
}

// ── mcc 的视频回调（拉模型：解码线程在 video_decode.cpp 里驱动） ────────────
int dr_setup(int videoFormat, int width, int height, int frameRate, void* context, int flags)
{
    (void)context;
    (void)flags;

    CAT_LOG_INFO("视频流：%dx%d@%d，格式 0x%x", width, height, frameRate, videoFormat);

    catcher_session* s = g_current;
    if (s == nullptr || s->decoder == nullptr) {
        return -1;
    }

    // 🔴 记下**协商后**的分辨率：`catcher_send_mouse_position` 要用它把宿主给的
    //    "帧内坐标"换算成协议侧的参考坐标系。请求值（`c->width`）在这里没用 ——
    //    它可能是 0（= 库默认），也可能被 pitcher 调整成了别的值。
    if (s->owner != nullptr) {
        s->owner->stream_width = width;
        s->owner->stream_height = height;
        s->owner->stream_fps = frameRate;
        s->owner->video_format = videoFormat;
    }

    const char* reason = nullptr;
    int rc = s->decoder->start(videoFormat, width, height, frameRate, s->owner, &reason);
    if (rc != CATCHER_OK) {
        CAT_LOG_ERROR("解码器启动失败：%s", reason != nullptr ? reason : "(无说明)");
        static std::string lastReason;
        lastReason = reason != nullptr ? reason : "解码器启动失败";
        catcher_emit_event(s->owner, CATCHER_EV_STAGE_FAILED, lastReason.c_str());
        return -1;
    }

    // 🔴 **硬解失败退回软解必须上报**（SPEC §9.3：降级不能只写一行日志）。
    //    在此之前 `video_decode.cpp` 只打了一条 `CAT_LOG_WARN` —— 那条日志走 stderr，
    //    而宿主（尤其**非 C 宿主**，如 JS）根本看不到 stderr ⇒ 分不清"这台机器本来
    //    就没有硬解"和"硬解坏了"。这正是 §9.3 判据点名的那种静默降级。
    //    事件之外另有可**查询**的口（`catcher_is_hardware_decode`）—— 两条独立通道：
    //    事件要宿主注册了回调才收得到，查询口随时可问。
    //
    //    ⚠️ 用 `hardwareDecodeState()` 而不是 `!isHardwareAccelerated()`：
    //    Android API < 28 拿不到 codec 名 ⇒ 状态是 0（未知），不能误报成"软解"。
    if (s->decoder->hardwareDecodeState() == 2) {
        const char* why = s->decoder->hardwareFallbackReason();
        // 与上面失败那条同一处置（也是本文件既有写法）：事件载荷只在本回调内有效，
        // 所以用一份静态缓冲，不用栈上的临时对象。
        static std::string degraded;
        degraded = "硬解不可用，已回退软解";
        if (why != nullptr) {
            degraded += "（";
            degraded += why;
            degraded += "）";
        }
        CAT_LOG_WARN("%s", degraded.c_str());
        catcher_emit_event(s->owner, CATCHER_EV_DEGRADED, degraded.c_str());
    }

#ifdef __ANDROID__
    // Android 没有帧回调，分辨率/帧率只能走事件。载荷是栈上的，只在回调内有效。
    catcher_video_config_t vc;
    std::memset(&vc, 0, sizeof(vc));
    vc.size = sizeof(vc);
    vc.width = width;
    vc.height = height;
    vc.fps = frameRate;
    catcher_emit_event(s->owner, CATCHER_EV_VIDEO_CONFIG, &vc);
#endif

    return 0;
}

void dr_cleanup(void)
{
    // 🔴 这里**只做标记，不做拆除**。
    //
    // 本回调是 mcc 在自己的 `LiStopConnection` 内部调起来的。若在这里去
    // `decoder->stop()`（它会 join 解码线程），就是在 mcc 的停止路径里重入地
    // 做拆除 —— 2026-09-30 实跑正是在这一步段错误：日志停在
    // 「mcc: Stopping video stream...」再没有下文。
    //
    // 参照实现的口径：moonlight-qt 里 **`Session::drCleanup` 根本没有定义**，
    // `m_VideoCallbacks.cleanup` 一直是 NULL（`LiInitializeVideoCallbacks` 清零后
    // 从未赋值）。
    // 🔴 **停止点已改到 `LiStopConnection()` 之前**（2026-11-16）：mcc 的
    //    `stopVideoDepacketizer()` 会销毁解码队列的互斥量，而本库的解码线程
    //    正等在 `LiWaitForNextVideoFrame()` 上 —— 在 mcc 之后 join 会撞上
    //    已销毁的锁（Android bionic FORTIFY 直接 abort）。详见
    //    `catcher_stop_impl` 里那段说明。
    //    这个回调保留只是为了让日志里有一条**顺序锚点**。
    CAT_LOG_INFO("mcc 触发 drCleanup（解码器已在 LiStopConnection 之前停止）");
}

int dr_get_capabilities(void)
{
    if (g_current != nullptr && g_current->decoder != nullptr) {
        return g_current->decoder->capabilities();
    }
    return 0;
}

// ── Phase 2：RTSP 握手完成后建立 audio + control ICE ────────────────────────
// 这个回调**在 performRtspHandshake() 内部同步触发**，必须在这里就绪：
// LiStartConnection 紧接着就启动 control/video/audio 三条流，而它们需要
// audio/control 的 ICE 连接指针已经有效。
void on_rtsp_handshake_done(int audioPort, int controlPort, void* userCtx)
{
    auto* channel = static_cast<nt_channel_t*>(userCtx);
    catcher_session* s = g_current;
    if (s == nullptr || channel == nullptr) {
        return;
    }

    CAT_LOG_INFO("RTSP 握手完成，开始 Phase 2（audio_port=%d, control_port=%d）",
                 audioPort, controlPort);

    int ret = nt_channel_report_rtsp_done(channel, audioPort, controlPort);
    if (ret != NT_OK) {
        CAT_LOG_ERROR("Phase 2（audio+control ICE）失败：%d", ret);
        s->phase2Ok = false;
        return;
    }

    void* videoConn = nt_channel_get_video_conn(channel);
    void* audioConn = nt_channel_get_audio_conn(channel);
    void* controlConn = nt_channel_get_control_conn(channel);

    CAT_LOG_INFO("Phase 2 完成：video=%p audio=%p control=%p", videoConn, audioConn, controlConn);

    LiSetCrossNetworkIceConns(videoConn, audioConn, controlConn);
    nt_channel_send_session_start(channel);

    s->phase2Ok = true;
}

void on_channel_error(const char* msg, void* userData)
{
    // 🔴 本回调**从 keepalive 线程触发**，且在通道锁已释放之后。
    //    只做日志/事件，不得再回调任何通道 API（否则是自锁）。
    //
    // 取消路径上的这条错误是**预期内的**：`nt_channel_abort()` 让在飞的
    // wait_candidates 从 socket 读里返回，nat_traverse 把它记成
    // "wait_candidates timeout"（它分不清"被叫醒"与"真超时"）。
    // 用户主动退出时照 ERROR 打，会在日志里留下两条**假故障** ——
    // 而日志是宿主排查的唯一来源。`userData` 就是发起这次 start 的客户端。
    const char* text = msg != nullptr ? msg : "(null)";
    auto* c = static_cast<catcher_client*>(userData);
    if (c != nullptr && start_ctl_cancel_requested(c)) {
        CAT_LOG_INFO("NAT 通道错误（启动被取消，属预期）：%s", text);
        return;
    }
    CAT_LOG_ERROR("NAT 通道错误：%s", text);
}

// ── 协调器连接：懒建（2026-10-19）────────────────────────────────────────────
// 信令 + 心跳从"每会话"改成了"**每客户端**"：`catcher_start()` 与
// `catcher_list_machines()` 都走这里，建起来之后**跨会话保留**，`catcher_destroy()`
// 收尾（`destroy_coordinator`）。
//
// 为什么必须改：`list_machines` 是"机器发现"的唯一入口，而它**必须先于** start
// 发生（平台模式下协调器正是靠它触发 acquire）。会话级的连接做不到这件事 ——
// 列表页那一刻根本没有会话。
//
// ⚠️ 它**不建通道**（通道仍在 start 里建）：列表只需要信令 + 心跳。
int ensure_signaling(catcher_client* c)
{
    if (c->sig != nullptr) {
        return CATCHER_OK;   // 已建（可能正处于"断了但会惰性重连"的状态）
    }

    nt_config_t ntCfg;
    memset(&ntCfg, 0, sizeof(ntCfg));
    ntCfg.stun_server = c->stun_server;   // NULL/空 ⇒ 用 nat_traverse 自己的默认值
    if (nt_init(&ntCfg) != NT_OK) {
        CAT_LOG_ERROR("nt_init 失败");
        return CATCHER_ERR_INTERNAL;
    }

    // client_id 只解析一次，之后**跨会话不变**：它是协调器识别"还是这个人"的依据，
    // 每次 start 都换一个的话，`session_resume`（秒开）永远命中不了。
    //
    // 🔴 默认身份与 pitcher 的 machine_id **同源**：硬件指纹
    // （`nt_machine_id_get_or_create`，sha256("<system_uuid>|<board_serial>|<sorted macs>")[:32]，
    // 每次现算、刻意不落盘 —— 克隆镜像不会复制出同一个身份，2026-11-13 定案）。
    // 原先的 "catcher-<开机毫秒>"（GetTickCount64）**每次重启都变** ⇒ 按 client_id
    // 归并的监控/计费会把一台终端算成多台；且两台终端在相近的开机毫秒连接会撞出
    // 同一个 id ⇒ 协调器的 `Register` 会让新连接顶替旧连接，两台终端互踢。
    if (c->client_id_buf[0] == '\0') {
        if (c->client_id != nullptr && c->client_id[0] != '\0') {
            snprintf(c->client_id_buf, sizeof(c->client_id_buf), "%s", c->client_id);
        }
        else {
            char fingerprint[64];
            if (nt_machine_id_get_or_create(fingerprint, sizeof(fingerprint)) == 0) {
                snprintf(c->client_id_buf, sizeof(c->client_id_buf), "%s", fingerprint);
            }
            else {
                // 硬件探测失败（machine_id.c 拒绝伪造随机身份）⇒ 退回旧的进程级
                // 兜底：不唯一也不稳定，只保证会话还能建，必须大声说出来。
                snprintf(c->client_id_buf, sizeof(c->client_id_buf), "catcher-%llu",
                         monotonic_ms());
                CAT_LOG_WARN("client_id 硬件指纹探测失败，退回不稳定的 catcher-<开机毫秒>"
                             "（本次会话可建，但身份不唯一，请核查该终端的硬件探测）");
            }
        }
    }

    nt_signaling_t* sig = nt_signaling_create();
    if (sig == nullptr) {
        nt_cleanup();
        return CATCHER_ERR_COORDINATOR;
    }
    nt_signaling_set_reconnect_enabled(sig, 1);

    /* SO-01b（2026-10-30）：client 的注册候选**无人读取**（协调器只把 server
     * 的那份发给 catcher），而采集它必须发生在 register 之前 —— 那时
     * `register_ack.stun_addr` 还没到，只能撞默认公网 STUN（本机 187 ms；
     * 封 STUN 的环境 5 s）。传空候选 = 让 nat_traverse 先注册、拿到协调器的
     * STUN 地址之后再采集；`request_session` 用的就是那一份。 */
    nt_candidates_t local;
    memset(&local, 0, sizeof(local));

    CAT_LOG_INFO("连接协调器 %s，client_id=%s", c->coordinator_url, c->client_id_buf);
    if (nt_signaling_open(sig, c->coordinator_url, "client", c->client_id_buf, &local) != NT_OK) {
        CAT_LOG_ERROR("信令建连失败（协调器 %s 在跑吗？）", c->coordinator_url);
        nt_signaling_disconnect(sig);
        nt_cleanup();
        return CATCHER_ERR_COORDINATOR;
    }

    // 心跳：让协调器知道这台客户端还活着。顺序上必须在 channel 之前启动、
    // 在 channel 之后停止（见 destroy_coordinator 的说明）。
    nt_heartbeat_config_t hbCfg;
    memset(&hbCfg, 0, sizeof(hbCfg));
    hbCfg.sig = sig;
    hbCfg.machine_id = c->client_id_buf;   // 常驻字段，存活期覆盖心跳线程
    hbCfg.get_status = hb_get_status;      // required，不能是 NULL
    hbCfg.user_data = nullptr;
    hbCfg.interval_ms = 10000;
    if (nt_heartbeat_start(&hbCfg) != NT_OK) {
        CAT_LOG_WARN("心跳启动失败 —— 会话可以继续，但协调器可能更快判我们离线");
    }
    else {
        c->hb_running = 1;
    }

    c->sig = sig;
    return CATCHER_OK;
}

// ── 通道：懒建 + 跨会话复用（2026-10-19）────────────────────────────────────
// 通道持有 video/audio/control 三条 ICE 连接，**必须跨会话活着**：
// 协调器的 `session_resume`（秒开）就是"在已有 ICE 上直接开流"，而 `channel.c`
// 收到 session_resume 却发现自己没有 video 连接时，会明确判成"配对失效"并返回
// `NT_ERR_INVALID`（那条防御的注释写得很清楚：进程重启后的陈旧配对正是这个形状）。
//
// 什么时候重建：
//   ① 还没有；
//   ② 处于 `NT_CHANNEL_ERROR`（keepalive 连续 3 次发送失败）；
//   ③ 上一次 start **失败**过 —— 由 `teardown(…, keep_channel=false)` 直接拆掉，
//      状态未知的通道留着只会让下一次失败得更晚。
int ensure_channel(catcher_client* c)
{
    if (c->chan != nullptr && nt_channel_get_state(c->chan) == NT_CHANNEL_ERROR) {
        CAT_LOG_WARN("通道处于 ERROR —— 拆掉重建（下次会话要重新 ICE）");
        start_ctl_unpublish(c, c->chan);
        nt_channel_destroy(c->chan);
        c->chan = nullptr;
    }
    if (c->chan != nullptr) {
        CAT_LOG_INFO("复用已有通道（state=%s）—— 本次会话可走协调器的 session_resume",
                     nt_channel_state_str(nt_channel_get_state(c->chan)));
        return CATCHER_OK;
    }

    nt_channel_config_t chCfg;
    memset(&chCfg, 0, sizeof(chCfg));
    chCfg.role = NT_ROLE_CLIENT;
    chCfg.coordinator_url = c->coordinator_url;
    chCfg.client_id = c->client_id_buf;
    chCfg.borrowed_signaling = c->sig;   // 借来的：信令是客户端级的，比通道活得久
    chCfg.keepalive_interval_sec = kKeepaliveIntervalSec;
    chCfg.on_error = on_channel_error;
    // 让 on_channel_error 能判断"这条错误是不是取消路径上的预期收场"。
    chCfg.callback_user_data = c;

    c->chan = nt_channel_create(&chCfg);
    if (c->chan == nullptr) {
        CAT_LOG_ERROR("nt_channel_create 返回 NULL");
        return CATCHER_ERR_INTERNAL;
    }

    int connRet = nt_channel_connect(c->chan);
    if (connRet != NT_OK) {
        CAT_LOG_ERROR("nt_channel_connect 失败：%d", connRet);
        start_ctl_unpublish(c, c->chan);
        nt_channel_destroy(c->chan);
        c->chan = nullptr;
        return CATCHER_ERR_COORDINATOR;
    }
    return CATCHER_OK;
}

// ── 续播段记账：信令重连且媒体隧道存活 ⇒ 补发 session_start（2026-11-13）────
// LC 重启后 catcher 的 WS 惰性重连只重发 register；LAN 隧道还在流，但新 LC 实例
// 对这一段一无所知 ⇒ 台账（coordinator/ledger.go）丢段（2026-11-13 生产 201 的
// ⑥SIGTERM 验证实测：~84s 续播零入账）。补发的 session_start 带**真实 machine_id**
// ——不能走 nt_channel_send_session_start：client 角色它发的是 client_id
// （channel.c 的线上惯例），点不了名。协调器按「无配对 + machine_id 可解析」
// 落一条新台账会话（新 session_id、独立起止，契约 §5.3 续播段）。
// 幂等：同一 LC 上的重复 session_start 被 handleSessionStart 的 InSession 闸挡掉；
// 跨 LC 重启则正是我们要的。
//
// 边沿触发、一次性：发失败（NT_ERR_NETWORK，多为「判到 UP 与发送之间连接又断」）
// 只记日志、不重试 —— 迁移是电平边沿，重试会变成每 500 ms 重发。失败后果是
// 「这一段在协调器侧无台账」，日志可查。
//
// 🔴 只补发、不请求：绝不走 request_session —— 那条路（FindServer）会为仍在串流的
//    busy pitcher 再建一场全 ICE 会话（Occupied 不随 LC 重启恢复，会打断活隧道）。
void replay_session_start_after_reconnect(catcher_client* c, nt_channel_t* channel)
{
    if (c == nullptr || channel == nullptr) {
        return;
    }
    if (c->conn_dead != 0) {
        return;   // 会话已死 ⇒ 无续播段
    }
    if (c->machine_id[0] == '\0') {
        return;   // 不知道在跟谁流 ⇒ 无从点名
    }
    const int st = nt_channel_get_state(channel);
    if (st != NT_CHANNEL_READY && st != NT_CHANNEL_STREAMING) {
        return;   // 通道不在活态（ERROR / 未就绪）⇒ 无可记的流
    }

    CAT_LOG_INFO("信令重连且媒体隧道存活 ⇒ 重发 session_start（续播段记账，machine=%s）",
                 c->machine_id);
    const int rc = nt_signaling_send_session_start(c->sig, c->machine_id);
    if (rc != NT_OK) {
        CAT_LOG_WARN("续播段 session_start 补发失败：%d（这一段在协调器侧无台账）", rc);
    }
}

// ── 串流期轮询线程（2026-10-19）──────────────────────────────────────────────
// 每 500 ms 排空一次协调器推来的消息，并把结果变成宿主看得见的事件。
//
// 🔴 **两个平面，语义互不蕴含**（`channel.h` 的 `nt_channel_poll` 头号契约）：
//    · **数据面**（`NT_POLL_TRANSPORT_DEAD`）= 本端与对端的三条 ICE 全死了 ⇒
//      "用户真的走了"，报 `CATCHER_EV_DISCONNECTED`；
//    · **信令面**（`NT_POLL_CLOSED` / `NT_POLL_ERROR`）= 与**协调器**的 WS 断了 ⇒
//      只说明收不到通知，**不得据此拆流** —— 把它当拆流信号，协调器一重启就会
//      踢掉正在串流的用户。这里只发 `CATCHER_EV_COORDINATOR_DOWN`，库自己重连。
//
// ⚠️ 本线程**只发事件、不拆会话**：拆会话要 `LiStopConnection()` + join 解码线程，
//    而那两件事必须由宿主的 `catcher_stop()` 路径做（在轮询线程里做等于自我 join）。
//    这与既有的 `cl_connection_terminated` 是同一条契约：库报"断了"，
//    宿主调 `catcher_stop()` 收尾。
void poller_loop(catcher_session* s)
{
    catcher_client* c = s->owner;

    while (!s->poller_stop.load()) {
        // 分片睡：关会话时要能在 100 ms 内收工（整段 500 ms 睡死了就是又一条
        // 「有界尾巴」，与 pitcher 侧 0078 修掉的那条同类）。
        for (int i = 0; i < 5 && !s->poller_stop.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (s->poller_stop.load() || s->channel == nullptr) {
            break;
        }

        int ev = nt_channel_poll(s->channel);
        switch (ev) {
        case NT_POLL_REMOTE_STOP:
            // 协调器要求停流（`session_stop_notify`）：**通道与配对保留**，
            // 宿主可以立刻再 start（那正是它被保留的原因）。
            CAT_LOG_INFO("协调器要求停流（session_stop）");
            catcher_emit_event(c, CATCHER_EV_REMOTE_STOP, "session_stop");
            break;
        case NT_POLL_REMOTE_DISCONNECT:
            CAT_LOG_INFO("协调器报对端已断开（peer_disconnected）");
            // 对端真的走了 ⇒ 会话已死：锁存（闸住 catcher_send_*，见
            // cl_connection_terminated 里的注释）。信令事件本身是边沿
            // （事件队列取走即无），不需要第二个锁存。
            if (c != nullptr) {
                c->conn_dead = 1;
            }
            catcher_emit_event(c, CATCHER_EV_DISCONNECTED, &ev);
            break;
        case NT_POLL_TRANSPORT_DEAD:
            // 数据面判据：三条 ICE 全死 ⇒ 对端真的走了。
            // 🔴 只报一次（2026-11-02）：判据是电平（consent 过期后持续为真），
            //    不锁存的话宿主每 500 ms 收到一次 errorCode=3 —— 正是那次
            //    "杀 pitcher 后 catcher 刷屏"的第二段来源。
            if (!s->transport_dead_emitted.exchange(true)) {
                CAT_LOG_INFO("数据面已断（三条 ICE 全死）");
                if (c != nullptr) {
                    c->conn_dead = 1;
                }
                catcher_emit_event(c, CATCHER_EV_DISCONNECTED, &ev);
            }
            break;
        case NT_POLL_CLOSED:
        case NT_POLL_ERROR:
            // **信令面**：只报状态，绝不拆流（见上面的契约）。
            if (s->last_signaling_connected != 0) {
                s->last_signaling_connected = 0;
                CAT_LOG_WARN("与协调器的信令连接断了（不拆流，库会自己重连）");
                catcher_emit_event(c, CATCHER_EV_COORDINATOR_DOWN, &ev);
            }
            break;
        default:
            break;
        }

        // 信令面的"恢复"是**轮询出来的状态迁移**，不是协调器推的事件 ——
        // 别去协议里找它（重连是惰性的：下一次调用时才真的重连）。
        int nowConnected = (c->sig != nullptr && nt_signaling_is_connected(c->sig)) ? 1 : 0;
        if (nowConnected != s->last_signaling_connected) {
            if (nowConnected) {
                CAT_LOG_INFO("与协调器的信令连接已恢复");
                catcher_emit_event(c, CATCHER_EV_COORDINATOR_UP, nullptr);
                // 续播段记账：恢复的若是一场活流，补发 session_start（见函数头）。
                replay_session_start_after_reconnect(c, s->channel);
            }
            else {
                CAT_LOG_WARN("与协调器的信令连接断了（不拆流，库会自己重连）");
                catcher_emit_event(c, CATCHER_EV_COORDINATOR_DOWN, nullptr);
            }
            s->last_signaling_connected = nowConnected;
        }
    }
}

// 停轮询线程（幂等，预算内 join）。teardown 与 start 的失败路径都走它。
void poller_stop_and_join(catcher_session* s)
{
    if (!s->poller.joinable()) {
        return;
    }
    s->poller_stop.store(true);
    s->poller.join();   // 分片睡 ⇒ 最多 ~100 ms
    s->poller = std::thread();
}

// ── 机器列表 / 选机（2026-10-19）────────────────────────────────────────────
constexpr uint32_t kListMachinesTimeoutMs = 10000;   // 与 moonlight-qt 同值
constexpr uint32_t kMaxAutoPick           = 32;      // 自动选机时最多看多少台

// **不加锁**的列表实现：调用方要么已经持有 `g_io_mutex`（start 里），
// 要么就是公开入口自己（它负责加锁）。加锁的入口与 start 共用同一条信令连接，
// 所以两者必须互斥 —— 见 `g_io_mutex` 那段。
int list_machines_inner(catcher_client* c, catcher_machine_entry_t* out,
                        uint32_t max_entries, uint32_t* out_count, uint32_t timeout_ms)
{
    if (ensure_signaling(c) != CATCHER_OK) {
        return CATCHER_ERR_COORDINATOR;
    }

    // `nt_machine_entry_t` 与公开结构体**逐字段同形**（两个头文件各自声明），
    // 这里逐个字段搬，不做指针强转 —— 强转靠的是"两边布局恰好一样"，
    // 而那是会在某次加字段时静默失效的假设。
    std::vector<nt_machine_entry_t> raw(max_entries);
    int n = nt_signaling_list_machines(c->sig, raw.data(), static_cast<int>(max_entries),
                                       timeout_ms);
    if (n < 0) {
        // 🔴 **不写 out / out_count**：调用方据此判"查询失败"（查不到 ≠ 确实没有）。
        CAT_LOG_WARN("list_machines 失败：%d（不写输出）", n);
        return (n == NT_ERR_TIMEOUT) ? CATCHER_ERR_TIMEOUT : CATCHER_ERR_COORDINATOR;
    }

    for (int i = 0; i < n; ++i) {
        snprintf(out[i].machine_id, sizeof(out[i].machine_id), "%s", raw[i].machine_id);
        snprintf(out[i].display_name, sizeof(out[i].display_name), "%s", raw[i].display_name);
        snprintf(out[i].status, sizeof(out[i].status), "%s", raw[i].status);
        out[i].occupied    = raw[i].occupied;
        out[i].booting     = raw[i].booting;
        out[i].eta_seconds = raw[i].eta_seconds;
        snprintf(out[i].request_id, sizeof(out[i].request_id), "%s", raw[i].request_id);
    }
    *out_count = static_cast<uint32_t>(n);

    // 顺带刷新"我们配着哪台"的本地缓存。判据：非平台模式下协调器只把**我们自己**
    // 那台标成 occupied（`GetRegisteredServers` 只列"自己的 + 空闲的"）。
    c->paired = 0;
    c->machine_id[0] = '\0';
    for (int i = 0; i < n; ++i) {
        if (raw[i].occupied) {
            c->paired = 1;
            snprintf(c->machine_id, sizeof(c->machine_id), "%s", raw[i].machine_id);
            break;
        }
    }
    CAT_LOG_INFO("list_machines：%d 台（本机配对：%s）", n,
                 c->paired ? c->machine_id : "(无)");
    return CATCHER_OK;
}

// 拉一次列表并挑一台（自动选机路径，即 `host_id` 为空时）。
int pick_machine(catcher_client* c, std::string* out)
{
    catcher_machine_entry_t entries[kMaxAutoPick];
    memset(entries, 0, sizeof(entries));
    uint32_t n = 0;
    int rc = list_machines_inner(c, entries, kMaxAutoPick, &n, kListMachinesTimeoutMs);
    if (rc != CATCHER_OK) {
        return rc;
    }
    if (n == 0) {
        CAT_LOG_ERROR("协调器没有可用的机器");
        return CATCHER_ERR_NO_MACHINE;
    }

    // 挑哪一台：
    //   · 有 `occupied` 的 ⇒ 那是**协调器刚分配给我们的**（非平台模式首次 list 之后
    //     就是这个形状，平台模式 acquire 完成后也是）；
    //   · 否则只有一台 ⇒ 就它（平台模式的「正在开机」条目走这条 —— 列表里只有它）；
    //   · 否则第一台 online 的。
    // ⚠️ **没有"优先挑不在开机的"这一条**：平台模式下列表里只有那一台 booting 的，
    //    没得挑；非平台模式下 booting 恒为 0。写清楚，免得下一个人以为漏了。
    const catcher_machine_entry_t* pick = nullptr;
    for (uint32_t i = 0; i < n; ++i) {
        if (entries[i].occupied) { pick = &entries[i]; break; }
    }
    if (pick == nullptr && n == 1) {
        pick = &entries[0];
    }
    if (pick == nullptr) {
        for (uint32_t i = 0; i < n; ++i) {
            if (strcmp(entries[i].status, "online") == 0) { pick = &entries[i]; break; }
        }
    }
    if (pick == nullptr) {
        pick = &entries[0];
    }
    if (pick->machine_id[0] == '\0') {
        CAT_LOG_ERROR("协调器返回的条目没有 machine_id");
        return CATCHER_ERR_NO_MACHINE;
    }

    *out = pick->machine_id;
    CAT_LOG_INFO("自动选机：%s（%s%s）", pick->machine_id,
                 pick->status, pick->booting ? " · 正在开机" : "");
    // 让宿主能显示"正在开机，预计 N 秒" —— 它不必再查一次列表（会话期也查不了）。
    catcher_emit_event(c, CATCHER_EV_MACHINE_SELECTED, pick);
    return CATCHER_OK;
}

// 选机。**`host_id` 给了就一个报文都不发** —— 这是 A1/A2 既有验收路径
// 逐字节不变的保证（`--host` 的用法一直如此）。
int resolve_target(catcher_client* c, std::string* out)
{
    if (c->host_id != nullptr && c->host_id[0] != '\0') {
        // 🔴 **遗留配对与点名不一致 ⇒ 先归还遗留机器**（2026-11-11）。
        // 配对是跨会话保留的：上一次会话可能配着 B（或 `list_machines` 的自动分配
        // 副作用占了一台 B）。带着它去 request_session，协调器的 existingPairing
        // 分支会把会话撮合到 B 上 —— 点名 A、连上 B，两端日志一切正常。
        // （协调器侧 2026-11-11 起有同样的闸；这里先归还属于双保险 +
        // 及时把白占的机器还回池子，不必等空闲扫描或 app 退出。）
        if (c->paired && c->machine_id[0] != '\0' &&
            strcmp(c->machine_id, c->host_id) != 0) {
            CAT_LOG_INFO("遗留配对指向 %s，与点名 %s 不一致 ⇒ 先归还再按点名走",
                         c->machine_id, c->host_id);
            nt_signaling_send_pairing_release(c->sig, c->pairing_id);
            c->paired = 0;
            c->pairing_id[0] = '\0';
            c->machine_id[0] = '\0';
        }
        *out = c->host_id;
        return CATCHER_OK;
    }
    // 已经配着一台（上一次会话留下的）⇒ **直接用它，不再查列表**。
    // 查列表是有副作用的（非平台模式会替我们占机、平台模式会触发 acquire），
    // 而且它要多一次往返；复用已有配对正是 `session_resume` 想要的那条路。
    // 万一这台已经没了，`request_session` 会回 404，那时再查（见 re_resolve_after_404）。
    if (c->paired && c->machine_id[0] != '\0') {
        *out = c->machine_id;
        CAT_LOG_INFO("沿用已配对的机器 %s", c->machine_id);
        return CATCHER_OK;
    }
    return pick_machine(c, out);
}

// 协调器回 404 之后的补救：先查一次列表（**平台模式下 acquire 的唯一触发入口**），
// 再决定能不能重试。
//
// 🔴 **点名的主机不在列表里就必须放弃**：非平台模式下这次 list 已经替我们占了一台
//    （可能是**别的**机器），此时再 `request_session(host_id)` 会落进协调器的
//    `existingPairingID != ""` 分支，把它**替我们占的那台**撮合过来 ——
//    用户点的是 A、连上的是 B，而且两端日志里一切正常。这是本设计里唯一的
//    "静默连错机器"路径，这条判断就是它的闸。
int re_resolve_after_404(catcher_client* c, std::string* target)
{
    if (c->host_id == nullptr || c->host_id[0] == '\0') {
        CAT_LOG_INFO("协调器说没有可用机器 —— 重新要一台");
        return pick_machine(c, target);
    }

    catcher_machine_entry_t entries[kMaxAutoPick];
    memset(entries, 0, sizeof(entries));
    uint32_t n = 0;
    int rc = list_machines_inner(c, entries, kMaxAutoPick, &n, kListMachinesTimeoutMs);
    if (rc != CATCHER_OK) {
        return rc;
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (strcmp(entries[i].machine_id, c->host_id) == 0) {
            CAT_LOG_INFO("点名的主机 %s 在列表里（%s%s）—— 重试一次",
                         c->host_id, entries[i].status,
                         entries[i].booting ? " · 正在开机" : "");
            // 🔴 list 的副作用可能刚把**另一台**在线空闲机占给本 catcher
            //    （`handleListMachines` 的自动分配）。带着它去重试，协调器的
            //    existingPairing 分支会把它撮合过来 —— 点名 A、连上 B。
            //    （协调器侧 2026-11-11 起有同样的闸；先归还属于双保险。）
            if (c->paired && c->machine_id[0] != '\0' &&
                strcmp(c->machine_id, c->host_id) != 0) {
                CAT_LOG_INFO("list 副作用占下了 %s，与点名 %s 不一致 ⇒ 归还",
                             c->machine_id, c->host_id);
                nt_signaling_send_pairing_release(c->sig, c->pairing_id);
                c->paired = 0;
                c->pairing_id[0] = '\0';
                c->machine_id[0] = '\0';
            }
            return CATCHER_OK;
        }
    }
    CAT_LOG_ERROR("点名的主机 %s 不在协调器的机器列表里", c->host_id);
    // 🔴 放弃前把 list 副作用占下的那台**还回去**：它是自动分配的，与点名无关；
    //    留着它，下一次 start 的 existingPairing 分支会把它撮合过来（静默连错机器），
    //    而且一台在线机器会被白占到 app 退出。
    if (c->paired) {
        CAT_LOG_INFO("归还 list 副作用占下的 %s（点名 %s 已放弃）", c->machine_id, c->host_id);
        nt_signaling_send_pairing_release(c->sig, c->pairing_id);
        c->paired = 0;
        c->pairing_id[0] = '\0';
        c->machine_id[0] = '\0';
    }
    return CATCHER_ERR_NO_MACHINE;
}

// 拆掉协调器连接（**只在 `catcher_destroy` 走**）。顺序是 `channel.h` 写死的契约：
//     nt_heartbeat_stop() → [通道] → nt_signaling_disconnect()
// 理由是发送路径没有登记进在飞计数 —— 心跳线程正卡在 send/重连里时销毁
// signaling 会 UAF。**先停心跳。**
//
// ⚠️ 通道不在这里拆：它的生命期跟着**会话**（见 teardown），本函数只保证
//    "心跳先于信令停" 这一条。
void destroy_coordinator(catcher_client* c)
{
    if (c->sig == nullptr && c->chan == nullptr) {
        return;
    }
    if (c->hb_running) {
        nt_heartbeat_stop();     // ← 必须在 channel_destroy 之前（发送路径没登记在飞计数）
        c->hb_running = 0;
    }
    if (c->chan != nullptr) {
        start_ctl_unpublish(c, c->chan);
        nt_channel_destroy(c->chan);
        c->chan = nullptr;
    }
    if (c->sig == nullptr) {
        nt_cleanup();
        return;
    }
    // 进程退出语义：把占着的机器还回去（对齐 moonlight-qt 的
    // shutdown_persistent_signaling）。不发的话要等协调器 30 秒心跳超时才回收。
    if (c->paired) {
        CAT_LOG_INFO("归还机器（pairing_release，pairing=%s）", c->pairing_id);
        nt_signaling_send_pairing_release(c->sig, c->pairing_id);
        c->paired = 0;
        c->pairing_id[0] = '\0';
        c->machine_id[0] = '\0';
    }
    nt_signaling_disconnect(c->sig);
    c->sig = nullptr;
    nt_cleanup();
}

// ── 拆除：顺序是契约，不能重排 ──────────────────────────────────────────────
// 🔴 **本函数只拆"会话"，不拆协调器连接**（2026-10-19 起）：信令与心跳跨会话保留，
//    这样下一次 `catcher_start()` 才能命中协调器的 `session_resume`（秒开），
//    也才能让 `catcher_list_machines()` 在两次会话之间继续可用。
//    ⚠️ 与之配套的语义变更：`catcher_stop()` **不再归还机器**（配对保留到
//    `catcher_destroy()` 或显式 `catcher_release_machine()`）—— 协调器的口径本来就是
//    "占用与 streaming session 无关"（`handleListMachines` 的注释）。
// `keep_channel`：
//   · `true`  —— **正常停流**（`catcher_stop`）。通道留着，下一次 start 走
//                `session_resume` 秒开；这是 2026-10-19 起的默认语义。
//   · `false` —— **start 失败**。状态未知的通道留着只会让下一次失败得更晚，
//                一律拆掉（`ensure_channel` 下次重建，代价是一次全量 ICE）。
void teardown(catcher_session* s, bool keep_channel)
{
    // 🔴 **第一件事**：停轮询线程。它每 500 ms 用一次 `s->channel` / `c->sig`，
    //    留着它就会在下面 destroy 通道之后还去碰（UAF），而且它的 join 预算
    //    只有 ~100 ms（分片睡），放最后做也一样安全 —— 但"先停观察者、再拆被观察的"
    //    是这类收尾的通例，读起来不会误以为顺序无所谓。
    poller_stop_and_join(s);

    if (s->decoder != nullptr) {
        s->decoder->stop();
        delete s->decoder;
        s->decoder = nullptr;
    }
    audio_shutdown();

    if (s->stream != nullptr) {
        // 🔴 **只调 destroy，不要先 stop。**
        //
        // `nt_stream.h` 把两者的关系写死了：
        //   · `nt_stream_stop`    —— "Soft-stop: … After this call, the stream
        //                            handle is **invalid (freed)**."
        //   · `nt_stream_destroy` —— "Hard-stop: destroy stream
        //                            (**equivalent to stream_stop + free**)."
        // 即 stop **本身就是一次 free**，destroy 是 stop+free。两个都调就是
        // **double free**：2026-09-30 实跑的段错误就精确落在这里，日志停在
        // nat_traverse 的 `stream: destroy` 之后再无输出。
        //
        // 名字会骗人 —— "stop 然后 destroy" 是大多数 API 的形状，这个不是。
        // 本仓的参照实现（moonlight-qt 的 session.cpp）同样只调 destroy。
        nt_stream_destroy(s->stream);
        s->stream = nullptr;
    }

    if (s->channel != nullptr) {
        if (keep_channel) {
            CAT_LOG_INFO("停流：通道保留（state=%s）—— 下次 start 走 session_resume",
                         nt_channel_state_str(nt_channel_get_state(s->channel)));
        }
        else {
            // 🔴 必须在 destroy **之前**摘指针：`catcher_cancel_start()` 可能在另一个
            //    线程里刚读到它，而 destroy 会 free —— 不摘就是 A5 同族的 UAF。
            start_ctl_unpublish(s->owner, s->channel);
            nt_channel_destroy(s->channel);
            if (s->owner != nullptr && s->owner->chan == s->channel) {
                s->owner->chan = nullptr;
            }
        }
        s->channel = nullptr;
    }
    // 🔴 **心跳 / 信令 / nt_cleanup 都不在这里**（2026-10-19 起）—— 它们是
    //    客户端级的（`ensure_signaling` / `destroy_coordinator`）。
    //    这里**也不再发 pairing_release**：机器保留给下一次会话（`session_resume`），
    //    归还走 `catcher_release_machine()` 或 `catcher_destroy()`。
    s->signaling = nullptr;   // 只是不再引用；真正的所有权在 `c->sig`
    s->sessionId.clear();

    g_current = nullptr;
    if (s->owner != nullptr) {
        s->owner->sess = nullptr;
    }
}

}  // namespace

// ── 建连 ────────────────────────────────────────────────────────────────────
extern "C" int catcher_start_impl(catcher_client* c);

int catcher_start_impl(catcher_client* c)
{
    if (g_sessionActive.exchange(true)) {
        CAT_LOG_ERROR("本进程已有一个会话在跑 —— libcatcher 第一期只支持单实例"
                      "（mcc 的连接监听回调不带用户数据，见 SPEC §5.1 的同类约束）");
        return CATCHER_ERR_ALREADY_STARTED;
    }

    // 与查询类入口（`catcher_list_machines` / `catcher_release_machine`）互斥 ——
    // 它们共用同一条信令连接，而那条连接**只有一个读线程**（见 g_io_mutex）。
    // **try_lock**：拿到说明此刻有查询在飞，直接拒（会话不该等一个列表查询）。
    std::unique_lock<std::mutex> io(g_io_mutex, std::try_to_lock);
    if (!io.owns_lock()) {
        g_sessionActive.store(false);
        return CATCHER_ERR_BUSY;
    }

    // 从这里到下面的 start_ctl_end() 之间，`catcher_cancel_start()` 可以在另一个
    // 线程里取消这次启动。所有出口都必须经过 start_ctl_end()。
    start_ctl_begin(c);

    catcher_session* s = new (std::nothrow) catcher_session();
    if (s == nullptr) {
        start_ctl_end(c);
        g_sessionActive.store(false);
        return CATCHER_ERR_INTERNAL;
    }
    s->owner = c;
    c->sess = s;

    // 用立即执行的 lambda 把「每个失败点都直接 return 错误码」和
    // 「无论如何都要拆干净」分开 —— 这条链上的资源是层层叠起来的，
    // 中途裸 return 会漏掉 channel / signaling（"跑一次就废"的那类 bug）。
    int rc = [&]() -> int {
        // ── ① 协调器连接（信令 + 心跳）：**懒建、跨会话复用** ──
        // 它可能已经由 `catcher_list_machines()` 建好了（列表页先于会话），
        // 那就直接复用 —— 这也是"同一个 client_id 再连一次"能被协调器认成
        // `session_resume` 的前提。
        int sigRet = ensure_signaling(c);
        if (sigRet != CATCHER_OK) {
            return sigRet;
        }
        s->signaling = c->sig;
        s->clientId = c->client_id_buf;

        // ── ② channel：Phase 1（video ICE）。懒建 / 复用（见 ensure_channel）──
        int chRet = ensure_channel(c);
        if (chRet != CATCHER_OK) {
            return chRet;
        }
        s->channel = c->chan;

        // 🔴 发布与"取消已到"的判定在同一把锁里 —— 否则 cancel 可能恰好落在
        //    「通道刚建好、还没发布」这一瞬间：它看不到通道，只能设标志，而这里
        //    若不复查标志，就会照常开始那场长等待（默认 350 s）。
        if (!start_ctl_publish(c, s->channel)) {
            // 通道还没交给任何人用（stream / mcc 都没接上）⇒ 自己 abort。
            // teardown(…, false) 随后会 destroy 它。
            CAT_LOG_INFO("启动在通道发布前被取消");
            nt_channel_abort(s->channel);
            return CATCHER_ERR_CANCELED;
        }

        // ── ③ 选机：host_id 给了就用它（**不做任何额外查询**，A1/A2 的行为保证）；
        //       没给就问协调器要一台（平台模式下这一步同时也是 acquire 的触发点）──
        std::string target;
        {
            int selRet = resolve_target(c, &target);
            if (selRet != CATCHER_OK) {
                return selRet;
            }
        }

        // ── ④ 请求会话 + ⑤ 等 Phase 1（打洞 + ICE）──
        // 两次尝试的上限（与 moonlight-qt 的 2-attempt 循环同形）：
        //   第 1 次可能走的是协调器的 `session_resume`（复用通道），而那条路在
        //   **通道里没有活着的 video 连接**时会失败（`channel.c` 的防御分支）——
        //   那就拆掉通道、重建、退回全量 ICE 再来一次。
        const uint32_t waitMs = wait_timeout_ms(c);
        int  lastRc = CATCHER_ERR_HOST_NOT_FOUND;
        bool need_channel_rebuild = false;   // 只有"resume 失效"那条路才需要拆通道
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt > 0 && need_channel_rebuild) {
                // 🔴 **必须"拆通道再重建"**，不能只重新 request：复用失败那条分支是
                //    `channel.c` 在 `wait_candidates` **内部**判的，同一条通道上再
                //    request 会再撞同一个错（moonlight-qt 同样是 destroy + create + connect）。
                //    ⚠️ 只有这一条路才重建 —— 404 那条路上通道本身是好的，
                //    拆了等于白白重做一次 ICE gathering。
                CAT_LOG_INFO("回退：拆掉旧通道，用全量 ICE 重试一次");
                start_ctl_unpublish(c, c->chan);
                nt_channel_destroy(c->chan);
                c->chan = nullptr;
                s->channel = nullptr;
                if (ensure_channel(c) != CATCHER_OK) {
                    lastRc = CATCHER_ERR_COORDINATOR;
                    break;
                }
                s->channel = c->chan;
                if (!start_ctl_publish(c, s->channel)) {
                    nt_channel_abort(s->channel);
                    return CATCHER_ERR_CANCELED;
                }
            }

            CAT_LOG_INFO("请求目标主机 %s 的会话…（第 %d 次）", target.c_str(), attempt + 1);
            int reqRet = nt_channel_request(s->channel, target.c_str());
            if (reqRet == NT_ERR_ABORTED) {
                CAT_LOG_INFO("启动在请求阶段被取消");
                return CATCHER_ERR_CANCELED;
            }
            if (reqRet != NT_OK) {
                CAT_LOG_ERROR("nt_channel_request 失败：%d", reqRet);
                lastRc = CATCHER_ERR_COORDINATOR;
                break;
            }

            CAT_LOG_INFO("等待连接建立（上限 %u 秒）…", waitMs / 1000);
            int waitRet = nt_channel_wait_connection(s->channel, waitMs);
            if (waitRet == NT_OK) {
                lastRc = CATCHER_OK;
                break;
            }
            if (waitRet == NT_ERR_ABORTED) {
                // 取消不是故障：用户按了退出，别报成"主机不存在"。
                CAT_LOG_INFO("等待连接被取消");
                return CATCHER_ERR_CANCELED;
            }
            // 🔴 `NT_ERR_INVALID` 是**三种语义相反**的失败共用的一张皮（见
            //    `nat_traverse/include/signaling_client.h` 的 `nt_signaling_last_error`）：
            //      · 协调器 404「尚未申请到机器」 ⇒ 先 list（触发 acquire）再重试；
            //      · 协调器 504（acquire 失败/超预算） ⇒ **不重试**（重试 = 再冷启一台）；
            //      · 没有 last_error ⇒ `channel.c` 的 resume 失效 ⇒ 退回全量 ICE 重试。
            //
            // ⚠️ **先读 error，再判超时**：协调器的 `error` 完全可能落在
            //    "发完 request_session"与"进等待"之间，被 `client_wait_connection`
            //    开头那次排空读走（`poll_events` 是读到就 free 的循环）⇒ 等待方只看到
            //    超时，**而协调器那句话才是真正的原因**。实测就是这么撞上的
            //    （`test_machine_list` ⑥：504 被排空吃掉 ⇒ 报超时）。
            //    它的代价是"上一次遗留的 error 会盖住这一次的超时" —— 但那条 error
            //    本来就是同一条连接上协调器说过的话，且**注册成功时会清零**，
            //    比一个笼统的超时更有信息量。
            int sigCode = 0;
            char sigMsg[256] = {0};
            int hasErr = nt_signaling_last_error(c->sig, &sigCode, sigMsg, sizeof(sigMsg));
            if (waitRet == NT_ERR_TIMEOUT) {
                if (hasErr) {
                    CAT_LOG_ERROR("等待连接超时（%u 秒），但协调器报过 code=%d：%s",
                                  waitMs / 1000, sigCode, sigMsg);
                }
                else {
                    CAT_LOG_ERROR("等待连接超时（%u 秒）", waitMs / 1000);
                }
            }
            else {
                CAT_LOG_ERROR("等待连接失败：%d（协调器 code=%d%s%s）", waitRet, sigCode,
                              hasErr ? " " : "（无）", hasErr ? sigMsg : "");
            }
            // 🔴 ST-22（2026-10-27）：**SDP 交换超时**要单独判，且必须排在 504/404
            // 之前 —— `last_error` 是**粘性**的（同一条连接上早先的 404 会留到这一拍），
            // 而那两路处置会把一次正常可重试的失败判成终态。
            //
            // 与"等候选超时"的区别：机器已经分配、`session_assigned` 也到了，
            // 缺的是**对端** SDP（或收尾的 hole_punch_ready）。C 侧现在是绝对截止，
            // 不会再被心跳 ack 无限续期。
            //
            // 处置：先归还配对（**老 LC 不会自己释放**，否则一台机会被卡死的会话
            // 占到 `-pairing-idle-timeout`），再复用 attempt 1 的"拆通道重试一次"。
            // 新 LC 会自己释放并推 `peer_disconnected` ⇒ 那条路返回 -10，
            // 走下面既有的分支（同样会拆通道重试一次）。
            if (waitRet == NT_ERR_SDP_TIMEOUT) {
                nt_channel_info_t sdpInfo;
                memset(&sdpInfo, 0, sizeof(sdpInfo));
                sdpInfo.size = sizeof(sdpInfo);
                const char* releaseId = "";
                if (nt_channel_get_info(s->channel, &sdpInfo) == NT_OK) {
                    releaseId = sdpInfo.session_id;
                }
                CAT_LOG_ERROR("对端 SDP 交换超时 ⇒ 归还配对（session=%s）并整链重试一次",
                              releaseId[0] ? releaseId : "(未知)");
                (void)nt_signaling_send_pairing_release(c->sig, releaseId);
                lastRc = CATCHER_ERR_TIMEOUT;
                if (attempt > 0) {
                    break;
                }
                need_channel_rebuild = true;
                continue;
            }
            if (hasErr && sigCode == 504) {
                lastRc = CATCHER_ERR_MACHINE_NOT_READY;
                break;
            }
            if (hasErr && sigCode == 404) {
                if (attempt > 0) {
                    lastRc = CATCHER_ERR_NO_MACHINE;
                    break;
                }
                // 404 的两种成因都要先"查一次列表"：平台模式下 acquire 就是由它触发的。
                int r = re_resolve_after_404(c, &target);
                if (r != CATCHER_OK) {
                    lastRc = r;
                    break;
                }
                continue;   // 换台机器（或确认了同一台）再试一次
            }
            if (waitRet == NT_ERR_TIMEOUT) {
                lastRc = CATCHER_ERR_TIMEOUT;
                break;
            }
            // 没有协调器错误 ⇒ 是通道侧那条 resume 失效（`channel.c` 的
            // "session_resume without existing video connection"）⇒ 下次拆通道、
            // 走全量 ICE。
            need_channel_rebuild = true;
            lastRc = CATCHER_ERR_HOST_NOT_FOUND;
            if (attempt > 0) {
                break;
            }
        }
        if (lastRc != CATCHER_OK) {
            return lastRc;
        }

        // 🔴 size 必须先置 —— nt_channel_get_info 的契约（SPEC §7.2 #5）。
        //    P1.5 找到的那个真实缺陷就是库自己内部漏置了这一步，静默失败了一整轮。
        nt_channel_info_t info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        if (nt_channel_get_info(s->channel, &info) != NT_OK) {
            CAT_LOG_ERROR("nt_channel_get_info 被拒绝（size 未置？）");
            return CATCHER_ERR_INTERNAL;
        }
        // ⚠️ **不再打印 `rtt=`** —— 这里原先打的是 `info.rtt_ms`，而那个字段
        //    nat_traverse **从不写入**（恒 0，判据见 `channel.h` 的同名字段注释）。
        //    打一个恒为 0 的假读数比不打更坏：它会被当成"延迟真的只有 0 毫秒"。
        //    真实 RTT 在 ENet 控制流上，由 `catcher_get_stats` 经
        //    `LiGetEstimatedRttInfo()` 取 —— 而**此刻**它还没建起来（ENet peer
        //    在 LiStartConnection 之后才连），所以这一行本来也取不到。
        CAT_LOG_INFO("通道就绪：session=%s conv_id=0x%08x 模式=%s",
                     info.session_id, info.conv_id, info.connection_mode);
        s->sessionId = info.session_id;

        // 记下"我们现在配着哪台"（`catcher_get_coordinator_state` 读它，
        // `catcher_release_machine` 用它发 pairing_release）。
        // ⚠️ `session_id` 是协调器给这一场会话的 id，**不是** pairing id —— 但在
        //    `handlePairingRelease` 那条路上服务端根本不读它（见 release_machine），
        //    所以拿它当诊断值是对的，别据此推断配对关系。
        snprintf(c->pairing_id, sizeof(c->pairing_id), "%s", info.session_id);
        c->paired = 1;
        if (target[0] != '\0') {
            snprintf(c->machine_id, sizeof(c->machine_id), "%s", target.c_str());
        }

        // ── ⑦ stream：KCP over ICE，供 RTSP 复用 ──
        nt_stream_config_t stCfg;
        memset(&stCfg, 0, sizeof(stCfg));
        stCfg.channel = s->channel;
        stCfg.conv_id = info.conv_id;
        stCfg.session_id = info.session_id;
        stCfg.total_timeout_ms = 10000;

        s->stream = nt_stream_create(&stCfg);
        if (s->stream == nullptr) {
            CAT_LOG_ERROR("nt_stream_create 返回 NULL");
            return CATCHER_ERR_INTERNAL;
        }

        rtsp_udp_context_t* rtspCtx = nt_stream_get_rtsp_ctx(s->stream);
        if (rtspCtx == nullptr) {
            CAT_LOG_ERROR("取 RTSP context 失败");
            return CATCHER_ERR_INTERNAL;
        }

        // ── ⑧ 把跨网上下文注入 mcc ──
        LiSetRtspOverUdpContext(rtspCtx);

        // 🔴 "rtspudp://" 是 mcc 侧识别跨网模式的**唯一开关**（SPEC §6.6）。
        //    它被封装在库内部，不暴露给宿主 —— 这正是本函数存在于库里的原因。
        static char kRtspUdpUrl[]    = "rtspudp://";
        static char kHostAddress[]   = "0.0.0.0";
        static char kSiAppVersion[]  = "7.1.431.-1";
        static char kSiGfeVersion[]  = "3.23.0.74";

        SERVER_INFORMATION hostInfo;
        memset(&hostInfo, 0, sizeof(hostInfo));
        hostInfo.address = kHostAddress;
        hostInfo.serverInfoAppVersion = kSiAppVersion;
        hostInfo.serverInfoGfeVersion = kSiGfeVersion;
        hostInfo.serverCodecModeSupport = SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10 |
                                          SCM_AV1_MAIN8 | SCM_AV1_MAIN10;
        hostInfo.rtspSessionUrl = kRtspUdpUrl;

        STREAM_CONFIGURATION streamCfg;
        memset(&streamCfg, 0, sizeof(streamCfg));
        streamCfg.streamingRemotely = STREAM_CFG_REMOTE;
        streamCfg.packetSize = 1024;
        // 音频布局由宿主配置（`catcher_config_t.audio_channels`，`catcher_create`
        // 已把它规整成 2 或 6）⇒ 这里做一次映射。它写进 SDP 的音频配置，
        // **pitcher 会照着它协商 opus 的声道/流/耦合流数**；
        // 实际解出来的声道数以 mcc 在 `arInit` 递过来的
        // `OPUS_MULTISTREAM_CONFIGURATION` 为准（audio_decode.cpp），
        // 也就是 `catcher_pcm_t.channels` 给的那个。
        streamCfg.audioConfiguration = (c->audio_channels == 6)
                                           ? AUDIO_CONFIGURATION_51_SURROUND
                                           : AUDIO_CONFIGURATION_STEREO;
        streamCfg.width = c->width > 0 ? c->width : 1920;
        streamCfg.height = c->height > 0 ? c->height : 1080;
        streamCfg.fps = c->fps > 0 ? c->fps : 60;
        streamCfg.bitrate = c->bitrate_kbps > 0 ? c->bitrate_kbps : 10000;

        // 🔴 `supportedVideoFormats` **必须显式给**。漏了它，它就保持上面 memset 的 0，
        //    而 mcc 的 DESCRIBE 协商（`RtspConnection.c`）是三分支：
        //      AV1  ← 要求 (supported & MASK_AV1) && SDP 里有 "AV1/90000"
        //      H265 ← 要求 (supported & MASK_H265) && SDP 里有 "sprop-parameter-sets=AAAAAU"
        //      H264 ← 兜底
        //    两项都判 0 ⇒ **无条件落到 H.264**。后果不是"画质差一点"，是
        //    **RFI（参考帧失效）被永久关掉**：
        //      · H.264 的 RFI 位是 `CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC`，
        //        而 mcc 里**没有任何解码器会声明它**（上游 moonlight-qt 的 cuda/d3d11va/
        //        dxva2/vdpau/plvk 也只声明 HEVC 与 AV1 两位）；
        //      · ⇒ `isReferenceFrameInvalidationSupportedByDecoder()` 恒 false
        //        （`Misc.c`）⇒ `ControlStream.c` 的 `queueFrameInvalidationTuple`
        //        走 `else` 分支，**每次判定丢帧都 `LiRequestIdrFrame()`**。
        //    也就是说：丢一个包 = 重发一个**整帧关键帧**（实测 ~14–18 kB），
        //    而不是补一小段参考帧。于是丢包越多 → 关键帧越多 → 码率越高 → 丢得更多。
        //    **LOCAL 档看不出**（丢包≈0，几乎不触发）；**跨网/转发档一丢包就雪崩**。
        //    2026-10-08 实测：同一会话 pitcher 编码 1026 帧，catcher 只交付 19 帧（1.9%）。
        //
        //    ⚠️ 上游 moonlight-qt 是靠 `session.cpp` 的 `m_SupportedVideoFormats`
        //       （按解码器探测结果排序后 `front()`）填这个字段的。本 SDK **不做探测**
        //       （见 `video_decode.cpp` 文件头「测试帧」段：假的测试向量比不探测更坏），
        //       所以这里给一份**保守的固定表**，取值依据：
        //         · 只给 **8 位 profile** —— 解码器只交付 NV12 CPU 平面 / D3D11 的 NV12
        //           纹理（`CATCHER_FMT_NV12_CPU` / `CATCHER_FMT_D3D11_TEX`），
        //           没有 HDR/10 位通路。声明 10 位只会让宿主收到它处理不了的 P010。
        //         · **HEVC 优先、H.264 兜底** —— HEVC 能拿到 RFI；H.264 保留在表里，
        //           宿主不支持 HEVC（或 pitcher 的 `active_hevc_mode == 1`）时协商自然回落。
        //         · **不给 AV1** —— 三者里 AV1 硬解最不普遍，而本 SDK 没有探测手段，
        //           误选到它只会掉进 dav1d 软解。等补上探测再开。
        //
        //    判据（改完必须能在日志里核到）：
        //      ① catcher 的 `dr_setup` 那行 `视频流：…，格式 0x…` 从 **0x1**(H.264)
        //         变成 **0x100**(H.265)；
        //      ② catcher 日志里 **不再出现** `mcc: Reference frame invalidation is not
        //         supported by this host`（那是 `RtspConnection.c` 的 RFI 判定行）；
        //      ③ pitcher 日志里 `IDX_REQUEST_IDR_FRAME` 不再刷屏。
        //    ⚠️ 前置条件：**pitcher 侧必须是 NVENC**。全项目只有 `video.cpp` 里
        //      nvenc 那个 encoder 声明了 `REF_FRAMES_INVALIDATION`；AMF / QuickSync /
        //      软件编码器都不发 SDP 里那行 `a=x-nv-video[0].refPicInvalidation:1`，
        //      此时 ① 仍会变、② 却依旧成立 —— 那是**主机能力问题，不是本项的 bug**。
        streamCfg.supportedVideoFormats = VIDEO_FORMAT_H265 | VIDEO_FORMAT_H264;

        // 输入加密密钥：mcc 用它加密回传的键鼠数据。跨网模式下协商出的密钥
        // 经 SDP ANNOUNCE 内联传递（SPEC §12.3）。
        streamCfg.encryptionFlags = ENCFLG_ALL;
        RAND_bytes(reinterpret_cast<unsigned char*>(streamCfg.remoteInputAesKey),
                   sizeof(streamCfg.remoteInputAesKey));
        RAND_bytes(reinterpret_cast<unsigned char*>(streamCfg.remoteInputAesIv), 4);

        // 跨网 ICE 连接指针：Phase 1 的视频连接此刻已有效；
        // audio/control 会在下面的 on_rtsp_handshake_done 里补上。
        LiSetCrossNetworkIceConns(nt_channel_get_video_conn(s->channel),
                                  nt_channel_get_audio_conn(s->channel),
                                  nt_channel_get_control_conn(s->channel));

        // ── ⑨ 拉起来 ──
        g_current = s;
        s->decoder = new (std::nothrow) VideoDecoder();
        if (s->decoder == nullptr) {
            return CATCHER_ERR_INTERNAL;
        }
#ifdef __ANDROID__
        // client 上的 Surface 跨 stop/start 保留；这里给 decoder 再拿一份引用。
        // 不能释放/清空 pending —— 否则第二次 start 没有输出目标。
        {
            std::lock_guard<std::mutex> lk(g_android_surface_mutex);
            if (c->android_pending_surface != nullptr) {
                auto* window = static_cast<ANativeWindow*>(c->android_pending_surface);
                const int surfaceRc = s->decoder->setSurface(window);
                if (surfaceRc != CATCHER_OK) {
                    CAT_LOG_ERROR("转交 Surface 给解码器失败（%d）", surfaceRc);
                }
            }
        }
#endif
        audio_set_owner(c);
        /* 🔴 2026-10-29（SB-12）：这里原来是 `s->phase2Ok = true;`（**握手之前**就置真），
         * 于是"Phase 2 从来没跑"与"Phase 2 成功"在下面对 `err` 的判定里长得一模一样。
         * 现在改成"默认未成功、由 `on_rtsp_handshake_done` 置真"：
         * 回调没被调起来（握手异常）/ `report_rtsp_done` 失败，都会如实落成 false。 */
        s->phase2Ok = false;
        LiSetRtspDoneCallback(on_rtsp_handshake_done, s->channel);

        CONNECTION_LISTENER_CALLBACKS connCbs = make_conn_callbacks();
        DECODER_RENDERER_CALLBACKS videoCbs;
        LiInitializeVideoCallbacks(&videoCbs);
        videoCbs.setup = dr_setup;
        videoCbs.cleanup = dr_cleanup;
        videoCbs.capabilities = dr_get_capabilities();

        // 🔴 **不能同时给 `CAPABILITY_PULL_RENDERER` 和 `submitDecodeUnit`。**
        //    这是 mcc 的硬约束，写在 `Connection.c` 的 `LiStartConnection`
        //    最前面两条校验里，违反时直接 `err = -1` 返回 —— **发生在任何阶段
        //    日志之前**，所以症状是"LiStartConnection 失败：-1，且一条 stage
        //    日志都没有"。2026-09-30 实跑就是这么踩到的。
        //    本库的解码器**始终**报告拉模型（帧由我们自己的解码线程拉），
        //    所以 `submitDecodeUnit` 置空是唯一正确的组合；
        //    这里不保留 push 分支 —— 一条从不执行的兜底路径会让
        //    "主路径其实没生效"变成看不见的事（docs/教训集.md §3.7）。
        videoCbs.submitDecodeUnit = nullptr;
        if (!(videoCbs.capabilities & CAPABILITY_PULL_RENDERER)) {
            CAT_LOG_ERROR("解码器没有报告拉模型能力 —— 本库的解码线程依赖它，拒绝启动");
            return CATCHER_ERR_INTERNAL;
        }

        AUDIO_RENDERER_CALLBACKS audioCbs;
        audio_fill_callbacks(&audioCbs);

        CAT_LOG_INFO("启动 mcc 连接（RTSP over UDP / KCP）…");
        int err = LiStartConnection(&hostInfo, &streamCfg, &connCbs,
                                    &videoCbs, &audioCbs,
                                    nullptr, 0, nullptr, 0);
        s->liStarted = true;

        // 立刻摘掉：这个回调只在握手里需要一次。
        LiSetRtspDoneCallback(nullptr, nullptr);

        if (err != 0) {
            if (!s->phase2Ok) {
                CAT_LOG_ERROR("Phase 2（audio/control 通道）失败");
            }
            CAT_LOG_ERROR("LiStartConnection 失败：%d", err);
            return CATCHER_ERR_INTERNAL;
        }

        // ── ⑩ 串流期轮询线程（最后一步：到这里会话真的起来了）──
        // 它的判据与理由见 `poller_loop` 上面那段；`teardown` 负责停它。
        s->last_signaling_connected =
            (c->sig != nullptr && nt_signaling_is_connected(c->sig)) ? 1 : 0;
        s->poller_stop.store(false);
        s->poller = std::thread(poller_loop, s);
        return CATCHER_OK;
    }();

    if (rc != CATCHER_OK) {
        // 🔴 顺序同 teardown：先停 mcc（它唤醒解码线程），再拆通道。
        if (s->liStarted) {
            LiStopConnection();
            s->liStarted = false;
        }
        LiSetRtspDoneCallback(nullptr, nullptr);
        LiSetRtspOverUdpContext(nullptr);
        // start 失败 ⇒ 通道状态未知，**拆掉**（keep_channel=false）：
        // 留着它只会让下一次失败得更晚。信令与心跳不动（它们是客户端级的）。
        teardown(s, /*keep_channel=*/false);
        // 取消优先于失败成因：`nt_channel_abort()` 可能让后续的 stream / RTSP
        // 步骤以 INTERNAL 之类的面目返回，而用户真正做的是"退出"。
        if (start_ctl_cancel_requested(c)) {
            rc = CATCHER_ERR_CANCELED;
        }
        start_ctl_end(c);
        delete s;
        g_sessionActive.store(false);
        return rc;
    }

    // 成功：从这里起 `catcher_cancel_start()` 不再指向这条会话
    // （之后再想停就只能走 `catcher_stop()`）。
    start_ctl_end(c);
    CAT_LOG_INFO("跨网会话已建立");
    return CATCHER_OK;
}

// ── 取消启动 ────────────────────────────────────────────────────────────────
// 实现在本文件（与 start/stop 同一理由：要碰 `catcher_session` / 通道）。
// 语义见 `catcher.h`：只对**在飞**的 start 有效；它不释放任何对象 —— 释放仍由
// start 线程的失败收尾（teardown）做，这正是 T-03 / A5 那条顺序。
extern "C" int catcher_cancel_start_impl(catcher_client* c);

int catcher_cancel_start_impl(catcher_client* c)
{
    std::lock_guard<std::mutex> lk(g_start.mutex);

    if (!g_start.in_flight || g_start.client != c) {
        return CATCHER_ERR_NOT_STARTED;
    }

    g_start.cancel_requested = true;
    if (g_start.channel != nullptr) {
        // 叫醒停在 `nt_channel_wait_connection(…, 默认 350 s)`（以及另外 4 个长调用）
        // 上的 start 线程。abort 不阻塞，持锁调用是安全的：teardown 要靠同一把锁
        // 才能摘指针，因此它不可能在 abort 用完之后、拿到锁之前把通道 free 掉。
        nt_channel_abort(g_start.channel);
    }
    return CATCHER_OK;
}

// ── 断开 ────────────────────────────────────────────────────────────────────
extern "C" int catcher_stop_impl(catcher_client* c);

int catcher_stop_impl(catcher_client* c)
{
    catcher_session* s = c->sess;
    if (s == nullptr) {
        return CATCHER_OK;
    }

    // 🔴 异常终止的会话**不保留通道**（2026-11-02）：conn_dead 已置位 ⇒ 三条 ICE
    //    （至少控制流）已死，`session_resume` 复用的是死 ICE，留着通道只会让
    //    下一次 start 必败（复用 → resume → 死连接上握手 → 失败，循环）。
    //    拆掉后 `ensure_channel` 走全量重建（配对仍保留，不重复配对）。
    //    正常 stop（用户主动/协调器要求）conn_dead == 0 ⇒ 维持既有语义
    //    （通道保留、下次秒开）。
    const bool keep_channel = (c->conn_dead == 0);
    if (!keep_channel) {
        CAT_LOG_INFO("会话异常终止 —— 通道一并拆掉（死 ICE 无法 session_resume，"
                     "下次 start 全量重建；配对保留）");
    }

    // 🔴 **先告诉协调器"这一场结束了"**（2026-10-19 新增）。它只清 `InSession`
    //    并通知对端停流，**保留配对与 ICE 通道**（`coordinator/signaling.go` 的
    //    `handleSessionStop`）⇒ 下一次 start 走 `session_resume` 秒开。
    //    顺序与 moonlight-qt 一致：session_stop → 拆流 → LiStopConnection
    //    （那边专门把这一步提到 LiStopConnection **之前**，否则会被拖慢数秒）。
    //    ⚠️ 发失败只记日志：会话该停还是要停，不能因为一条通知发不出去就卡住。
    if (s->channel != nullptr) {
        if (nt_channel_send_session_stop(s->channel, "session_stop") != NT_OK) {
            CAT_LOG_WARN("session_stop 通知发送失败（不影响本地收尾）");
        }
    }

    // 🔴 **先停我们自己的解码线程，再停 mcc。**
    //    mcc 的 `stopVideoDepacketizer()` 会**销毁**解码单元队列的互斥量，而本库的
    //    解码线程正阻塞在 `LiWaitForNextVideoFrame()` 上 —— 它不在 mcc 的 join
    //    名单里（我们是 `CAPABILITY_PULL_RENDERER`，mcc 认为消费者归宿主）。
    //    Android 的 bionic FORTIFY 会在"锁已销毁的互斥量"时直接 abort
    //    （实测：`pthread_mutex_lock called on a destroyed mutex`，
    //    栈 = LiWaitForNextVideoFrame → LbqWaitForQueueElement）。
    //    `VideoDecoder::stop()` 自己会 `LiWakeWaitForVideoFrame()` 再 join，
    //    **不需要** `LiStopConnection` 来叫醒它。Windows 上同样的顺序只是侥幸
    //    （SRWLOCK 销毁是空操作），Android 上会稳定崩。
    if (s->decoder != nullptr) {
        s->decoder->stop();
    }

    if (s->liStarted) {
        LiStopConnection();
        s->liStarted = false;
    }
    LiSetRtspDoneCallback(nullptr, nullptr);
    LiSetRtspOverUdpContext(nullptr);

    teardown(s, keep_channel);
    delete s;
    g_sessionActive.store(false);
    return CATCHER_OK;
}

// ── 机器列表 / 协调器状态 / 归还（2026-10-19）────────────────────────────────
// 实现在本文件（与 start/stop 同一理由：要碰 `catcher_client` 的协调器面状态）。
// 公开契约见 catcher.h —— 那里是单一出处，这里只写实现上非看不可的部分。

extern "C" void catcher_destroy_coordinator_impl(catcher_client* c);

void catcher_destroy_coordinator_impl(catcher_client* c)
{
    if (c == nullptr) {
        return;
    }
    destroy_coordinator(c);
}

extern "C" int catcher_list_machines_impl(catcher_client* c, catcher_machine_entry_t* out,
                                          uint32_t max_entries, uint32_t* out_count,
                                          uint32_t timeout_ms);

int catcher_list_machines_impl(catcher_client* c, catcher_machine_entry_t* out,
                               uint32_t max_entries, uint32_t* out_count, uint32_t timeout_ms)
{
    if (c == nullptr || out == nullptr || out_count == nullptr || max_entries == 0) {
        return CATCHER_ERR_INVALID_ARG;
    }
    // 会话进行中一律拒：信令连接正被会话路径用着（单读者，见 catcher.h）。
    if (c->started) {
        return CATCHER_ERR_BUSY;
    }
    // 与 start 互斥。**try_lock**：拿不到就立刻拒，不排队（start 最长持锁 350 s）。
    std::unique_lock<std::mutex> io(g_io_mutex, std::try_to_lock);
    if (!io.owns_lock()) {
        return CATCHER_ERR_BUSY;
    }
    return list_machines_inner(c, out, max_entries, out_count, timeout_ms);
}

extern "C" int catcher_get_coordinator_state_impl(catcher_client* c,
                                                  catcher_coordinator_info_t* out);

int catcher_get_coordinator_state_impl(catcher_client* c, catcher_coordinator_info_t* out)
{
    if (c == nullptr || out == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (out->size < sizeof(catcher_coordinator_info_t)) {
        return CATCHER_ERR_INVALID_ARG;   // 同其它入口：不满足就一个字段都不写
    }
    // **本地读，不发报文** —— 所以不需要 g_io_mutex，也不会 BUSY。
    // `live` 的语义：我们手上这份是"最近一次真实往返的结果"，还是仅仅"建过连接"。
    out->size      = sizeof(catcher_coordinator_info_t);
    out->live      = (c->sig != nullptr) ? 1 : 0;
    out->connected = (c->sig != nullptr && nt_signaling_is_connected(c->sig)) ? 1 : 0;
    out->paired    = c->paired;
    snprintf(out->machine_id, sizeof(out->machine_id), "%s", c->paired ? c->machine_id : "");
    snprintf(out->pairing_id, sizeof(out->pairing_id), "%s", c->pairing_id);
    return CATCHER_OK;
}

extern "C" int catcher_release_machine_impl(catcher_client* c);

int catcher_release_machine_impl(catcher_client* c)
{
    if (c == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    // 串流中拒绝：让协调器替你强拆会话是能跑通的（它会 force-clear），
    // 但那会在两端日志里留下"强行清理"的痕迹，且用户态是"画面突然没了"。
    if (c->started) {
        return CATCHER_ERR_ALREADY_STARTED;
    }
    if (c->sig == nullptr) {
        return CATCHER_ERR_NOT_STARTED;   // 从没建过协调器连接
    }

    std::unique_lock<std::mutex> io(g_io_mutex, std::try_to_lock);
    if (!io.owns_lock()) {
        return CATCHER_ERR_BUSY;
    }
    if (!c->paired) {
        return CATCHER_OK;   // 幂等：没有配对 = 无事可做
    }

    // ⚠️ 协调器的 `handlePairingRelease` **不读**消息里的 PairingID（它用的是连接上
    //    的服务端状态），所以这里传什么都放得掉；但日志与诊断仍应给**协调器认定的
    //    那个 id** —— 拿不到时（列表查询不返回 pairing id）给空串，那正是"未知"。
    CAT_LOG_INFO("归还机器 %s（pairing=%s）", c->machine_id,
                 c->pairing_id[0] != '\0' ? c->pairing_id : "(未知)");
    nt_signaling_send_pairing_release(c->sig, c->pairing_id);
    c->paired = 0;
    c->pairing_id[0] = '\0';
    c->machine_id[0] = '\0';
    return CATCHER_OK;
}

// ── 解码路径查询 ────────────────────────────────────────────────────────────
// 实现在本文件（不在 catcher_api.cpp）是因为 `catcher_session` 的定义只在这里 ——
// 其余 C ABI 一律在 catcher_api.cpp，这里是有理由的例外。
int catcher_get_video_info(catcher_client_t* c, catcher_video_info_t* out)
{
    if (c == nullptr || out == nullptr) {
        return CATCHER_ERR_INVALID_ARG;
    }
    if (out->size < sizeof(catcher_video_info_t)) {
        return CATCHER_ERR_INVALID_ARG;   // 同其它入口：不满足就**一个字段都不写**
    }

    out->size = sizeof(catcher_video_info_t);
    // 默认 0 = 尚不可用（未 start / 解码器还没建），见 catcher.h 的口径。
    out->hardware_decode = 0;

    // `c->sess` 在 catcher_start_impl 里赋值、在这里读；两者之间宿主拿不到句柄
    // 之外的并发入口（单实例 + 调用方串行），所以不需要额外同步。
    catcher_session* s = c->sess;
    if (s != nullptr && s->decoder != nullptr) {
        // 0 = 未 start / Android API < 28 无法判定；1 = 硬解；2 = 软解。
        out->hardware_decode = s->decoder->hardwareDecodeState();
    }
    return CATCHER_OK;
}
