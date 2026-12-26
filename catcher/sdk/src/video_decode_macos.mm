// video_decode_macos.mm — VideoToolbox 硬解（失败回退软解）→ catcher_frame_t 回调
//
// 与 Windows `video_decode.cpp` 同接口（见 video_decode.h）：
//   · 拉模型解码线程（CAPABILITY_PULL_RENDERER）
//   · 硬解成功交付 CATCHER_FMT_CVPIXELBUFFER（CVPixelBufferRef，零拷贝）
//   · 硬解不可用/打开失败/运行期失败回退 YUV420P 软解 + swscale → NV12_CPU
//   · 降级原因写入 hardwareFallbackReason()，由 session_cross.cpp 发 CATCHER_EV_DEGRADED
//
// VideoToolbox 帧：FFmpeg 的 AV_PIX_FMT_VIDEOTOOLBOX 输出在 frame->data[3] 里放
// CVPixelBufferRef；只接受 NV12 双平面 8bit（420v/420f），不把其它格式伪装成
// CATCHER_FMT_CVPIXELBUFFER（见 catcher.h 的格式契约）。

#include "catcher_internal.h"
#include "video_decode.h"

#include <Limelight.h>

#include <CoreFoundation/CoreFoundation.h>
#include <CoreVideo/CoreVideo.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <atomic>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>

