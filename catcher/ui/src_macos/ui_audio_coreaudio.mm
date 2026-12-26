// ui_audio_coreaudio.mm — CoreAudio AudioUnit 默认输出播放（语义对齐 Windows WASAPI）
//
// · 第一次 push 才按 PCM 的声道/采样率开设备（开设备在独立线程，不在音频回调里）
// · 200 ms 环形缓冲，满则丢最旧并计数
// · 2 声道 stereo / 6 声道 FL FR FC LFE BL BR；默认设备不支持请求声道数时发 AUDIO_FAILED，
//   不静默降混（文档约定）

#include "ui_internal_macos.h"

#include <AudioToolbox/AudioToolbox.h>
#include <AudioUnit/AudioUnit.h>
#include <CoreAudio/CoreAudio.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace {

constexpr uint32_t kRingMs = 200;

uint32_t default_output_channels(AudioDeviceID* out_device = nullptr)
{
    if (out_device != nullptr) *out_device = kAudioObjectUnknown;
    AudioObjectPropertyAddress dev_addr = {
        kAudioHardwarePropertyDefaultOutputDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    AudioObjectID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &dev_addr, 0, nullptr,
                                   &size, &device) != noErr || device == kAudioObjectUnknown) {
        return 0;
    }
    if (out_device != nullptr) *out_device = (AudioDeviceID)device;

    AudioObjectPropertyAddress cfg_addr = {
        kAudioDevicePropertyStreamConfiguration,
        kAudioDevicePropertyScopeOutput,
        kAudioObjectPropertyElementMain
    };
    UInt32 cfg_size = 0;
    if (AudioObjectGetPropertyDataSize(device, &cfg_addr, 0, nullptr, &cfg_size) != noErr ||
        cfg_size == 0) {
        return 0;
    }
    std::vector<uint8_t> raw(cfg_size);
    auto* list = reinterpret_cast<AudioBufferList*>(raw.data());
    if (AudioObjectGetPropertyData(device, &cfg_addr, 0, nullptr, &cfg_size, list) != noErr) {
        return 0;
    }
    uint32_t total = 0;
    for (UInt32 i = 0; i < list->mNumberBuffers; ++i) {
        total += list->mBuffers[i].mNumberChannels;
    }
    return total;
}

bool build_channel_layout(uint32_t channels, std::vector<uint8_t>* out)
{
    AudioChannelLabel labels[6] = {};
    if (channels == 1) {
        labels[0] = kAudioChannelLabel_Center;
    }
    else if (channels == 2) {
        labels[0] = kAudioChannelLabel_Left;
        labels[1] = kAudioChannelLabel_Right;
    }
    else if (channels == 6) {
        // 与 FFmpeg/Opus multistream 5.1 输出顺序一致：FL FR FC LFE BL BR
        labels[0] = kAudioChannelLabel_Left;
        labels[1] = kAudioChannelLabel_Right;
        labels[2] = kAudioChannelLabel_Center;
        labels[3] = kAudioChannelLabel_LFEScreen;
        labels[4] = kAudioChannelLabel_LeftSurround;
        labels[5] = kAudioChannelLabel_RightSurround;
    }
    else {
        return false;
    }

    const size_t base = offsetof(AudioChannelLayout, mChannelDescriptions);
    out->assign(base + (size_t)channels * sizeof(AudioChannelDescription), 0);
    auto* layout = reinterpret_cast<AudioChannelLayout*>(out->data());
    layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
    layout->mNumberChannelDescriptions = channels;
    for (uint32_t i = 0; i < channels; ++i) {
        layout->mChannelDescriptions[i].mChannelLabel = labels[i];
    }
    return true;
}

}  // namespace

UiAudioCoreAudio::~UiAudioCoreAudio()
{
    stop();
}

