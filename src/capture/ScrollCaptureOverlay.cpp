#include "ScrollCaptureOverlay.h"
#include "ScreenCapturer.h"
#include <QPainter>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QScrollBar>
#include <QFrame>
#include <QKeyEvent>
#include <QResizeEvent>
#include <QApplication>
#include <QClipboard>
#include <QFileDialog>
#include <QDateTime>
#include <QStandardPaths>
#include <QMessageBox>
#include <QWindow>
#include <QDebug>
#include <algorithm>

static constexpr int kBorderWidth = 3;

ScrollCaptureOverlay::ScrollCaptureOverlay(QScreen *screen, const QRect &localLogicalRect, QWidget *parent)
    : QWidget(parent, Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool)
    , m_screen(screen)
    , m_screenLocalRect(localLogicalRect.normalized())
    , m_captureRect(localLogicalRect.normalized())
    , m_stitcher(std::make_unique<ScrollStitcher>())
    , m_capturer(std::make_unique<ScrollFrameCapturer>()) {
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setFocusPolicy(Qt::StrongFocus);

    winId();
    if (windowHandle() && m_screen) {
        windowHandle()->setScreen(m_screen);
    }
    if (m_screen) {
        setGeometry(m_screen->geometry());
    }

    m_borderOuterRect = m_captureRect.adjusted(-kBorderWidth, -kBorderWidth, kBorderWidth, kBorderWidth);

    setupUI();
    layoutFloatingWidgets();
    updateWindowMask();

    connect(m_capturer.get(), &ScrollFrameCapturer::frameCaptured, this, &ScrollCaptureOverlay::onFrameCaptured);
    connect(m_capturer.get(), &ScrollFrameCapturer::captureError, this, &ScrollCaptureOverlay::onCaptureError);

    m_pulseTimer = new QTimer(this);
    m_pulseTimer->setInterval(450);
    connect(m_pulseTimer, &QTimer::timeout, this, &ScrollCaptureOverlay::onPulseTick);

    m_stateResetTimer = new QTimer(this);
    m_stateResetTimer->setSingleShot(true);
    m_stateResetTimer->setInterval(600);
    connect(m_stateResetTimer, &QTimer::timeout, this, [this]() {
        if (!m_isPaused && m_visualState == VisualState::Stitching) {
            m_visualState = VisualState::Waiting;
            update(m_borderOuterRect.intersected(rect()));
        }
    });

    m_streamStartTimer = new QTimer(this);
    m_streamStartTimer->setSingleShot(true);
    connect(m_streamStartTimer, &QTimer::timeout, this, [this]() {
        if (m_closing || !m_screen) return;
        QRect globalRect(m_screen->geometry().topLeft() + m_screenLocalRect.topLeft(), m_screenLocalRect.size());
        m_capturer->start(m_screen, globalRect);
    });
}

ScrollCaptureOverlay::~ScrollCaptureOverlay() {
    stopCapture();
}

