/*
 * catcher.h — libcatcher 的对外 C ABI（Windows x64 / Android / macOS arm64）
 *
 * 定位：客户端库，**只出帧 + 回调**。协议栈、解码、输入回传都在库内；
 *       渲染与音频播放**不属于库**，由宿主自行实现（本仓提供一个参考实现，
 *       在 catcher/samples/ 下，不编进 catcher.dll）。
 *
 * 设计约束（SPEC §6.1 / §6.2）：
 *   1. C ABI 一旦发布就难改 ⇒ 所有参数字结构体首字段必须是 `uint32_t size`；
 *   2. 所有导出符号必须是 `catcher_*` 前缀；
 *   3. 所有错误码统一为「0 = 成功，负值 = 失败」，不混入"返回字节数"这类语义；
 *   4. 回调**不得**在回调返回后持有 planes[] 指针；如需保留请自行拷贝或 add_ref。
 *   5. 回调跑在**库自己的线程**上（视频那条是**解码线程**）⇒ 回调里**不得**做慢活。
 *      这不是性能建议，是正确性契约 —— 违约的后果是顶爆 mcc 的接收队列，
 *      症状看起来像网络问题。展开与判据见下面 `catcher_video_cb` 上面的那一段。
 */
#ifndef CATCHER_H
#define CATCHER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── 导出控制 ─────────────────────────────────────────────────────────────
 * 静态使用时 CATCHER_API 展开为空；共享构建（CATCHER_SHARED）下只有带
 * CATCHER_API 的符号会进导出表 —— 与 nat_traverse 的 NT_API 同一套做法
 * （见 SPEC §7.2 #9）。判据：`dumpbin /exports catcher.dll` 的结果与
 * 头文件里 CATCHER_API 的声明数 1:1（验收项 A6）。
 */
#if defined(_WIN32) && defined(CATCHER_SHARED)
# ifdef CATCHER_BUILD
# define CATCHER_API __declspec(dllexport)
# else
# define CATCHER_API __declspec(dllimport)
# endif
#elif defined(CATCHER_SHARED)
/* ELF/Mach-O（Android/Linux）：显式标出 C ABI 的导出符号。
 * 构建加 -fvisibility=hidden 后，只有带本属性的声明会进动态符号表，
 * 与 Windows 的 dllexport 同一套「导出集 = 头文件里的 CATCHER_API」判据。 */
# define CATCHER_API __attribute__((visibility("default")))
#else
# define CATCHER_API
#endif

/* ABI 版本：宿主应在 catcher_create() 之前核对 catcher_version() 的返回值。 */
#define CATCHER_ABI_VERSION 1u

typedef struct catcher_client catcher_client_t;   /* opaque */

/* ── 错误码 ─────────────────────────────────────────────────────────────
 * 统一约定：0 = 成功，负值 = 失败。不要在这里混入"返回字节数"这类语义
 * （那正是 nat_traverse 在 P1 之前踩过的坑，见 SPEC §7.2 #1）。
 */
enum {
    CATCHER_OK                      = 0,
    CATCHER_ERR_INVALID_ARG         = -1,
    CATCHER_ERR_ALREADY_STARTED     = -2,
    CATCHER_ERR_NOT_STARTED         = -3,
    CATCHER_ERR_NO_DECODER          = -4,   /* 没有可用的硬件/软件解码器 */
    CATCHER_ERR_COORDINATOR         = -5,   /* 信令/协调器不可用 */
    CATCHER_ERR_HOST_NOT_FOUND      = -6,   /* 目标主机不在协调器的机器列表里 */
    CATCHER_ERR_TIMEOUT             = -7,
    CATCHER_ERR_UNSUPPORTED         = -8,   /* 该能力本轮未实现（如 mDNS 发现） */
    CATCHER_ERR_INTERNAL            = -9,
    CATCHER_ERR_CANCELED            = -10,  /* catcher_start 被 catcher_cancel_start 取消 */
    CATCHER_ERR_BUSY                = -11,  /* 信令正被占用（会话在跑 / start 在飞）—— 见 catcher_list_machines */
    CATCHER_ERR_NO_MACHINE          = -12,  /* 协调器没有可用的机器（或列表里没有你点名的那台）*/
    CATCHER_ERR_MACHINE_NOT_READY   = -13,  /* 平台模式：机器没开起来（acquire 失败/超预算）*/
    CATCHER_ERR_STREAM_DEAD         = -14,  /* 会话异常终止（对端断开/数据面死亡）。
                                               会话对象还在（等宿主 catcher_stop 收尾），
                                               但 mcc 连接已死：`catcher_send_*` 一律快速失败，
                                               不再把包塞进死的发送队列。
                                               宿主收到 CATCHER_EV_DISCONNECTED 后照常
                                               catcher_stop → （可选）catcher_start 重连。 */
};

/* ── 视频帧格式 ─────────────────────────────────────────────────────────
 * 优先 GPU 句柄，避免 CPU 往返（SPEC §6.1）。
 */
enum {
    CATCHER_FMT_NV12_CPU   = 1,   /* planes[0..1] 是 CPU 指针 */
    CATCHER_FMT_D3D11_TEX  = 2,   /* gpu_handle = ID3D11Texture2D*（NV12） */
    CATCHER_FMT_AVFRAME    = 3,   /* gpu/cpu 混合，交由调用方 ffmpeg 处理 */
    /* macOS VideoToolbox 硬解（2026-12-25）：
     *   gpu_handle = CVPixelBufferRef（NV12 双平面 8bit），gpu_device/gpu_context = NULL，
     *   planes[0..1] 不填；width/height、pts_us、add_ref/release 与其它格式同义。
     * 只承诺 kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange（420v）与
     * ...FullRange（420f）；其它像素格式由实现回退到 NV12_CPU，不伪造本格式。
     * ⚠️ CVPixelBufferRef 只在回调内有效；要跨回调保留必须调 add_ref()（CFRetain 包装），
     *    随后用 release()（CFRelease 包装）释放；add_ref 成功返回 0。
     * ⚠️ 与 D3D11 纹理一样，保留只保证对象活着、不保证内容不被复用；不要攒帧。 */
    CATCHER_FMT_CVPIXELBUFFER = 4,
};

/* ── 配置 ───────────────────────────────────────────────────────────────
 * `size` 必须是 sizeof(catcher_config_t)。库在读取任何字段之前先校验它；
 * 不满足则返回 CATCHER_ERR_INVALID_ARG 且**一个字段都不读**。
 *
 * 🔴 **这里的每一个字段都有真实的读取方。** 2026-10-08 清掉了一批
 *    "声明了却从不被读"的字段（设了不报错、也不生效）—— 那与"写-only 字段"
 *    是同一类缺陷：它让宿主以为某项配置生效了。处置是**接线，或者删掉**，
 *    不是留在头文件里当装饰。判据：对每个字段，
 *    `grep -rn "<内部字段名>" catcher/sdk/src/` 必须命中"拷贝点 + 读取方"两处。
 *
 *    本轮删掉了两个（连同判据一并记在这里，免得下次有人想加回来）：
 *      · `config_file` —— 配置文件由**宿主**（catcher-demo）解析后经本结构体传入，
 *        库侧没有任何读取点。留着它 = 同一批配置有两个来源。
 *      · `audio_sample_rate` —— **够不着**：Moonlight 的 opus 配置在 mcc 的 `arInit`
 *        里协商（`OPUS_MULTISTREAM_CONFIGURATION`），`STREAM_CONFIGURATION` 里
 *        **根本没有采样率字段**（全协议恒 48 kHz）。硬填一个值只会制造一个
 *        与真实解码输出不符的假读数。
 *
 *    🔴 **但它们的位置留成了占位，没有真的拿掉 —— 这一条比"保持干净"重要。**
 *       `size` 那道校验只拒绝**更小**的结构体；从中间删字段会让后面所有字段
 *       整体前移，而用旧头文件编的宿主传进来的 `size` 反而**更大**，于是被放行，
 *       库从错位的偏移上读到一个野指针（`log_file` 会正好压在旧的
 *       `audio_channels`+`audio_sample_rate` 那 8 个字节上）。
 *       ⇒ **删除公开 ABI 结构体的中间字段时，必须留占位保布局**（或升 ABI 版本）。
 *       留占位还有个额外好处：旧宿主设的那两个值**本来就不生效**，现在依然不生效，
 *       行为一字不差。 */