OSStatus UiAudioCoreAudio::render_callback(void* refCon, AudioUnitRenderActionFlags* flags,
                                           const AudioTimeStamp* ts, UInt32 bus, UInt32 frames,
                                           AudioBufferList* ioData)
{
    (void)flags; (void)ts; (void)bus;
    auto* self = static_cast<UiAudioCoreAudio*>(refCon);
    if (self == nullptr || ioData == nullptr || ioData->mNumberBuffers == 0) {
        return noErr;
    }

    auto* out = static_cast<float*>(ioData->mBuffers[0].mData);
    if (out == nullptr) return noErr;

    const size_t ch = self->channels_;
    const size_t want = (size_t)frames * ch;
    size_t got = 0;
    if (ch > 0) {
        std::lock_guard<std::mutex> lock(self->mutex_);
        got = (self->count_ < want) ? self->count_ : want;
        const size_t ring_size = self->ring_.size();
        if (ring_size > 0) {
            for (size_t i = 0; i < got; ++i) {
                out[i] = self->ring_[self->read_pos_];
                self->read_pos_ = (self->read_pos_ + 1) % ring_size;
            }
        }
        else {
            got = 0;
        }
        self->count_ -= got;
    }
    if (got < want) {
        std::memset(out + got, 0, (want - got) * sizeof(float));
    }
    return noErr;
}

void UiAudioCoreAudio::open_and_start(uint32_t channels, uint32_t sample_rate)
{
    char why[192] = "未知原因";
    auto note = [&why](const char* reason) {
        std::snprintf(why, sizeof(why), "%s", reason);
        std::fprintf(stderr, "[catcher-ui][audio] %s\n", why);
    };

    AudioComponentInstance unit = nullptr;
    AudioDeviceID opened_device = kAudioObjectUnknown;
    bool ok = [&]() -> bool {
        const uint32_t max_ch = default_output_channels(&opened_device);
        if (max_ch == 0) {
            note("没有默认播放设备（CoreAudio 默认输出不可用）");
            return false;
        }
        if (max_ch < channels) {
            char buf[160];
            std::snprintf(buf, sizeof(buf),
                          "默认输出设备最多 %u 声道，请求 %u 声道（不静默降混）",
                          max_ch, channels);
            note(buf);
            return false;
        }

        std::vector<uint8_t> layout;
        if (!build_channel_layout(channels, &layout)) {
            note("不支持的声道数（仅支持 1/2/6）");
            return false;
        }

        AudioComponentDescription desc = {};
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_DefaultOutput;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (comp == nullptr) {
            note("找不到 DefaultOutput AudioUnit");
            return false;
        }
        OSStatus st = AudioComponentInstanceNew(comp, &unit);
        if (st != noErr || unit == nullptr) {
            note("AudioComponentInstanceNew 失败");
            return false;
        }

        AudioStreamBasicDescription asbd = {};
        asbd.mSampleRate = (Float64)sample_rate;
        asbd.mFormatID = kAudioFormatLinearPCM;
        asbd.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
        asbd.mBytesPerPacket = channels * sizeof(float);
        asbd.mFramesPerPacket = 1;
        asbd.mBytesPerFrame = channels * sizeof(float);
        asbd.mChannelsPerFrame = channels;
        asbd.mBitsPerChannel = 32;
        st = AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat,
                                  kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
        if (st != noErr) {
            note("AudioUnitSetProperty(StreamFormat) 失败");
            return false;
        }

        st = AudioUnitSetProperty(unit, kAudioUnitProperty_AudioChannelLayout,
                                  kAudioUnitScope_Input, 0, layout.data(),
                                  (UInt32)layout.size());
        if (st != noErr) {
            note("AudioUnitSetProperty(AudioChannelLayout) 失败（设备不接受该声道布局）");
            return false;
        }

        AURenderCallbackStruct cb = {};
        cb.inputProc = &UiAudioCoreAudio::render_callback;
        cb.inputProcRefCon = this;
        st = AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback,
                                  kAudioUnitScope_Input, 0, &cb, sizeof(cb));
        if (st != noErr) {
            note("AudioUnitSetProperty(SetRenderCallback) 失败");
            return false;
        }

        st = AudioUnitInitialize(unit);
        if (st != noErr) {
            note("AudioUnitInitialize 失败");
            return false;
        }
        st = AudioOutputUnitStart(unit);
        if (st != noErr) {
            note("AudioOutputUnitStart 失败");
            return false;
        }

        unit_ = unit;
        unit = nullptr;
        opened_device_id_.store((uint32_t)opened_device);
        ok_.store(true);
        std::fprintf(stderr, "[catcher-ui][audio] CoreAudio 已打开：%u 声道 @ %u Hz\n",
                     channels, sample_rate);
        if (on_opened) on_opened(channels, sample_rate);
        return true;
    }();

    if (!ok) {
        if (unit != nullptr) AudioComponentInstanceDispose(unit);
        failed_.store(true);
        if (on_error) on_error(why);
    }
}