void ScrollCaptureOverlay::setupUI() {
    // 1. Top Status Pill
    m_statusPill = new QWidget(this);
    m_statusPill->setObjectName("statusPill");
    m_statusPill->setStyleSheet(
        "#statusPill {"
        "   background-color: rgba(24, 24, 28, 0.94);"
        "   border: 1px solid rgba(255, 255, 255, 0.16);"
        "   border-radius: 14px;"
        "}"
    );
    auto *pillLayout = new QHBoxLayout(m_statusPill);
    pillLayout->setContentsMargins(10, 4, 12, 4);
    pillLayout->setSpacing(7);

    m_statusDot = new QLabel(m_statusPill);
    m_statusDot->setFixedSize(8, 8);
    m_statusDot->setStyleSheet("background-color: #007AFF; border-radius: 4px;");

    m_statusLabel = new QLabel("长截图准备中 · 请在框内向下滚动滚轮", m_statusPill);
    m_statusLabel->setStyleSheet("color: #F2F2F7; font-size: 12px; font-weight: 500; background: transparent;");

    pillLayout->addWidget(m_statusDot);
    pillLayout->addWidget(m_statusLabel);
    m_statusPill->adjustSize();

    // 2. Side Live Preview Panel
    m_previewPanel = new QWidget(this);
    m_previewPanel->setObjectName("previewPanel");
    m_previewPanel->setStyleSheet(
        "#previewPanel {"
        "   background-color: rgba(24, 24, 28, 0.94);"
        "   border: 1px solid rgba(255, 255, 255, 0.16);"
        "   border-radius: 8px;"
        "}"
    );
    auto *previewLayout = new QVBoxLayout(m_previewPanel);
    previewLayout->setContentsMargins(8, 8, 8, 8);
    previewLayout->setSpacing(6);

    m_previewHeaderLabel = new QLabel("实时预览 · 等待画面...", m_previewPanel);
    m_previewHeaderLabel->setStyleSheet("color: #D1D1D6; font-size: 12px; font-weight: bold; background: transparent;");
    previewLayout->addWidget(m_previewHeaderLabel);

    m_previewScroll = new QScrollArea(m_previewPanel);
    m_previewScroll->setFrameShape(QFrame::NoFrame);
    m_previewScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_previewScroll->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_previewScroll->setWidgetResizable(false);
    m_previewScroll->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
    m_previewScroll->setStyleSheet(
        "QScrollArea { background-color: rgba(12, 12, 14, 0.85); border-radius: 4px; }"
        "QScrollBar:vertical { background: transparent; width: 6px; margin: 2px 0; }"
        "QScrollBar::handle:vertical { background: rgba(255, 255, 255, 0.30); border-radius: 3px; min-height: 24px; }"
        "QScrollBar::handle:vertical:hover { background: rgba(255, 255, 255, 0.50); }"
        "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0px; }"
    );

    m_previewImageLabel = new QLabel(m_previewScroll);
    m_previewImageLabel->setAlignment(Qt::AlignTop | Qt::AlignHCenter);
    m_previewImageLabel->setStyleSheet("background: transparent;");
    m_previewScroll->setWidget(m_previewImageLabel);
    previewLayout->addWidget(m_previewScroll, 1);

    // 3. Floating Action Toolbar
    m_toolbar = new QWidget(this);
    m_toolbar->setObjectName("scrollToolbar");
    m_toolbar->setFixedHeight(40);
    m_toolbar->setStyleSheet(
        "#scrollToolbar {"
        "   background-color: rgba(28, 28, 32, 0.96);"
        "   border: 1px solid rgba(255, 255, 255, 0.18);"
        "   border-radius: 8px;"
        "}"
        "QPushButton {"
        "   background: transparent;"
        "   color: #ECECEC;"
        "   font-size: 13px;"
        "   font-weight: 600;"
        "   border: none;"
        "   border-radius: 5px;"
        "   padding: 4px 9px;"
        "   min-height: 28px;"
        "}"
        "QPushButton:hover {"
        "   background-color: rgba(255, 255, 255, 0.14);"
        "}"
        "QPushButton#btnDone {"
        "   background-color: #007AFF;"
        "   color: white;"
        "   padding: 4px 12px;"
        "}"
        "QPushButton#btnDone:hover {"
        "   background-color: #1A88FF;"
        "}"
        "QPushButton#btnCancel:hover {"
        "   background-color: rgba(255, 59, 48, 0.85);"
        "   color: white;"
        "}"
    );

    auto *tbLayout = new QHBoxLayout(m_toolbar);
    tbLayout->setContentsMargins(6, 4, 6, 4);
    tbLayout->setSpacing(4);

    auto makeBtn = [this](const QString &text, const QString &tip, const QString &objName = QString()) {
        auto *btn = new QPushButton(text, m_toolbar);
        btn->setToolTip(tip);
        btn->setCursor(Qt::PointingHandCursor);
        if (!objName.isEmpty()) btn->setObjectName(objName);
        return btn;
    };

    m_btnPause = makeBtn("⏸ 暂停", "暂停 / 继续滚动拼接 (Space)");
    m_btnReset = makeBtn("🔄 重置", "清空已拼接内容并重新开始");

    auto *sep1 = new QFrame(m_toolbar);
    sep1->setFrameShape(QFrame::VLine);
    sep1->setStyleSheet("color: rgba(255,255,255,0.2);");

    m_btnPin = makeBtn("📌", "贴图到屏幕 (Ctrl+P)");
    m_btnOcr = makeBtn("🔤", "长图文字识别 OCR (Shift+C)");
    m_btnSave = makeBtn("💾", "保存长截图 (Ctrl+S)");

    auto *sep2 = new QFrame(m_toolbar);
    sep2->setFrameShape(QFrame::VLine);
    sep2->setStyleSheet("color: rgba(255,255,255,0.2);");

    m_btnDone = makeBtn("✓ 完成", "完成并复制到剪贴板 (Enter / Ctrl+C)", "btnDone");
    m_btnCancel = makeBtn("✕", "取消长截图 (Esc)", "btnCancel");

    tbLayout->addWidget(m_btnPause);
    tbLayout->addWidget(m_btnReset);
    tbLayout->addWidget(sep1);
    tbLayout->addWidget(m_btnPin);
    tbLayout->addWidget(m_btnOcr);
    tbLayout->addWidget(m_btnSave);
    tbLayout->addWidget(sep2);
    tbLayout->addWidget(m_btnDone);
    tbLayout->addWidget(m_btnCancel);

    m_toolbar->adjustSize();

    connect(m_btnPause, &QPushButton::clicked, this, &ScrollCaptureOverlay::onTogglePause);
    connect(m_btnReset, &QPushButton::clicked, this, &ScrollCaptureOverlay::onReset);
    connect(m_btnPin, &QPushButton::clicked, this, &ScrollCaptureOverlay::onPin);
    connect(m_btnOcr, &QPushButton::clicked, this, &ScrollCaptureOverlay::onOcr);
    connect(m_btnSave, &QPushButton::clicked, this, &ScrollCaptureOverlay::onSave);
    connect(m_btnDone, &QPushButton::clicked, this, &ScrollCaptureOverlay::onCopy);
    connect(m_btnCancel, &QPushButton::clicked, this, &ScrollCaptureOverlay::onCancel);
}