typedef struct {
    uint32_t    size;

    /* 占位（原 `config_file`）。**不是配置项，值被忽略** —— 见上面的说明。 */
    const void* _reserved_config_file;

    const char* coordinator_url;   /* 必填（跨网模式）。NULL 或无此键 ⇒ 本轮无法建连 */
    /* 目标主机的 machine_id。**可以不给**（NULL 或空串 = 交给协调器分配）：
     *   · 非平台协调器（GC）：`request_session` 带空 target ⇒ 它随机挑一台空闲机；
     *     想自己挑就先 `catcher_list_machines()` 拿列表，再把选中的 id 填进来。
     *   · 平台协调器（LC）：**target 被忽略** —— 分配的唯一入口是平台 acquire，
     *     而 acquire 由 `catcher_list_machines()` 触发（见该函数的说明）。
     * ⚠️ 给了 id 时库**不会**先拉列表（那是 A1/A2 既有路径的行为保证）；
     *    只有在协调器回了"找不到"之后才可能去查一次，见 `catcher_start` 的说明。 */
    const char* host_id;
    const char* client_id;         /* NULL = 自动生成：
                                    *   Windows/Android：硬件指纹（与 pitcher 的 machine_id 同源，
                                    *     sha256("<system_uuid>|<board_serial>|<sorted macs>")[:32]）。
                                    *   macOS：优先 IOKit IOPlatformUUID → sha256[:32]；不可用时生成
                                    *     UUIDv4 并持久化到 ~/Library/Application Support/TerryStudio/
                                    *     catcher/client_id（0600）；读取失败则本进程随机并打 WARN。
                                    *     显式配置始终最优先。 */
    const char* stun_server;       /* NULL = 交给 nat_traverse 自己的默认值 */

    /* 🔴 下面这四个**会一路传到 pitcher 的编码器**：写进 SDP 的
     *    `x-nv-video[0].clientViewportWd/Ht`、`x-nv-video[0].maxFPS`、
     *    `x-nv-vqos[0].bw.maximumBitrateKbps`，pitcher 读它们决定实际编码参数。
     *    跨网档（转发/移动网带宽常只有几 Mbps）**必须靠它们压低**。
     *    ⚠️ SDP 实际下发的码率不是原值：`bitrate_kbps × 0.8`（20% 留给 FEC）`− 500`
     *       （给音频与控制流让路）。例：4000 ⇒ pitcher 侧 2700 kbps。
     *    ⚠️ 2026-10-08 之前这四个**是死的**（`catcher_create` 漏拷贝），已修。
     *       当时的现象：调用方设了也不生效，**无报错、无日志**，
     *       pitcher 日志里始终是 `1920x1080@60` / `Streaming bitrate is 7500000`。 */
    int32_t     width;             /* 0 = 1920 */
    int32_t     height;            /* 0 = 1080 */
    int32_t     fps;               /* 0 = 60 */
    int32_t     bitrate_kbps;      /* 0 = 10000 */

    /* 请求的音频声道数。写进 SDP 的音频配置，**pitcher 会照着它协商 opus**。
     *   0 或 2 = 立体声（`AUDIO_CONFIGURATION_STEREO`）
     *   6      = 5.1（`AUDIO_CONFIGURATION_51_SURROUND`）
     *   其它值 ⇒ 拒绝（`CATCHER_ERR_INVALID_ARG`），不静默取默认。
     * ⚠️ 这是**请求值**：实际解码输出的声道数以 mcc 在 `arInit` 里递过来的
     *    `OPUS_MULTISTREAM_CONFIGURATION` 为准，`catcher_pcm_t.channels` 给的是后者。 */
    int32_t     audio_channels;

    /* 占位（原 `audio_sample_rate`）。**不是配置项，值被忽略** —— 见上面的说明。 */
    int32_t     _reserved_audio_sample_rate;

    /* 日志级别：0（或负）= 默认 info；**2 = info / 3 = warning / 4 = error**。
     * 低于该级别的 `CAT_LOG_*` 不输出。
     * 🔴 **没有 1(debug)**：本库当前没有任何 debug 级的调用点，
     *    提供一个到不了的级别与"声明了却从不返回的错误码"是同一类缺陷。
     *    传 1 会被 `catcher_create` **拒绝**（`CATCHER_ERR_INVALID_ARG`），
     *    不是静默当成 info。库的日志走 stderr；给了 `log_file`
     *    时**同时**追加写该文件（不是重定向 —— stderr 仍然保留，它才是宿主
     *    实时排查的通道）。 */
    int32_t     log_level;
    /* NULL = 只走 stderr，不落盘。
     *
     * 🔴 **编码契约（2026-10-20）：UTF-8。** 路径含非 ASCII 时**必须**传 UTF-8 字节 ——
     *    本库用 `fopen`/`_wfopen` 开文件，而 `fopen` 的窄串走 CRT、按 **ACP** 解
     *    （本机 936/GBK），两者在中文目录下打架且**不报错**（要么打不开，要么落一个
     *    乱码名的文件）。
     *    ⇒ 从宽字符转一次：`WideCharToMultiByte(CP_UTF8, …)`；**不要**直接把
     *      `argv` 或 `GetModuleFileNameA` 的字节传进来（那是 ACP）。
     *    ⇒ 传了非法 UTF-8 时**不崩**：库往 stderr 打一条 `🔴` 并降级为"只走 stderr"。 */
    const char* log_file;

    /* 建连阶段的等待上限（毫秒）。0（或负）= 默认 **350000**（350 s）。
     *
     * 🔴 **为什么默认要 350 秒**：平台模式下协调器**刻意**在源 IP 对齐完成前
     *    不下发 `session_assigned`（`coordinator/signaling.go` 的
     *    `requestSessionViaAcquire`），而冷启一台关机机器实测 **128–130 秒**、
     *    平台终态上界 ≈315 s（`cold_boot_timeout` 300 s + 检查器 ≤15 s），
     *    协调器侧预算 330 s ⇒ 客户端取 350 s 兜底。
     *    ⚠️ 本库此前是 **60 s**，注释里论证的是"打洞正常是秒级" —— 那句对
     *    平台模式不成立：用户点「开机中」的条目**必然**在第 60 秒超时。
     *    真实的失败由协调器提前发 `error` 中断（`CATCHER_ERR_NO_MACHINE` /
     *    `_MACHINE_NOT_READY`），所以 350 s 只是兜底，不是常态等待。
     *
     * ⚠️ 代价：局域网下对端不可达时，用户从等 1 分钟变成等 5.8 分钟。
     *    ⇒ CI / 验收脚本、以及"只想快速失败"的宿主可以压到 60000。
     *    判据：`catcher/sdk/tests/` 里的用例一律用小值，**没有**一条真的等 350 s。 */
    int32_t     connection_timeout_ms;
} catcher_config_t;

/* ── 帧 ─────────────────────────────────────────────────────────────────
 * 调用方**不得**在回调返回后持有 planes[]；如需保留请自行拷贝/AddRef。
 * gpu_handle 的释放由库在回调返回后负责，除非调用方对 add_ref() 返回 0。
 */