void UiAudioCoreAudio::push(const float* interleaved, uint32_t frames,
                            uint32_t channels, uint32_t sample_rate)
{
    if (interleaved == nullptr || frames == 0 || channels == 0) return;

    // 默认输出设备中途变化/消失：不静默继续（也不降混），按契约报 AUDIO_FAILED 一次。
    // 每 ~0.6 秒查一次即可，避免在每个音频包上都打 CoreAudio HAL。
    if (ok_.load() && ((push_count_.fetch_add(1) & 31u) == 0)) {
        AudioDeviceID current = kAudioObjectUnknown;
        const uint32_t cur_ch = default_output_channels(&current);
        const uint32_t opened = opened_device_id_.load();
        if (cur_ch == 0 || opened == 0 || (uint32_t)current != opened) {
            if (!device_changed_notified_.exchange(true) && on_error) {
                on_error(cur_ch == 0 ? "默认输出设备已消失（无可用播放设备）"
                                     : "默认输出设备已变化——音频未自动重开，不静默降混");
            }
        }
    }

    if (!started_) {
        started_ = true;
        channels_ = channels;
        rate_ = sample_rate;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ring_.assign((size_t)sample_rate * kRingMs / 1000u * channels, 0.0f);
            read_pos_ = write_pos_ = count_ = 0;
        }
        open_thread_ = std::thread([this, channels, sample_rate] {
            open_and_start(channels, sample_rate);
        });
    }

    if (channels != channels_) {
        std::fprintf(stderr,
                     "[catcher-ui][audio] 声道数从 %u 变成 %u —— 本段丢弃\n",
                     channels_, channels);
        dropped_frames_.fetch_add(frames);
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (ring_.empty()) {
        dropped_frames_.fetch_add(frames);
        return;
    }
    const size_t want = (size_t)frames * channels_;
    if (want >= ring_.size()) {
        dropped_frames_.fetch_add(frames);
        return;
    }
    const size_t overflow = (count_ + want > ring_.size()) ? (count_ + want - ring_.size()) : 0;
    if (overflow > 0) {
        read_pos_ = (read_pos_ + overflow) % ring_.size();
        count_ -= overflow;
        dropped_frames_.fetch_add(overflow / channels_);
    }
    for (size_t i = 0; i < want; ++i) {
        ring_[write_pos_] = interleaved[i];
        write_pos_ = (write_pos_ + 1) % ring_.size();
    }
    count_ += want;
}

void UiAudioCoreAudio::stop()
{
    if (open_thread_.joinable()) open_thread_.join();

    if (unit_ != nullptr) {
        AudioComponentInstance unit = (AudioComponentInstance)unit_;
        if (ok_.load()) {
            AudioOutputUnitStop(unit);
            AudioUnitUninitialize(unit);
        }
        AudioComponentInstanceDispose(unit);
        unit_ = nullptr;
    }
    ok_.store(false);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ring_.clear();
        read_pos_ = write_pos_ = count_ = 0;
    }
    failed_.store(false);
    opened_device_id_.store(0);
    device_changed_notified_.store(false);
    push_count_.store(0);
    started_ = false;
}