void ScrollCaptureOverlay::updateWorkareaOffset() {
    QScreen *actualScreen = (windowHandle() && windowHandle()->screen()) ? windowHandle()->screen() : m_screen;
    if (!actualScreen) return;

    if (ScreenCapturer::isWayland()) {
        // On GNOME Wayland, showFullScreen() forces an opaque black compositor backdrop behind
        // transparent windows. Using showMaximized() preserves 100% alpha transparency, while
        // Mutter offsets the maximized surface below the top panel (e.g. 40px on primary monitor, 0px on secondary).
        int dh = actualScreen->geometry().height() - height();
        int dw = actualScreen->geometry().width() - width();
        int offsetY = (dh > 0 && dh <= 64) ? dh : (dh > 64 ? 36 : 0);
        int offsetX = (dw > 0 && dw <= 100) ? dw : 0;
        m_workareaOffset = QPoint(offsetX, offsetY);
    } else {
        m_workareaOffset = QPoint(0, 0);
    }

    m_captureRect = m_screenLocalRect.translated(-m_workareaOffset);
    m_borderOuterRect = m_captureRect.adjusted(-kBorderWidth, -kBorderWidth, kBorderWidth, kBorderWidth);
}

void ScrollCaptureOverlay::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    updateWorkareaOffset();
    layoutFloatingWidgets();
    updateWindowMask();
    update();
}