typedef struct catcher_frame {
    uint32_t size;
    int32_t  format;               /* CATCHER_FMT_* */
    int32_t  width, height;
    uint64_t pts_us;

    void*    planes[4];            /* CPU 数据指针，或 NULL */
    uint32_t strides[4];           /* 每行字节数（CPU 格式） */

    void*    gpu_handle;           /* ID3D11Texture2D* / CVPixelBufferRef 等，或 NULL */
    void*    gpu_device;           /* ID3D11Device*，或 NULL（CVPixelBuffer 为 NULL） */
    void*    gpu_context;          /* ID3D11DeviceContext*，或 NULL（CVPixelBuffer 为 NULL） */
    /* 🔴 CATCHER_FMT_D3D11_TEX 下 gpu_handle 是**纹理数组**，不是单张纹理 ——
     * FFmpeg 的 D3D11VA 解码池默认用 Texture2DArray。取 NV12 的视图要
     *   CreateShaderResourceView(gpu_handle, &{format=NV12, ViewDimension=
     *   TEXTURE2DARRAY, Texture2DArray={MipSlice=0, FirstArraySlice=gpu_subresource,
     *   ArraySize=1}}, &srv)
     * 把它当单张纹理用，画面会**静默取到第 0 层**（或直接失败）。 */
    uint32_t gpu_subresource;      /* 纹理数组的切片序号；非纹理格式时为 0 */

    uint32_t _reserved0;           /* 保持 8 字节对齐 */

    /* 可选：调用方若想在回调返回后继续持有 gpu_handle，调用 add_ref()。
     * 返回 0 = 已增加引用（调用方随后必须调 release()）；非 0 = 本帧不支持保留。
     *
     * 🔴 **这两个指针现在总是非 NULL**（2026-10-10 接线前它们**恒为 NULL** —— 那时
     *    照着上面那句写的宿主会在第一次收到硬解帧时调一个空指针**直接崩**）。
     *    两条路径的实现不同，宿主**不需要判空**，只看返回值：
     *      · `CATCHER_FMT_D3D11_TEX` → 真的 AddRef/Release（纹理是 COM 对象），返回 0；
     *      · `CATCHER_FMT_CVPIXELBUFFER` → CFRetain/CFRelease 包装，返回 0；
     *      · `CATCHER_FMT_NV12_CPU`  → 返回**非 0**（CPU 平面出了回调就还回解码器，
     *        没有保留的余地 —— 要留只能自己拷贝）。
     *
     * ⚠️ **AddRef 只保住对象，保不住内容。** 硬解纹理属于**解码器的帧池**
     *    （池大小固定），回池之后解器会把下一帧写进同一张纹理 ⇒ 扣着它既可能看到
     *    错的内容，也会把池子抽干。⇒ **可以跨回调延后一拍呈现，但不要攒帧。**
     *    要长期持有就得像参考渲染器那样**拷进自己的纹理**。 */
    int      (*add_ref)(void* gpu_handle);
    void     (*release)(void* gpu_handle);
} catcher_frame_t;

/* ── 视频参数事件（Android P1）────────────────────────────────────────────
 * Android 没有帧回调（MediaCodec 直接写 Surface），所以分辨率/帧率不能像
 * Windows 那样从 `catcher_frame_t` 里读。`dr_setup` 在解码器启动成功后发一条
 * `CATCHER_EV_VIDEO_CONFIG`，宿主据此设置画面比例 / `Surface.setFrameRate`。
 *
 * 载荷只在回调内有效（与其它事件同一契约）。`fps` 是协商值；0 = 未知。
 */
typedef struct catcher_video_config {
    uint32_t size;              /* 必须 = sizeof(catcher_video_config_t) */
    int32_t  width;
    int32_t  height;
    int32_t  fps;
} catcher_video_config_t;

/* ── 音频 ───────────────────────────────────────────────────────────────
 * samples 指向交错 float32；仅在本回调内有效。
 */
typedef struct catcher_pcm {
    uint32_t       size;
    const float*   samples;
    uint32_t       frames;         /* 每声道采样数 */
    uint32_t       channels;
    uint32_t       sample_rate;
    uint64_t       pts_us;
} catcher_pcm_t;

/* ── 统计 ───────────────────────────────────────────────────────────────
 * 口径：全部为**自最近一次 catcher_start() 起的累计值**；抖动/延迟/码率为瞬时值。
 */
typedef struct catcher_stats {
    uint32_t size;

    uint64_t received_frames;      /* 收包层收到的帧 */
    uint64_t decoded_frames;
    uint64_t delivered_frames;     /* 已交回调的帧；Android = 已交 Surface 渲染的帧 */
    uint64_t network_dropped_frames;
    uint64_t delivered_pcm_frames; /* 已交回调的每声道采样数 */

    /* 控制流 RTT，来自 ENet（`LiGetEstimatedRttInfo`，`ControlStream.c`）。
     * 🔴 **0 = 尚不可用**，不是一个"0 毫秒"的读数：该 API 只在 ENet peer
     *    处于 CONNECTED 时才给值（未连接 / 上游不是 ENet 控制流时拿不到）。
     *    调用方据此判"可用与否"，不要拿 0 去做比较或告警。
     * ⚠️ 别去读 `nt_channel_info_t.rtt_ms` —— 那个字段本库**从不写入**
     *    （`grep -n "rtt_ms" nat_traverse/src/channel.c` 零命中，且 `nt_channel_t`
     *    是 calloc 出来的 ⇒ 恒 0）。已在 `nat_traverse/include/channel.h` 就地标注。 */
    uint32_t rtt_ms;
    uint32_t rtt_variance_ms;
    double   fps;                  /* 已交付帧率 */
    double   video_mbps;           /* 当前视频码率（不含 FEC 开销） */
    double   decode_time_ms;       /* 平均解码耗时 */
} catcher_stats_t;

/* ── 解码路径 ───────────────────────────────────────────────────────────
 * 回答"现在这一路是硬解还是软解"。**不放进 `catcher_stats_t`** —— 那是破坏性变更：
 * `catcher_get_stats` 是整结构体拷贝且要求 `out->size >= sizeof(catcher_stats_t)`，
 * 往里加字段会让**用旧头文件编的宿主**全部拿到 `CATCHER_ERR_INVALID_ARG`。
 * 本结构体走标准的"首字段 size + 将来只往后加"契约，是加法。
 *
 * 取值口径与 `catcher_stats_t.rtt_ms` 一致：**0 = 尚不可用**（还没 start，
 * 或者会话已建但解码器尚未创建），不是一个"软解"的读数。 */
typedef struct catcher_video_info {
    uint32_t size;              /* 必须 = sizeof(catcher_video_info_t) */
    int32_t  hardware_decode;   /* 0 = 尚不可用；1 = 硬件解码（D3D11VA）；2 = 软件解码 */
} catcher_video_info_t;

/* ── 串流参数 + 原始计数器（2026-11-16 新增）──────────────────────────────
 * 为什么需要它：`catcher_stats_t` 里的 `fps` / `video_mbps` / `decode_time_ms`
 * 的口径是**自最近一次 catcher_start() 起的累计平均**（不是瞬时值）。做
 * "实时串流质量"显示时要的是**时长窗口**的值，而窗口值只能由宿主自己差分 ——
 * 那就必须拿到**原始量**。本入口交出原始量：
 *
 *     Δvideo_bytes / Δt                → 窗口码率
 *     Δdecode_seconds / Δdecoded_frames → 窗口解码耗时
 *     （帧数与丢帧数继续从 `catcher_get_stats` 取，在那里已经是原始累计值。）
 *
 * 🔴 **为什么不把这些字段并进 `catcher_stats_t`**：`catcher_get_stats` 要求
 *    `out->size >= sizeof(catcher_stats_t)`，结构体一长，用旧头文件编的宿主
 *    全部拿到 `CATCHER_ERR_INVALID_ARG`。这是**新符号 + 新结构体**，纯加法。
 *
 * 线程安全：与 `catcher_get_stats` 同一条口径 —— 任意线程可调；内部字段由解码
 * 线程累加，读到"上一毫秒的值"是允许的，**不要**拿它做同步用途。
 */
typedef struct catcher_stream_stats {
    uint32_t size;             /* 必须 = sizeof(catcher_stream_stats_t) */

    /* `dr_setup` 协商出来的流参数。0 = 尚未协商（没 start 过 / 正在建连）。 */
    int32_t  width;
    int32_t  height;
    int32_t  fps;
    /* Limelight 协议的 `VIDEO_FORMAT_*`：0x1 = H.264、0x100 = HEVC（8 位）、…；
     * 0 = 未知。本 SDK 当前只协商 H.264 / HEVC。 */
    int32_t  video_format;

    /* 单调累加的原始量。口径与 `catcher_stats_t` 同源：
     *   · `video_bytes`    ↔ `received_frames`：每帧 `fullLength` 之和，**不含 FEC**；
     *   · `decode_seconds` ↔ `decoded_frames`：只算 FFmpeg 的 send/receive 两段，
     *     不含宿主的视频回调（否则这个数会随宿主做的事而变）。 */
    uint64_t video_bytes;
    double   decode_seconds;
} catcher_stream_stats_t;

