#include "Application.h"
#include <QApplication>
#include <QClipboard>
#include <QMessageBox>
#include <QScreen>
#include <QTimer>
#include <QDebug>

Application::Application(QObject *parent)
    : QObject(parent)
    , m_capturer(std::make_unique<ScreenCapturer>())
    , m_ocrEngine(std::make_unique<OcrEngine>()) {

    connect(m_capturer.get(), &ScreenCapturer::screenCaptured, this, &Application::onScreenCaptured);
    connect(m_capturer.get(), &ScreenCapturer::captureFailed, this, &Application::onCaptureFailed);
}

Application::~Application() {
    closeAllOverlays();
    qDeleteAll(m_activeOverlays);
    m_activeOverlays.clear();
}

void Application::start() {
    m_tray = new SystemTray(this);
    connect(m_tray, &SystemTray::captureRequested, this, &Application::triggerCapture);
    connect(m_tray, &SystemTray::pinClipboardRequested, this, &Application::pinFromClipboard);
    connect(m_tray, &SystemTray::quitRequested, qApp, &QApplication::quit);

    m_tray->show();

    // Pre-create CaptureOverlays for all connected screens so they are ready instantly!
    initOverlays();
}

void Application::initOverlays() {
    QList<QScreen *> screens = QGuiApplication::screens();
    if (m_activeOverlays.size() == screens.size()) {
        bool matches = true;
        for (int i = 0; i < screens.size(); ++i) {
            if (m_activeOverlays[i]->targetScreen() != screens[i]) {
                matches = false;
                break;
            }
        }
        if (matches) return;
    }

    qDeleteAll(m_activeOverlays);
    m_activeOverlays.clear();

    for (QScreen *s : screens) {
        auto *overlay = new CaptureOverlay(s);
        overlay->hide();
        m_activeOverlays.append(overlay);

        connect(overlay, &CaptureOverlay::pinRequested, this, &Application::onPinRequested);
        connect(overlay, &CaptureOverlay::ocrRequested, this, &Application::onOcrRequested);
        connect(overlay, &CaptureOverlay::scrollCaptureRequested, this, &Application::onScrollCaptureRequested);

        // When user starts selecting on one monitor, clear selection on other monitors
        connect(overlay, &CaptureOverlay::selectionStarted, this, [this](CaptureOverlay *active) {
            for (auto *o : m_activeOverlays) {
                if (o != active) {
                    o->clearSelection();
                }
            }
        });

        // When any overlay finishes/closes, close (hide) all overlays
        connect(overlay, &CaptureOverlay::overlayClosed, this, &Application::closeAllOverlays);
    }
}

#include <QElapsedTimer>

static QElapsedTimer s_totalCaptureTimer;

void Application::triggerCapture() {
    s_totalCaptureTimer.restart();
    QGuiApplication::setOverrideCursor(Qt::CrossCursor);
    closeAllOverlays();
    m_capturer->capture();
}

void Application::closeAllOverlays() {
    for (auto *o : m_activeOverlays) {
        o->hide();
    }
    if (m_scrollOverlay) {
        auto *so = m_scrollOverlay;
        m_scrollOverlay = nullptr;
        so->stopCapture();
        so->hide();
        so->deleteLater();
    }
}

void Application::pinFromClipboard() {
    QClipboard *clipboard = QApplication::clipboard();
    QPixmap pixmap = clipboard->pixmap();
    if (pixmap.isNull()) {
        QMessageBox::information(nullptr, "PixPin 提示", "剪贴板中没有可用的图像数据。");
        return;
    }
    QPoint pos = QCursor::pos() - QPoint(pixmap.width() / 2, pixmap.height() / 2);
    onPinRequested(pixmap, pos);
}

void Application::onScreenCaptured(const QImage &image) {
    QGuiApplication::restoreOverrideCursor();
    if (image.isNull()) {
        onCaptureFailed("捕获到的屏幕图像为空");
        return;
    }

    initOverlays();

    QList<QScreen *> screens = QGuiApplication::screens();
    if (screens.isEmpty() || m_activeOverlays.size() != screens.size()) {
        onCaptureFailed("未检测到有效显示器");
        return;
    }

    QRect totalGeometry;
    for (QScreen *s : screens) {
        totalGeometry = totalGeometry.united(s->geometry());
    }

    double ratioX = (double)image.width() / totalGeometry.width();
    double ratioY = (double)image.height() / totalGeometry.height();

    for (int i = 0; i < screens.size(); ++i) {
        QScreen *s = screens[i];
        QRect screenGeo = s->geometry();
        QRect rawRect(
            qRound((screenGeo.x() - totalGeometry.x()) * ratioX),
            qRound((screenGeo.y() - totalGeometry.y()) * ratioY),
            qRound(screenGeo.width() * ratioX),
            qRound(screenGeo.height() * ratioY)
        );
        rawRect = rawRect.intersected(image.rect());

        QImage screenRawImage = image.copy(rawRect);
        QPixmap screenRawPixmap = QPixmap::fromImage(screenRawImage);

        auto *overlay = m_activeOverlays[i];
        overlay->resetAndSetImage(screenRawPixmap, screenRawImage);
        overlay->showFullScreen();
        overlay->raise();
        overlay->activateWindow();
    }

    qDebug() << "[PERF] Total time from triggerCapture to overlays shown:" << s_totalCaptureTimer.elapsed() << "ms";
}

