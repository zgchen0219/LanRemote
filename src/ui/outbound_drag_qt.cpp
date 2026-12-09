#include "ui/outbound_drag_bridge.hpp"

#include <QCoreApplication>
#include <QDrag>
#include <QFile>
#include <QGuiApplication>
#include <QMimeData>
#include <QPointer>
#include <QUrl>
#include <QWidget>

namespace lanremote {
namespace {

QString transferProblem(const ReversePullResult& result) {
    if (result.paths.empty()) return QObject::tr("无法拉取文件 · %1").arg(QString::fromStdString(result.error));
    if (result.saved_to_downloads) return QObject::tr("拉取未完成，已接收的文件已保存至默认目录");
    return QObject::tr("无法移至默认目录，已验证的文件仍在暂存目录");
}

} // namespace

void startStagedOutboundDrag(QWidget& window, OutboundDragHooks hooks, bool enableNativeDrag) {
    const QPointer<QWidget> owner(&window);
    hooks.status(QObject::tr("正在拉取文件…"));
    const auto callback = [owner, hooks, enableNativeDrag](ReversePullResult result) mutable {
        QMetaObject::invokeMethod(QCoreApplication::instance(), [owner, hooks, enableNativeDrag,
                                  result = std::move(result)] {
            if (!owner) return;
            if (!result.error.empty()) {
                hooks.status(transferProblem(result));
                hooks.ended();
                return;
            }
            bool save = true;
            if (enableNativeDrag && QGuiApplication::mouseButtons().testFlag(Qt::LeftButton)) {
                // The native drag can run a nested event loop. Neither the QDrag nor its
                // result callback assumes that the source window survives that loop.
                QPointer<QDrag> drag = new QDrag(owner);
                auto* mime = new QMimeData;
                QList<QUrl> urls;
                for (const auto& path : result.paths) urls << QUrl::fromLocalFile(QFile::decodeName(path.c_str()));
                mime->setUrls(urls);
                drag->setMimeData(mime);
                save = drag->exec(Qt::CopyAction) != Qt::CopyAction;
                if (drag) drag->deleteLater();
            }
            if (!owner) return;
            const auto finished = hooks.finish(save);
            if (save) {
                hooks.status(finished.error.empty() ? QObject::tr("已拉取并保存至默认目录")
                                                     : transferProblem(finished));
            } else {
                hooks.status(QObject::tr("已交付拉取的文件"));
            }
            hooks.ended();
        }, Qt::QueuedConnection);
    };
    if (!hooks.pull(callback)) {
        hooks.cancel();
        hooks.status(QObject::tr("文件拉取请求已失效"));
        hooks.ended();
    }
}

#ifndef __APPLE__
void startOutboundDrag(QWidget& window, const DragReverseOffer&, OutboundDragHooks hooks) {
    startStagedOutboundDrag(window, std::move(hooks), true);
}
#endif

} // namespace lanremote
