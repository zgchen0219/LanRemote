#include "ui/metal_video_surface_macos.hpp"
#include "platform/macos/pixel_buffer.hpp"
#include "ui/video_mailbox.hpp"
#include "ui/presentation_stats.hpp"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
#import <QuartzCore/CAShapeLayer.h>
#import <QuartzCore/CATextLayer.h>
#include <algorithm>
#import <dispatch/dispatch.h>
#include <QWidget>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

@interface LRMetalVideoView : NSView
@end
@implementation LRMetalVideoView
- (NSView*)hitTest:(NSPoint)point { (void)point; return nil; }
- (BOOL)acceptsFirstResponder { return NO; }
@end

@interface LRDropOverlayView : LRMetalVideoView
@end
@implementation LRDropOverlayView
- (BOOL)isFlipped { return YES; }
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

struct MetalVideoSurface::Impl : std::enable_shared_from_this<Impl> {
    struct PendingFrame {
        RawVideoFrame frame;
        CGSize drawableSize;
    };

    using Clock = VideoMailbox<PendingFrame>::Clock;

    QWidget& host;
    std::function<void()> onFailure;
    LRMetalVideoView* view{};
    LRDropOverlayView* overlayView{};
    CAShapeLayer *selectionFillLayer{}, *selectionBorderLayer{}, *cornersLayer{}, *ringLayer{}, *dotLayer{};
    CALayer* capsuleLayer{};
    CATextLayer* textLayer{};
    std::optional<MetalDropOverlay> scene;

    void createOverlay() {
        overlayView = [LRDropOverlayView new];
        overlayView.wantsLayer = YES;
        overlayView.layer.masksToBounds = YES;
        auto shape = [&]() {
            auto item = [CAShapeLayer layer];
            item.fillColor = nil;
            [overlayView.layer addSublayer:item];
            return item;
        };
        selectionFillLayer = shape();
        selectionBorderLayer = shape();
        selectionBorderLayer.lineWidth = 2.5;
        cornersLayer = shape();
        cornersLayer.lineWidth = 4;
        cornersLayer.lineCap = kCALineCapRound;
        cornersLayer.lineJoin = kCALineJoinRound;
        ringLayer = shape();
        ringLayer.lineWidth = 2;
        dotLayer = shape();
        capsuleLayer = [CALayer layer];
        capsuleLayer.cornerRadius = 15;
        capsuleLayer.backgroundColor = [NSColor colorWithSRGBRed:17./255 green:29./255 blue:43./255 alpha:235./255].CGColor;
        [overlayView.layer addSublayer:capsuleLayer];
        textLayer = [CATextLayer layer];
        textLayer.foregroundColor = NSColor.whiteColor.CGColor;
        textLayer.alignmentMode = kCAAlignmentCenter;
        textLayer.wrapped = YES;
        textLayer.font = (__bridge CFTypeRef)[NSFont systemFontOfSize:13];
        textLayer.fontSize = 13;
        [capsuleLayer addSublayer:textLayer];
        [view.superview addSubview:overlayView positioned:NSWindowAbove relativeTo:view];
    }

