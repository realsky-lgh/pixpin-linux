#pragma once

#include <QObject>
#include <QImage>
#include <QRect>
#include <QScreen>
#include <QTimer>
#include <QMutex>
#include <QThread>
#include <atomic>
#include <memory>

class ScrollFrameCapturer : public QObject {
    Q_OBJECT
public:
    explicit ScrollFrameCapturer(QObject *parent = nullptr);
    ~ScrollFrameCapturer() override;

    // Start continuously capturing the given logical global rectangle on targetScreen.
    void start(QScreen *screen, const QRect &globalLogicalRect);
    void stop();
    bool isRunning() const { return m_running.load(); }

signals:
    void frameCaptured(const QImage &frame);
    void captureError(const QString &reason);

private slots:
    void onMutterPipeWireStreamAdded(uint nodeId);
    void onPollMailbox();
    void onX11GrabTick();

private:
    bool startMutterPipeWire(const QRect &globalLogicalRect);
    void startPipeWireWorker(uint nodeId);
    void stopMutterSession();

    QScreen *m_screen = nullptr;
    QRect m_globalRect;
    std::atomic<bool> m_running{false};

    // Mutter ScreenCast DBus state
    QString m_sessionPath;
    QString m_streamPath;
    bool m_signalConnected = false;

    // PipeWire background worker thread & latest-frame mailbox
    QThread *m_pwThread = nullptr;
    std::atomic<bool> m_pwActive{false};
    QMutex m_frameMutex;
    QImage m_pendingFrame;
    bool m_hasPendingFrame = false;

    QTimer *m_mailboxTimer = nullptr;
    QTimer *m_x11Timer = nullptr;
};