void ScrollCaptureOverlay::layoutFloatingWidgets() {
    const QRect bounds = rect();
    const int margin = 8;

    // 1. Toolbar positioning: prefer below outer border, then above, then bottom-inside fallback
    m_toolbar->adjustSize();
    int tbW = m_toolbar->width();
    int tbH = m_toolbar->height();
    int tbX = std::clamp(m_borderOuterRect.right() - tbW + 1, bounds.left() + margin, bounds.right() - tbW - margin);
    int tbY = m_borderOuterRect.bottom() + margin;

    m_toolbarOverlapsCapture = false;
    if (tbY + tbH > bounds.bottom() - 4) {
        // Try placing above
        int aboveY = m_borderOuterRect.top() - margin - tbH;
        if (aboveY >= bounds.top() + 4) {
            tbY = aboveY;
        } else {
            // Fullscreen height selection fallback: float near bottom center
            tbY = bounds.bottom() - tbH - 8;
            m_toolbarOverlapsCapture = m_captureRect.intersects(QRect(tbX, tbY, tbW, tbH));
        }
    }
    m_toolbar->move(tbX, tbY);

    // 2. Status Pill positioning: prefer above capture box if not colliding with toolbar
    m_statusPill->adjustSize();
    int pillW = m_statusPill->width();
    int pillH = m_statusPill->height();
    int pillX = std::clamp(m_borderOuterRect.left(), bounds.left() + margin, bounds.right() - pillW - margin);
    int pillY = m_borderOuterRect.top() - margin - pillH;
    QRect pillCandidate(pillX, pillY, pillW, pillH);

    bool showPill = true;
    if (pillY < bounds.top() + 4 || pillCandidate.intersects(m_toolbar->geometry())) {
        // Try below on the left side if toolbar is above or doesn't collide
        int belowY = m_borderOuterRect.bottom() + margin;
        QRect belowCand(pillX, belowY, pillW, pillH);
        if (belowY + pillH <= bounds.bottom() - 4 && !belowCand.intersects(m_toolbar->geometry())) {
            pillY = belowY;
        } else {
            showPill = false; // Will show status in preview header instead so we never intrude into captureRect
        }
    }
    m_statusPill->setVisible(showPill);
    if (showPill) {
        m_statusPill->move(pillX, pillY);
    }

    // 3. Live Preview Panel: place to the right of capture box, or left if tight
    int rightSpace = bounds.right() - m_borderOuterRect.right() - 16;
    int leftSpace = m_borderOuterRect.left() - bounds.left() - 16;

    int panelW = 248;
    int panelX = -1;
    if (rightSpace >= 190) {
        panelW = std::min(260, rightSpace);
        panelX = m_borderOuterRect.right() + 12;
    } else if (leftSpace >= 190) {
        panelW = std::min(260, leftSpace);
        panelX = m_borderOuterRect.left() - 12 - panelW;
    }

    if (panelX >= 0) {
        int panelH = std::clamp(m_borderOuterRect.height(), 280, bounds.height() - 60);
        int panelY = std::clamp(m_borderOuterRect.top(), bounds.top() + 12, bounds.bottom() - panelH - 12);
        QRect panelRect(panelX, panelY, panelW, panelH);

        // Avoid overlapping toolbar
        if (panelRect.intersects(m_toolbar->geometry())) {
            if (m_toolbar->geometry().top() > m_borderOuterRect.bottom()) {
                panelRect.setBottom(std::max(panelRect.top() + 200, m_toolbar->geometry().top() - 8));
            }
        }

        m_previewPanel->setGeometry(panelRect);
        m_previewPanel->show();
        m_previewContentWidth = std::max(120, panelW - 26);
    } else {
        m_previewPanel->hide();
    }
}

void ScrollCaptureOverlay::updateWindowMask() {
    // Crucial for Wayland & X11 click-through / scroll-through:
    // ONLY the thin outer border + floating UI panels receive input;
    // the entire interior of m_captureRect (and the rest of the desktop) passes mouse/wheel events straight through!
    QRegion mask;

    QRect clampedOuter = m_borderOuterRect.intersected(rect());
    QRegion borderRegion(clampedOuter);
    borderRegion -= QRegion(m_captureRect);
    mask += borderRegion;

    if (m_toolbar && m_toolbar->isVisible()) {
        mask += QRegion(m_toolbar->geometry());
    }
    if (m_statusPill && m_statusPill->isVisible()) {
        mask += QRegion(m_statusPill->geometry());
    }
    if (m_previewPanel && m_previewPanel->isVisible()) {
        mask += QRegion(m_previewPanel->geometry());
    }

    setMask(mask);
}