/* ── 事件 ───────────────────────────────────────────────────────────────
 * 事件在库内部线程上触发；回调里**不得**再调用 catcher_* 的阻塞型 API
 * （三条回调**共同**的线程契约与理由写在下面 `catcher_event_cb` 上面那一段 —— 那里是单一出处）。
 */
typedef enum {
    CATCHER_EV_STAGE_STARTING   = 1,   /* data = const char* 阶段名 */
    CATCHER_EV_STAGE_FAILED     = 2,   /* data = const char* 失败描述 */
    CATCHER_EV_CONNECTED        = 3,   /* 已进入串流 */
    CATCHER_EV_DISCONNECTED     = 4,   /* data = const int* 错误码。-1 = mcc 控制流死亡
                                           （对端进程没了/网络断）；2 = 协调器报对端已断开；
                                           3 = 数据面死亡（三条 ICE 全死）。
                                           🔴 每种原因**只报一次**（库内锁存，不重复刷）。
                                           报出之后库内状态不变：会话对象还在、
                                           `c->started` 仍为 1 —— **收尾是宿主的活**：
                                           调 `catcher_stop()`（对已死的会话它很快）；
                                           想自行恢复就在之后对同一个 client 再调
                                           `catcher_start()`（demo 两路都有现成实现）。
                                           期间 `catcher_send_*` 返回 CATCHER_ERR_STREAM_DEAD。 */
    CATCHER_EV_DEGRADED         = 5,   /* 静默降级上报（SPEC §9.3） */

    /* ── 协调器面（2026-10-19 新增）──────────────────────────────────────
     * ⚠️ 与 `catcher_ui.h` 的事件号**不复用**：那边的透传段只镜像 1…5，
     *    本层自己的从 100 起。这里 6…9 是 libcatcher 自己的新段。 */
    CATCHER_EV_COORDINATOR_DOWN = 6,   /* 信令面断了。data = const int32_t*（NT_* 码）
                                        * 🔴 **不得据此拆流**：信令断了只说明收不到
                                        *    协调器通知，不说明用户走了（那是数据面的事，
                                        *    见 `nat_traverse/include/channel.h` 的头号契约）。
                                        *    库会自己重连（惰性：下一次调用时重连）。 */
    CATCHER_EV_COORDINATOR_UP   = 7,   /* 信令面恢复（重连成功后的第一次成功调用）。
                                        * ⚠️ 它是**轮询出来的状态迁移**，不是协调器推的
                                        *    事件 —— 别去协议里找它。 */
    CATCHER_EV_REMOTE_STOP      = 8,   /* 协调器要求停流（session_stop_notify）。
                                        * data = const char* 原因（可能为 NULL）。
                                        * **通道与配对保留** ⇒ 宿主可以立刻再 start。 */
    CATCHER_EV_MACHINE_SELECTED = 9,   /* 本次 start 选定的机器。
                                        * data = const catcher_machine_entry_t*
                                        * （`booting` / `eta_seconds` 就在这里 ⇒ 宿主
                                        *  能显示"正在开机，预计 N 秒"，不必再查一次列表）。
                                        * ⚠️ 指针只在回调内有效。
                                        * 只在**自动选机**时发（host_id 给了就不发 —— 那是
                                        * 宿主自己选的，它已经知道）。 */
    CATCHER_EV_VIDEO_CONFIG     = 10,  /* Android：协商出的视频参数。
                                        * data = const catcher_video_config_t*（仅回调内有效）。
                                        * 在解码器启动成功后、`CATCHER_EV_CONNECTED` 前后发出；
                                        * Windows 不发（那里从帧的 width/height 读）。 */
    CATCHER_EV_DECODER_ERROR    = 11,  /* Android：MediaCodec 无法恢复。
                                        * data = const char* 原因（仅回调内有效）。
                                        * 解码器会先在库内重建 codec（含重新提交 CSD + 请求 IDR）；
                                        * 只有连续重建失败才发本事件。发出后解码线程已停，
                                        * 库内会话仍活着 —— 宿主的恢复动作与
                                        * `CATCHER_EV_DISCONNECTED` 相同：stop 后再 start。
                                        * Windows 不发（软解失败另有 DEGRADED 路径）。 */
} catcher_event_kind_t;

typedef struct catcher_event {
    uint32_t size;
    int32_t  kind;                 /* CATCHER_EV_* */
    const void* data;              /* 语义见上方各 kind 的说明 */
} catcher_event_t;

/* ── 三个回调跑在哪条线程上：**这是契约，不是实现细节** ───────────────────
 * 🔴 **视频回调跑在库的解码线程上。** 从它被调用到它返回，解码循环就停在那里
 *    （调用链：`video_decode.cpp` 的 `deliver_frame` → `catcher_emit_video`，
 *     由 `LiWaitForNextVideoFrame` 那条解码线程调下来）。音频回调在 **mcc 的音频
 *    线程**上（`docs/P3-执行记录.md` 的线程模型表）；§9.1 那条缺陷就是"在它里面
 *    现开 WASAPI 设备"撞出来的（同样把 mcc 的队列顶爆，同样是自愈）。
 * ⇒ **回调里不要做慢活**：建设备/交换链、开音频设备、等锁、磁盘 IO、
 *    `catcher_*` 的阻塞型 API。"在回调里就地画"这种**最自然**的写法正好是错的。
 *    后果不是"慢"：mcc 的解码单元队列**上限只有 15 个**
 *    （`VideoDepacketizer.c` 的 `LbqInitializeLinkedBlockingQueue(&decodeUnitQueue, 15)`），
 *    满了就**整条清空 + 要一个 IDR** ⇒ 一次溢出丢 **16** 个解码单元
 *    （60 fps 下约 300 ms 画面）。症状是 `mcc: Video decode unit queue overflow`，
 *    **看起来像网络问题** —— 2026-10-09 修掉的那条缺陷就是这么来的（P4 §9 第 10 条）。
 * ✅ 正确做法：回调里只做**每帧常数级**的活（拷贝进自己的纹理，或直接 blit）；
 *    一次性初始化放到**别的线程**去，回调只判"好了没有"。参考实现见
 *    `catcher/ui/src/ui_render_d3d11.cpp`（交换链与着色器在后台线程建，
 *    建好之前的帧直接丢弃 —— 不阻塞、也不攒着）。
 */
typedef void (*catcher_event_cb)(catcher_client_t* c, const catcher_event_t* ev, void* user);
typedef void (*catcher_video_cb)(catcher_client_t* c, const catcher_frame_t* f, void* user);
typedef void (*catcher_audio_cb)(catcher_client_t* c, const catcher_pcm_t* p, void* user);

/* ── 生命周期 ───────────────────────────────────────────────────────────
 * catcher_create **零 I/O**：不建连、不开文件（日志文件除外）、不发任何报文；
 * 回调可在 create 之后、start 之前随时注册。
 * 协调器连接（信令 + 心跳）在**第一个动作**上懒建 —— `catcher_start()` 或
 * `catcher_list_machines()`，之后**跨会话保留**（见 `catcher_stop` 的说明）。
 *
 * ⚠️ `catcher_destroy` 因此**可能做网络 I/O**（发一条 `pairing_release` 再断开），
 *    耗时是"一次发送 + 一次关闭"，不含任何长等待。这是**有意的**：进程退出时
 *    把占着的机器还回去，否则要等协调器 30 秒心跳超时才回收。
 *
 * 🔴 **第一期只支持「每进程一个会话」**：第二个 client 的 `catcher_start()`
 *    会返回 `CATCHER_ERR_ALREADY_STARTED`（mcc 的连接监听回调不带用户数据，
 *    库内用进程级状态接的）。`catcher_cancel_start()` 的启动控制块同样按这个
 *    前提设计 —— **做多实例时要一起改的三处**写在 `session_cross.cpp` 的
 *    `start_control` 注释里（单一出处，这里不复述）。
 */
