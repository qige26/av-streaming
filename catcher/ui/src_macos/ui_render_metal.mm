// ui_render_metal.mm — CAMetalLayer + CVMetalTextureCache 呈现
//
// · 解码线程 render() 只保留最新一帧（CVPixelBuffer CFRetain / CPU 平面复制）
// · 主线程 render_tick() 取帧、建 CVMetalTexture，NV12 → RGB（Rec.601/709 + video/full range），
//   再画 20% 黑底浮层（premultiplied RGBA）
// · 不把 CVPixelBuffer 尺寸当作可见尺寸：按 frame->width/height 裁 UV

#include "ui_internal_macos.h"

#include <CoreVideo/CoreVideo.h>
#include <Metal/Metal.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

const char* kShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VOut {
    float4 pos [[position]];
    float2 uv;
};

vertex VOut vs_main(const device float4* verts [[buffer(0)]], uint vid [[vertex_id]]) {
    float4 v = verts[vid];
    VOut o;
    o.pos = float4(v.x, v.y, 0.0, 1.0);
    o.uv = v.zw;
    return o;
}

struct VideoU {
    float4 r;
    float4 g;
    float4 b;
    float y_mul;
    float y_add;
    float c_mul;
    float c_add;
};

fragment float4 fs_video(VOut in [[stage_in]],
                        texture2d<float> texY [[texture(0)]],
                        texture2d<float> texUV [[texture(1)]],
                        constant VideoU& u [[buffer(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    float yv = texY.sample(s, in.uv).r;
    float2 uv = texUV.sample(s, in.uv).rg;
    float y = (yv + u.y_add) * u.y_mul;
    float uu = (uv.x + u.c_add) * u.c_mul;
    float vv = (uv.y + u.c_add) * u.c_mul;
    float3 yuv = float3(y, uu, vv);
    float3 rgb = float3(dot(u.r.xyz, yuv), dot(u.g.xyz, yuv), dot(u.b.xyz, yuv));
    return float4(clamp(rgb, float3(0.0), float3(1.0)), 1.0);
}

fragment float4 fs_overlay(VOut in [[stage_in]],
                           texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);
    return tex.sample(s, in.uv);
}
)MSL";

struct VideoUniforms {
    float r[4];
    float g[4];
    float b[4];
    float y_mul;
    float y_add;
    float c_mul;
    float c_add;
};

struct Vertex {
    float x, y, u, v;
};

static_assert(sizeof(VideoUniforms) == 64, "VideoUniforms 必须与 MSL 结构布局一致");

id<MTLRenderPipelineState> make_pipeline(id<MTLDevice> dev, id<MTLLibrary> lib,
                                         NSString* vs_name, NSString* fs_name, bool blend)
{
    id<MTLFunction> vs = [lib newFunctionWithName:vs_name];
    id<MTLFunction> fs = [lib newFunctionWithName:fs_name];
    if (!vs || !fs) return nil;
    MTLRenderPipelineDescriptor* desc = [[MTLRenderPipelineDescriptor alloc] init];
    desc.vertexFunction = vs;
    desc.fragmentFunction = fs;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    if (blend) {
        desc.colorAttachments[0].blendingEnabled = YES;
        desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    NSError* err = nil;
    id<MTLRenderPipelineState> ps = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
    if (!ps) {
        UI_LOG_ERROR("Metal 管线(%s)创建失败：%s", vs_name.UTF8String,
                     err ? err.localizedDescription.UTF8String : "unknown");
    }
    return ps;
}

void release_id(void*& p)
{
    if (p) { ui_release_obj(p); p = nullptr; }
}

}  // namespace

UiRenderMetal::~UiRenderMetal()
{
    shutdown();
}

void UiRenderMetal::set_layer(void* metal_layer)
{
    layer_ = metal_layer;
}

void UiRenderMetal::release_metal_locked()
{
    if (cpu_tex_y_) release_id(cpu_tex_y_);
    if (cpu_tex_uv_) release_id(cpu_tex_uv_);
    cpu_w_ = cpu_h_ = 0;
    if (overlay_tex_) release_id(overlay_tex_);
    overlay_w_ = overlay_h_ = 0;
    if (pipeline_video_) release_id(pipeline_video_);
    if (pipeline_overlay_) release_id(pipeline_overlay_);
    if (queue_) release_id(queue_);
    if (device_) release_id(device_);
    if (cm_cache_) {
        CVMetalTextureCacheFlush((CVMetalTextureCacheRef)cm_cache_, 0);
        CFRelease((CVMetalTextureCacheRef)cm_cache_);
        cm_cache_ = nullptr;
    }
}

bool UiRenderMetal::init()
{
    if (pipeline_state_.load() == kStateReady) return true;
    if (layer_ == nullptr) {
        return false;
    }
    pipeline_state_.store(kStateBuilding);

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            UI_LOG_ERROR("Metal 不可用：MTLCreateSystemDefaultDevice 返回 nil");
            pipeline_state_.store(kStateFailed);
            return false;
        }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!queue) {
            UI_LOG_ERROR("Metal 命令队列创建失败");
            pipeline_state_.store(kStateFailed);
            return false;
        }
        CVMetalTextureCacheRef cache = nullptr;
        if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, dev, nullptr, &cache) != kCVReturnSuccess ||
            cache == nullptr) {
            UI_LOG_ERROR("CVMetalTextureCacheCreate 失败");
            pipeline_state_.store(kStateFailed);
            return false;
        }

        NSError* err = nil;
        NSString* src = [NSString stringWithUTF8String:kShaderSource];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        if (!lib) {
            UI_LOG_ERROR("Metal 着色器编译失败：%s",
                         err ? err.localizedDescription.UTF8String : "unknown");
            CVMetalTextureCacheFlush(cache, 0);
            CFRelease(cache);
            pipeline_state_.store(kStateFailed);
            return false;
        }
        id<MTLRenderPipelineState> pv = make_pipeline(dev, lib, @"vs_main", @"fs_video", false);
        id<MTLRenderPipelineState> po = make_pipeline(dev, lib, @"vs_main", @"fs_overlay", true);
        if (!pv || !po) {
            CVMetalTextureCacheFlush(cache, 0);
            CFRelease(cache);
            pipeline_state_.store(kStateFailed);
            return false;
        }

        device_ = ui_retain_obj(dev);
        queue_ = ui_retain_obj(queue);
        cm_cache_ = (void*)cache;
        pipeline_video_ = ui_retain_obj(pv);
        pipeline_overlay_ = ui_retain_obj(po);
        // CAMetalLayer 默认 device 是 nil；不设置的话 nextDrawable 拿不到可绘制对象。
        [(__bridge CAMetalLayer*)layer_ setDevice:dev];
    }

    pipeline_state_.store(kStateReady);
    return true;
}