    void layoutOverlay(const MetalDropOverlay& data, CGFloat scale) {
        const auto rect = overlayView.bounds;
        const CGFloat w = rect.size.width, h = rect.size.height;
        overlayView.layer.contentsScale = scale;
        for (CALayer* item in overlayView.layer.sublayers) {
            item.contentsScale = scale;
            if (item != capsuleLayer) {
                item.frame = rect;
                item.hidden = !data.normPoint;
            }
        }
        textLayer.contentsScale = scale;
        QRectF box;
        if (data.normPoint) {
            const auto c = data.argb;
            NSColor* color = [NSColor colorWithSRGBRed:((c >> 16) & 255)/255. green:((c >> 8) & 255)/255.
                                                 blue:(c & 255)/255. alpha:(c >> 24)/255.];
            selectionFillLayer.fillColor = [color colorWithAlphaComponent:24./255].CGColor;
            selectionBorderLayer.strokeColor = cornersLayer.strokeColor = ringLayer.strokeColor = color.CGColor;
            dotLayer.fillColor = color.CGColor;
            const CGFloat x = data.normPoint->x()*w, y = data.normPoint->y()*h;
            const auto& b = data.normBounds;
            box = b ? QRectF(b->x()*w, b->y()*h, b->width()*w, b->height()*h) : QRectF(x-54, y-38, 108, 76);
            box = box.intersected(QRectF(3, 3, w-6, h-6));
            const bool small = box.width() < 8 || box.height() < 8;
            selectionFillLayer.hidden = selectionBorderLayer.hidden = cornersLayer.hidden = small;
            if (!small) {
                const CGFloat r = b ? 4 : 10;
                auto outline = CGPathCreateWithRoundedRect(box.toCGRect(), r, r, nullptr);
                selectionFillLayer.path = selectionBorderLayer.path = outline;
                CGPathRelease(outline);
                auto corners = CGPathCreateMutable();
                const auto len = std::min({14., box.width()/3, box.height()/3});
                for (int dx : {-1, 1}) for (int dy : {-1, 1}) {
                    const auto u = dx > 0 ? box.left() : box.right();
                    const auto v = dy > 0 ? box.top() : box.bottom();
                    CGPathMoveToPoint(corners, nullptr, u + dx*len, v);
                    CGPathAddLineToPoint(corners, nullptr, u, v);
                    CGPathAddLineToPoint(corners, nullptr, u, v + dy*len);
                }
                cornersLayer.path = corners;
                CGPathRelease(corners);
            }
            const auto circle = [&](CAShapeLayer* item, CGFloat r) {
                auto path = CGPathCreateWithEllipseInRect(CGRectMake(x-r, y-r, 2*r, 2*r), nullptr);
                item.path = path;
                CGPathRelease(path);
            };
            circle(ringLayer, b ? 9 : 17);
            circle(dotLayer, 3);
        }
        capsuleLayer.hidden = w < 56 || h < 38;
        if (capsuleLayer.hidden) return;
        NSString* label = data.label.toNSString();
        auto attrs = @{NSFontAttributeName: [NSFont systemFontOfSize:13]};
        const auto cw = std::min(w-16, std::ceil([label sizeWithAttributes:attrs].width)+28);
        const auto measured = [label boundingRectWithSize:NSMakeSize(cw-24, h)
            options:NSStringDrawingUsesLineFragmentOrigin attributes:attrs];
        const auto ch = std::min(h-16, std::max(30., std::ceil(measured.size.height)+12));
        const auto center = data.normBounds && !box.isEmpty() ? box.center().x() : w/2;
        const auto top = data.normBounds && box.top() > ch+10 ? box.top()-ch-6 : h-ch-8;
        capsuleLayer.frame = CGRectMake(std::clamp(center-cw/2, 8., std::max(8., w-cw-8)), top, cw, ch);
        textLayer.frame = CGRectMake(12, 5, cw-24, ch-10);
        if (![label isEqual:textLayer.string]) textLayer.string = label;
    }

    void setDropOverlay(const MetalDropOverlay& data, NSRect target, CGFloat scale) {
        NSCAssert(NSThread.isMainThread, @"Main thread only");
        const bool resized = !overlayView || !NSEqualRects(overlayView.frame, target) ||
                             overlayView.layer.contentsScale != scale;
        if (!resized && !overlayView.hidden && scene == data) return;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (!overlayView) createOverlay();
        if (resized) overlayView.frame = target;
        // Fading only changes the parent layer. Reuse the existing paths and text.
        if (resized || !scene || scene->normPoint != data.normPoint || scene->normBounds != data.normBounds ||
            scene->label != data.label || scene->argb != data.argb) {
            layoutOverlay(data, scale);
        }
        overlayView.layer.opacity = static_cast<float>(data.opacity);
        overlayView.hidden = NO;
        scene = data;
        [CATransaction commit];
    }

