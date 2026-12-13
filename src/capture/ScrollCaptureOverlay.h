#pragma once

#include <QWidget>
#include <QScreen>
#include <QRect>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QPixmap>
#include <memory>
#include "ScrollStitcher.h"
#include "ScrollFrameCapturer.h"

class ScrollCaptureOverlay : public QWidget {
    Q_OBJECT
public:
    explicit ScrollCaptureOverlay(QScreen *screen, const QRect &localLogicalRect, QWidget *parent = nullptr);
    ~ScrollCaptureOverlay() override;

    void startCapture(int streamDelayMs = 0);
    void stopCapture();

signals:
    void pinRequested(const QPixmap &pixmap, const QPoint &pos);
    void ocrRequested(const QPixmap &pixmap);
    void closed();

protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private slots:
    void onFrameCaptured(const QImage &frame);
    void onCaptureError(const QString &reason);
    void onTogglePause();
    void onReset();
    void onCopy();
    void onSave();
    void onPin();
    void onOcr();
    void onCancel();
    void onPulseTick();

private:
    enum class VisualState {
        Waiting,    // Waiting for first frame / idle
        Stitching,  // Actively stitched new frame (green flash)
        Warning,    // Scrolled too fast / mismatch (amber warning)
        Paused      // Paused by user (gray)
    };

    void setupUI();
    void updateWorkareaOffset();
    void layoutFloatingWidgets();
    void updateWindowMask();
    void refreshPreview();
    void setStatusText(const QString &hint, VisualState state);
    QPixmap finalizePixmap();

    QScreen *m_screen = nullptr;
    QRect m_screenLocalRect;    // Screen-local logical rect (relative to screen top-left, used for RecordArea)
    QPoint m_workareaOffset;    // Offset of maximized window origin relative to screen top-left (e.g. GNOME top bar)
    QRect m_captureRect;        // Window-local logical rect matching m_screenLocalRect
    QRect m_borderOuterRect;    // Outer rect of 3px frame border in window-local coords

    std::unique_ptr<ScrollStitcher> m_stitcher;
    std::unique_ptr<ScrollFrameCapturer> m_capturer;

    bool m_isPaused = false;
    bool m_closing = false;
    VisualState m_visualState = VisualState::Waiting;
    int m_pulsePhase = 0;
    QString m_currentHint;
    QTimer *m_pulseTimer = nullptr;
    QTimer *m_stateResetTimer = nullptr;
    QTimer *m_streamStartTimer = nullptr;

    // Floating UI widgets (all placed outside m_captureRect when possible)
    QWidget *m_statusPill = nullptr;
    QLabel *m_statusDot = nullptr;
    QLabel *m_statusLabel = nullptr;

    QWidget *m_previewPanel = nullptr;
    QLabel *m_previewHeaderLabel = nullptr;
    QScrollArea *m_previewScroll = nullptr;
    QLabel *m_previewImageLabel = nullptr;
    int m_previewContentWidth = 220;

    QWidget *m_toolbar = nullptr;
    QPushButton *m_btnPause = nullptr;
    QPushButton *m_btnReset = nullptr;
    QPushButton *m_btnPin = nullptr;
    QPushButton *m_btnOcr = nullptr;
    QPushButton *m_btnSave = nullptr;
    QPushButton *m_btnDone = nullptr;
    QPushButton *m_btnCancel = nullptr;

    bool m_toolbarOverlapsCapture = false;
};