namespace {

constexpr int kMaxConsecutiveFailedDecodes = 30;
constexpr int kMaxSpsExtraSize = 512;

AVCodecID codecIdForVideoFormat(int videoFormat)
{
    if (videoFormat & VIDEO_FORMAT_MASK_H264) return AV_CODEC_ID_H264;
    if (videoFormat & VIDEO_FORMAT_MASK_H265) return AV_CODEC_ID_HEVC;
    if (videoFormat & VIDEO_FORMAT_MASK_AV1)  return AV_CODEC_ID_AV1;
    return AV_CODEC_ID_NONE;
}

bool isSupportedCvPixelFormat(OSType fmt)
{
    return fmt == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
           fmt == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────

struct VideoDecoder::Impl {
    catcher_client* owner = nullptr;

    AVCodecContext* ctx = nullptr;
    AVPacket*       pkt = nullptr;
    AVBufferRef*    hwDeviceCtx = nullptr;
    AVCodecID       codecId = AV_CODEC_ID_NONE;
    const AVCodec*  codec = nullptr;

    // 软解专用：I420 → NV12（见 to_nv12()）。
    SwsContext* sws = nullptr;
    AVFrame*    nv12 = nullptr;

    std::atomic<bool> shouldQuit{false};
    std::atomic<bool> threadRunning{false};
    std::thread       thread;

    int   originalWidth = 0;
    int   originalHeight = 0;
    int   videoFormat = 0;
    int   frameRate = 0;
    std::atomic<bool> started{false};
    std::atomic<bool> hardware{false};
    // get_format 是否真的选中了 AV_PIX_FMT_VIDEOTOOLBOX（否则说明走到了软格式）
    bool  hwFormatSelected = false;
    /// 硬解不可用/回退软解原因（字符串字面量或静态串，生命周期覆盖会话）。
    const char* hwFallbackReason = nullptr;
    // 运行期回退时保存原因（需要比字面量更长的生命周期？用固定缓冲）
    char  fallbackBuf[160] = {};
    int   consecutiveFailedDecodes = 0;
    bool  fallbackAttempted = false;

    uint64_t decodedFrames = 0;
    uint64_t deliveredFrames = 0;

    int32_t  lastFrameNumber = 0;
    bool     hasLastFrameNumber = false;
    bool     frameLayoutLogged = false;
};

VideoDecoder::VideoDecoder() : m_p(new Impl()) {}

VideoDecoder::~VideoDecoder()
{
    stop();
    delete m_p;
}

bool VideoDecoder::isHardwareAccelerated() const { return m_p->hardware.load(); }

int VideoDecoder::hardwareDecodeState() const
{
    if (!m_p->started.load()) return 0;
    return m_p->hardware.load() ? 1 : 2;
}

const char* VideoDecoder::hardwareFallbackReason() const { return m_p->hwFallbackReason; }

int VideoDecoder::capabilities() const
{
    int caps = CAPABILITY_PULL_RENDERER;
    if (!m_p->hardware) {
        unsigned hw = std::thread::hardware_concurrency();
        int slices = hw == 0 ? 1 : (hw > 4 ? 4 : static_cast<int>(hw));
        caps |= CAPABILITY_SLICES_PER_FRAME(slices);
        caps |= CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC;
        caps |= CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
    }
    return caps;
}

// ── 格式协商 ───────────────────────────────────────────────────────────────
static enum AVPixelFormat get_hw_format(AVCodecContext* ctx,
                                        const enum AVPixelFormat* pixFmts)
{
    auto* p = static_cast<VideoDecoder::Impl*>(ctx->opaque);
    p->hwFormatSelected = false;
    if (!p->hardware) {
        return pixFmts[0];
    }
    for (const enum AVPixelFormat* f = pixFmts; *f != AV_PIX_FMT_NONE; f++) {
        if (*f == AV_PIX_FMT_VIDEOTOOLBOX) {
            p->hwFormatSelected = true;
            return *f;
        }
    }
    // 解码器没有列出 VideoToolbox 输出：让 FFmpeg 选软件格式；start() 里会据此
    // 把 hardware 改成 false 并上报 DEGRADED。
    return pixFmts[0];
}

// ── 软解帧 I420 → NV12 ──────────────────────────────────────────────────────
static AVFrame* to_nv12(VideoDecoder::Impl* p, AVFrame* src)
{
    p->sws = sws_getCachedContext(p->sws,
                                  src->width, src->height, static_cast<AVPixelFormat>(src->format),
                                  src->width, src->height, AV_PIX_FMT_NV12,
                                  SWS_POINT, nullptr, nullptr, nullptr);
    if (p->sws == nullptr) {
        CAT_LOG_ERROR("sws_getCachedContext 失败，无法把软解帧转成 NV12；丢弃本帧");
        return nullptr;
    }
    if (p->nv12 == nullptr) {
        p->nv12 = av_frame_alloc();
        if (p->nv12 == nullptr) {
            CAT_LOG_ERROR("NV12 转换帧分配失败；丢弃本帧");
            return nullptr;
        }
    }
    if (p->nv12->data[0] == nullptr ||
        p->nv12->width != src->width || p->nv12->height != src->height) {
        av_frame_unref(p->nv12);
        p->nv12->format = AV_PIX_FMT_NV12;
        p->nv12->width  = src->width;
        p->nv12->height = src->height;
        if (av_frame_get_buffer(p->nv12, 32) < 0) {
            CAT_LOG_ERROR("NV12 转换帧缓冲分配失败（%dx%d）；丢弃本帧", src->width, src->height);
            return nullptr;
        }
    }
    if (av_frame_make_writable(p->nv12) < 0) {
        CAT_LOG_ERROR("NV12 转换帧不可写；丢弃本帧");
        return nullptr;
    }
    sws_scale(p->sws, src->data, src->linesize, 0, src->height,
              p->nv12->data, p->nv12->linesize);
    p->nv12->pts = src->pts;
    return p->nv12;
}

// ── add_ref / release ───────────────────────────────────────────────────────
static int frame_add_ref_cvpixel(void* gpu_handle)
{
    if (gpu_handle == nullptr) return -1;
    CFRetain(static_cast<CFTypeRef>(gpu_handle));
    return 0;
}

static void frame_release_cvpixel(void* gpu_handle)
{
    if (gpu_handle != nullptr) CFRelease(static_cast<CFTypeRef>(gpu_handle));
}

static int frame_add_ref_unsupported(void* /*gpu_handle*/) { return -1; }
static void frame_release_noop(void* /*gpu_handle*/) {}

// ── 帧组装 ──────────────────────────────────────────────────────────────────
static void deliver_frame(VideoDecoder::Impl* p, AVFrame* frame)
{
    if (p->owner == nullptr || p->owner->video_cb == nullptr) {
        return;
    }

    catcher_frame_t f;
    memset(&f, 0, sizeof(f));
    f.size = sizeof(f);
    f.width = frame->width;
    f.height = frame->height;
    f.pts_us = frame->pts > 0 ? static_cast<uint64_t>(frame->pts) * 1000000ull / 90000ull : 0;

    if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        CVPixelBufferRef pb = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
        if (pb == nullptr) {
            CAT_LOG_WARN("VideoToolbox 帧没有 CVPixelBufferRef（data[3] 为空），丢弃");
            return;
        }
        const OSType fmt = CVPixelBufferGetPixelFormatType(pb);
        if (CVPixelBufferGetPlaneCount(pb) != 2 || !isSupportedCvPixelFormat(fmt)) {
            // 不伪造 CATCHER_FMT_CVPIXELBUFFER：只承诺 420v/420f 双平面。
            CAT_LOG_WARN("VideoToolbox 输出不是受支持的 NV12（planes=%zu fmt=0x%x），丢弃本帧；"
                         "若持续出现请回退软解", CVPixelBufferGetPlaneCount(pb),
                         static_cast<unsigned>(fmt));
            return;
        }
        f.format = CATCHER_FMT_CVPIXELBUFFER;
        f.gpu_handle = pb;
        f.gpu_device = nullptr;
        f.gpu_context = nullptr;
        f.gpu_subresource = 0;
        f.add_ref = &frame_add_ref_cvpixel;
        f.release = &frame_release_cvpixel;
    }
    else {
        f.format = CATCHER_FMT_NV12_CPU;
        f.planes[0] = frame->data[0];
        f.planes[1] = frame->data[1];
        f.strides[0] = static_cast<uint32_t>(frame->linesize[0]);
        f.strides[1] = static_cast<uint32_t>(frame->linesize[1]);
        f.add_ref = &frame_add_ref_unsupported;
        f.release = &frame_release_noop;
    }

    catcher_emit_video(p->owner, &f);
    p->deliveredFrames++;
    p->owner->stats.delivered_frames++;
}

// ── 打开/关闭解码器（硬件尝试 + 软解回退共用） ─────────────────────────────
static int open_codec(VideoDecoder::Impl* p, const AVCodec* codec, bool hardware,
                      const char** reason)
{
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (ctx == nullptr) {
        *reason = "avcodec_alloc_context3 失败（内存不足）";
        return CATCHER_ERR_NO_DECODER;
    }

    p->hwFormatSelected = false;
    p->hardware = hardware;

    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
    ctx->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;
    ctx->err_recognition = AV_EF_EXPLODE;
    ctx->opaque = p;
    ctx->get_format = get_hw_format;
    ctx->width = p->originalWidth;
    ctx->height = p->originalHeight;
    ctx->pkt_timebase.num = 1;
    ctx->pkt_timebase.den = 90000;

    if (hardware) {
        if (p->hwDeviceCtx == nullptr) {
            *reason = "没有 VideoToolbox 硬件设备上下文";
            avcodec_free_context(&ctx);
            return CATCHER_ERR_NO_DECODER;
        }
        ctx->hw_device_ctx = av_buffer_ref(p->hwDeviceCtx);
        if (ctx->hw_device_ctx == nullptr) {
            *reason = "av_buffer_ref(VideoToolbox hw device) 失败";
            avcodec_free_context(&ctx);
            return CATCHER_ERR_NO_DECODER;
        }
        ctx->thread_count = 1;
    }
    else {
        ctx->thread_type = FF_THREAD_SLICE;
        unsigned hw = std::thread::hardware_concurrency();
        ctx->thread_count = hw == 0 ? 1 : (hw > 4 ? 4 : static_cast<int>(hw));
        ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    }

    int err = avcodec_open2(ctx, codec, nullptr);
    if (err < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(err, errbuf, sizeof(errbuf));
        static thread_local char openErr[256];
        std::snprintf(openErr, sizeof(openErr), "avcodec_open2 失败：%s", errbuf);
        *reason = openErr;
        avcodec_free_context(&ctx);
        return CATCHER_ERR_NO_DECODER;
    }

    p->ctx = ctx;
    if (hardware && !p->hwFormatSelected) {
        // get_format 没有选到 VideoToolbox（解码器未提供该输出）⇒ 按软解处理。
        p->hardware = false;
        return CATCHER_OK;
    }
    return CATCHER_OK;
}

static void close_codec(VideoDecoder::Impl* p)
{
    if (p->ctx != nullptr) {
        avcodec_free_context(&p->ctx);
    }
}

static void emit_degraded(VideoDecoder::Impl* p, const char* why)
{
    if (p->owner == nullptr) return;
    std::string msg = "硬解不可用，已回退软解";
    if (why != nullptr && why[0] != '\0') {
        msg += "（";
        msg += why;
        msg += "）";
    }
    catcher_emit_event(p->owner, CATCHER_EV_DEGRADED, msg.c_str());
}

// 运行期硬解失败：切到软解并请求 IDR。只在解码线程上调用。
static bool reopen_software(VideoDecoder::Impl* p)
{
    if (p->codec == nullptr) return false;
    CAT_LOG_WARN("VideoToolbox 解码失败，切换到软件解码");
    close_codec(p);
    if (p->hwDeviceCtx != nullptr) {
        av_buffer_unref(&p->hwDeviceCtx);
    }
    p->hardware = false;
    p->hwFormatSelected = false;
    std::snprintf(p->fallbackBuf, sizeof(p->fallbackBuf),
                  "VideoToolbox 解码失败（运行期回退软解）");
    p->hwFallbackReason = p->fallbackBuf;
    const char* why = nullptr;
    int rc = open_codec(p, p->codec, false, &why);
    if (rc != CATCHER_OK) {
        CAT_LOG_ERROR("运行期回退软解也失败：%s", why != nullptr ? why : "(无说明)");
        return false;
    }
    emit_degraded(p, p->hwFallbackReason);
    p->consecutiveFailedDecodes = 0;
    p->hasLastFrameNumber = false;
    LiRequestIdrFrame();
    return true;
}

// ── 解码一帧 ────────────────────────────────────────────────────────────────
static int submit_decode_unit(VideoDecoder::Impl* p, PDECODE_UNIT du)
{
    if (p->decodedFrames == 0 && du->frameType != FRAME_TYPE_IDR) {
        return DR_NEED_IDR;
    }

    if (p->owner != nullptr) {
        p->owner->stats.received_frames++;
        p->owner->video_bytes += du->fullLength;
        if (!p->hasLastFrameNumber) {
            p->hasLastFrameNumber = true;
            p->lastFrameNumber = du->frameNumber;
        }
        else if (du->frameNumber > p->lastFrameNumber) {
            p->owner->stats.network_dropped_frames +=
                static_cast<uint64_t>(du->frameNumber - p->lastFrameNumber - 1);
            p->lastFrameNumber = du->frameNumber;
        }
    }

    auto t0 = std::chrono::steady_clock::now();

    int required = du->fullLength;
    if (du->frameType == FRAME_TYPE_IDR) required += kMaxSpsExtraSize;

    if (av_new_packet(p->pkt, required + AV_INPUT_BUFFER_PADDING_SIZE) < 0) {
        return DR_NEED_IDR;
    }

    int offset = 0;
    for (PLENTRY entry = du->bufferList; entry != nullptr; entry = entry->next) {
        if (offset + static_cast<int>(entry->length) > required) {
            CAT_LOG_WARN("DECODE_UNIT 超长：已写 %d + %u > 预算 %d，截断本帧",
                         offset, entry->length, required);
            break;
        }
        memcpy(p->pkt->data + offset, entry->data, entry->length);
        offset += static_cast<int>(entry->length);
    }
    p->pkt->size = offset;
    p->pkt->flags = (du->frameType == FRAME_TYPE_IDR) ? AV_PKT_FLAG_KEY : 0;
    p->pkt->pts = static_cast<int64_t>(du->rtpTimestamp);
    p->pkt->dts = p->pkt->pts;

    int err = avcodec_send_packet(p->ctx, p->pkt);
    if (p->owner != nullptr) {
        p->owner->video_decode_seconds += std::chrono::duration<double>(
                                              std::chrono::steady_clock::now() - t0).count();
    }
    av_packet_unref(p->pkt);
    if (err < 0) {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(err, errbuf, sizeof(errbuf));
        CAT_LOG_WARN("avcodec_send_packet 失败：%s（frame %d）", errbuf, du->frameNumber);

        if (p->hardware && !p->fallbackAttempted) {
            p->fallbackAttempted = true;
            if (reopen_software(p)) return DR_NEED_IDR;
        }
        if (++p->consecutiveFailedDecodes >= kMaxConsecutiveFailedDecodes) {
            CAT_LOG_ERROR("连续 %d 帧解码失败，停止解码线程", p->consecutiveFailedDecodes);
            p->shouldQuit.store(true);
        }
        LiRequestIdrFrame();
        return DR_NEED_IDR;
    }

    return DR_OK;
}

static void receive_frames(VideoDecoder::Impl* p)
{
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) return;