void UiRenderMetal::release_frame(Frame& f)
{
    if (f.pb) {
        CFRelease((CFTypeRef)f.pb);
        f.pb = nullptr;
    }
    f.y.clear();
    f.uv.clear();
    f.valid = false;
    f.gpu = false;
    f.width = f.height = 0;
}

void UiRenderMetal::render(const catcher_frame_t* frame)
{
    if (frame == nullptr) return;
    if (frame->format != CATCHER_FMT_CVPIXELBUFFER && frame->format != CATCHER_FMT_NV12_CPU) {
        return;
    }
    if (frame->width <= 0 || frame->height <= 0) return;

    Frame nf;
    nf.valid = true;
    nf.width = frame->width;
    nf.height = frame->height;

    if (frame->format == CATCHER_FMT_CVPIXELBUFFER) {
        if (frame->gpu_handle == nullptr) return;
        nf.gpu = true;
        nf.pb = frame->gpu_handle;
        // 直接 CFRetain 持有 CVPixelBufferRef；与 catcher_frame_t::add_ref 的语义相同，
        // 但不需要在回调后再配对调用 release（我们持有到呈现/命令缓冲完成）。
        CFRetain((CFTypeRef)nf.pb);
    }
    else {
        const uint8_t* ysrc = (const uint8_t*)frame->planes[0];
        const uint8_t* uvsrc = (const uint8_t*)frame->planes[1];
        if (ysrc == nullptr || uvsrc == nullptr) return;
        const int y_stride = frame->strides[0] ? (int)frame->strides[0] : frame->width;
        const int uv_stride = frame->strides[1] ? (int)frame->strides[1] : frame->width;
        const int uv_h = (frame->height + 1) / 2;
        nf.y.resize((size_t)frame->width * (size_t)frame->height);
        for (int r = 0; r < frame->height; ++r) {
            std::memcpy(nf.y.data() + (size_t)r * frame->width,
                        ysrc + (size_t)r * y_stride, (size_t)frame->width);
        }
        nf.uv.resize((size_t)frame->width * (size_t)uv_h);
        for (int r = 0; r < uv_h; ++r) {
            std::memcpy(nf.uv.data() + (size_t)r * frame->width,
                        uvsrc + (size_t)r * uv_stride, (size_t)frame->width);
        }
    }

    have_last_frame_.store(true);
    last_frame_width_.store(frame->width);
    last_frame_height_.store(frame->height);
    last_frame_gpu_.store(frame->format == CATCHER_FMT_CVPIXELBUFFER);

    std::lock_guard<std::mutex> lock(frame_mu_);
    if (have_latest_ && latest_.valid) {
        release_frame(latest_);
        ++frames_dropped_while_ready_;
    }
    latest_ = std::move(nf);
    have_latest_ = true;
}

