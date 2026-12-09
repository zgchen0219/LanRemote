#import <AppKit/AppKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>

#include "ui/outbound_drag_bridge.hpp"

#include "core/file_paths.hpp"

#include <QFile>
#include <QPointer>
#include <QWidget>

#include <chrono>
#include <condition_variable>
#include <set>

namespace lanremote {
namespace {

using namespace std::chrono_literals;
constexpr std::uint64_t prefetchLimit = 20ULL * 1024 * 1024;

bool prefetch(const std::vector<DragFile>& files) {
    auto remaining = prefetchLimit;
    for (const auto& file : files) {
        if (file.size > remaining) return false;
        remaining -= file.size;
    }
    return true;
}

NSError* promiseError(NSString* description) {
    return [NSError errorWithDomain:@"LanRemote.FilePromise" code:1
                          userInfo:@{NSLocalizedDescriptionKey:description}];
}

} // namespace

class PromiseBatch : public std::enable_shared_from_this<PromiseBatch> {
public:
    explicit PromiseBatch(OutboundDragHooks hooks) : hooks_(std::move(hooks)) {}

    // Request, dragEnded and tidy run on the main thread. Promise writers wait on a separate operation queue.
    void request() {
        if (requested_ || ended_) return;
        requested_ = true;
        const auto self = shared_from_this();
        hooks_.status(QObject::tr("正在拉取承诺文件…"));
        if (!hooks_.pull([self](ReversePullResult result) {
            self->setResult(std::move(result));
            dispatch_async(dispatch_get_main_queue(), ^{ self->tidy(); });
        })) {
            setResult({{}, false, "File offer expired"});
            tidy();
        }
    }

    std::filesystem::path awaitFile(std::size_t index) {
        const auto self = shared_from_this();
        dispatch_async(dispatch_get_main_queue(), ^{ self->request(); });
        std::unique_lock lock(mutex_);
        if (!ready_.wait_for(lock, 120s, [this] { return result_.has_value(); })) {
            lock.unlock();
            dispatch_async(dispatch_get_main_queue(), ^{
                self->cancel(QObject::tr("文件承诺写入超时"));
            });
            return {};
        }
        if (!result_->error.empty() || index >= result_->paths.size()) return {};
        return result_->paths[index];
    }

    void dragEnded(bool accepted) {
        finishedGesture_ = true;
        if (!accepted) {
            cancel(QObject::tr("本地文件拖放已取消"));
            return;
        }
        tidy();
        if (!requested_ && !ended_) {
            const auto self = shared_from_this();
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                if (!self->requested_ && !self->ended_) self->cancel(QObject::tr("目标应用未请求承诺文件"));
            });
        }
    }

    void writeFailed() const {
        const auto status = hooks_.status;
        dispatch_async(dispatch_get_main_queue(), ^{ status(QObject::tr("目标文件写入失败，已拉取的文件留在暂存目录")); });
    }

private:
    void setResult(ReversePullResult result) {
        std::lock_guard lock(mutex_);
        if (!result_) result_ = std::move(result);
        ready_.notify_all();
    }

    void tidy() {
        if (ended_ || !finishedGesture_) return;
        std::optional<ReversePullResult> result;
        {
            std::lock_guard lock(mutex_);
            result = result_;
        }
        if (!result) return;
        if (result->error.empty()) {
            // Destinations may still be reading the staged files. Release the core's
            // batch handle without moving those URLs.
            hooks_.finish(false);
            hooks_.status(QObject::tr("文件已拉取，正在交付给目标应用"));
        } else if (result->saved_to_downloads && !result->paths.empty()) {
            hooks_.status(QObject::tr("拉取未完成，已接收的文件已保存至默认目录"));
        } else {
            hooks_.status(QObject::tr("无法拉取承诺文件 · %1").arg(QString::fromStdString(result->error)));
        }
        ended_ = true;
        hooks_.ended();
    }

    void cancel(const QString& message) {
        if (ended_) return;
        bool staged{};
        {
            std::lock_guard lock(mutex_);
            staged = result_ && result_->error.empty() && !result_->paths.empty();
            result_ = ReversePullResult{{}, false, "File promise cancelled"};
            ready_.notify_all();
        }
        hooks_.cancel();
        const auto saved = staged ? hooks_.finish(true) : ReversePullResult{};
        hooks_.status(saved.saved_to_downloads && !saved.paths.empty()
            ? QObject::tr("本地拖放已取消，已拉取的文件已保存至默认目录") : message);
        ended_ = true;
        hooks_.ended();
    }

    OutboundDragHooks hooks_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::optional<ReversePullResult> result_;
    bool requested_{};
    bool finishedGesture_{};
    bool ended_{};
};

} // namespace lanremote

@interface LRPromiseDelegate : NSObject<NSFilePromiseProviderDelegate> {
@public
    std::shared_ptr<lanremote::PromiseBatch> batch;
    std::size_t index;
    NSString* filename;
}
@end

@implementation LRPromiseDelegate

- (NSString*)filePromiseProvider:(NSFilePromiseProvider*)provider fileNameForType:(NSString*)type {
    static_cast<void>(provider);
    static_cast<void>(type);
    return filename;
}