    while (!p->shouldQuit.load()) {
        auto t0 = std::chrono::steady_clock::now();
        int err = avcodec_receive_frame(p->ctx, frame);
        if (p->owner != nullptr) {
            p->owner->video_decode_seconds += std::chrono::duration<double>(
                                                  std::chrono::steady_clock::now() - t0).count();
        }
        if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) break;
        if (err < 0) {
            char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(err, errbuf, sizeof(errbuf));
            CAT_LOG_WARN("avcodec_receive_frame 失败：%s", errbuf);
            if (p->hardware && !p->fallbackAttempted) {
                p->fallbackAttempted = true;
                if (reopen_software(p)) {
                    av_frame_unref(frame);
                    break;
                }
            }
            if (++p->consecutiveFailedDecodes >= kMaxConsecutiveFailedDecodes) {
                CAT_LOG_ERROR("连续 %d 次解码失败，停止解码线程", p->consecutiveFailedDecodes);
                p->shouldQuit.store(true);
            }
            LiRequestIdrFrame();
            break;
        }

        p->consecutiveFailedDecodes = 0;
        p->decodedFrames++;
        if (p->owner != nullptr) p->owner->stats.decoded_frames++;

        // 帧布局取证（每路码流一次）
        if (!p->frameLayoutLogged && frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            p->frameLayoutLogged = true;
            CVPixelBufferRef pb = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
            if (pb != nullptr) {
                const size_t pbW = CVPixelBufferGetWidth(pb);
                const size_t pbH = CVPixelBufferGetHeight(pb);
                if (frame->crop_left != 0 || frame->crop_top != 0) {
                    CAT_LOG_WARN("VideoToolbox 帧可见区不在纹理左上角：crop_left=%zu crop_top=%zu"
                                 "（帧 %dx%d，buffer %zux%zu）",
                                 frame->crop_left, frame->crop_top,
                                 frame->width, frame->height, pbW, pbH);
                }
                else if (pbW > static_cast<size_t>(frame->width) ||
                         pbH > static_cast<size_t>(frame->height)) {
                    CAT_LOG_INFO("VideoToolbox 帧 %dx%d 位于 %zux%zu 的缓冲内（右/下为对齐填充）"
                                 "—— 呈现层按可见区裁剪",
                                 frame->width, frame->height, pbW, pbH);
                }
            }
        }