    void clearDropOverlay() {
        NSCAssert(NSThread.isMainThread, @"Main thread only");
        if (overlayView && !overlayView.hidden) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            overlayView.hidden = YES;
            [CATransaction commit];
        }
    }

    CAMetalLayer* layer{};
    id<MTLCommandQueue> queue{};
    id<MTLRenderPipelineState> pipeline{};
    CVMetalTextureCacheRef cache{};
    dispatch_queue_t renderQueue = dispatch_queue_create("lanremote.metal-present", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t inFlight = dispatch_semaphore_create(2);

    std::mutex mailboxMutex;
    std::mutex statsMutex;
    PresentationStats stats;
    VideoMailbox<PendingFrame> mailbox;
    std::atomic_bool renderQueued{false};
    std::atomic_bool idleStopQueued{false};
    std::atomic_bool linkRunning{false};
    std::atomic_bool stopping{false};
    std::atomic_bool failed{false};

    // AppKit and display-link lifecycle are controlled on the main thread.
    CVDisplayLinkRef displayLink{};
    CGDirectDisplayID displayId{};
    bool displayReady{};

    Impl(QWidget& widget, std::function<void()> failure) : host(widget), onFailure(std::move(failure)) {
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
        layer.allowsNextDrawableTimeout = YES;
        view.layer = layer;
        view.wantsLayer = YES;
        [parent addSubview:view positioned:NSWindowBelow relativeTo:nil];
    }

    // Use CVDisplayLink for the macOS 12.3 deployment floor. The SDK
    // deprecates this API in favor of view display links introduced in macOS 14.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    void setDisplay(CGDirectDisplayID id) {
        if (displayReady && id == displayId) return;
        stopLink();
        displayId = id;
        if (!displayLink && CVDisplayLinkCreateWithActiveCGDisplays(&displayLink) == kCVReturnSuccess) {
            if (CVDisplayLinkSetOutputCallback(displayLink, displayTick, this) != kCVReturnSuccess) {
                CVDisplayLinkRelease(displayLink);
                displayLink = nullptr;
            }
        }
        displayReady = displayLink && id != kCGNullDirectDisplay &&
                       CVDisplayLinkSetCurrentCGDisplay(displayLink, id) == kCVReturnSuccess;
        bool pending{};
        {
            const std::lock_guard lock(mailboxMutex);
            pending = mailbox.hasPending();
        }
        if (pending && view && !view.hidden && !stopping.load() && !failed.load()) {
            startOrRender();
        }
    }

    void stopLink() {
        if (linkRunning.exchange(false)) CVDisplayLinkStop(displayLink);
    }

    void startOrRender() {
        if (linkRunning.load()) return;
        if (displayReady) {
            linkRunning.store(true);
            if (CVDisplayLinkStart(displayLink) != kCVReturnSuccess) {
                linkRunning.store(false);
                displayReady = false;
            }
        }
        scheduleRender();
    }

    void shutdown() {
        clearDropOverlay();
        stopping.store(true);
        clearMailbox();
        stopLink();
        if (displayLink) {
            CVDisplayLinkRelease(displayLink);
            displayLink = nullptr;
        }
        if (view) view.hidden = YES;

        // A drawable acquisition can still be in progress. Drain away from
        // the UI thread, then finish AppKit teardown on the main queue.
        const auto self = shared_from_this();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            dispatch_sync(self->renderQueue, ^{
                if (self->cache) {
                    CVMetalTextureCacheFlush(self->cache, 0);
                    CFRelease(self->cache);
                    self->cache = nullptr;
                }
            });
            dispatch_async(dispatch_get_main_queue(), ^{
                [self->overlayView removeFromSuperview];
                [self->view removeFromSuperview];
            });
        });
    }