CATCHER_API int  catcher_create(const catcher_config_t* cfg, catcher_client_t** out);
CATCHER_API int  catcher_destroy(catcher_client_t* c);

/* Android：**没有帧回调** —— MediaCodec 直接解到宿主 Surface，本函数返回
 * `CATCHER_ERR_UNSUPPORTED`。不要注册一个永不回调的空槽（那会被误当成
 * 「接上就有帧」）；Windows 语义不变，仍可注册。 */
CATCHER_API int  catcher_set_video_cb(catcher_client_t* c, catcher_video_cb cb, void* user);
CATCHER_API int  catcher_set_audio_cb(catcher_client_t* c, catcher_audio_cb cb, void* user);
CATCHER_API int  catcher_set_event_cb(catcher_client_t* c, catcher_event_cb cb, void* user);

CATCHER_API int  catcher_start(catcher_client_t* c);
CATCHER_API int  catcher_stop(catcher_client_t* c);

/* 取消**正在进行的** `catcher_start()`：叫醒它，让它尽快返回
 * `CATCHER_ERR_CANCELED`。
 *
 * 为什么需要它：`catcher_start()` 可能停在等对端建连的那一步，上限 **60 秒**
 * （`session_cross.cpp` 的 `kWaitConnectionTimeoutMs`）。宿主退出时若只是在
 * 另一个线程里 join 那条 start 线程，会等满整个窗口 —— 用户看到的是
 * "按了退出，窗口冻结一分钟"。
 *
 * 线程契约：本函数**就是**给另一个线程在 `catcher_start()` 还没返回时调的，
 * 与那条 start 并发安全。它只"叫醒、不释放"：
 *   · 被取消的 `catcher_start()` 返回 `CATCHER_ERR_CANCELED`，**不留下会话**
 *     （通道 / 信令由那条 start 线程自己收尾）；
 *   · 取消之后**不需要**（也不应该）再调 `catcher_stop()` —— 从来没有会话起来。
 *
 * ⚠️ 取消是**异步**的：本函数只负责叫醒。`catcher_start()` 还要自己拆通道/信令
 *    （通常几十到几百毫秒）⇒ 宿主仍然必须**等它返回**之后才能 `catcher_destroy()`
 *    或复用这个客户端（与平常的生命周期契约一样）。
 *
 * 返回：
 *   · `CATCHER_OK`              —— 确有一次在飞的 start，取消请求已送达；
 *   · `CATCHER_ERR_NOT_STARTED` —— 没有在飞的 start（已经返回，或从未开始）。
 *     会话**已经起来**时也是这个码 —— 那种情况要停会话请调 `catcher_stop()`。
 *
 * ⚠️ 覆盖不了 `nt_signaling_open()` 内部的 `ws_connect()`（R-18：TCP 连接 /
 *    HTTP 升级没有超时，也没有可打断的句柄）。取消恰好落在这个窗口时，start
 *    仍要等它自己返回；之后的第一个检查点会立刻收工。
 */
CATCHER_API int  catcher_cancel_start(catcher_client_t* c);

/* ── 输入开关 ───────────────────────────────────────────────────────────
 * 库只负责**回传**，捕获（读键盘/鼠标/手柄）属于宿主。
 *
 * 🔴 **这是一个闸门，不是一个声明。** 2026-10-08 定案：
 *    未置位的类别，对应的 `catcher_send_*` 一律返回 `CATCHER_ERR_UNSUPPORTED`，
 *    包不会进 mcc 的队列。
 *    ⇒ **不调用 `catcher_set_input` = 全部关闭**（结构体零初始化的语义与这里一致：
 *      `CATCHER_INPUT_NONE` 就是 0）。
 *    ⚠️ 在此之前它是写-only 的（设了 `CATCHER_INPUT_NONE` 之后 `catcher_send_*`
 *      照样发），宿主分不清"被闸住了"与"发出去了对方没理"。
 *    归类：`CATCHER_INPUT_MOUSE` 同时管**移动、按键、滚轮**三者
 *    （它们走的是同一条 mcc 通道，拆开只会制造一个没有实现差异的开关）。
 */
enum {
    CATCHER_INPUT_NONE     = 0,
    CATCHER_INPUT_KEYBOARD = 1u << 0,
    CATCHER_INPUT_MOUSE    = 1u << 1,
    CATCHER_INPUT_GAMEPAD  = 1u << 2,
    CATCHER_INPUT_TOUCH    = 1u << 3,
};

CATCHER_API int  catcher_set_input(catcher_client_t* c, uint32_t mask);

/* 键/鼠标按键的"动作"。**不复用任何上游的数值** —— 库把它翻译成
 * 协议侧的动作码（`KEY_ACTION_*` / `BUTTON_ACTION_*`），
 * 所以这里的取值是库自己的契约，宿主不需要认识 Moonlight 协议。 */
enum {
    CATCHER_ACTION_RELEASE = 0,
    CATCHER_ACTION_PRESS   = 1,
    CATCHER_ACTION_REPEAT  = 2,   /* 仅键盘：按住产生的自动重复 */
};

/* 修饰键位掩码，逐位或起来传给 `catcher_send_key` 的 `modifiers`。
 *
 * 🔴 它**不是**"这个键本身是不是修饰键"，而是"发这个键的同时按着哪些修饰键" ——
 *    Sunshine 用它来合成修饰键的按下（`input.cpp` 的 synthetic_modifiers），
 *    这样 Ctrl+C 这类组合在主机侧才成立：即便宿主只发了 `C` 这一个键，
 *    只要 modifiers 里带了 `CATCHER_MODIFIER_CTRL`，主机也会先按下 Ctrl。
 *    ⇒ 宿主**每次都要传当前的修饰键状态**，不能只在按下修饰键那一次传。
 *
 * ⚠️ 取值**有意**与协议相同（与 `CATCHER_BUTTON_*` 同一处置）：
 *    它们直接落进 `LiSendKeyboardEvent` 的 modifiers 参数，
 *    另立一套只会在中间多一次没有意义的映射。
 */
enum {
    CATCHER_MODIFIER_SHIFT = 0x01,
    CATCHER_MODIFIER_CTRL  = 0x02,
    CATCHER_MODIFIER_ALT   = 0x04,
    CATCHER_MODIFIER_META  = 0x08,   /* Win 键 */
};

/* 鼠标键编号（与 Moonlight 协议一致，见 `BUTTON_*`）。
 * ⚠️ 这几个值**有意**与协议相同（不像 CATCHER_ACTION_* 那样另立一套）——
 * 库对该参数的校验就是「必须在协议取值范围内」，绕一层没有意义。 */
enum {
    CATCHER_BUTTON_LEFT   = 1,
    CATCHER_BUTTON_MIDDLE = 2,
    CATCHER_BUTTON_RIGHT  = 3,
    CATCHER_BUTTON_X1     = 4,
    CATCHER_BUTTON_X2     = 5,
};
CATCHER_API int  catcher_send_key(catcher_client_t* c, int32_t vk, uint8_t action, uint8_t modifiers);
CATCHER_API int  catcher_send_mouse_move(catcher_client_t* c, int32_t dx, int32_t dy);
CATCHER_API int  catcher_send_mouse_button(catcher_client_t* c, int32_t button, uint8_t action);

/* 绝对定位（桌面操作 / 需要精确指到某点的场景）。
 * 🔴 坐标用**流内坐标**：`x ∈ [0, stream_width-1]`、`y ∈ [0, stream_height-1]`，
 *    也就是"你在收到的这一帧里的像素位置"。宿主因此可以直接用
 *    `catcher_frame_t.width/height` 换算，**不需要知道协议侧的
 *    referenceWidth/referenceHeight**（那是库要封装掉的东西，SPEC §6.6 同一口径）。
 *    参考尺寸取自最近一次 `dr_setup` 协商到的分辨率；还没协商出来时返回
 *    `CATCHER_ERR_NOT_STARTED`。
 * ⚠️ 越界坐标会被**夹到边界**而不是报错 —— 与上游 moonlight-qt 的行为一致
 *    （它的绝对模式正是先夹到视频区域再发）。 */
