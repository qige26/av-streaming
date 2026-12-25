// audio_decode.cpp — Opus 多流解码 → float32 PCM 回调
//
// 参考了 moonlight-qt 的 app/streaming/audio/audio.cpp，但**只取解码那一段**：
// 那份 255 行里绝大部分是音频**设备**管理（SDL / slaudio 后端选择、初始化失败
// 后的重建、丢弃窗口）。SDK 不做输出，所以那些一行都不需要。
//
// 真正有效的只有两处，也正是最容易写错的：
//   1. 用 mcc 在 `arInit` 里递过来的 OPUS_MULTISTREAM_CONFIGURATION 建解码器
//      —— **不能自己假设声道数/耦合流数**，那是协商结果；
//   2. 用 opus_multistream_decode_float，输出交错 float32，与 catcher_pcm_t 一致。

#include "catcher_internal.h"

#include <Limelight.h>        // 自带 extern "C" 守卫，不要再包一层
#include <opus_multistream.h>

#include <cstdlib>
#include <cstring>

namespace {

constexpr int kMaxAudioSamplesPerFrame = 4800;   // 100 ms @48 kHz，远大于实际的 240

struct AudioDecoder {
    OpusMSDecoder* decoder = nullptr;
    int channelCount = 0;
    int sampleRate = 0;
    int samplesPerFrame = 0;
    float* buffer = nullptr;
    catcher_client* owner = nullptr;

    // ── 诊断计数（2026-10-08 加）──
    // 起因：一次 155 秒的会话只交付了 50 次 PCM 回调，而按帧率推算应当远不止。
    // 「收到多少包」与「解出多少包」是两个不同的数，**分开记才能定性**：
    //   · callbacks ≈ decoded  ⇒ 解码没问题，瓶颈在**上游没送那么多**；
    //   · callbacks >> decoded ⇒ 包在到，但都没解出样本（DTX / 静音 / 解码失败）。
    // 没有这两个数时，只能对着 `delivered_pcm_frames` 一个孤零零的合计数猜。
    uint64_t callbacks = 0;   // mcc 递进来多少包
    uint64_t decoded = 0;     // 其中解出 >0 个采样的
    uint64_t silent = 0;      // 解出 0 个采样的（DTX / 静音包，不是错误）
};

AudioDecoder g_audio;

int audio_init(int audioConfiguration,
               const POPUS_MULTISTREAM_CONFIGURATION opusConfig,
               void* arContext,
               int arFlags)
{
    (void)audioConfiguration;
    (void)arContext;
    (void)arFlags;

    if (opusConfig == nullptr) {
        return -1;
    }

    if (g_audio.decoder != nullptr) {
        opus_multistream_decoder_destroy(g_audio.decoder);
        g_audio.decoder = nullptr;
    }

    int error = OPUS_OK;
    g_audio.decoder = opus_multistream_decoder_create(opusConfig->sampleRate,
                                                      opusConfig->channelCount,
                                                      opusConfig->streams,
                                                      opusConfig->coupledStreams,
                                                      opusConfig->mapping,
                                                      &error);
    if (g_audio.decoder == nullptr) {
        CAT_LOG_ERROR("Opus 多流解码器创建失败：%d", error);
        return -1;
    }

    g_audio.channelCount = opusConfig->channelCount;
    g_audio.sampleRate = opusConfig->sampleRate;
    g_audio.samplesPerFrame = opusConfig->samplesPerFrame;

    free(g_audio.buffer);
    g_audio.buffer = static_cast<float*>(
        malloc(sizeof(float) * kMaxAudioSamplesPerFrame * g_audio.channelCount));
    if (g_audio.buffer == nullptr) {
        opus_multistream_decoder_destroy(g_audio.decoder);
        g_audio.decoder = nullptr;
        return -1;
    }

    CAT_LOG_INFO("音频：%d 声道 @ %d Hz，每帧 %d 采样",
                 g_audio.channelCount, g_audio.sampleRate, g_audio.samplesPerFrame);
    return 0;
}

void audio_cleanup(void)
{
    if (g_audio.decoder != nullptr) {
        opus_multistream_decoder_destroy(g_audio.decoder);
        g_audio.decoder = nullptr;
    }
    free(g_audio.buffer);
    g_audio.buffer = nullptr;
}

void audio_decode_and_deliver(char* sampleData, int sampleLength)
{
    if (g_audio.decoder == nullptr || g_audio.buffer == nullptr) {
        return;
    }
    g_audio.callbacks++;
    int maxFrames = kMaxAudioSamplesPerFrame;

    int decoded = opus_multistream_decode_float(g_audio.decoder,
                                                reinterpret_cast<unsigned char*>(sampleData),
                                                sampleLength,
                                                g_audio.buffer,
                                                maxFrames,
                                                0);
    if (decoded <= 0) {
        // 静音的包也会返回 0 —— 它不是错误，别刷日志。但**要计数**（见 AudioDecoder 的说明）。
        g_audio.silent++;
        return;
    }
    g_audio.decoded++;

    if (g_audio.owner == nullptr || g_audio.owner->audio_cb == nullptr) {
        return;
    }

    catcher_pcm_t pcm;
    memset(&pcm, 0, sizeof(pcm));
    pcm.size = sizeof(pcm);
    pcm.samples = g_audio.buffer;
    pcm.frames = static_cast<uint32_t>(decoded);
    pcm.channels = static_cast<uint32_t>(g_audio.channelCount);
    pcm.sample_rate = static_cast<uint32_t>(g_audio.sampleRate);

    catcher_emit_audio(g_audio.owner, &pcm);

    g_audio.owner->stats.delivered_pcm_frames += static_cast<uint64_t>(decoded);
}

}  // namespace

// ── 给 session 用的接口 ─────────────────────────────────────────────────────
void audio_set_owner(catcher_client* owner) { g_audio.owner = owner; }

void audio_shutdown(void)
{
    // 收尾时把三个数打出来 —— 它是判断"音频为什么少"的**唯一判据**：
    //   · packets ≈ decoded  ⇒ 上游就没送那么多（主机侧静音 / 没在放声音）；
    //   · packets >> decoded ⇒ 包到了但都解不出样本（DTX 或解码失败）。
    // 一次会话一行，不值当为它动 ABI（`catcher_stats_t` 加字段要走版本）。
    if (g_audio.callbacks > 0) {
        CAT_LOG_INFO("音频统计：收到 %llu 包，解出 %llu 包，静音/空包 %llu",
                     static_cast<unsigned long long>(g_audio.callbacks),
                     static_cast<unsigned long long>(g_audio.decoded),
                     static_cast<unsigned long long>(g_audio.silent));
    }
    g_audio.callbacks = g_audio.decoded = g_audio.silent = 0;
    audio_cleanup();
}

// ── 给 mcc 的 AUDIO_RENDERER_CALLBACKS ──────────────────────────────────────
void audio_fill_callbacks(AUDIO_RENDERER_CALLBACKS* cbs)
{
    LiInitializeAudioCallbacks(cbs);
    cbs->init = audio_init;
    cbs->cleanup = audio_cleanup;
    cbs->decodeAndPlaySample = audio_decode_and_deliver;
    // 库不做输出设备 ⇒ 不存在"设备缓冲"的时长约束，任意时长的采样都能接。
    cbs->capabilities = CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION;
}