#pragma clang diagnostic pop

    void clearMailbox() {
        std::optional<PendingFrame> discarded;
        {
            const std::lock_guard lock(mailboxMutex);
            discarded = mailbox.clear();
        }
    }

    void hide() {
        clearDropOverlay();
        clearMailbox();
        stopLink();
        if (!view || view.hidden) return;
        view.hidden = YES;
        const auto self = shared_from_this();
        dispatch_async(renderQueue, ^{
            if (self->cache) CVMetalTextureCacheFlush(self->cache, 0);
        });
    }

    static CVReturn displayTick(CVDisplayLinkRef, const CVTimeStamp*, const CVTimeStamp*,
                                CVOptionFlags, CVOptionFlags*, void* context) {
        auto& self = *static_cast<Impl*>(context);
        if (!self.linkRunning.load()) return kCVReturnSuccess;
        bool idle;
        bool pending;
        {
            const std::lock_guard lock(self.mailboxMutex);
            idle = self.mailbox.idle(Clock::now());
            pending = self.mailbox.hasPending();
        }
        if (idle) {
            if (!self.idleStopQueued.exchange(true)) {
                const auto weak = self.weak_from_this();
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (const auto state = weak.lock()) {
                        state->idleStopQueued.store(false);
                        bool stillIdle;
                        {
                            const std::lock_guard lock(state->mailboxMutex);
                            stillIdle = state->mailbox.idle(Clock::now());
                        }
                        if (stillIdle) {
                            state->stopLink();
                            state->scheduleRender();
                        }
                    }
                });
            }
        } else if (pending) {
            self.scheduleRender();
        }
        return kCVReturnSuccess;
    }

    void scheduleRender(bool retryDrawable = false) {
        if (stopping.load() || failed.load() || renderQueued.load()) return;
        {
            const std::lock_guard lock(mailboxMutex);
            if (!mailbox.hasPending()) return;
        }
        if (renderQueued.exchange(true)) return;
        const auto self = shared_from_this();
        const auto render = ^{
            @autoreleasepool {
                self->renderQueued.store(false);
                self->renderPendingOnQueue();
            }
        };
        if (retryDrawable) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), renderQueue, render);
        } else {
            dispatch_async(renderQueue, render);
        }
    }

    void fail() {
        if (failed.exchange(true)) return;
        const auto weak = weak_from_this();
        dispatch_async(dispatch_get_main_queue(), ^{
            if (const auto self = weak.lock(); self && !self->stopping.load()) {
                self->hide();
                self->onFailure();
            }
        });
    }

    void renderPendingOnQueue() {
        if (stopping.load() || failed.load()) return;
        if (dispatch_semaphore_wait(inFlight, DISPATCH_TIME_NOW) != 0) return;
        std::optional<PendingFrame> pending;
        std::uint64_t generation{};
        {
            const std::lock_guard lock(mailboxMutex);
            pending = mailbox.take(true);
            generation = mailbox.generation();
        }
        if (!pending || stopping.load()) {
            dispatch_semaphore_signal(inFlight);
            return;
        }

        auto drawable = [layer nextDrawable];
        if (!drawable) {
            bool idleNow{};
            {
                const std::lock_guard lock(mailboxMutex);
                idleNow = mailbox.idle(Clock::now());
                mailbox.restore(std::move(*pending), generation);
            }
            dispatch_semaphore_signal(inFlight);
            // A nil drawable can occur transiently during Space switches, occlusion, or display sleep;
            // keep Metal active instead of permanently degrading to OpenGL.
            if (!idleNow && !linkRunning.load()) scheduleRender(true);
            return;
        }
        {
            const std::lock_guard lock(mailboxMutex);
            if (generation != mailbox.generation()) {
                dispatch_semaphore_signal(inFlight);
                return;
            }
        }
        if (!encode(*pending, drawable)) {
            dispatch_semaphore_signal(inFlight);
            fail();
        }
    }

    bool encode(const PendingFrame& pending, id<CAMetalDrawable> drawable) {
        const auto& frame = pending.frame;
        const auto pb = static_cast<CVPixelBufferRef>(frame.macos_pixel_buffer.get());
        const auto size = pending.drawableSize;
        CVMetalTextureCacheFlush(cache, 0);
        CVMetalTextureRef y{}, uv{};
        const auto map = [&](unsigned plane, MTLPixelFormat format, CVMetalTextureRef* texture) {
            return CVMetalTextureCacheCreateTextureFromImage(nullptr, cache, pb, nullptr, format,
                CVPixelBufferGetWidthOfPlane(pb, plane), CVPixelBufferGetHeightOfPlane(pb, plane), plane, texture);
        };
        if (map(0, MTLPixelFormatR8Unorm, &y) || map(1, MTLPixelFormatRG8Unorm, &uv)) {
            if (y) CFRelease(y);
            if (uv) CFRelease(uv);
            return false;
        }
        auto command = [queue commandBuffer];
        auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        auto encoder = [command renderCommandEncoderWithDescriptor:pass];
        if (!encoder) {
            CFRelease(y);
            CFRelease(uv);
            return false;
        }
        const bool bt709 = frame.color_matrix == ColorMatrix::Bt709 ||
            (frame.color_matrix == ColorMatrix::Unknown && (frame.width >= 1280 || frame.height >= 720));
        unsigned flags = (size.width == frame.width && size.height == frame.height ? 1 : 0) |
            (bt709 ? 2 : 0) |
            (CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange ? 4 : 0);
        [encoder setRenderPipelineState:pipeline];
        [encoder setFragmentTexture:CVMetalTextureGetTexture(y) atIndex:0];
        [encoder setFragmentTexture:CVMetalTextureGetTexture(uv) atIndex:1];
        [encoder setFragmentBytes:&flags length:sizeof(flags) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [encoder endEncoding];
        __block auto owner = frame.macos_pixel_buffer;
        const auto permit = inFlight;
        const auto weak = weak_from_this();
        [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
            CFRelease(y);
            CFRelease(uv);
            owner.reset();
            dispatch_semaphore_signal(permit);
            if (const auto self = weak.lock()) {
                if (completed.status == MTLCommandBufferStatusError) self->fail();
                else {
                    if (self->stats.enabled && completed.status == MTLCommandBufferStatusCompleted) {
                        const std::lock_guard lock(self->statsMutex);
                        self->stats.presented("Metal", "mailbox_dropped", Clock::now());
                    }
                    if (!self->linkRunning.load()) self->scheduleRender();
                }
            }
        }];
        [command presentDrawable:drawable];
        [command commit];
        return true;
    }
};

MetalVideoSurface::MetalVideoSurface(QWidget& host, std::function<void()> onFailure)
    : impl_(std::make_shared<Impl>(host, std::move(onFailure))) {
    if (isValid()) updateDisplayScreen();
}

