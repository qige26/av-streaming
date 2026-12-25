// video_decode.h — SDK 自己的精简解码器（P3-Q3 改选：不移植 ffmpeg.cpp）
//
// 只做一件事：**NAL → AVFrame → 回调**。不做渲染、不做 pacing、不做 overlay。
// 与 moonlight-qt 的 FFmpegVideoDecoder 的关系：调用序列与已知坑有参照，
// 但没有共用代码 —— 那份的渲染器是它的硬解设备来源，剥不干净（见 P3 执行记录）。
#pragma once

struct catcher_client;

class VideoDecoder {
public:
    // 定义在 .cpp。**刻意公开**：内部实现里有一批自由函数（D3D11 设备建立、
    // mcc 的 down-call 回调）要按 C 风格传指针，做成成员只会更难读。
    struct Impl;

    VideoDecoder();
    ~VideoDecoder();

    // 返回 0 成功。失败时 *reason 输出一句可直接打给用户的说明。
    int start(int videoFormat, int width, int height, int frameRate,
              catcher_client* owner, const char** reason);
    void stop();

    // 供 mcc 的 DECODER_RENDERER_CALLBACKS.capabilities 使用。
    int  capabilities() const;
    bool isHardwareAccelerated() const;

    // 0 = 尚不可用/未知（未 start，或 Android API < 28 无法从 codec 名判定）；
    // 1 = 硬件；2 = 软件。`catcher_get_video_info()` 直接用它，避免把
    // “API < 28 不知道”误报成“软解”。
    int  hardwareDecodeState() const;

    // 硬解不可用、回退软解时的原因；**没发生回退时返回 nullptr**。
    // 🔴 与 hardwareDecodeState() == 2 配对：软解时它必定非空（`start()` 只在这一条
    //    分支上写它）。调用方（`dr_setup()`）用它拼 `CATCHER_EV_DEGRADED` 的说明 ——
    //    SPEC §9.3 要求"降级必须上报，不能只写一行日志"。
    const char* hardwareFallbackReason() const;

    // 解码线程主体（由 start() 拉起）。
    void decoderThreadProc();

#ifdef __ANDROID__
    // 设置/替换输出 Surface；库自己 acquire，旧引用由库 release。
    // 未 start 时保存，start 时使用；已 start 时热切换输出目标。
    int setSurface(struct ANativeWindow* window);
#endif

private:
    Impl* m_p;
};