void ScrollCaptureOverlay::startCapture(int streamDelayMs) {
    if (!m_screen) return;

    m_stitcher->reset();
    m_isPaused = false;
    m_closing = false;
    m_btnPause->setText("⏸ 暂停");

    setStatusText("等待画面 · 请将鼠标移入框内向下滚动滚轮", VisualState::Waiting);

    if (ScreenCapturer::isWayland()) {
        // Avoid showFullScreen() on Wayland because Mutter renders a solid black backdrop behind fullscreen windows!
        showMaximized();
    } else {
        showFullScreen();
    }
    raise();
    activateWindow();
    updateWorkareaOffset();
    layoutFloatingWidgets();
    updateWindowMask();

    m_pulseTimer->start();

    if (streamDelayMs > 0) {
        m_streamStartTimer->start(streamDelayMs);
    } else {
        QRect globalRect(m_screen->geometry().topLeft() + m_screenLocalRect.topLeft(), m_screenLocalRect.size());
        m_capturer->start(m_screen, globalRect);
    }
}

void ScrollCaptureOverlay::stopCapture() {
    if (m_streamStartTimer) m_streamStartTimer->stop();
    if (m_pulseTimer) m_pulseTimer->stop();
    if (m_stateResetTimer) m_stateResetTimer->stop();
    if (m_capturer) m_capturer->stop();
}

void ScrollCaptureOverlay::setStatusText(const QString &hint, VisualState state) {
    m_currentHint = hint;
    m_visualState = state;

    QString dimPrefix;
    if (m_stitcher->hasImage()) {
        dimPrefix = QString("长截图 %1×%2 · ").arg(m_stitcher->imageWidth()).arg(m_stitcher->totalHeight());
    } else {
        dimPrefix = "长截图 · ";
    }

    m_statusLabel->setText(dimPrefix + hint);
    m_statusPill->adjustSize();

    // Keep pill within screen bounds & update mask if pill grew
    QRect bounds = rect();
    int pillX = std::clamp(m_statusPill->x(), bounds.left() + 8, bounds.right() - m_statusPill->width() - 8);
    m_statusPill->move(pillX, m_statusPill->y());

    QString dotColor = "#007AFF";
    if (state == VisualState::Stitching) dotColor = "#34C759";
    else if (state == VisualState::Warning) dotColor = "#FF9500";
    else if (state == VisualState::Paused) dotColor = "#8E8E93";
    m_statusDot->setStyleSheet(QString("background-color: %1; border-radius: 4px;").arg(dotColor));

    if (m_previewHeaderLabel) {
        if (m_stitcher->hasImage()) {
            m_previewHeaderLabel->setText(QString("实时预览 · %1 × %2 px")
                .arg(m_stitcher->imageWidth()).arg(m_stitcher->totalHeight()));
        } else {
            m_previewHeaderLabel->setText("实时预览 · 等待画面...");
        }
    }

    updateWindowMask();
    update(m_borderOuterRect.intersected(rect()));
}

void ScrollCaptureOverlay::onPulseTick() {
    if (m_isPaused) return;
    m_pulsePhase = (m_pulsePhase + 1) % 2;
    if (m_visualState == VisualState::Waiting) {
        m_statusDot->setStyleSheet(m_pulsePhase == 0
            ? "background-color: #007AFF; border-radius: 4px;"
            : "background-color: #5AC8FA; border-radius: 4px;");
    }
}