CATCHER_API int  catcher_send_mouse_position(catcher_client_t* c, int32_t x, int32_t y);

/* 滚轮。单位是 **WHEEL_DELTA(120) 的分数** —— 与 Win32 的 WM_MOUSEWHEEL
 * 同口径，宿主把窗口消息里的值直接转进来即可：
 *     垂直：`GET_WHEEL_DELTA_WPARAM(wParam)` 原样传
 *     水平：`GET_WHEEL_DELTA_WPARAM(wParam)` 原样传（WM_MOUSEHWHEEL）
 * 正数 = 向前/向右滚动（与 Win32 一致）。0 = 该方向不滚。 */
CATCHER_API int  catcher_send_scroll(catcher_client_t* c, int32_t vertical, int32_t horizontal);

/* ── 文本（UTF-8） ───────────────────────────────────────────────────────
 * 向主机当前文本焦点插入 UTF-8 文本（中文/emoji/多字节字符）。
 *
 * 单次调用允许的最大 UTF-8 字节数（超长由宿主按码点边界分多次调用）。
 * ⚠️ 上限写死在库侧：mcc 发送线程会按 UTF-8 码点把整串拆成单码点包
 *    （`InputStream.c` 的 UTF8_TEXT_EVENT_MAGIC 分支），库**不**再按 32 字节拆。
 */
#define CATCHER_TEXT_MAX_BYTES 4096u

/* 向主机文本焦点插入 UTF-8 文本（中文/emoji/多字节字符）。
 * 长度单位是字节，不需要 NUL 结尾。
 * 整串一次交给 mcc；由 mcc 按 UTF-8 码点拆包并处理与按键的顺序。
 * mcc 发送线程处理每个文本事件前会等控制流排空并额外 sleep 50 ms（不阻塞本调用），
 * 请把一段文本合并为一次调用，不要逐字调用。
 *
 * 校验顺序与返回码（参数校验先于门控，便于无会话契约测试）：
 *   1. c == NULL                                  ⇒ CATCHER_ERR_INVALID_ARG
 *   2. len > CATCHER_TEXT_MAX_BYTES               ⇒ CATCHER_ERR_INVALID_ARG
 *   3. len > 0 && utf8 == NULL                    ⇒ CATCHER_ERR_INVALID_ARG
 *   4. len > 0 且 UTF-8 非法（截断/过长编码/代理项/>U+10FFFF/孤立续字节）
 *                                                 ⇒ CATCHER_ERR_INVALID_ARG
 *   5. 键盘输入门控未通过（`CATCHER_INPUT_KEYBOARD`）⇒ NOT_STARTED / STREAM_DEAD / UNSUPPORTED
 *   6. len == 0                                   ⇒ CATCHER_OK（不发包）
 *   7. 入 mcc 队列：成功 ⇒ CATCHER_OK；mcc 未初始化 ⇒ NOT_STARTED；其余 ⇒ INTERNAL
 *
 * 文本与按键共用 mcc 的 `packetQueue` 与键盘门控，顺序由 mcc 发送线程保证。
 * 主机侧走 `SendInput(KEYEVENTF_UNICODE)`（不走 VHID）；对过滤注入的窗口
 * （WeGame 等）与 Raw Input 游戏不保证生效。 */
CATCHER_API int  catcher_send_text(catcher_client_t* c, const char* utf8, uint32_t len);

/* ── 手柄 ───────────────────────────────────────────────────────────────
 * 库只负责**回传**；读手柄（XInput / SDL / 手柄驱动的消息）属于宿主。
 *
 * ⚠️ 按键位掩码的取值**有意**与协议相同（同 `CATCHER_BUTTON_*` 的处置）：
 *    它们直接落进 `LiSendMultiControllerEvent` 的 buttonFlags，另立一套
 *    只会在中间多一次没有意义的映射。
 *    📌 它们**同时**与 Win32 `XINPUT_GAMEPAD_*` 的位一一对应且**取值相同**
 *    （只有名字不同，如 `GUIDE`/`SPECIAL` 两边都是 0x0400）⇒ XInput 宿主
 *    可以直接透传。本仓 demo 用 `static_assert` 逐位钉住了这一条，
 *    上游哪天改了任一侧都会**编译失败**而不是静默错位。
 */
enum {
    CATCHER_GAMEPAD_DPAD_UP        = 0x0001,
    CATCHER_GAMEPAD_DPAD_DOWN      = 0x0002,
    CATCHER_GAMEPAD_DPAD_LEFT      = 0x0004,
    CATCHER_GAMEPAD_DPAD_RIGHT     = 0x0008,
    CATCHER_GAMEPAD_START          = 0x0010,   /* 协议侧 PLAY_FLAG */
    CATCHER_GAMEPAD_BACK           = 0x0020,
    CATCHER_GAMEPAD_LEFT_THUMB     = 0x0040,
    CATCHER_GAMEPAD_RIGHT_THUMB    = 0x0080,
    CATCHER_GAMEPAD_LEFT_SHOULDER  = 0x0100,
    CATCHER_GAMEPAD_RIGHT_SHOULDER = 0x0200,
    CATCHER_GAMEPAD_GUIDE          = 0x0400,   /* 协议侧 SPECIAL_FLAG */
    CATCHER_GAMEPAD_A              = 0x1000,
    CATCHER_GAMEPAD_B              = 0x2000,
    CATCHER_GAMEPAD_X              = 0x4000,
    CATCHER_GAMEPAD_Y              = 0x8000,
    /* 以下为 Sunshine 扩展位（GFE 不认，本产品的对端是 Sunshine） */
    CATCHER_GAMEPAD_PADDLE1        = 0x010000,
    CATCHER_GAMEPAD_PADDLE2        = 0x020000,
    CATCHER_GAMEPAD_PADDLE3        = 0x040000,
    CATCHER_GAMEPAD_PADDLE4        = 0x080000,
    CATCHER_GAMEPAD_TOUCHPAD       = 0x100000, /* Sony 系手柄的触摸板按键 */
    CATCHER_GAMEPAD_MISC           = 0x200000, /* 分享/麦克风/静音等 */
};

/* 手柄槽位。`controller_index` 的合法区间是 **[0, 15]**：
 *   主机端 Sunshine 的 `activeGamepadMask` 是 16 位（GFE 只有 4 位，但本产品的
 *   对端是 Sunshine）。⚠️ 宿主**不必**认识那个掩码 —— 库自己维护它
 *   （见 `catcher_send_gamepad_arrival` / `_departure` 的说明）。
 */
enum { CATCHER_GAMEPAD_MAX_INDEX = 15 };

/* 上报一个手柄的完整状态。**变化时才发** —— 主机端每个包都会走一次虚拟手柄
 * 更新，按帧率刷无变化的包是纯浪费（上游 moonlight-qt 同样是"变化才发"）。
 *
 * `left_trigger` / `right_trigger`：0–255。XInput 原生就是这个范围，直接传。
 * `*_stick_*`：-32768–32767。XInput 原生就是这个范围，直接传。
 *   0 表示摇杆回中。**库不做死区** —— 死区是设备侧的概念（不同手柄不同），
 *   库在这里替你做只会让"轻推不走"变成一条查不出来的规则。
 *
 * ⚠️ 首次上报某个槽位之前，应先调 `catcher_send_gamepad_arrival()`：
 *    直接发状态也能让手柄出现在主机上（协议里 arrival 是可选的），
 *    但主机只能靠猜来决定模拟成哪种手柄。
 */
CATCHER_API int  catcher_send_gamepad(catcher_client_t* c, int32_t controller_index,
                                      uint32_t buttons,
                                      uint8_t left_trigger, uint8_t right_trigger,
                                      int16_t left_stick_x, int16_t left_stick_y,
                                      int16_t right_stick_x, int16_t right_stick_y);

/* ── 手柄的接入 / 拔出 ───────────────────────────────────────────────────
 * 取值**有意**与协议相同（同 `CATCHER_GAMEPAD_*` 的处置）。
 */
