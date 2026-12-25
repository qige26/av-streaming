// ui_stats_overlay_macos.mm — 串流质量浮层的采样、排版与 CoreText 光栅化
//
// 文本口径与 Windows `ui_stats_overlay.cpp` 相同；区别是光栅化用 CoreText 到 premultiplied
// RGBA8（Metal 浮层纹理用 RGBA8Unorm + source-over 混合）。只在主线程调用。

#include "ui_internal_macos.h"

#import <CoreText/CoreText.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

const char* codec_name(int32_t format, char* buf, size_t buflen)
{
    switch (format) {
    case 0x0001: return "H.264";
    case 0x0004: return "H.264";
    case 0x0100: return "HEVC";
    case 0x0200: return "HEVC";
    case 0x0400: return "HEVC";
    case 0x0800: return "HEVC";
    case 0:      return "?";
    default:
        std::snprintf(buf, buflen, "0x%X", (unsigned)format);
        return buf;
    }
}

constexpr const char* kNa = "—";

bool rasterize_rgba(const std::string& text, int font_px, StatsOverlayMac::Image* out)
{
    if (text.empty() || out == nullptr) return false;
    const int px = std::max(10, std::min(font_px, 40));

    @autoreleasepool {
        CFStringRef cf_text = CFStringCreateWithCString(kCFAllocatorDefault, text.c_str(),
                                                        kCFStringEncodingUTF8);
        if (cf_text == nullptr) return false;

        CTFontRef font = CTFontCreateUIFontForLanguage(kCTFontUIFontSystem, (CGFloat)px, nullptr);
        if (font == nullptr) {
            font = CTFontCreateWithName(CFSTR("Helvetica"), (CGFloat)px, nullptr);
        }
        if (font == nullptr) {
            CFRelease(cf_text);
            return false;
        }
        CGColorRef white = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 1.0);

        CFMutableAttributedStringRef attr = CFAttributedStringCreateMutable(kCFAllocatorDefault, 0);
        CFAttributedStringReplaceString(attr, CFRangeMake(0, 0), cf_text);
        const CFRange full = CFRangeMake(0, CFAttributedStringGetLength(attr));
        CFAttributedStringSetAttribute(attr, full, kCTFontAttributeName, font);
        CFAttributedStringSetAttribute(attr, full, kCTForegroundColorAttributeName, white);

        CTFramesetterRef fs = CTFramesetterCreateWithAttributedString(attr);
        CGSize suggested = CTFramesetterSuggestFrameSizeWithConstraints(
            fs, CFRangeMake(0, 0), nullptr, CGSizeMake(4096, 4096), nullptr);
        const int pad = std::max(6, px / 3);
        int w = (int)std::ceil(suggested.width) + pad * 2;
        int h = (int)std::ceil(suggested.height) + pad * 2;
        if (w <= 0 || h <= 0 || w > 4096 || h > 2048) {
            CFRelease(fs); CFRelease(attr); CFRelease(white); CFRelease(font); CFRelease(cf_text);
            return false;
        }

        std::vector<uint8_t> pixels((size_t)w * (size_t)h * 4, 0);
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(
            pixels.data(), (size_t)w, (size_t)h, 8, (size_t)w * 4, cs,
            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(cs);
        if (ctx == nullptr) {
            CFRelease(fs); CFRelease(attr); CFRelease(white); CFRelease(font); CFRelease(cf_text);
            return false;
        }

        // 20% 黑底（premultiplied：0,0,0,51）
        CGContextSetRGBFillColor(ctx, 0.0, 0.0, 0.0, 0.2);
        CGContextFillRect(ctx, CGRectMake(0, 0, w, h));

        // 翻成左上原点绘制文本，使位图第 0 行是顶部（Metal 纹理 UV 直接对应）。
        CGContextSetTextMatrix(ctx, CGAffineTransformIdentity);
        CGContextTranslateCTM(ctx, 0, (CGFloat)h);
        CGContextScaleCTM(ctx, 1.0, -1.0);

        CGPathRef path = CGPathCreateWithRect(CGRectMake(pad, pad, w - pad * 2, h - pad * 2), nullptr);
        CTFrameRef frame = CTFramesetterCreateFrame(fs, CFRangeMake(0, 0), path, nullptr);
        if (frame != nullptr) {
            CTFrameDraw(frame, ctx);
            CFRelease(frame);
        }
        CGPathRelease(path);
        CGContextRelease(ctx);

        CFRelease(fs);
        CFRelease(attr);
        CFRelease(white);
        CFRelease(font);
        CFRelease(cf_text);

        out->rgba.swap(pixels);
        out->width = w;
        out->height = h;
        out->pitch = w * 4;
        return true;
    }
}

}  // namespace

void StatsOverlayMac::reset()
{
    last_ = Snapshot{};
}