void ScrollCaptureOverlay::onFrameCaptured(const QImage &frame) {
    if (m_isPaused || m_closing || frame.isNull()) return;

    // If toolbar had to overlap a fullscreen capture rect, exclude its physical pixel height from stitching
    if (m_toolbarOverlapsCapture && !m_stitcher->hasImage() && m_captureRect.height() > 0) {
        int overlapLogical = std::max(0, m_captureRect.bottom() - m_toolbar->geometry().top() + 8);
        double scaleY = double(frame.height()) / double(m_captureRect.height());
        m_stitcher->setExcludeBottomPixels(qRound(overlapLogical * scaleY));
    }

    StitchResult res = m_stitcher->addFrame(frame);

    switch (res.status) {
        case StitchStatus::Initialized:
            setStatusText("请在框内缓慢向下滚动滚轮", VisualState::Waiting);
            refreshPreview();
            break;

        case StitchStatus::Stitched:
            setStatusText(QString("已拼接 +%1px · 继续向下滚动，完成后点 ✓").arg(res.deltaY), VisualState::Stitching);
            m_stateResetTimer->start();
            refreshPreview();
            break;

        case StitchStatus::ScrolledUp:
            setStatusText("向上回滚中（不重复拼接），请继续向下滚动", VisualState::Waiting);
            break;

        case StitchStatus::AlreadyCaptured:
            setStatusText("正在经过已拼接区域，继续向下滚动以拼接新内容", VisualState::Waiting);
            break;

        case StitchStatus::TooFast:
            setStatusText("滚动过快！请稍微向上回滚一点再继续", VisualState::Warning);
            break;

        case StitchStatus::MaxHeightReached:
            setStatusText("已达最大长度限制，请点击完成保存", VisualState::Warning);
            break;

        case StitchStatus::NoChange:
        default:
            break;
    }
}

void ScrollCaptureOverlay::onCaptureError(const QString &reason) {
    stopCapture();
    hide();
    QMessageBox::warning(nullptr, "PixPin 长截图", reason);
    if (!m_closing) {
        m_closing = true;
        emit closed();
    }
}

void ScrollCaptureOverlay::refreshPreview() {
    if (!m_previewPanel || !m_previewPanel->isVisible() || !m_stitcher->hasImage()) return;

    QImage preview = m_stitcher->previewImage(m_previewContentWidth);
    if (preview.isNull()) return;

    QPixmap pm = QPixmap::fromImage(preview);
    m_previewImageLabel->setPixmap(pm);
    m_previewImageLabel->resize(pm.size());

    // Auto-scroll preview to the bottom so user watches new content stitching in real-time
    if (auto *vbar = m_previewScroll->verticalScrollBar()) {
        vbar->setValue(vbar->maximum());
    }
}

void ScrollCaptureOverlay::onTogglePause() {
    m_isPaused = !m_isPaused;
    if (m_isPaused) {
        m_btnPause->setText("▶ 继续");
        setStatusText("已暂停拼接 · 点击 ▶ 继续", VisualState::Paused);
    } else {
        m_btnPause->setText("⏸ 暂停");
        setStatusText("已恢复 · 请在框内向下滚动滚轮", VisualState::Waiting);
    }
}

void ScrollCaptureOverlay::onReset() {
    m_stitcher->reset();
    m_isPaused = false;
    m_btnPause->setText("⏸ 暂停");
    m_previewImageLabel->clear();
    m_previewImageLabel->resize(0, 0);
    setStatusText("已重置 · 等待新画面，请向下滚动", VisualState::Waiting);
}

QPixmap ScrollCaptureOverlay::finalizePixmap() {
    stopCapture();
    QImage img = m_stitcher->resultImage();
    if (img.isNull()) return QPixmap();
    return QPixmap::fromImage(img);
}

void ScrollCaptureOverlay::onCopy() {
    if (m_closing) return;
    m_closing = true;

    // Crucial for Wayland: commit clipboard selection BEFORE hiding/destroying this surface,
    // while the window still holds active compositor focus and the click/key input serial!
    QImage img = m_stitcher->resultImage();
    if (!img.isNull()) {
        QApplication::clipboard()->setPixmap(QPixmap::fromImage(img));
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    }

    stopCapture();
    hide();
    emit closed();
}