enum {
    CATCHER_GAMEPAD_TYPE_UNKNOWN  = 0x00,
    CATCHER_GAMEPAD_TYPE_XBOX     = 0x01,
    CATCHER_GAMEPAD_TYPE_PS       = 0x02,
    CATCHER_GAMEPAD_TYPE_NINTENDO = 0x03,
};
enum {
    CATCHER_GAMEPAD_CAP_ANALOG_TRIGGERS = 0x01,
    CATCHER_GAMEPAD_CAP_RUMBLE          = 0x02,
    CATCHER_GAMEPAD_CAP_TRIGGER_RUMBLE  = 0x04,
    CATCHER_GAMEPAD_CAP_TOUCHPAD        = 0x08,
    CATCHER_GAMEPAD_CAP_ACCEL           = 0x10,
    CATCHER_GAMEPAD_CAP_GYRO            = 0x20,
    CATCHER_GAMEPAD_CAP_BATTERY_STATE   = 0x40,
    CATCHER_GAMEPAD_CAP_RGB_LED         = 0x80,
    CATCHER_GAMEPAD_CAP_DUAL_TOUCHPAD   = 0x100,
};

/* 告诉主机"第 N 号槽位接入了一个什么样的手柄"。`supported_buttons` 是
 * `CATCHER_GAMEPAD_*` 的按位或，`capabilities` 是 `CATCHER_GAMEPAD_CAP_*` 的。
 *
 * 🔴 **`activeGamepadMask` 由库维护，宿主不传。** 调用本函数即置上第 N 位；
 *    调 `catcher_send_gamepad_departure` 即清掉。宿主**不需要**（也不应该）
 *    自己拼那个掩码 —— 它是协议细节，漏在 C ABI 外面只会变成第二处可能算错的地方。
 *
 * ⚠️ 掩码是**累计**的，且不随会话重置：`catcher_start` 之后若宿主不重新
 *    arrival，掩码只会影响 `activeGamepadMask` 这个提示字段（主机据此知道
 *    有哪几个槽位是活的）—— 状态包本身照发。**会话重启后应重新 arrival**，
 *    这与手柄是否真的还在插着一致。
 */
CATCHER_API int  catcher_send_gamepad_arrival(catcher_client_t* c, int32_t controller_index,
                                              int32_t type, uint32_t supported_buttons,
                                              uint32_t capabilities);

/* 告诉主机"第 N 号槽位的手柄拔掉了"。会清掉该槽位的掩码位，
 * 并**先把该槽位清零发一次状态**（否则主机侧的虚拟手柄会停在最后一个
 * 按下的键上 —— 与键盘卡键同一类现象，用户看不出来）。
 */
CATCHER_API int  catcher_send_gamepad_departure(catcher_client_t* c, int32_t controller_index);

/* ── 触摸 ───────────────────────────────────────────────────────────────
 * 形状与其他 `catcher_send_*` **有意不同**：首字段是 `uint32_t size`，
 * 与 `catcher_config_t` / `catcher_frame_t` 同一套前向兼容契约
 * （`size` 不满足 ⇒ `CATCHER_ERR_INVALID_ARG`，且**一个字段都不读**）。
 * 理由：触摸的状态字段有八个，摊成八个标量参数的函数既难读、又**没法**在不
 * 破坏 ABI 的前提下加字段。
 *
 * ⚠️ 坐标是**视频区域内**的归一化坐标：左上 (0.0,0.0) → 右下 (1.0,1.0)。
 *    不是像素、也不是宿主窗口坐标 —— 这正是库要封装掉的那层
 *    （协议侧的 referenceWidth/Height、触控区偏移都在库里换算）。
 *    宿主拿 `catcher_frame_t.width/height`（或窗口里的画面矩形）除一下即可。
 *
 * ⚠️ 主机**可能不支持**触摸：本函数会返回 `CATCHER_ERR_UNSUPPORTED`，
 *    宿主应据此回退（退回鼠标位置事件，或干脆停发触摸）。
 *    宿主不要靠"发一次试试"来探测 —— 但本库也**不**提供一个额外的能力查询：
 *    那会让宿主以为还有第三种结果（见 catcher.h 末尾对"够不着的 API"的口径）。
 */
enum {
    CATCHER_TOUCH_HOVER        = 0x00,   /* 悬停（未接触）。pressure 在此语义是距离 */
    CATCHER_TOUCH_DOWN         = 0x01,
    CATCHER_TOUCH_UP           = 0x02,
    CATCHER_TOUCH_MOVE         = 0x03,
    CATCHER_TOUCH_CANCEL       = 0x04,   /* 只有 pointer_id 有效，其余字段被对端忽略 */
    CATCHER_TOUCH_BUTTON_ONLY  = 0x05,   /* 笔的按键状态变了，坐标未变 */
    CATCHER_TOUCH_HOVER_LEAVE  = 0x06,
    CATCHER_TOUCH_CANCEL_ALL   = 0x07,   /* 取消所有活动触点；除 size/event_type 外
                                          * 的字段都被对端忽略 */
};
/* ⚠️ 上面两个 CANCEL 事件：本库**也不校验**被忽略的那些字段（包括 NaN 坐标），
 *    并把它们按 0 发出去 —— 取消是收尾动作，不该因为一个不会被读的值而失败。 */
enum { CATCHER_ROT_UNKNOWN = 0xFFFF };   /* rotation = 角度未知时填这个 */

typedef struct catcher_touch {
    uint32_t size;             /* 必须 = sizeof(catcher_touch_t) */

    int32_t  event_type;       /* CATCHER_TOUCH_* */
    uint32_t pointer_id;       /* 一次触摸交互内**必须保持不变**（down/up/move 同一个） */

    /* 🔴 下面五个 0.0–1.0 的归一化量：**越界会被夹到 [0,1]**（±inf 也夹得住），
     *    **NaN 会被拒**（`CATCHER_ERR_INVALID_ARG`）—— NaN 夹不住，只能拒。
     *    ⚠️ 压力这一条的来由是实测：Windows 的 `POINTER_TOUCH_INFO.pressure`
     *       **不保证**是 0–1024（微软自己的触摸注入样例里填的是 32000），
     *       按 1024 归一化的宿主会把 31.25 算出来。夹住它，链路上才不会有
     *       一个语义上不存在的值悄悄过去。 */
    float    x, y;             /* 0.0–1.0，见上（视频区域内） */
    float    pressure;         /* 0.0–1.0；DOWN/MOVE 时 0.0 = 真实压力未知 */
    float    contact_major;    /* 接触椭圆的半长/半短轴（归一化）。0.0 = 未知 */
    float    contact_minor;    /* 圆形接触面或只有长轴时，两个填同一个值 */
    uint16_t rotation;         /* 相对"竖直"的角度，0–359；未知 = CATCHER_ROT_UNKNOWN */
    uint16_t _reserved0;       /* 不是配置项，**值被忽略** —— 留量：将来加字段时
                                * 不必动已有字段的偏移（本结构体目前没有 8 字节成员，
                                * 所以对齐是 4，这个占位是为了**加字段**不是为了对齐） */
} catcher_touch_t;

CATCHER_API int  catcher_send_touch(catcher_client_t* c, const catcher_touch_t* t);

/* ── 协调器 / 机器（2026-10-19）───────────────────────────────────────────
 * 这一组补的是**机器发现**：在此之前本库只能连一台**事先知道 id** 的机器
 * （`catcher_config_t.host_id`），而协调器的"自动分配空闲机器"发生在
 * `list_machines` 这一步 —— 不发这条消息就拿不到分配，平台模式下更是
 * **连不上**（`request_session` 会因为"没有在飞的 acquire"直接回 404）。
 *
 * 字段与 `nt_machine_entry_t`（`nat_traverse/include/signaling_client.h`）
 * **逐字段同形**：两边的语义完全一样，另立一套只会制造第二处会分叉的映射。
 */
typedef struct catcher_machine_entry {
    char    machine_id[64];
    char    display_name[128];
    /* 🔴 原样来自协调器的 `"online"` / `"offline"`，**本库不另立枚举** ——
     *    协调器明确不引入第三个值（非 online 会被宿主普遍判成离线）。
     *    平台模式下"正在开机"的条目**也是** `"online"`，靠 `booting` 区分。 */
    char    status[16];
    int32_t occupied;        /* 1 = 已被占用（**包括被本客户端自己占用**）*/
    int32_t booting;         /* 1 = 平台模式正在开机。**展示用标记，不是禁用判据** ——
                              *     照样可以 start，开机失败由协调器提前报错 */
    int32_t eta_seconds;     /* 0 = 未知。⚠️ 仅供参考，**不得当截止时间** */
    char    request_id[64];  /* 平台 acquire 的关联 id，纯诊断 */
} catcher_machine_entry_t;