void Application::onCaptureFailed(const QString &reason) {
    QGuiApplication::restoreOverrideCursor();
    qWarning() << "Capture failed:" << reason;
    if (m_tray) {
        m_tray->showMessage("PixPin 截图失败", reason, QSystemTrayIcon::Warning, 3000);
    }
}

void Application::onPinRequested(const QPixmap &pixmap, const QPoint &pos) {
    if (pixmap.isNull()) return;

    auto *pinWin = new PinWindow(pixmap);

    // If pinning a very tall long screenshot, scale display size to fit comfortably on screen
    // while keeping m_originalPixmap at 100% native resolution for copying/saving/OCR.
    QScreen *targetScreen = QGuiApplication::screenAt(pos);
    if (!targetScreen) targetScreen = QGuiApplication::primaryScreen();
    if (targetScreen) {
        QSize avail = targetScreen->availableGeometry().size();
        qreal maxH = avail.height() * 0.82;
        qreal maxW = avail.width() * 0.82;
        if (pixmap.height() > maxH || pixmap.width() > maxW) {
            qreal fitScale = std::min(maxH / pixmap.height(), maxW / pixmap.width());
            pinWin->setScale(std::clamp(fitScale, 0.2, 1.0));
        }
    }

    if (!pos.isNull()) {
        pinWin->move(pos);
    }
    connect(pinWin, &PinWindow::ocrRequested, this, &Application::onOcrRequested);
    m_pinWindows.append(pinWin);

    connect(pinWin, &PinWindow::destroyed, [this, pinWin]() {
        m_pinWindows.removeAll(pinWin);
    });

    pinWin->show();
}

void Application::onScrollCaptureRequested(QScreen *screen, const QRect &localRect) {
    if (!screen || !localRect.isValid()) {
        closeAllOverlays();
        return;
    }

    if (m_scrollOverlay) {
        m_scrollOverlay->stopCapture();
        m_scrollOverlay->deleteLater();
        m_scrollOverlay = nullptr;
    }

    // Show ScrollCaptureOverlay FIRST while CaptureOverlay on `screen` is still active/focused,
    // so Wayland compositor maps showMaximized() onto the exact same monitor `screen`.
    // Then immediately hide all frozen CaptureOverlays and start PipeWire 80ms later for a clean Frame 0.
    m_scrollOverlay = new ScrollCaptureOverlay(screen, localRect);
    connect(m_scrollOverlay, &ScrollCaptureOverlay::pinRequested, this, &Application::onPinRequested);
    connect(m_scrollOverlay, &ScrollCaptureOverlay::ocrRequested, this, &Application::onOcrRequested);
    connect(m_scrollOverlay, &ScrollCaptureOverlay::closed, this, [this]() {
        if (m_scrollOverlay) {
            auto *so = m_scrollOverlay;
            m_scrollOverlay = nullptr;
            so->deleteLater();
        }
    });
    // Wait 360ms for GNOME Shell's ~250ms window close/open zoom+fade animation to finish completely
    // before PipeWire grabs Frame 0, eliminating any top-of-image ghosting or shrunk border artifact.
    m_scrollOverlay->startCapture(360);

    for (auto *o : m_activeOverlays) {
        o->hide();
    }
}

void Application::onOcrRequested(const QPixmap &pixmap) {
    if (pixmap.isNull()) return;

    QString recognized = m_ocrEngine->recognizeText(pixmap);
    bool hasText = !recognized.trimmed().isEmpty();
    if (!hasText) {
        recognized = "(未识别出清晰文本)";
    } else {
        // Automatically copy recognized text directly to clipboard
        QApplication::clipboard()->setText(recognized);
    }

    auto *dialog = new OcrResultDialog(recognized, hasText);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
}
