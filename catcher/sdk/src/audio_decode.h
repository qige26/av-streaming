// audio_decode.h — 内部接口（audio_decode.cpp 实现）
#pragma once

#include <Limelight.h>   // 自带 extern "C" 守卫，不要再包一层

struct catcher_client;

// 填充 mcc 的音频回调。SDK 只做 Opus 解码 → PCM 回调，**不做输出**。
void audio_fill_callbacks(AUDIO_RENDERER_CALLBACKS* cbs);

// 回调要投递给哪个客户端（在 catcher_start 之前设置）。
void audio_set_owner(catcher_client* owner);

// 会话结束时释放解码器与缓冲。
void audio_shutdown();