/* 查询协调器上的机器列表。
 *
 * 🔴 **它有副作用，不是只读操作。** 协调器在**第一次**收到 `list_machines`
 *    时就会替本客户端占一台机：
 *      · 非平台模式（GC）：`FindServer("")` 挑一台空闲机并标记占用；
 *      · 平台模式（LC）：**触发一次平台 acquire** —— 可能真的冷启一台关机机器。
 *    ⇒ 宿主别为了刷 UI 反复调（平台模式下幂等，非平台模式下第一次就占机）。
 *    占用的归还：`catcher_release_machine()`，或 `catcher_destroy()`（进程退出语义）。
 *
 * 🔴 **会话进行中 / `catcher_start()` 在飞时返回 `CATCHER_ERR_BUSY`。**
 *    信令 WebSocket **只有一个读线程**（`nat_traverse/include/signaling_client.h`
 *    的头号契约）；会话路径正读着那条连接，两个读者会互相吃报文，双方各自等满
 *    超时、日志一片空白。上游 moonlight-qt 因此**刻意**在会话期跳过这个查询
 *    （`computermanager.cpp` 记了一次真实事故）。这是唯一安全的行为。
 *
 * 🔴 **首次调用会懒建信令连接 + 心跳**（不建通道、不建会话）。
 *    `catcher_create()` 仍然**零 I/O** —— I/O 发生在第一个**动作**上。
 *
 * 返回值与出参（**三态，必须分开读**）：
 *   · `CATCHER_OK` + `*out_count == 0` —— 查询成功，池里**确实一台都没有**；
 *   · `CATCHER_OK` + `*out_count > 0`  —— 台数；
 *   · `< 0`                             —— 查询失败（超时 / 连接不可用 / 协调器报错），
 *     此时 **`out` 与 `*out_count` 一个字节都不写**。
 *   ⇒ **失败（<0）时不得据此清掉宿主已保存的机器列表** —— 那会把"查不到"
 *     误当成"确实没有"，一次超时就够抹掉用户的列表。
 *   ⚠️ 三态用出参表达而不是"负值即失败/非负即条数"：`catcher.h` 的错误码契约是
 *      「0 = 成功，负值 = 失败，不混入'返回字节数'这类语义」。
 *
 * @param out        输出数组（不能为 NULL）
 * @param max_entries 数组容量（必须 > 0）
 * @param out_count  输出：条数（**失败时不写**）
 * @param timeout_ms 查询超时（协调器正常在毫秒级回复；平台 acquire 的**启动**
 *                   在服务端 8 s 内返回，所以 10000 够用）
 */
CATCHER_API int  catcher_list_machines(catcher_client_t* c,
                                       catcher_machine_entry_t* out,
                                       uint32_t max_entries,
                                       uint32_t* out_count,
                                       uint32_t timeout_ms);

/* 本客户端在协调器上的状态（**本地读，不发任何报文**，随时可调）。
 *
 * 存在的理由与 pitcher 侧 `pitcher_get_host_status()` 相同：**状态是持续的、
 * 事件是瞬时的** —— 只靠事件会在"事件发生的那一刻宿主还没注册回调"时漏掉。
 */
typedef struct catcher_coordinator_info {
    uint32_t size;            /* 必须 = sizeof(catcher_coordinator_info_t) */
    int32_t  live;            /* 1 = 本客户端与协调器**真正连上过**（因此下面的状态来自
                               * 一次真实往返）；0 = 从未连过（字段全是初值） */
    int32_t  connected;       /* 1 = 信令 WS 已连上并注册 */
    int32_t  paired;          /* 1 = 协调器认为本客户端配着一台机器 */
    char     machine_id[64];  /* paired == 1 时有效，否则空串 */
    char     pairing_id[64];  /* 诊断用 */
} catcher_coordinator_info_t;

CATCHER_API int  catcher_get_coordinator_state(catcher_client_t* c,
                                               catcher_coordinator_info_t* out);

/* 把当前占用的机器**还给协调器**（发 `pairing_release`，并清掉本地配对状态）。
 *
 * 🔴 **为什么需要它**：非平台模式的协调器在"列机器那一刻"就把机器占掉了，
 *    而占用一直持续到 `pairing_release` 或心跳超时（**与 streaming session 无关**）。
 *    没有这个入口，一个只想"看看有哪些机器"的宿主会一直占着一台机 ——
 *    别人选不到它，而宿主这边没有任何提示。
 *
 * 🔴 **与 `catcher_stop()` 是两件事**：
 *      · `catcher_stop()`          —— 停**串流**：发 `session_stop`，通道与配对**保留**
 *                                    （下一次 `catcher_start()` 走协调器的
 *                                     `session_resume` 快速路径，秒开）；
 *      · `catcher_release_machine()` —— 归还**机器**：协调器把该机标回可用。
 *    ⇒ 串流中调用会被拒（`CATCHER_ERR_ALREADY_STARTED`）：先 stop 再 release。
 *      让协调器替你强拆会话是能跑通的，但那条路在日志里是"强行清理"。
 *
 * 幂等：没有配对时返回 `CATCHER_OK`（无事可做）。从未建过协调器连接时返回
 * `CATCHER_ERR_NOT_STARTED`。
 */
CATCHER_API int  catcher_release_machine(catcher_client_t* c);

/* ── 状态 ─────────────────────────────────────────────────────────────── */
CATCHER_API int  catcher_get_stats(catcher_client_t* c, catcher_stats_t* out);

/* 串流参数 + 原始计数器，见 `catcher_stream_stats_t` 的说明。
 *
 * 和 `catcher_get_stats` 一样：`out->size` 不足就拒绝，且**一个字段都不写**。
 * 未 start 时返回 `CATCHER_OK` 但参数全为 0 —— 那是"尚未协商"，不是一个读数。
 * 调用频率没有限制（它不碰网络、不加锁、不分配内存）。 */
CATCHER_API int  catcher_get_stream_stats(catcher_client_t* c, catcher_stream_stats_t* out);

/* 解码路径查询。**硬解失败回退软解时会先发一条 `CATCHER_EV_DEGRADED`** ——
 * 两条通道各自独立：事件要宿主注册了回调才收得到，这个随时可问。
 * （在此之前的实现里，软解回退**只有一行 stderr 日志**：宿主看不到、也查不到，
 *  分不清"这台机器本来就没有硬解"和"硬解坏了"。2026-10-10 起两条都给。） */
CATCHER_API int  catcher_get_video_info(catcher_client_t* c, catcher_video_info_t* out);

CATCHER_API const char* catcher_strerror(int code);
CATCHER_API const char* catcher_version(void);
CATCHER_API uint32_t    catcher_abi_version(void);

/* ────────────────────────────────────────────────────────────────────────
 * **仍未**提供的能力，如实登记在此，不声明成"总是返回 CATCHER_ERR_UNSUPPORTED
 * 的空壳"—— 那比没有更坏：它会让宿主以为这条路是通的。
 *
 *   catcher_list_hosts()  —— mDNS 主机发现。实现它要拖进 qmdnsengine，
 *       而 qmdnsengine 的 .pro 是 `QT += network`（已实测）⇒ 与验收项 A3
 *       「catcher.dll 的依赖表里没有 Qt6*.dll」直接冲突。
 *       📌 **2026-10-19 起"发现"这件事本身已经有了**，只是走协调器而不是 mDNS：
 *       `catcher_list_machines()`（见上）。本条剩下的只是"**局域网内**不经协调器
 *       的发现" —— 而本产品的建连方式只有跨网一种（SPEC §9.2 的订正）。
 *
 * 详见 docs/P3-执行记录.md。
 * ──────────────────────────────────────────────────────────────────────── */

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* CATCHER_H */