bool UiRenderMetal::ensure_cpu_textures(int w, int h)
{
    if (cpu_tex_y_ && cpu_tex_uv_ && cpu_w_ == w && cpu_h_ == h) return true;
    if (cpu_tex_y_) release_id(cpu_tex_y_);
    if (cpu_tex_uv_) release_id(cpu_tex_uv_);
    cpu_w_ = cpu_h_ = 0;
    id<MTLDevice> dev = (__bridge id<MTLDevice>)device_;
    if (!dev) return false;

    const int uv_w = std::max(1, w / 2);
    const int uv_h = std::max(1, h / 2);
    MTLTextureDescriptor* dy = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                 width:(NSUInteger)w
                                                                                height:(NSUInteger)h
                                                                             mipmapped:NO];
    dy.usage = MTLTextureUsageShaderRead;
    dy.storageMode = MTLStorageModeShared;
    MTLTextureDescriptor* duv = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm
                                                                                  width:(NSUInteger)uv_w
                                                                                 height:(NSUInteger)uv_h
                                                                              mipmapped:NO];
    duv.usage = MTLTextureUsageShaderRead;
    duv.storageMode = MTLStorageModeShared;
    id<MTLTexture> ty = [dev newTextureWithDescriptor:dy];
    id<MTLTexture> tuv = [dev newTextureWithDescriptor:duv];
    if (!ty || !tuv) {
        UI_LOG_ERROR("CPU 上传纹理创建失败（%dx%d）", w, h);
        return false;
    }
    cpu_tex_y_ = ui_retain_obj(ty);
    cpu_tex_uv_ = ui_retain_obj(tuv);
    cpu_w_ = w;
    cpu_h_ = h;
    return true;
}