        // 编码器 padding 裁剪（与 Windows 同口径）
        if (frame->width != p->originalWidth || frame->height != p->originalHeight) {
            int dw = frame->width - p->originalWidth;
            int dh = frame->height - p->originalHeight;
            if (dw >= 0 && dw < 64 && dh >= 0 && dh < 64) {
                if (p->decodedFrames == 1) {
                    CAT_LOG_WARN("按编码器 padding 裁剪：(%d,%d) → (%d,%d)",
                                 frame->width, frame->height,
                                 p->originalWidth, p->originalHeight);
                }
                frame->crop_right = dw;
                frame->crop_bottom = dh;
                av_frame_apply_cropping(frame, 0);
            }
        }

        // 硬解帧只承诺 NV12 双平面 8bit（420v/420f）；实际输出不符合时不能
        // 伪装成 CATCHER_FMT_CVPIXELBUFFER，按运行期硬解失败回退软解。
        if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
            CVPixelBufferRef pb = reinterpret_cast<CVPixelBufferRef>(frame->data[3]);
            const OSType fmt = (pb != nullptr) ? CVPixelBufferGetPixelFormatType(pb) : 0;
            const size_t planes = (pb != nullptr) ? CVPixelBufferGetPlaneCount(pb) : 0;
            if (pb == nullptr || planes != 2 || !isSupportedCvPixelFormat(fmt)) {
                CAT_LOG_WARN("VideoToolbox 输出不是受支持的 NV12（planes=%zu fmt=0x%x）",
                             planes, static_cast<unsigned>(fmt));
                if (p->hardware.load() && !p->fallbackAttempted) {
                    p->fallbackAttempted = true;
                    if (reopen_software(p)) {
                        av_frame_unref(frame);
                        break;
                    }
                }
                if (++p->consecutiveFailedDecodes >= kMaxConsecutiveFailedDecodes) {
                    CAT_LOG_ERROR("连续 %d 次输出不支持的像素格式，停止解码线程",
                                  p->consecutiveFailedDecodes);
                    p->shouldQuit.store(true);
                }
                LiRequestIdrFrame();
                av_frame_unref(frame);
                break;
            }
        }

        AVFrame* out = frame;
        if (frame->format != AV_PIX_FMT_VIDEOTOOLBOX) {
            out = to_nv12(p, frame);
            if (out == nullptr) {
                av_frame_unref(frame);
                continue;
            }
        }
        deliver_frame(p, out);
        av_frame_unref(frame);
    }
    av_frame_free(&frame);
}

