#include "ui/metal_video_surface_macos.hpp"
#include "platform/macos/pixel_buffer.hpp"

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <QWidget>
#include <atomic>
#include <cmath>
#include <memory>

@interface LRMetalVideoView : NSView
@end
@implementation LRMetalVideoView
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
@end

namespace lanremote {
namespace {
constexpr auto shader = R"MSL(
#include <metal_stdlib>
using namespace metal;
struct Vertex { float4 pos [[position]]; float2 uv; };
vertex Vertex vertexMain(uint id [[vertex_id]]) {
    float2 uv = float2(id & 1, id >> 1);
    return {float4(2*uv.x-1, 1-2*uv.y, 0, 1), uv};
}
fragment float4 fragmentMain(Vertex v [[stage_in]], texture2d<float> luma [[texture(0)]],
                             texture2d<float> chroma [[texture(1)]], constant uint& flags [[buffer(0)]]) {
    constexpr sampler linearSampler(coord::normalized, address::clamp_to_edge, filter::linear);
    constexpr sampler nearestSampler(coord::normalized, address::clamp_to_edge, filter::nearest);
    float y;
    if (flags & 1) y = luma.sample(nearestSampler,v.uv).r;
    else {
        float2 d = 1.0/float2(luma.get_width(),luma.get_height());
        y = luma.sample(linearSampler,v.uv).r;
        float4 n = float4(luma.sample(linearSampler,v.uv+float2(d.x,0)).r,
                          luma.sample(linearSampler,v.uv-float2(d.x,0)).r,
                          luma.sample(linearSampler,v.uv+float2(0,d.y)).r,
                          luma.sample(linearSampler,v.uv-float2(0,d.y)).r);
        float lo=min(y,min(min(n.x,n.y),min(n.z,n.w))), hi=max(y,max(max(n.x,n.y),max(n.z,n.w)));
        y=clamp(y+0.30*smoothstep(0.02,0.15,hi-lo)*(y-dot(n,float4(0.25))),lo,hi);
    }
    float2 uv=chroma.sample(linearSampler,v.uv).rg-128.0/255.0;
    if (!(flags & 4)) { y=(y-16.0/255.0)*255.0/219.0; uv*=255.0/224.0; }
    float kr=(flags & 2)?0.2126:0.299, kb=(flags & 2)?0.0722:0.114;
    float r=y+2*(1-kr)*uv.y, b=y+2*(1-kb)*uv.x;
    return float4(saturate(float3(r,(y-kr*r-kb*b)/(1-kr-kb),b)),1);
}
)MSL";
}

struct MetalVideoSurface::Impl {
    std::shared_ptr<std::atomic_bool> failed = std::make_shared<std::atomic_bool>(false);
    QWidget& host;
    LRMetalVideoView* view{};
    CAMetalLayer* layer{};
    id<MTLCommandQueue> queue{};
    id<MTLRenderPipelineState> pipeline{};
    CVMetalTextureCacheRef cache{};