void UiRenderMetal::upload_overlay_if_pending()
{
    std::vector<uint8_t> pixels;
    int w = 0, h = 0, pitch = 0;
    {
        std::lock_guard<std::mutex> lock(overlay_mu_);
        if (!overlay_pending_dirty_) return;
        pixels.swap(overlay_pending_);
        w = overlay_pending_w_;
        h = overlay_pending_h_;
        pitch = overlay_pending_pitch_;
        overlay_pending_dirty_ = false;
    }
    if (w <= 0 || h <= 0 || pixels.empty()) return;
    id<MTLDevice> dev = (__bridge id<MTLDevice>)device_;
    if (!dev) return;

    MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                               width:(NSUInteger)w
                                                                              height:(NSUInteger)h
                                                                           mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:d];
    if (!tex) {
        UI_LOG_ERROR("浮层纹理创建失败（%dx%d）", w, h);
        return;
    }
    std::vector<uint8_t> tight;
    const uint8_t* src = pixels.data();
    if (pitch != w * 4) {
        tight.resize((size_t)w * (size_t)h * 4);
        for (int r = 0; r < h; ++r) {
            std::memcpy(tight.data() + (size_t)r * w * 4, pixels.data() + (size_t)r * pitch, (size_t)w * 4);
        }
        src = tight.data();
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
            mipmapLevel:0
              withBytes:src
            bytesPerRow:(NSUInteger)w * 4];
    if (overlay_tex_) release_id(overlay_tex_);
    overlay_tex_ = ui_retain_obj(tex);
    overlay_w_ = w;
    overlay_h_ = h;
}