void ScrollCaptureOverlay::onSave() {
    if (m_closing) return;
    m_closing = true;
    QPixmap pm = finalizePixmap();
    hide();
    if (!pm.isNull()) {
        QString defaultPath = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
        QString fileName = QString("PixPin_Long_%1.png").arg(QDateTime::currentDateTime().toString("yyyyMMdd_hhmmss"));
        QString filePath = QFileDialog::getSaveFileName(
            nullptr, "保存长截图", defaultPath + "/" + fileName,
            "PNG 图像 (*.png);;JPEG 图像 (*.jpg)"
        );
        if (!filePath.isEmpty()) {
            if (!filePath.endsWith(".png", Qt::CaseInsensitive)
                && !filePath.endsWith(".jpg", Qt::CaseInsensitive)
                && !filePath.endsWith(".jpeg", Qt::CaseInsensitive)) {
                filePath += ".png";
            }
            pm.save(filePath);
        }
    }
    emit closed();
}

void ScrollCaptureOverlay::onPin() {
    if (m_closing) return;
    m_closing = true;
    QPixmap pm = finalizePixmap();
    hide();
    if (!pm.isNull() && m_screen) {
        QPoint globalPos = m_screen->geometry().topLeft() + m_screenLocalRect.topLeft();
        emit pinRequested(pm, globalPos);
    }
    emit closed();
}

void ScrollCaptureOverlay::onOcr() {
    if (m_closing) return;
    m_closing = true;
    QPixmap pm = finalizePixmap();
    hide();
    if (!pm.isNull()) {
        emit ocrRequested(pm);
    }
    emit closed();
}

void ScrollCaptureOverlay::onCancel() {
    if (m_closing) return;
    m_closing = true;
    stopCapture();
    hide();
    emit closed();
}

void ScrollCaptureOverlay::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    // Clear entire surface transparent
    p.setCompositionMode(QPainter::CompositionMode_Source);
    p.fillRect(rect(), Qt::transparent);
    p.setCompositionMode(QPainter::CompositionMode_SourceOver);

    // Choose border color based on current stitching state
    QColor borderColor(0, 122, 255); // PixPin Blue
    if (m_visualState == VisualState::Stitching) {
        borderColor = QColor(52, 199, 89); // Emerald Green on active stitch
    } else if (m_visualState == VisualState::Warning) {
        borderColor = QColor(255, 149, 0); // Amber Warning on too-fast scroll
    } else if (m_visualState == VisualState::Paused) {
        borderColor = QColor(142, 142, 147); // Neutral Gray when paused
    }

    // Draw crisp outer frame strictly outside m_captureRect
    QRect r = m_borderOuterRect;
    p.setPen(Qt::NoPen);
    p.setBrush(borderColor);

    // Top bar
    p.drawRect(r.left(), r.top(), r.width(), kBorderWidth);
    // Bottom bar
    p.drawRect(r.left(), m_captureRect.bottom() + 1, r.width(), kBorderWidth);
    // Left bar
    p.drawRect(r.left(), m_captureRect.top(), kBorderWidth, m_captureRect.height());
    // Right bar
    p.drawRect(m_captureRect.right() + 1, m_captureRect.top(), kBorderWidth, m_captureRect.height());
}

void ScrollCaptureOverlay::keyPressEvent(QKeyEvent *event) {
    if (event->key() == Qt::Key_Escape) {
        onCancel();
    } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
        onCopy();
    } else if (event->key() == Qt::Key_Space) {
        onTogglePause();
    } else if (event->key() == Qt::Key_C && (event->modifiers() & Qt::ControlModifier)) {
        onCopy();
    } else if (event->key() == Qt::Key_S && (event->modifiers() & Qt::ControlModifier)) {
        onSave();
    } else if (event->key() == Qt::Key_P && (event->modifiers() & Qt::ControlModifier)) {
        onPin();
    } else if (event->key() == Qt::Key_C && (event->modifiers() & Qt::ShiftModifier)) {
        onOcr();
    } else {
        QWidget::keyPressEvent(event);
    }
}