    explicit Impl(QWidget& widget) : host(widget) {
        auto device = MTLCreateSystemDefaultDevice();
        if (!device) return;
        auto library = [device newLibraryWithSource:[NSString stringWithUTF8String:shader] options:nil error:nil];
        if (!library) return;
        auto desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [library newFunctionWithName:@"vertexMain"];
        desc.fragmentFunction = [library newFunctionWithName:@"fragmentMain"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        pipeline = [device newRenderPipelineStateWithDescriptor:desc error:nil];
        queue = [device newCommandQueue];
        if (!queue || !pipeline || CVMetalTextureCacheCreate(nullptr, nullptr, device, nullptr, &cache)) return;

        auto parent = (__bridge NSView*)reinterpret_cast<void*>(host.winId());
        if (!parent) return;
        view = [LRMetalVideoView new];
        view.hidden = YES;
        layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        layer.maximumDrawableCount = 3;
        layer.displaySyncEnabled = YES;
        layer.allowsNextDrawableTimeout = NO;
        view.layer = layer;
        view.wantsLayer = YES;
        [parent addSubview:view positioned:NSWindowBelow relativeTo:nil];
    }

    ~Impl() {
        [view removeFromSuperview];
        if (cache) {
            CVMetalTextureCacheFlush(cache, 0);
            CFRelease(cache);
        }
    }
};

MetalVideoSurface::MetalVideoSurface(QWidget& host) : impl_(std::make_unique<Impl>(host)) {}
MetalVideoSurface::~MetalVideoSurface() = default;

bool MetalVideoSurface::isValid() const noexcept {
    return impl_->view != nil && impl_->view.superview != nil && !impl_->failed->load();
}

MetalDrawResult MetalVideoSurface::draw(const RawVideoFrame& frame, const QRectF& rect) {
    auto& s = *impl_;
    if (!s.view || !s.view.superview || s.failed->load()) return MetalDrawResult::Failed;
    if (rect.isEmpty()) return MetalDrawResult::Skipped;
    auto pb = static_cast<CVPixelBufferRef>(frame.macos_pixel_buffer.get());
    if (!macos::isNv12(pb, frame.width, frame.height)) return MetalDrawResult::Failed;
    const auto scale = s.host.devicePixelRatioF();
    const auto size = CGSizeMake(std::round(rect.width()*scale), std::round(rect.height()*scale));
    if (size.width < 1 || size.height < 1) return MetalDrawResult::Skipped;

    CVMetalTextureCacheFlush(s.cache, 0);
    CVMetalTextureRef y{}, uv{};
    const auto map = [&](unsigned plane, MTLPixelFormat format, CVMetalTextureRef* texture) {
        return CVMetalTextureCacheCreateTextureFromImage(nullptr, s.cache, pb, nullptr, format,
            CVPixelBufferGetWidthOfPlane(pb, plane), CVPixelBufferGetHeightOfPlane(pb, plane), plane, texture);
    };
    const auto release = [&] { if (y) CFRelease(y); if (uv) CFRelease(uv); };
    if (map(0, MTLPixelFormatR8Unorm, &y) || map(1, MTLPixelFormatRG8Unorm, &uv)) {
        release();
        return MetalDrawResult::Failed;
    }
    const auto parent = s.view.superview;
    const auto top = parent.isFlipped ? rect.top() : NSHeight(parent.bounds) - rect.bottom();
    const auto targetFrame = NSMakeRect(rect.left(), top, rect.width(), rect.height());
    if (!NSEqualRects(s.view.frame, targetFrame)) s.view.frame = targetFrame;
    if (s.layer.contentsScale != scale) s.layer.contentsScale = scale;
    if (!CGSizeEqualToSize(s.layer.drawableSize, size)) s.layer.drawableSize = size;
    if (s.view.hidden) s.view.hidden = NO;
    auto drawable = [s.layer nextDrawable];
    if (!drawable) { release(); return MetalDrawResult::Skipped; }
    auto command = [s.queue commandBuffer];
    if (!command) { release(); return MetalDrawResult::Failed; }
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) { release(); return MetalDrawResult::Failed; }
    const bool bt709 = frame.color_matrix == ColorMatrix::Bt709 ||
        (frame.color_matrix == ColorMatrix::Unknown && (frame.width >= 1280 || frame.height >= 720));
    unsigned flags = (size.width == frame.width && size.height == frame.height ? 1 : 0) |
        (bt709 ? 2 : 0) | (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? 4 : 0);
    [encoder setRenderPipelineState:s.pipeline];
    [encoder setFragmentTexture:CVMetalTextureGetTexture(y) atIndex:0];
    [encoder setFragmentTexture:CVMetalTextureGetTexture(uv) atIndex:1];
    [encoder setFragmentBytes:&flags length:sizeof(flags) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [encoder endEncoding];
    auto owner = frame.macos_pixel_buffer;
    auto failed = s.failed;
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status == MTLCommandBufferStatusError) failed->store(true);
        (void)owner;
        CFRelease(y);
        CFRelease(uv);
    }];
    [command presentDrawable:drawable];
    [command commit];
    return MetalDrawResult::Presented;
}

void MetalVideoSurface::hide() {
    if (!impl_->view || impl_->view.hidden) return;
    impl_->view.hidden = YES;
    if (impl_->cache) CVMetalTextureCacheFlush(impl_->cache, 0);
}

void MetalVideoSurface::raiseOverlay(QWidget& overlay) {
    auto hint = (__bridge NSView*)reinterpret_cast<void*>(overlay.winId());
    if (impl_->view && hint && hint.superview == impl_->view.superview)
        [hint.superview addSubview:hint positioned:NSWindowAbove relativeTo:impl_->view];
}

} // namespace lanremote