bool StatsOverlayMac::update(catcher_client_t* client, int font_px, Image* out)
{
    if (client == nullptr || out == nullptr) return false;

    catcher_stats_t st;
    std::memset(&st, 0, sizeof(st));
    st.size = sizeof(st);
    if (catcher_get_stats(client, &st) != CATCHER_OK) return false;

    catcher_stream_stats_t si;
    std::memset(&si, 0, sizeof(si));
    si.size = sizeof(si);
    if (catcher_get_stream_stats(client, &si) != CATCHER_OK) return false;

    catcher_video_info_t vi;
    std::memset(&vi, 0, sizeof(vi));
    vi.size = sizeof(vi);
    const bool have_vi = (catcher_get_video_info(client, &vi) == CATCHER_OK);

    const auto now = std::chrono::steady_clock::now();
    const double dt = std::chrono::duration<double>(now - last_.at).count();

    double rx_fps = 0.0, dec_fps = 0.0, out_fps = 0.0;
    double mbps = 0.0, dec_ms = 0.0, drop_pct = 0.0;
    bool have_rate = false;
    bool have_dec_ms = false;

    if (last_.valid && dt > 1e-3 &&
        st.received_frames >= last_.received_frames &&
        st.decoded_frames >= last_.decoded_frames &&
        st.delivered_frames >= last_.delivered_frames &&
        st.network_dropped_frames >= last_.dropped_frames &&
        si.video_bytes >= last_.video_bytes &&
        si.decode_seconds >= last_.decode_seconds) {
        const uint64_t d_rx = st.received_frames - last_.received_frames;
        const uint64_t d_dec = st.decoded_frames - last_.decoded_frames;
        const uint64_t d_out = st.delivered_frames - last_.delivered_frames;
        const uint64_t d_drop = st.network_dropped_frames - last_.dropped_frames;
        const uint64_t d_bytes = si.video_bytes - last_.video_bytes;
        const double d_decode_s = si.decode_seconds - last_.decode_seconds;

        rx_fps = (double)d_rx / dt;
        dec_fps = (double)d_dec / dt;
        out_fps = (double)d_out / dt;
        mbps = (double)d_bytes * 8.0 / dt / 1e6;
        const uint64_t total = d_rx + d_drop;
        drop_pct = (total > 0) ? (100.0 * (double)d_drop / (double)total) : 0.0;
        if (d_dec > 0) {
            dec_ms = d_decode_s * 1000.0 / (double)d_dec;
            have_dec_ms = true;
        }
        have_rate = true;
    }

    last_.valid = true;
    last_.received_frames = st.received_frames;
    last_.decoded_frames = st.decoded_frames;
    last_.delivered_frames = st.delivered_frames;
    last_.dropped_frames = st.network_dropped_frames;
    last_.video_bytes = si.video_bytes;
    last_.decode_seconds = si.decode_seconds;
    last_.at = now;

    char codec_buf[16];
    const char* codec = codec_name(si.video_format, codec_buf, sizeof(codec_buf));

    char res[48];
    if (si.width > 0 && si.height > 0 && si.fps > 0)
        std::snprintf(res, sizeof(res), "%dx%d@%d", si.width, si.height, si.fps);
    else if (si.width > 0 && si.height > 0)
        std::snprintf(res, sizeof(res), "%dx%d", si.width, si.height);
    else
        std::snprintf(res, sizeof(res), "%s", kNa);

    const char* hw = "?";
    if (have_vi) {
        hw = (vi.hardware_decode == 1) ? "HW" : (vi.hardware_decode == 2) ? "SW" : "?";
    }

    char rate_rx[16], rate_dec[16], rate_out[16], rate_mbps[16], rate_drop[16], rate_dms[16];
    auto put = [](char* b, size_t n, bool ok, double v, int width, int prec) {
        if (ok) std::snprintf(b, n, "%*.*f", width, prec, v);
        else std::snprintf(b, n, "%*s", width, kNa);
    };
    put(rate_rx, sizeof(rate_rx), have_rate, rx_fps, 5, 1);
    put(rate_dec, sizeof(rate_dec), have_rate, dec_fps, 5, 1);
    put(rate_out, sizeof(rate_out), have_rate, out_fps, 5, 1);
    put(rate_mbps, sizeof(rate_mbps), have_rate, mbps, 6, 2);
    put(rate_drop, sizeof(rate_drop), have_rate, drop_pct, 5, 2);
    put(rate_dms, sizeof(rate_dms), have_dec_ms, dec_ms, 4, 1);

    char rtt[48];
    if (st.rtt_ms > 0) std::snprintf(rtt, sizeof(rtt), "%u ms (±%u)", st.rtt_ms, st.rtt_variance_ms);
    else std::snprintf(rtt, sizeof(rtt), "N/A");

    char line_now[320], line_total[320];
    std::snprintf(line_now, sizeof(line_now),
                  "%s  %s  %s   OUT %sfps (RX %s / DEC %s)   BR %s Mbps   DROP %s%%   RTT %s   DECODE %s ms",
                  codec, res, hw, rate_out, rate_rx, rate_dec,
                  rate_mbps, rate_drop, rtt, rate_dms);
    std::snprintf(line_total, sizeof(line_total),
                  "TOTAL   RX %llu   DEC %llu   OUT %llu   DROP %llu",
                  (unsigned long long)st.received_frames,
                  (unsigned long long)st.decoded_frames,
                  (unsigned long long)st.delivered_frames,
                  (unsigned long long)st.network_dropped_frames);

    char text[640];
    std::snprintf(text, sizeof(text), "%s\n%s", line_now, line_total);
    return rasterize_rgba(std::string(text), font_px, out);
}