- (NSOperationQueue*)operationQueueForFilePromiseProvider:(NSFilePromiseProvider*)provider {
    static_cast<void>(provider);
    static NSOperationQueue* queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = [[NSOperationQueue alloc] init];
        queue.maxConcurrentOperationCount = 4;
        queue.qualityOfService = NSQualityOfServiceUserInitiated;
    });
    return queue;
}

- (void)filePromiseProvider:(NSFilePromiseProvider*)provider writePromiseToURL:(NSURL*)url
         completionHandler:(void (^)(NSError*))completion {
    static_cast<void>(provider);
    const auto path = batch->awaitFile(index);
    if (path.empty()) {
        completion(lanremote::promiseError(@"The remote file could not be received"));
        return;
    }

    NSURL* source = [NSURL fileURLWithFileSystemRepresentation:path.c_str() isDirectory:NO relativeToURL:nil];
    NSError* writeError = nil;
    @try {
        // AppKit supplies the promised destination, and the receiver can already hold
        // a coordination claim there. Copy directly as in the AppKit promise sample.
        if (![[NSFileManager defaultManager] copyItemAtURL:source toURL:url error:&writeError] && !writeError) {
            writeError = lanremote::promiseError(@"The promised file could not be copied");
        }
    } @catch (NSException* exception) {
        writeError = lanremote::promiseError(exception.reason);
    }
    if (writeError) batch->writeFailed();
    completion(writeError);
}

@end

@interface LRPromiseSource : NSObject<NSDraggingSource> {
@public
    std::shared_ptr<lanremote::PromiseBatch> batch;
}
@end

@implementation LRPromiseSource

- (NSDragOperation)draggingSession:(NSDraggingSession*)session sourceOperationMaskForDraggingContext:(NSDraggingContext)context {
    static_cast<void>(session);
    static_cast<void>(context);
    return NSDragOperationCopy;
}

- (void)draggingSession:(NSDraggingSession*)session endedAtPoint:(NSPoint)point operation:(NSDragOperation)operation {
    static_cast<void>(session);
    static_cast<void>(point);
    batch->dragEnded(operation != NSDragOperationNone);
}

@end

namespace lanremote {

void startOutboundDrag(QWidget& window, const DragReverseOffer& offer, OutboundDragHooks hooks) {
    if (!(NSEvent.pressedMouseButtons & 1U)) {
        startStagedOutboundDrag(window, std::move(hooks), false);
        return;
    }
    @try {
        NSView* view = (__bridge NSView*)reinterpret_cast<void*>(window.winId());
        if (view.window) {
            const auto screenPosition = NSEvent.mouseLocation;
            const auto point = [view.window convertPointFromScreen:screenPosition];
            const auto local = [view convertPoint:point fromView:nil];
            NSEvent* down = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:point modifierFlags:0
                timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:view.window.windowNumber context:nil
                eventNumber:0 clickCount:1 pressure:1.0];
            auto state = std::make_shared<PromiseBatch>(hooks);
            LRPromiseSource* source = [[LRPromiseSource alloc] init];
            source->batch = state;
            auto* items = [[NSMutableArray<NSDraggingItem*> alloc] initWithCapacity:offer.files.size()];
            std::set<QString> names;
            for (std::size_t i = 0; i < offer.files.size(); ++i) {
                const auto& offered = offer.files[i];
                auto name = offered.filename;
                for (std::size_t version = 1;
                     !names.insert(QString::fromStdString(name).normalized(QString::NormalizationForm_C).toCaseFolded()).second;
                     ++version) {
                    name = file_paths::versionedName(offered.filename, version);
                }
                LRPromiseDelegate* delegate = [[LRPromiseDelegate alloc] init];
                delegate->batch = state;
                delegate->index = i;
                delegate->filename = [NSString stringWithUTF8String:name.c_str()];
                UTType* type = [UTType typeWithFilenameExtension:delegate->filename.pathExtension conformingToType:UTTypeData];
                NSFilePromiseProvider* provider = [[NSFilePromiseProvider alloc]
                    initWithFileType:(type ? type.identifier : UTTypeData.identifier) delegate:delegate];
                provider.userInfo = delegate; // NSFilePromiseProvider's delegate property is weak.
                NSDraggingItem* item = [[NSDraggingItem alloc] initWithPasteboardWriter:provider];
                NSImage* icon = [[NSWorkspace sharedWorkspace] iconForContentType:(type ? type : UTTypeData)];
                [item setDraggingFrame:NSMakeRect(local.x - 12, local.y - 12, 24, 24) contents:icon];
                [items addObject:item];
            }
            if (down && items.count && (NSEvent.pressedMouseButtons & 1U)) {
                NSDraggingSession* session = [view beginDraggingSessionWithItems:items event:down source:source];
                if (session) {
                    static const char lifetime{};
                    objc_setAssociatedObject(session, &lifetime, source, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                    session.animatesToStartingPositionsOnCancelOrFail = NO;
                    if (prefetch(offer.files)) state->request();
                    return;
                }
            }
        }
    } @catch (NSException*) {
        // The verified-download path remains available if Cocoa refuses to start a local gesture.
    }
    startStagedOutboundDrag(window, std::move(hooks), false);
}

} // namespace lanremote