void UiRenderMetal::render_tick()
{
    if (!layer_) return;
    if (pipeline_state_.load() == kStateNotStarted) {
        if (!init()) return;
    }
    const int pstate = pipeline_state_.load();
    if (pstate != kStateReady) {
        // 管线失败或未就绪：丢弃待呈现帧并计数（不静默留旧帧）。
        Frame dropped;
        {
            std::lock_guard<std::mutex> lock(frame_mu_);
            if (have_latest_) {
                dropped = std::move(latest_);
                have_latest_ = false;
            }
        }
        if (dropped.valid) {
            release_frame(dropped);
            ++dropped_before_ready_;
        }
        return;
    }

    @autoreleasepool {
        CAMetalLayer* layer = (__bridge CAMetalLayer*)layer_;
        const CGSize bounds = layer.bounds.size;
        if (bounds.width <= 0 || bounds.height <= 0) return;

        Frame f;
        {
            std::lock_guard<std::mutex> lock(frame_mu_);
            if (!have_latest_ || !latest_.valid) return;
            f = std::move(latest_);
            have_latest_ = false;
        }
        if (!f.valid) return;

        upload_overlay_if_pending();

        const CGFloat scale = layer.contentsScale > 0 ? layer.contentsScale : 1.0;
        const CGSize want_ds = CGSizeMake(bounds.width * scale, bounds.height * scale);
        if (layer.drawableSize.width != want_ds.width || layer.drawableSize.height != want_ds.height) {
            layer.drawableSize = want_ds;
        }

        const double bw = bounds.width;
        const double bh = bounds.height;
        const double aspect = (double)f.width / (double)f.height;
        double vw = bw;
        double vh = bw / aspect;
        if (vh > bh) { vh = bh; vw = bh * aspect; }
        const double vx = (bw - vw) * 0.5;
        const double vy = (bh - vh) * 0.5;
        {
            std::lock_guard<std::mutex> lock(state_mu_);
            has_video_rect_ = true;
            vr_x_ = (int)std::lround(vx);
            vr_y_ = (int)std::lround(vy);
            vr_w_ = (int)std::lround(vw);
            vr_h_ = (int)std::lround(vh);
        }

        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) {
            release_frame(f);
            return;
        }

        id<MTLCommandQueue> queue = (__bridge id<MTLCommandQueue>)queue_;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor* rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = drawable.texture;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];

        id<MTLTexture> texY = nil;
        id<MTLTexture> texUV = nil;
        CVMetalTextureRef cvY = nullptr;
        CVMetalTextureRef cvUV = nullptr;
        CVPixelBufferRef pb = nullptr;
        double uv_scale_w = 1.0, uv_scale_h = 1.0;

        if (f.gpu) {
            pb = (CVPixelBufferRef)f.pb;
            f.pb = nullptr; // 所有权转给 completion handler
            CVMetalTextureCacheRef cache = (CVMetalTextureCacheRef)cm_cache_;
            const size_t yW = CVPixelBufferGetWidthOfPlane(pb, 0);
            const size_t yH = CVPixelBufferGetHeightOfPlane(pb, 0);
            const size_t uvW = CVPixelBufferGetWidthOfPlane(pb, 1);
            const size_t uvH = CVPixelBufferGetHeightOfPlane(pb, 1);
            CVReturn r1 = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pb, nullptr, MTLPixelFormatR8Unorm,
                yW, yH, 0, &cvY);
            CVReturn r2 = CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, pb, nullptr, MTLPixelFormatRG8Unorm,
                uvW, uvH, 1, &cvUV);
            if (r1 == kCVReturnSuccess && r2 == kCVReturnSuccess && cvY && cvUV &&
                yW > 0 && yH > 0) {
                texY = CVMetalTextureGetTexture(cvY);
                texUV = CVMetalTextureGetTexture(cvUV);
            }
            if (!texY || !texUV) {
                UI_LOG_WARN("CVMetalTextureCacheCreateTextureFromImage 失败");
                if (cvY) { CFRelease(cvY); cvY = nullptr; }
                if (cvUV) { CFRelease(cvUV); cvUV = nullptr; }
                if (pb) { CFRelease(pb); pb = nullptr; }
                [enc endEncoding];
                release_frame(f);
                return;
            }
            uv_scale_w = (double)f.width / (double)yW;
            uv_scale_h = (double)f.height / (double)yH;
        }
        else {
            if (!ensure_cpu_textures(f.width, f.height)) {
                [enc endEncoding];
                release_frame(f);
                return;
            }
            id<MTLTexture> ty = (__bridge id<MTLTexture>)cpu_tex_y_;
            id<MTLTexture> tuv = (__bridge id<MTLTexture>)cpu_tex_uv_;
            const int uv_w = std::max(1, f.width / 2);
            const int uv_h = std::max(1, f.height / 2);
            [ty replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)f.width, (NSUInteger)f.height)
                  mipmapLevel:0
                    withBytes:f.y.data()
                  bytesPerRow:(NSUInteger)f.width];
            [tuv replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)uv_w, (NSUInteger)uv_h)
                   mipmapLevel:0
                     withBytes:f.uv.data()
                   bytesPerRow:(NSUInteger)f.width];
            texY = ty;
            texUV = tuv;
        }

        // 视频 quad（NDC，左上原点 y 向下 → NDC y 向上）
        const float x0 = (float)(vx / bw * 2.0 - 1.0);
        const float x1 = (float)((vx + vw) / bw * 2.0 - 1.0);
        const float y_top = (float)(1.0 - vy / bh * 2.0);
        const float y_bot = (float)(1.0 - (vy + vh) / bh * 2.0);
        const float uw = (float)uv_scale_w;
        const float uh = (float)uv_scale_h;
        Vertex verts[6] = {
            { x0, y_top, 0.0f, 0.0f },
            { x1, y_top, uw,   0.0f },
            { x0, y_bot, 0.0f, uh   },
            { x1, y_top, uw,   0.0f },
            { x1, y_bot, uw,   uh   },
            { x0, y_bot, 0.0f, uh   },
        };

        VideoUniforms u = {};
        bool rec709 = false;
        bool full_range = false;
        if (f.gpu && pb) {
            full_range = (CVPixelBufferGetPixelFormatType(pb) ==
                          kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
            CFTypeRef att = CVBufferCopyAttachment(pb, kCVImageBufferYCbCrMatrixKey, nullptr);
            if (att != nullptr) {
                if (CFEqual(att, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) rec709 = true;
                CFRelease(att);
            }
        }
        if (rec709) {
            u.r[0] = 1.0f; u.r[1] = 0.0f;       u.r[2] = 1.5748f;
            u.g[0] = 1.0f; u.g[1] = -0.187324f; u.g[2] = -0.468124f;
            u.b[0] = 1.0f; u.b[1] = 1.8556f;    u.b[2] = 0.0f;
        }
        else {
            u.r[0] = 1.0f; u.r[1] = 0.0f;       u.r[2] = 1.402f;
            u.g[0] = 1.0f; u.g[1] = -0.344136f; u.g[2] = -0.714136f;
            u.b[0] = 1.0f; u.b[1] = 1.772f;     u.b[2] = 0.0f;
        }
        if (full_range) {
            u.y_mul = 1.0f; u.y_add = 0.0f;
            u.c_mul = 1.0f; u.c_add = -0.5f;
        }
        else {
            u.y_mul = 255.0f / 219.0f; u.y_add = -16.0f / 255.0f;
            u.c_mul = 255.0f / 224.0f; u.c_add = -128.0f / 255.0f;
        }

        // 与上游 Moonlight 一样显式设置 layer 色域，避免在 P3 屏幕上把
        // Rec.601/709 的 RGB 数值直接当原生色域显示造成偏色。
        const int want_cs = rec709 ? 2 : 1;
        if (layer_colorspace_kind_ != want_cs) {
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(
                rec709 ? kCGColorSpaceITUR_709 : kCGColorSpaceSRGB);
            if (cs) {
                layer.colorspace = cs;
                if (layer_colorspace_ != nullptr) {
                    CGColorSpaceRelease((CGColorSpaceRef)layer_colorspace_);
                }
                layer_colorspace_ = (void*)cs;
                layer_colorspace_kind_ = want_cs;
            }
        }

        [enc setRenderPipelineState:(__bridge id<MTLRenderPipelineState>)pipeline_video_];
        [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [enc setFragmentTexture:texY atIndex:0];
        [enc setFragmentTexture:texUV atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        // 浮层（premultiplied RGBA，右下角，1 texel = 1 物理像素）
        if (overlay_enabled_.load() && overlay_tex_ && overlay_w_ > 0 && overlay_h_ > 0) {
            const double ow_pts = overlay_w_ / scale;
            const double oh_pts = overlay_h_ / scale;
            const double margin = 10.0;
            double ox = vx + vw - ow_pts - margin;
            double oy = vy + vh - oh_pts - margin;
            if (ox < vx) ox = vx;
            if (oy < vy) oy = vy;
            const float ox0 = (float)(ox / bw * 2.0 - 1.0);
            const float ox1 = (float)((ox + ow_pts) / bw * 2.0 - 1.0);
            const float oy0 = (float)(1.0 - oy / bh * 2.0);
            const float oy1 = (float)(1.0 - (oy + oh_pts) / bh * 2.0);
            Vertex ov[6] = {
                { ox0, oy0, 0.0f, 0.0f },
                { ox1, oy0, 1.0f, 0.0f },
                { ox0, oy1, 0.0f, 1.0f },
                { ox1, oy0, 1.0f, 0.0f },
                { ox1, oy1, 1.0f, 1.0f },
                { ox0, oy1, 0.0f, 1.0f },
            };
            [enc setRenderPipelineState:(__bridge id<MTLRenderPipelineState>)pipeline_overlay_];
            [enc setVertexBytes:ov length:sizeof(ov) atIndex:0];
            [enc setFragmentTexture:(__bridge id<MTLTexture>)overlay_tex_ atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }

        [enc endEncoding];
        [cb presentDrawable:drawable];

        if (f.gpu && pb) {
            [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
                (void)buffer;
                if (cvY) CFRelease(cvY);
                if (cvUV) CFRelease(cvUV);
                if (pb) CFRelease(pb);
            }];
        }
        else {
            if (cvY) CFRelease(cvY);
            if (cvUV) CFRelease(cvUV);
            if (pb) CFRelease(pb);
        }
        [cb commit];
        // CPU 路径的 Y/UV 纹理是复用的；不等上一帧命令缓冲完成就 replaceRegion
        // 会让 GPU 读到下一帧的数据。软解回退路径才走这里，同步等待可接受。
        if (!f.gpu) [cb waitUntilCompleted];
        ++frames_rendered_;
        release_frame(f);
    }
}

void UiRenderMetal::shutdown()
{
    Frame f;
    {
        std::lock_guard<std::mutex> lock(frame_mu_);
        if (have_latest_) {
            f = std::move(latest_);
            have_latest_ = false;
        }
    }
    release_frame(f);

    {
        std::lock_guard<std::mutex> lock(overlay_mu_);
        overlay_pending_.clear();
        overlay_pending_w_ = overlay_pending_h_ = overlay_pending_pitch_ = 0;
        overlay_pending_dirty_ = false;
    }
    release_metal_locked();

    pipeline_state_.store(kStateNotStarted);
    if (layer_colorspace_ != nullptr) {
        if (layer_ != nullptr) [(__bridge CAMetalLayer*)layer_ setColorspace:nullptr];
        CGColorSpaceRelease((CGColorSpaceRef)layer_colorspace_);
        layer_colorspace_ = nullptr;
    }
    layer_colorspace_kind_ = 0;
    dropped_before_ready_.store(0);
    frames_rendered_.store(0);
    frames_dropped_while_ready_.store(0);
    have_last_frame_.store(false);
    last_frame_width_.store(0);
    last_frame_height_.store(0);
    last_frame_gpu_.store(false);

    std::lock_guard<std::mutex> lock(state_mu_);
    has_video_rect_ = false;
}

UiRenderMetal::Info UiRenderMetal::info() const
{
    Info out;
    out.pipeline_state = pipeline_state_.load();
    out.frames_rendered = frames_rendered_.load();
    out.frames_dropped_before_ready = dropped_before_ready_.load();
    out.have_last_frame = have_last_frame_.load();
    out.last_frame_width = last_frame_width_.load();
    out.last_frame_height = last_frame_height_.load();
    out.last_frame_gpu = last_frame_gpu_.load();
    return out;
}

bool UiRenderMetal::video_rect_client(int* x, int* y, int* w, int* h) const
{
    std::lock_guard<std::mutex> lock(state_mu_);
    if (!has_video_rect_) return false;
    if (x) *x = vr_x_;
    if (y) *y = vr_y_;
    if (w) *w = vr_w_;
    if (h) *h = vr_h_;
    return true;
}

void UiRenderMetal::set_overlay_enabled(bool on)
{
    overlay_enabled_.store(on);
    if (!on) {
        if (overlay_tex_) release_id(overlay_tex_);
        overlay_w_ = overlay_h_ = 0;
        std::lock_guard<std::mutex> lock(overlay_mu_);
        overlay_pending_.clear();
        overlay_pending_dirty_ = false;
        overlay_pending_w_ = overlay_pending_h_ = overlay_pending_pitch_ = 0;
    }
}

void UiRenderMetal::submit_overlay(const void* rgba, int width, int height, int pitch)
{
    if (!rgba || width <= 0 || height <= 0 || pitch < width * 4) return;
    std::lock_guard<std::mutex> lock(overlay_mu_);
    overlay_pending_.assign((const uint8_t*)rgba,
                            (const uint8_t*)rgba + (size_t)pitch * (size_t)height);
    overlay_pending_w_ = width;
    overlay_pending_h_ = height;
    overlay_pending_pitch_ = pitch;
    overlay_pending_dirty_ = true;
}

void UiRenderMetal::clear_overlay()
{
    if (overlay_tex_) release_id(overlay_tex_);
    overlay_w_ = overlay_h_ = 0;
    std::lock_guard<std::mutex> lock(overlay_mu_);
    overlay_pending_.clear();
    overlay_pending_dirty_ = false;
    overlay_pending_w_ = overlay_pending_h_ = overlay_pending_pitch_ = 0;
}