// ── 生命周期 ────────────────────────────────────────────────────────────────
int VideoDecoder::start(int videoFormat, int width, int height, int frameRate,
                        catcher_client* owner, const char** reason)
{
    Impl* p = m_p;
    static const char* kGeneric = "解码器初始化失败";
    if (reason == nullptr) reason = &kGeneric;

    p->owner = owner;
    p->videoFormat = videoFormat;
    p->originalWidth = width;
    p->originalHeight = height;
    p->frameRate = frameRate;
    p->frameLayoutLogged = false;
    p->hardware = false;
    p->hwFormatSelected = false;
    p->hwFallbackReason = nullptr;
    p->fallbackBuf[0] = '\0';
    p->fallbackAttempted = false;
    p->consecutiveFailedDecodes = 0;
    p->hasLastFrameNumber = false;
    p->decodedFrames = 0;
    p->deliveredFrames = 0;

    AVCodecID codecId = codecIdForVideoFormat(videoFormat);
    if (codecId == AV_CODEC_ID_NONE) {
        *reason = "未知的视频格式（videoFormat 里没有 H264/H265/AV1 任何一位）";
        return CATCHER_ERR_NO_DECODER;
    }
    const AVCodec* codec = avcodec_find_decoder(codecId);
    if (codec == nullptr) {
        *reason = "FFmpeg 里没有这个编码器的解码实现";
        return CATCHER_ERR_NO_DECODER;
    }
    p->codecId = codecId;
    p->codec = codec;

    // ── 先试硬解 ──
    const char* hwReason = nullptr;
    int hwErr = av_hwdevice_ctx_create(&p->hwDeviceCtx, AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
                                       nullptr, nullptr, 0);
    if (hwErr < 0) {
        hwReason = "av_hwdevice_ctx_create(VideoToolbox) 失败";
        p->hwDeviceCtx = nullptr;
    }
    else {
        p->hardware = true;
        int rc = open_codec(p, codec, true, &hwReason);
        if (rc != CATCHER_OK) {
            // 硬解打不开 ⇒ 清掉硬解上下文，回退软解再试一次。
            close_codec(p);
            if (p->hwDeviceCtx != nullptr) av_buffer_unref(&p->hwDeviceCtx);
            p->hardware = false;
            hwReason = "VideoToolbox 解码器打不开";
        }
        else if (!p->hwFormatSelected) {
            hwReason = "VideoToolbox 未提供 AV_PIX_FMT_VIDEOTOOLBOX 输出";
            p->hardware = false;
        }
    }

    if (!p->hardware) {
        CAT_LOG_WARN("硬解不可用（%s），回退软解", hwReason != nullptr ? hwReason : "未知原因");
        close_codec(p);
        if (p->hwDeviceCtx != nullptr) av_buffer_unref(&p->hwDeviceCtx);
        p->hwFallbackReason = hwReason != nullptr ? hwReason : "VideoToolbox 不可用";
        const char* swReason = nullptr;
        int rc = open_codec(p, codec, false, &swReason);
        if (rc != CATCHER_OK) {
            *reason = swReason != nullptr ? swReason : "软件解码器初始化失败";
            return CATCHER_ERR_NO_DECODER;
        }
    }

    p->pkt = av_packet_alloc();
    if (p->pkt == nullptr) {
        *reason = "av_packet_alloc 失败";
        close_codec(p);
        if (p->hwDeviceCtx != nullptr) av_buffer_unref(&p->hwDeviceCtx);
        return CATCHER_ERR_NO_DECODER;
    }

    CAT_LOG_INFO("VideoToolbox 初始化完成：%s，%dx%d@%d",
                 p->hardware ? "硬解" : "软解", width, height, frameRate);
    p->shouldQuit.store(false);
    p->threadRunning.store(true);
    p->started.store(true);
    p->thread = std::thread([this] { decoderThreadProc(); });
    return CATCHER_OK;
}

void VideoDecoder::stop()
{
    Impl* p = m_p;
    p->started.store(false);
    if (p->threadRunning.load()) {
        p->shouldQuit.store(true);
        LiWakeWaitForVideoFrame();
        if (p->thread.joinable()) p->thread.join();
        p->threadRunning.store(false);
    }

    if (p->pkt != nullptr) av_packet_free(&p->pkt);
    close_codec(p);
    if (p->nv12 != nullptr) av_frame_free(&p->nv12);
    if (p->sws != nullptr) {
        sws_freeContext(p->sws);
        p->sws = nullptr;
    }
    if (p->hwDeviceCtx != nullptr) av_buffer_unref(&p->hwDeviceCtx);
    p->hardware = false;
}

// ── 解码线程 ────────────────────────────────────────────────────────────────
void VideoDecoder::decoderThreadProc()
{
    Impl* p = m_p;
    while (!p->shouldQuit.load()) {
        VIDEO_FRAME_HANDLE handle = nullptr;
        PDECODE_UNIT du = nullptr;
        if (!LiWaitForNextVideoFrame(&handle, &du)) {
            if (p->shouldQuit.load()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        LiCompleteVideoFrame(handle, submit_decode_unit(p, du));
        receive_frames(p);
    }
}