MetalVideoSurface::~MetalVideoSurface() { impl_->shutdown(); }

bool MetalVideoSurface::isValid() const noexcept {
    return impl_->view != nil && impl_->view.superview != nil && !impl_->failed.load();
}

bool MetalVideoSurface::usesHardwareVSync() const noexcept { return impl_->displayReady; }

void MetalVideoSurface::updateDisplayScreen() {
    NSNumber* screenNumber = impl_->view.window.screen.deviceDescription[@"NSScreenNumber"];
    impl_->setDisplay(screenNumber ? screenNumber.unsignedIntValue : CGMainDisplayID());
}

MetalDrawResult MetalVideoSurface::submit(const RawVideoFrame& frame, const QRectF& rect) {
    if (!isValid()) return MetalDrawResult::Failed;
    if (rect.isEmpty()) return MetalDrawResult::Skipped;
    const auto pb = static_cast<CVPixelBufferRef>(frame.macos_pixel_buffer.get());
    if (!macos::isNv12(pb, frame.width, frame.height)) return MetalDrawResult::Failed;
    auto& s = *impl_;
    const auto scale = s.host.devicePixelRatioF();
    if (!std::isfinite(scale) || scale <= 0) return MetalDrawResult::Skipped;
    const auto size = CGSizeMake(std::round(rect.width() * scale), std::round(rect.height() * scale));
    if (size.width < 1 || size.height < 1) return MetalDrawResult::Skipped;

    const auto parent = s.view.superview;
    const auto top = parent.isFlipped ? rect.top() : NSHeight(parent.bounds) - rect.bottom();
    const auto targetFrame = NSMakeRect(rect.left(), top, rect.width(), rect.height());
    const bool frameChanged = !NSEqualRects(s.view.frame, targetFrame);
    const bool scaleChanged = s.layer.contentsScale != scale;
    const bool sizeChanged = !CGSizeEqualToSize(s.layer.drawableSize, size);
    const bool hiddenChanged = s.view.hidden;
    if (frameChanged || scaleChanged || sizeChanged || hiddenChanged) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        if (frameChanged) s.view.frame = targetFrame;
        if (scaleChanged) s.layer.contentsScale = scale;
        if (sizeChanged) s.layer.drawableSize = size;
        if (hiddenChanged) s.view.hidden = NO;
        if ((frameChanged || scaleChanged) && s.scene && s.overlayView && !s.overlayView.hidden) {
            s.setDropOverlay(*s.scene, targetFrame, scale);
        }
        [CATransaction commit];
    }

    std::optional<Impl::PendingFrame> replaced;
    {
        const std::lock_guard lock(s.mailboxMutex);
        replaced = s.mailbox.submit({frame, size}, Impl::Clock::now());
    }
    if (s.stats.enabled && replaced) {
        const std::lock_guard lock(s.statsMutex);
        ++s.stats.dropped;
    }
    s.startOrRender();
    return MetalDrawResult::Submitted;
}

void MetalVideoSurface::hide() { impl_->hide(); }

void MetalVideoSurface::clearDropOverlay() { impl_->clearDropOverlay(); }

void MetalVideoSurface::setDropOverlay(const MetalDropOverlay& data, const QRectF& rect) {
    NSCAssert(NSThread.isMainThread, @"Main thread only");
    if (!isValid() || rect.isEmpty()) return clearDropOverlay();
    auto parent = impl_->view.superview;
    const auto top = parent.isFlipped ? rect.top() : NSHeight(parent.bounds) - rect.bottom();
    const auto scale = parent.window ? parent.window.backingScaleFactor : impl_->layer.contentsScale;
    impl_->setDropOverlay(data, NSMakeRect(rect.left(), top, rect.width(), rect.height()), scale);
}

void MetalVideoSurface::raiseOverlay(QWidget& overlay) {
    NSCAssert(NSThread.isMainThread, @"Main thread only");
    auto hint = (__bridge NSView*)reinterpret_cast<void*>(overlay.winId());
    if (!hint.superview || hint.superview != impl_->view.superview) return;
    auto siblings = hint.superview.subviews;
    const auto hintIndex = [siblings indexOfObjectIdenticalTo:hint];
    const auto metalIndex = [siblings indexOfObjectIdenticalTo:impl_->view];
    if (hintIndex != NSNotFound && metalIndex != NSNotFound && hintIndex > metalIndex) return;
    [hint.superview addSubview:hint positioned:NSWindowAbove relativeTo:impl_->view];
}

} // namespace lanremote
